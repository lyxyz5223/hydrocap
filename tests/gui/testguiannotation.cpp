/**
 * @file testguiannotation.cpp
 * @brief 画笔标注：绘制、归一化坐标、处理器合成与"没开标注时原样放行"。
 */

#include "gui/wpsrecannotation.h"
#include "gui/wpsrecicons.h"
#include "gui/wpsrecprocessorchain.h"

#include "wpsrec/media/wpsrecframebuffer.h"
#include "wpsrec/media/wpsrecvideoframe.h"
#include "wpsrec/port/iwpsrecframesink.h"

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QImage>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QThread>
#include <QToolButton>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

namespace wpsrec::gui {
namespace {

using media::WpsRecFrameBuffer;
using media::WpsRecPlaneView;
using media::WpsRecPixelFormat;
using media::WpsRecVideoFormat;
using media::WpsRecVideoFrame;

class CollectingSink final : public port::IWpsRecVideoFrameSink {
public:
    WpsRecStatus onVideoFrame(const media::WpsRecVideoFrame& frame) override
    {
        frames.push_back(frame);
        return WpsRecStatus{};
    }

    std::vector<WpsRecVideoFrame> frames;
};

WpsRecVideoFrame makeSolidBgra(int width, int height, std::uint8_t b, std::uint8_t g,
                               std::uint8_t r)
{
    auto buffer = WpsRecFrameBuffer::allocate(static_cast<std::size_t>(width) * height * 4);
    for (int y = 0; y < height; ++y) {
        auto* row = buffer->data() + static_cast<std::ptrdiff_t>(y) * width * 4;
        for (int x = 0; x < width; ++x) {
            row[x * 4 + 0] = b;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = r;
            row[x * 4 + 3] = 255;
        }
    }
    std::array<WpsRecPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = WpsRecPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(width) * 4};
    const WpsRecVideoFormat format{width, height, WpsRecPixelFormat::Bgra, {30, 1}};
    return WpsRecVideoFrame{format, media::WpsRecMediaTime{0}, buffer, planes, 1,
                            media::WpsRecMediaTime::zero()};
}

std::array<std::uint8_t, 4> pixelAt(const WpsRecVideoFrame& frame, int x, int y)
{
    const auto& plane = frame.planes()[0];
    const auto* pixel = plane.data + static_cast<std::ptrdiff_t>(y) * plane.stride + x * 4;
    return {pixel[0], pixel[1], pixel[2], pixel[3]};
}

void drawWithMouse(WpsRecAnnotationOverlay& overlay, const QPoint& from, const QPoint& to)
{
    const QPointF start(from);
    const QPointF end(to);
    QMouseEvent press(QEvent::MouseButtonPress, start, start, Qt::LeftButton, Qt::LeftButton,
                      Qt::NoModifier);
    QCoreApplication::sendEvent(&overlay, &press);
    QMouseEvent move(QEvent::MouseMove, end, end, Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(&overlay, &move);
    QMouseEvent release(QEvent::MouseButtonRelease, end, end, Qt::LeftButton, Qt::NoButton,
                        Qt::NoModifier);
    QCoreApplication::sendEvent(&overlay, &release);
}

TEST(AnnotationPainting, DrawsAPenLineIntoAnArgbImage)
{
    QImage image(200, 100, QImage::Format_ARGB32);
    image.fill(Qt::transparent);

    WpsRecAnnotationStroke stroke;
    stroke.tool = WpsRecAnnotationTool::Pen;
    stroke.color = QColor(255, 0, 0);
    stroke.widthRatio = 0.02;
    stroke.points = {QPointF(0.1, 0.5), QPointF(0.9, 0.5)};
    const std::vector<WpsRecAnnotationStroke> strokes{stroke};

    {
        QPainter painter(&image);
        paintAnnotationStrokes(painter, image.size(), strokes);
    }

    const QColor center = image.pixelColor(100, 50);
    EXPECT_GT(center.red(), 180);
    EXPECT_LT(center.blue(), 60);
    EXPECT_EQ(image.pixelColor(10, 10).alpha(), 0);
}

TEST(AnnotationPainting, NormalizedPointsSurviveDifferentFrameSizes)
{
    WpsRecAnnotationStroke stroke;
    stroke.points = {QPointF(0.25, 0.25), QPointF(0.75, 0.25)};

    const QRect small = annotationDirtyRect({stroke}, QSize(200, 100));
    const QRect large = annotationDirtyRect({stroke}, QSize(400, 200));

    EXPECT_NEAR(small.center().x() / 200.0, 0.5, 0.02);
    EXPECT_NEAR(large.center().x() / 400.0, 0.5, 0.02);
    EXPECT_NEAR(small.center().y() / 100.0, 0.25, 0.05);
}

TEST(AnnotationOverlay, PassesFramesThroughWhileNoStrokeIsComposited)
{
    WpsRecAnnotationOverlay overlay;
    overlay.resize(320, 240);
    overlay.begin();
    const WpsRecVideoFrame input = makeSolidBgra(320, 240, 32, 32, 32);

    CollectingSink sink;
    ASSERT_TRUE(overlay.process(input, sink).ok());
    ASSERT_EQ(sink.frames.size(), 1u);
    EXPECT_EQ(sink.frames[0].buffer(), input.buffer());
    EXPECT_EQ(pixelAt(sink.frames[0], 10, 10)[0], 32);
}

TEST(AnnotationOverlay, DrawsAMouseStrokeIntoTheCompositedFrame)
{
    WpsRecAnnotationOverlay overlay;
    overlay.resize(320, 240);
    overlay.begin();
    overlay.setTool(WpsRecAnnotationTool::Pen);
    overlay.setColor(QColor(255, 0, 0));
    overlay.setWidthPixels(8);
    drawWithMouse(overlay, QPoint(40, 120), QPoint(280, 120));
    ASSERT_EQ(overlay.strokeCount(), 1u);

    const WpsRecVideoFrame input = makeSolidBgra(320, 240, 32, 32, 32);
    CollectingSink sink;
    ASSERT_TRUE(overlay.process(input, sink).ok());
    ASSERT_EQ(sink.frames.size(), 1u);

    const auto out = pixelAt(sink.frames[0], 160, 120);
    EXPECT_GT(out[2], 150);
    EXPECT_NE(sink.frames[0].buffer(), input.buffer());
    // 输入帧不能被改写：会话可能还有别的消费者拿着同一块 buffer。
    EXPECT_EQ(pixelAt(input, 160, 120)[0], 32);
    EXPECT_EQ(pixelAt(input, 160, 120)[2], 32);
}

#ifdef Q_OS_WIN
TEST(AnnotationOverlay, EmptyCanvasReceivesNativeMouseHits)
{
    // 覆盖层是分层窗口：如果整块画布 alpha 全为 0，Windows 的命中测试会直接
    // 把鼠标交给下层窗口，用户一笔都画不出来。这里用 WindowFromPoint 复现
    // 真实的系统命中测试，而不是 QTest 直接投递事件。
    WpsRecAnnotationOverlay overlay;
    overlay.resize(360, 240);
    overlay.move(40, 40);
    overlay.begin();
    overlay.show();
    QCoreApplication::processEvents();
    QThread::msleep(80);
    QCoreApplication::processEvents();

    const QPoint global = overlay.mapToGlobal(QPoint(180, 120));
    const POINT point{global.x(), global.y()};
    const HWND hit = WindowFromPoint(point);
    ASSERT_NE(hit, nullptr);
    EXPECT_EQ(GetAncestor(hit, GA_ROOT), reinterpret_cast<HWND>(overlay.winId()));

    overlay.hide();
}
#endif

TEST(AnnotationToolbar, IsAnIndependentWindowWithIconOnlyButtons)
{
    WpsRecAnnotationToolbar toolbar(nullptr);

    // 绘制工具必须和录制工具一样是独立顶层窗口：挂到画布下面拖动会卡，
    // 层次由主窗口的 raiseOverlayStack() 统一维护。
    EXPECT_EQ(toolbar.parentWidget(), nullptr);
    EXPECT_NE(toolbar.winId(), 0);

    struct ButtonCase {
        const char* name;
        WpsRecIcon icon;
    };
    const ButtonCase cases[] = {
        {"annotationPenButton", WpsRecIcon::Pen},
        {"annotationHighlighterButton", WpsRecIcon::Highlighter},
        {"annotationRectangleButton", WpsRecIcon::Rectangle},
        {"annotationArrowButton", WpsRecIcon::Arrow},
        {"annotationEraserButton", WpsRecIcon::Eraser},
        {"annotationUndoButton", WpsRecIcon::Undo},
        {"annotationClearButton", WpsRecIcon::Trash},
    };
    for (const ButtonCase& item : cases) {
        auto* button = toolbar.findChild<QToolButton*>(QString::fromLatin1(item.name));
        ASSERT_NE(button, nullptr) << item.name;
        EXPECT_TRUE(button->text().isEmpty()) << "工具按钮只能显示图标";
        EXPECT_FALSE(button->icon().isNull()) << item.name;
        EXPECT_EQ(button->width(), 34);
    }
    EXPECT_FALSE(toolbar.findChild<QToolButton*>(QStringLiteral("annotationPenButton"))
                     ->icon()
                     .pixmap(16, 16)
                     .isNull());
}

TEST(AnnotationOverlay, EndingAnnotationStopsCompositingAndReopeningKeepsTheDrawing)
{
    WpsRecAnnotationOverlay overlay;
    overlay.resize(320, 240);
    overlay.begin();
    QMouseEvent press(QEvent::MouseButtonPress, QPointF(30, 120), QPointF(30, 120),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent release(QEvent::MouseButtonRelease, QPointF(290, 120), QPointF(290, 120),
                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(&overlay, &press);
    QMouseEvent move(QEvent::MouseMove, QPointF(160, 120), QPointF(160, 120),
                     Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(&overlay, &move);
    QCoreApplication::sendEvent(&overlay, &release);
    ASSERT_EQ(overlay.strokeCount(), 1);

    // 关闭标注后必须停止合成：否则处理器每帧还会克隆整帧重绘旧笔画，CPU 一直不降。
    overlay.end();
    const WpsRecVideoFrame input = makeSolidBgra(320, 240, 20, 30, 40);
    CollectingSink afterEnd;
    ASSERT_TRUE(overlay.process(input, afterEnd).ok());
    ASSERT_EQ(afterEnd.frames.size(), 1u);
    EXPECT_EQ(afterEnd.frames[0].buffer(), input.buffer());

    // 关闭标注只停止合成，不能清空用户已经画的内容。
    overlay.end();

    // 重新打开要保留上次的笔画，并且只补画新增部分；不能在打开瞬间清空。
    overlay.begin();
    EXPECT_EQ(overlay.strokeCount(), 1);
    CollectingSink reopened;
    ASSERT_TRUE(overlay.process(input, reopened).ok());
    ASSERT_EQ(reopened.frames.size(), 1u);
    EXPECT_NE(reopened.frames[0].buffer(), input.buffer());
}

TEST(AnnotationOverlay, EndingWhileACompositeRunsDoesNotUseFreedBuffers)
{
    // 回归：合成缓冲和输出帧复用池由编码线程使用，end() 在 GUI 线程清空它们。
    // 两者不加渲染锁时，关闭标注会在 QPainter 正在画的时候释放 QImage，直接闪退。
    WpsRecAnnotationOverlay overlay;
    overlay.resize(640, 480);
    overlay.begin();
    overlay.setTool(WpsRecAnnotationTool::Pen);
    overlay.setColor(QColor(255, 0, 0));
    overlay.setWidthPixels(8);
    drawWithMouse(overlay, QPoint(40, 240), QPoint(600, 240));

    const WpsRecVideoFrame input = makeSolidBgra(640, 480, 20, 30, 40);
    struct CountingSink final : port::IWpsRecVideoFrameSink {
        WpsRecStatus onVideoFrame(const WpsRecVideoFrame&) override
        {
            count.fetch_add(1, std::memory_order_relaxed);
            return WpsRecStatus{};
        }
        std::atomic<int> count{0};
    } sink;

    std::atomic<bool> stop{false};
    std::thread worker([&overlay, &input, &sink, &stop] {
        while (!stop.load(std::memory_order_relaxed)) {
            overlay.process(input, sink);
        }
    });

    for (int i = 0; i < 500 && sink.count.load(std::memory_order_relaxed) == 0; ++i) {
        QThread::msleep(1);
    }
    ASSERT_GT(sink.count.load(std::memory_order_relaxed), 0)
        << "合成线程还没来得及跑，测试没有覆盖到竞争窗口";

    for (int i = 0; i < 20; ++i) {
        overlay.end();
        QThread::msleep(1);
        overlay.begin();
        QThread::msleep(1);
    }
    stop.store(true, std::memory_order_relaxed);
    worker.join();

    EXPECT_GT(sink.count.load(std::memory_order_relaxed), 0);
}

TEST(AnnotationToolbar, PaintsAnOpaqueBackgroundSoIconsStayReadable)
{
    WpsRecAnnotationOverlay overlay;
    WpsRecAnnotationToolbar toolbar(&overlay);
    toolbar.resize(340, 52);

    QImage image(toolbar.size(), QImage::Format_ARGB32);
    image.fill(Qt::transparent);
    toolbar.render(&image);
    EXPECT_GT(image.pixelColor(6, 26).alpha(), 200)
        << "工具条背景必须是不透明深色底，否则白色图标在明亮画面上看不清";
}

TEST(FrameTap, RemembersTheLatestFrameWithoutCopyingOrChangingIt)
{
    auto tap = std::make_shared<WpsRecFrameTap>();
    CollectingSink sink;
    const WpsRecVideoFrame first = makeSolidBgra(64, 48, 10, 20, 30);
    const WpsRecVideoFrame second = makeSolidBgra(64, 48, 40, 50, 60);

    ASSERT_TRUE(tap->process(first, sink).ok());
    ASSERT_TRUE(tap->process(second, sink).ok());
    ASSERT_EQ(sink.frames.size(), 2u);

    const auto latest = tap->latest();
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->buffer(), second.buffer());
    EXPECT_EQ(latest->format().width, second.format().width);
    EXPECT_EQ(pixelAt(*latest, 1, 1)[0], 40);

    tap->clear();
    EXPECT_FALSE(tap->latest().has_value());
}

TEST(AnnotationOverlay, ProcessorsChainInOrderAndStopAtTheFinalSink)
{
    auto annotation = std::make_shared<WpsRecAnnotationOverlay>();
    annotation->resize(320, 240);
    annotation->setCompositing(false);

    auto camera = std::make_shared<WpsRecAnnotationOverlay>();
    camera->setCompositing(false);

    WpsRecVideoProcessorChain chain({annotation, camera});
    const WpsRecVideoFrame input = makeSolidBgra(320, 240, 1, 2, 3);
    CollectingSink sink;
    ASSERT_TRUE(chain.process(input, sink).ok());
    ASSERT_EQ(sink.frames.size(), 1u);
    EXPECT_EQ(sink.frames[0].buffer(), input.buffer());
    EXPECT_EQ(chain.outputFormat(input.format()).width, 320);
}

// 4K 60fps 下每帧只有约 16ms 预算。这里给一个宽松上限，专门挡住“每帧重画
// 整幅笔画 / 整屏逐像素混合”这类退化；具体耗时打到日志里便于对比。
TEST(AnnotationOverlay, CompositesA4kFrameWithoutBlendingTheWholeCanvas)
{
    constexpr int width = 3840;
    constexpr int height = 2160;

    WpsRecAnnotationOverlay overlay;
    overlay.resize(width, height);
    overlay.begin();
    overlay.setTool(WpsRecAnnotationTool::Pen);
    overlay.setWidthPixels(8);
    overlay.setColor(QColor(255, 0, 0));

    auto mouse = [&](QEvent::Type type, const QPointF& point, Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, point, Qt::LeftButton, buttons, Qt::NoModifier);
        QCoreApplication::sendEvent(&overlay, &event);
    };
    mouse(QEvent::MouseButtonPress, QPointF(40, 40), Qt::LeftButton);
    mouse(QEvent::MouseMove, QPointF(width - 40, height - 40), Qt::LeftButton);
    mouse(QEvent::MouseButtonRelease, QPointF(width - 40, height - 40), Qt::NoButton);
    ASSERT_EQ(overlay.strokeCount(), 1u);

    const auto makeFrame = [&](WpsRecPixelFormat pixelFormat) {
        const std::size_t bytes = pixelFormat == WpsRecPixelFormat::Bgra
                                      ? static_cast<std::size_t>(width) * height * 4
                                      : static_cast<std::size_t>(width) * height * 3 / 2;
        auto buffer = WpsRecFrameBuffer::allocateUninitialized(bytes);
        std::array<WpsRecPlaneView, 4> planes{};
        if (pixelFormat == WpsRecPixelFormat::Bgra) {
            planes[0] = WpsRecPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(width) * 4};
        } else {
            planes[0] = WpsRecPlaneView{buffer->data(), width};
            planes[1] = WpsRecPlaneView{buffer->data() + static_cast<std::ptrdiff_t>(width) * height,
                                        width / 2};
            planes[2] = WpsRecPlaneView{
                buffer->data() + static_cast<std::ptrdiff_t>(width) * height * 5 / 4, width / 2};
        }
        const WpsRecVideoFormat format{width, height, pixelFormat, {30, 1}};
        return WpsRecVideoFrame{format, media::WpsRecMediaTime{0}, buffer, planes,
                                pixelFormat == WpsRecPixelFormat::Bgra ? 1u : 3u,
                                media::WpsRecMediaTime::zero()};
    };

    for (const auto pixelFormat : {WpsRecPixelFormat::Bgra, WpsRecPixelFormat::Yuv420p}) {
        const WpsRecVideoFrame input = makeFrame(pixelFormat);
        CollectingSink sink;
        ASSERT_TRUE(overlay.process(input, sink).ok());
        sink.frames.clear(); // 释放输出，允许复用缓冲

        QElapsedTimer timer;
        timer.start();
        constexpr int frames = 8;
        for (int i = 0; i < frames; ++i) {
            ASSERT_TRUE(overlay.process(input, sink).ok());
            sink.frames.clear();
        }
        const double average = static_cast<double>(timer.elapsed()) / frames;
        qInfo("4K annotation composite: %.1f ms/frame", average);
        EXPECT_LT(average, 50.0) << "单帧合成过慢，60fps 录制会被拖垮";
    }
}

} // namespace
} // namespace wpsrec::gui
