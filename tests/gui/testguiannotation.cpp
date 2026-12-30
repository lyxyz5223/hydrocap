/**
 * @file testguiannotation.cpp
 * @brief 画笔标注：绘制、归一化坐标、处理器合成与"没开标注时原样放行"。
 */

#include "gui/hydrocapannotation.h"
#include "gui/hydrocapclickoverlay.h"
#include "gui/hydrocapicons.h"
#include "gui/hydrocapprocessorchain.h"
#include "gui/hydrocapscreengeometry.h"
#include "guieventpump.h"

#include "hydrocap/media/hydrocapframebuffer.h"
#include "hydrocap/media/hydrocapvideoframe.h"
#include "hydrocap/port/ihydrocapframesink.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QImage>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QSpinBox>
#include <QThread>
#include <QToolButton>

#include <set>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

namespace hydrocap::gui {
namespace {

using media::HydrocapFrameBuffer;
using media::HydrocapPlaneView;
using media::HydrocapPixelFormat;
using media::HydrocapVideoFormat;
using media::HydrocapVideoFrame;

class CollectingSink final : public port::IHydrocapVideoFrameSink {
public:
    HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
    {
        frames.push_back(frame);
        return HydrocapStatus{};
    }

    std::vector<HydrocapVideoFrame> frames;
};

HydrocapVideoFrame makeSolidBgra(int width, int height, std::uint8_t b, std::uint8_t g,
                               std::uint8_t r)
{
    auto buffer = HydrocapFrameBuffer::allocate(static_cast<std::size_t>(width) * height * 4);
    for (int y = 0; y < height; ++y) {
        auto* row = buffer->data() + static_cast<std::ptrdiff_t>(y) * width * 4;
        for (int x = 0; x < width; ++x) {
            row[x * 4 + 0] = b;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = r;
            row[x * 4 + 3] = 255;
        }
    }
    std::array<HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = HydrocapPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(width) * 4};
    const HydrocapVideoFormat format{width, height, HydrocapPixelFormat::Bgra, {30, 1}};
    return HydrocapVideoFrame{format, media::HydrocapMediaTime{0}, buffer, planes, 1,
                            media::HydrocapMediaTime::zero()};
}

std::array<std::uint8_t, 4> pixelAt(const HydrocapVideoFrame& frame, int x, int y)
{
    const auto& plane = frame.planes()[0];
    const auto* pixel = plane.data + static_cast<std::ptrdiff_t>(y) * plane.stride + x * 4;
    return {pixel[0], pixel[1], pixel[2], pixel[3]};
}

void drawWithMouse(HydrocapAnnotationOverlay& overlay, const QPoint& from, const QPoint& to)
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

    HydrocapAnnotationStroke stroke;
    stroke.tool = HydrocapAnnotationTool::Pen;
    stroke.color = QColor(255, 0, 0);
    stroke.widthRatio = 0.02;
    stroke.points = {QPointF(0.1, 0.5), QPointF(0.9, 0.5)};
    const std::vector<HydrocapAnnotationStroke> strokes{stroke};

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
    HydrocapAnnotationStroke stroke;
    stroke.points = {QPointF(0.25, 0.25), QPointF(0.75, 0.25)};

    const QRect small = annotationDirtyRect({stroke}, QSize(200, 100));
    const QRect large = annotationDirtyRect({stroke}, QSize(400, 200));

    EXPECT_NEAR(small.center().x() / 200.0, 0.5, 0.02);
    EXPECT_NEAR(large.center().x() / 400.0, 0.5, 0.02);
    EXPECT_NEAR(small.center().y() / 100.0, 0.25, 0.05);
}

TEST(AnnotationOverlay, RedrawsASmallWindowStrokeAtTheNewSizeAndInTheRecording)
{
    QWidget owner;
    HydrocapAnnotationOverlay overlay(&owner);
    overlay.resize(200, 100);
    overlay.begin();
    overlay.setWidthPixels(12);
    const auto mouse = [&](QEvent::Type type, const QPointF& point, Qt::MouseButton button,
                           Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, point, button, buttons, Qt::NoModifier);
        QCoreApplication::sendEvent(&overlay, &event);
    };
    mouse(QEvent::MouseButtonPress, {40.25, 60}, Qt::LeftButton, Qt::LeftButton);
    mouse(QEvent::MouseMove, {100, 35}, Qt::NoButton, Qt::LeftButton);
    mouse(QEvent::MouseButtonRelease, {160, 60}, Qt::LeftButton, Qt::NoButton);

    const auto strokes = overlay.snapshot();
    ASSERT_EQ(strokes.size(), 1u);
    ASSERT_EQ(strokes.front().points.size(), 3);
    EXPECT_DOUBLE_EQ(strokes.front().points.front().x(), 40.25 / 200.0);
    EXPECT_EQ(strokes.front().points.back(), QPointF(0.8, 0.6));
    EXPECT_EQ(strokes.front().samplingSize, QSize(200, 100) * overlay.devicePixelRatioF());

    // Populate the small cache first so the larger paint has to rebuild it.
    (void)overlay.grab();
    const QSize enlarged(800, 400);
    overlay.resize(enlarged);
    const qreal pixelRatio = overlay.devicePixelRatioF();
    QImage preview = makeAnnotationImage(enlarged, pixelRatio);
    overlay.render(&preview, QPoint(), QRegion(), QWidget::DrawChildren);
    EXPECT_GT(preview.pixelColor(QPoint(280, 178) * pixelRatio).alpha(), 180);
    EXPECT_LT(preview.pixelColor(QPoint(280, 190) * pixelRatio).alpha(), 10);

    CollectingSink sink;
    ASSERT_TRUE(overlay.process(makeSolidBgra(800, 400, 32, 32, 32), sink).ok());
    ASSERT_EQ(sink.frames.size(), 1u);
    EXPECT_GT(pixelAt(sink.frames[0], 280, 178)[2], 180);
    EXPECT_EQ(pixelAt(sink.frames[0], 280, 190)[2], 32);
}

TEST(AnnotationPainting, AStairSteppedMouseTraceDoesNotWobbleWhenEnlarged)
{
    const QSize canvas(1600, 800);
    HydrocapAnnotationStroke stroke;
    stroke.widthRatio = 0.006;
    stroke.samplingSize = QSize(200, 100);
    for (int x = 0; x <= 80; ++x) {
        stroke.points.append(QPointF((20 + x) / 200.0, (20 + x / 2) / 100.0));
    }
    QImage image = makeAnnotationImage(canvas, 1.0);
    {
        QPainter painter(&image);
        paintAnnotationStrokes(painter, canvas, {stroke});
    }

    // Check the center of the visible stroke across the entire enlarged diagonal.
    qreal maxError = 0.0;
    for (int x = 180; x < 780; ++x) {
        const qreal expectedY = 160 + (x + 0.5 - 160) * 0.5;
        int coverage = 0;
        qreal weightedY = 0.0;
        const int center = qRound(expectedY);
        for (int y = center - 12; y <= center + 12; ++y) {
            const int alpha = image.pixelColor(x, y).alpha();
            coverage += alpha;
            weightedY += alpha * (y + 0.5);
        }
        ASSERT_GT(coverage, 0);
        maxError = std::max(maxError, std::abs(weightedY / coverage - expectedY));
    }
    EXPECT_LT(maxError, 0.7);
}

TEST(AnnotationPainting, ResizingDrawingKeepsTheOriginalSamplingPrecision)
{
    HydrocapAnnotationStroke stroke;
    stroke.samplingSize = QSize(200, 100);
    stroke.widthRatio = 0.008;
    constexpr std::array<int, 4> jitter{0, 1, -1, 0};
    for (int x = 0; x <= 32; ++x) {
        stroke.points.append(QPointF((10 + x) / 200.0,
                                     (3 + x * 5 / 8 + jitter[x % jitter.size()]) / 100.0));
    }
    const auto samples = stroke.points;
    QImage reference = makeAnnotationImage(QSize(1600, 800), 1.0);
    {
        QPainter painter(&reference);
        paintAnnotationStrokes(painter, reference.size(), {stroke});
    }

    transformAnnotationStroke(stroke, QTransform::fromScale(4, 4), 4);
    EXPECT_EQ(stroke.points, samples);
    QImage resized = makeAnnotationImage(QSize(400, 200), 1.0);
    {
        QPainter painter(&resized);
        paintAnnotationStrokes(painter, resized.size(), {stroke});
    }
    EXPECT_EQ(resized, reference.copy(resized.rect()));

    // The enlarged stroke still follows the intended diagonal between its endpoints.
    for (int x = 95; x < 320; ++x) {
        const qreal expected = 24 + (x + 0.5 - 80) * 0.625;
        const int center = qRound(expected);
        int coverage = 0;
        qreal weightedY = 0.0;
        for (int y = center - 12; y <= center + 12; ++y) {
            const int alpha = resized.pixelColor(x, y).alpha();
            coverage += alpha;
            weightedY += alpha * (y + 0.5);
        }
        ASSERT_GT(coverage, 0);
        EXPECT_NEAR(weightedY / coverage, expected, 0.7) << x;
    }
}

TEST(AnnotationPainting, HighDpiRasterKeepsTheTipOfASharpCorner)
{
    const QSize canvas(800, 400);
    QImage image = makeAnnotationImage(canvas, 1.5);
    EXPECT_EQ(image.size(), QSize(1200, 600));
    EXPECT_EQ(image.devicePixelRatio(), 1.5);
    EXPECT_FALSE(annotationImageMatches(image, canvas, 1.0));
    HydrocapAnnotationStroke stroke;
    stroke.tool = HydrocapAnnotationTool::Highlighter;
    stroke.widthRatio = 0.012;
    stroke.points = {{0.3, 0.7}, {0.5, 0.25}, {0.7, 0.7}};
    {
        QPainter painter(&image);
        paintAnnotationStrokes(painter, canvas, {stroke});
    }
    EXPECT_EQ(image.pixelColor(600, 150).alpha(), 96);
    EXPECT_EQ(image.pixelColor(600, 144).alpha(), 96);
    EXPECT_EQ(image.pixelColor(600, 140).alpha(), 0);
    const int edgeAlpha = image.pixelColor(600, 141).alpha();
    EXPECT_GT(edgeAlpha, 0);
    EXPECT_LT(edgeAlpha, 96);
}

TEST(AnnotationOverlay, PassesFramesThroughWhileNoStrokeIsComposited)
{
    HydrocapAnnotationOverlay overlay;
    overlay.resize(320, 240);
    overlay.begin();
    const HydrocapVideoFrame input = makeSolidBgra(320, 240, 32, 32, 32);

    CollectingSink sink;
    ASSERT_TRUE(overlay.process(input, sink).ok());
    ASSERT_EQ(sink.frames.size(), 1u);
    EXPECT_EQ(sink.frames[0].buffer(), input.buffer());
    EXPECT_EQ(pixelAt(sink.frames[0], 10, 10)[0], 32);
}

TEST(AnnotationOverlay, CompositesARotatedRectangleUsingItsFourCorners)
{
    HydrocapAnnotationOverlay overlay;
    HydrocapAnnotationStroke stroke;
    stroke.tool = HydrocapAnnotationTool::Rectangle;
    stroke.color = Qt::red;
    stroke.widthRatio = 0.03;
    stroke.points = {{0.5, 0.2}, {0.8, 0.5}, {0.5, 0.8}, {0.2, 0.5}};
    overlay.replaceStrokes({stroke});
    overlay.setCompositing(true);
    CollectingSink sink;
    ASSERT_TRUE(overlay.process(makeSolidBgra(200, 200, 0, 0, 0), sink).ok());
    ASSERT_EQ(sink.frames.size(), 1u);
    EXPECT_GT(pixelAt(sink.frames.front(), 130, 70)[2], 200);
    EXPECT_EQ(pixelAt(sink.frames.front(), 130, 100)[2], 0);
}

TEST(AnnotationOverlay, EnlargedRectangleMatchesTheOriginalRectangleRendering)
{
    const QSize canvas(640, 360);
    HydrocapAnnotationStroke stroke;
    stroke.tool = HydrocapAnnotationTool::Rectangle;
    stroke.color = QColor(255, 82, 82);
    stroke.widthRatio = 0.007;
    stroke.points = {{0.127, 0.203}, {0.873, 0.797}};
    for (const qreal pixelRatio : {1.0, 1.5}) {
        QImage actual = makeAnnotationImage(canvas, pixelRatio);
        QImage expected = makeAnnotationImage(canvas, pixelRatio);
        {
            QPainter painter(&actual);
            paintAnnotationStrokes(painter, canvas, {stroke});
        }
        {
            QPainter painter(&expected);
            painter.setRenderHint(QPainter::Antialiasing);
            painter.setBrush(Qt::NoBrush);
            painter.setPen(QPen(stroke.color, stroke.widthRatio * canvas.height(),
                                Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            const QPointF a(stroke.points[0].x() * canvas.width(), stroke.points[0].y() * canvas.height());
            const QPointF b(stroke.points[1].x() * canvas.width(), stroke.points[1].y() * canvas.height());
            painter.drawRect(QRectF(a, b).normalized());
        }
        EXPECT_EQ(actual, expected) << "DPR " << pixelRatio;
    }
}

TEST(AnnotationOverlay, EnlargedRotatedRectangleKeepsSmoothEdges)
{
    const QSize canvas(400, 400);
    QImage image = makeAnnotationImage(canvas, 1.5);
    HydrocapAnnotationStroke stroke;
    stroke.tool = HydrocapAnnotationTool::Rectangle;
    stroke.widthRatio = 0.013;
    stroke.points = {{0.5, 0.1}, {0.9, 0.5}, {0.5, 0.9}, {0.1, 0.5}};
    {
        QPainter painter(&image);
        paintAnnotationStrokes(painter, canvas, {stroke});
    }

    // Sample one pixel row parallel to a long edge.
    const int alpha = image.pixelColor(330, 95).alpha();
    EXPECT_GT(alpha, 0);
    EXPECT_LT(alpha, 255);
    for (int x = 330; x < 510; ++x) {
        EXPECT_NEAR(image.pixelColor(x, x - 235).alpha(), alpha, 2) << "x = " << x;
    }
    EXPECT_EQ(image.pixelColor(400, 240).alpha(), 0);
}

TEST(AnnotationOverlay, DrawsAMouseStrokeIntoTheCompositedFrame)
{
    HydrocapAnnotationOverlay overlay;
    overlay.resize(320, 240);
    overlay.begin();
    overlay.setTool(HydrocapAnnotationTool::Pen);
    overlay.setColor(QColor(255, 0, 0));
    overlay.setWidthPixels(8);
    drawWithMouse(overlay, QPoint(40, 120), QPoint(280, 120));
    ASSERT_EQ(overlay.strokeCount(), 1u);

    const HydrocapVideoFrame input = makeSolidBgra(320, 240, 32, 32, 32);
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
    if (QApplication::platformName() != QStringLiteral("windows")) {
        GTEST_SKIP() << "原生窗口命中测试只在 Windows 上有意义";
    }
    // 覆盖层是分层窗口：如果整块画布 alpha 全为 0，Windows 的命中测试会直接
    // 把鼠标交给下层窗口，用户一笔都画不出来。这里用 WindowFromPoint 复现
    // 真实的系统命中测试，而不是 QTest 直接投递事件。
    HydrocapAnnotationOverlay overlay;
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
    HydrocapAnnotationToolbar toolbar(nullptr);

    // 绘制工具必须和录制工具一样是独立顶层窗口：挂到画布下面拖动会卡，
    // 层次由主窗口的 raiseOverlayStack() 统一维护。
    EXPECT_EQ(toolbar.parentWidget(), nullptr);
    EXPECT_NE(toolbar.winId(), 0);

    struct ButtonCase {
        const char* name;
        HydrocapIcon icon;
    };
    const ButtonCase cases[] = {
        {"annotationPenButton", HydrocapIcon::Pen},
        {"annotationHighlighterButton", HydrocapIcon::Highlighter},
        {"annotationRectangleButton", HydrocapIcon::Rectangle},
        {"annotationArrowButton", HydrocapIcon::Arrow},
        {"annotationEraserButton", HydrocapIcon::Eraser},
        {"annotationUndoButton", HydrocapIcon::Undo},
        {"annotationClearButton", HydrocapIcon::Trash},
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
    HydrocapAnnotationOverlay overlay;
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
    const HydrocapVideoFrame input = makeSolidBgra(320, 240, 20, 30, 40);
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
    HydrocapAnnotationOverlay overlay;
    overlay.resize(640, 480);
    overlay.begin();
    overlay.setTool(HydrocapAnnotationTool::Pen);
    overlay.setColor(QColor(255, 0, 0));
    overlay.setWidthPixels(8);
    drawWithMouse(overlay, QPoint(40, 240), QPoint(600, 240));

    const HydrocapVideoFrame input = makeSolidBgra(640, 480, 20, 30, 40);
    struct CountingSink final : port::IHydrocapVideoFrameSink {
        HydrocapStatus onVideoFrame(const HydrocapVideoFrame&) override
        {
            count.fetch_add(1, std::memory_order_relaxed);
            return HydrocapStatus{};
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

TEST(AnnotationToolbar, PreviewWindowMatchesRecordingSizeAndCentersTheWidthEditor)
{
    const QString previousStyle = qApp->styleSheet();
    qApp->setStyleSheet(QStringLiteral(
        "QLineEdit, QSpinBox { min-height: 28px; }"
        "QLineEdit { padding: 2px 6px; }"
        "QSpinBox { min-width: 96px; }"));
    {
        QWidget owner;
        HydrocapAnnotationToolbar recording;
        HydrocapAnnotationToolbar preview(&owner, HydrocapAnnotationToolbar::Mode::PreviewWindow);
        owner.show();
        recording.show();
        preview.show();
        hydrocap::test::pumpEvents();

        EXPECT_EQ(preview.size(), recording.size());
        EXPECT_EQ(preview.height(), 52);
        auto* button = preview.findChild<QToolButton*>(QStringLiteral("annotationPenButton"));
        auto* width = preview.findChild<QSpinBox*>(QStringLiteral("annotationWidthSpin"));
        EXPECT_NE(button, nullptr);
        EXPECT_NE(width, nullptr);
        if (button && width) {
            EXPECT_EQ(button->size(), QSize(34, 34));
            EXPECT_EQ(width->size(), QSize(60, 30));
            EXPECT_NEAR(width->geometry().center().y(), button->geometry().center().y(), 1);
            const auto* editor = width->findChild<QLineEdit*>();
            EXPECT_NE(editor, nullptr);
            if (editor) {
                EXPECT_TRUE(width->rect().contains(editor->geometry()));
                EXPECT_NEAR(editor->geometry().center().y(), width->rect().center().y(), 1);
            }
        }
    }
    qApp->setStyleSheet(previousStyle);
}

TEST(AnnotationToolbar, PaintsAnOpaqueBackgroundSoIconsStayReadable)
{
    HydrocapAnnotationOverlay overlay;
    HydrocapAnnotationToolbar toolbar(&overlay);
    toolbar.resize(340, 52);

    QImage image(toolbar.size(), QImage::Format_ARGB32);
    image.fill(Qt::transparent);
    toolbar.render(&image);
    EXPECT_GT(image.pixelColor(6, 26).alpha(), 200)
        << "工具条背景必须是不透明深色底，否则白色图标在明亮画面上看不清";
}

TEST(FrameTap, RemembersTheLatestFrameWithoutCopyingOrChangingIt)
{
    auto tap = std::make_shared<HydrocapFrameTap>();
    CollectingSink sink;
    const HydrocapVideoFrame first = makeSolidBgra(64, 48, 10, 20, 30);
    const HydrocapVideoFrame second = makeSolidBgra(64, 48, 40, 50, 60);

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

TEST(AnnotationOverlay, ScreenClickRingShowsAndIsExcludedFromCapture)
{
    if (QGuiApplication::platformName() != QStringLiteral("windows")) {
        GTEST_SKIP() << "Requires a native Windows desktop";
    }
    const auto screens = screenMaps();
    ASSERT_FALSE(screens.isEmpty());
    const QPoint center = screens.front().physical.center();
    capture::HydrocapClickHotspot hotspot;
    HydrocapClickOverlay overlay(hotspot);
    overlay.start(clickRingStyle(36, 5, 1200, Qt::white, Qt::black));
    hotspot.noteClick({center.x(), center.y(),
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count()});
    QWidget* ring = nullptr;
    ASSERT_TRUE(hydrocap::test::spinUntil([&] {
        for (auto* window : QApplication::topLevelWidgets()) {
            if (window->objectName() == QStringLiteral("clickRingWindow") && window->isVisible()) {
                ring = window;
                return true;
            }
        }
        return false;
    }, 1000));
    EXPECT_TRUE(ring->windowFlags().testFlag(Qt::WindowTransparentForInput));
    DWORD affinity = WDA_NONE;
    EXPECT_TRUE(GetWindowDisplayAffinity(reinterpret_cast<HWND>(ring->winId()), &affinity));
    EXPECT_EQ(affinity, WDA_EXCLUDEFROMCAPTURE);
    overlay.stop();
    EXPECT_FALSE(ring->isVisible());
}

TEST(AnnotationOverlay, SourceLayersAppearInPreviewAndRecording)
{
    QImage sticker(20, 20, QImage::Format_ARGB32);
    sticker.fill(QColor(255, 0, 0, 128));
    QImage secondSticker(20, 20, QImage::Format_ARGB32);
    secondSticker.fill(QColor(0, 0, 255, 128));
    QImage preview(100, 80, QImage::Format_ARGB32);
    preview.fill(Qt::black);
    const QList<HydrocapSourceLayerVisual> layers{{sticker, QPointF(0.6, 0.5)},
                                                {secondSticker, QPointF(0.6, 0.5)}};
    QPainter painter(&preview);
    paintSourceLayers(painter, preview.rect(), layers);
    painter.end();

    CollectingSink sink;
    auto processor = makeSourceLayers(layers);
    ASSERT_TRUE(processor->process(makeSolidBgra(100, 80, 0, 0, 0), sink).ok());
    ASSERT_EQ(sink.frames.size(), 1u);
    const auto previewPixel = preview.pixelColor(65, 45);
    const auto recordedPixel = pixelAt(sink.frames.front(), 65, 45);
    EXPECT_GT(previewPixel.red(), 0);
    EXPECT_GT(previewPixel.blue(), previewPixel.red());
    EXPECT_NEAR(recordedPixel[2], previewPixel.red(), 1);
    EXPECT_NEAR(recordedPixel[0], previewPixel.blue(), 1);
    EXPECT_EQ(pixelAt(sink.frames.front(), 5, 5)[2], 0);
}

TEST(AnnotationOverlay, ScaledTextLayerIsRerenderedInsteadOfUpscalingItsBitmap)
{
    const QString text = QStringLiteral("文字叠加层清晰测试");
    const QColor color(Qt::white);
    const QImage base = renderSourceTextImage(text, QString(), color, true, true);
    ASSERT_FALSE(base.isNull());
    HydrocapSourceLayerVisual visual;
    visual.image = base;
    visual.text = text;
    visual.textColor = color;
    visual.bold = true;
    visual.textBackground = true;

    const QSizeF scaled(base.width() * 2.0, base.height() * 2.0);
    QImage vectorImage(scaled.toSize(), QImage::Format_ARGB32);
    vectorImage.fill(Qt::black);
    QPainter vectorPainter(&vectorImage);
    paintSourceLayer(vectorPainter, QRectF(QPointF(0, 0), scaled), visual);
    vectorPainter.end();

    QImage bitmapImage(vectorImage.size(), QImage::Format_ARGB32);
    bitmapImage.fill(Qt::black);
    QPainter bitmapPainter(&bitmapImage);
    bitmapPainter.setRenderHint(QPainter::SmoothPixmapTransform);
    bitmapPainter.drawImage(QRectF(QPointF(0, 0), scaled), base);
    bitmapPainter.end();

    const auto maxHorizontalDelta = [](const QImage& image) {
        int maximum = 0;
        for (int y = 0; y < image.height(); ++y) {
            for (int x = 1; x < image.width(); ++x) {
                const int left = image.pixelColor(x - 1, y).red();
                const int right = image.pixelColor(x, y).red();
                maximum = std::max(maximum, std::abs(right - left));
            }
        }
        return maximum;
    };
    EXPECT_NE(vectorImage, bitmapImage);
    // 位图放大后笔画边缘被插值摊平，重新排版渲染的文字边缘仍能一步从背景跳到前景。
    EXPECT_GT(maxHorizontalDelta(vectorImage), maxHorizontalDelta(bitmapImage));
}

TEST(AnnotationOverlay, RotatedAndScaledLayersMatchRecordedPixels)
{
    QImage sticker(20, 10, QImage::Format_ARGB32);
    sticker.fill(Qt::red);
    const QList<HydrocapSourceLayerVisual> layers{{sticker, QPointF(0.45, 0.35), 1.5, 90.0}};
    QImage preview(100, 80, QImage::Format_ARGB32);
    preview.fill(Qt::black);
    QPainter painter(&preview);
    paintSourceLayers(painter, preview.rect(), layers);
    painter.end();
    CollectingSink sink;
    auto processor = makeSourceLayers(layers);
    ASSERT_TRUE(processor->process(makeSolidBgra(100, 80, 0, 0, 0), sink).ok());
    ASSERT_EQ(sink.frames.size(), 1u);
    EXPECT_EQ(preview.pixelColor(69, 19), QColor(Qt::red));
    EXPECT_EQ(pixelAt(sink.frames.front(), 69, 19)[2], 255);
    EXPECT_EQ(pixelAt(sink.frames.front(), 47, 36)[2], 0);
}

TEST(AnnotationOverlay, RecordingOmitsHiddenLayersAndBlanksTheScreenIndependently)
{
    QImage sticker(20, 20, QImage::Format_ARGB32);
    sticker.fill(Qt::red);
    const QList<HydrocapSourceLayerVisual> layers{{sticker, QPointF(0.1, 0.1), 1.0, 0.0, false},
                                                {sticker, QPointF(0.6, 0.5)}};
    auto background = makeSourceLayers({}, true);
    auto overlays = makeSourceLayers(layers);
    CollectingSink blanked;
    CollectingSink result;
    ASSERT_TRUE(background->process(makeSolidBgra(100, 80, 255, 255, 255), blanked).ok());
    ASSERT_EQ(blanked.frames.size(), 1u);
    ASSERT_TRUE(overlays->process(blanked.frames.front(), result).ok());
    ASSERT_EQ(result.frames.size(), 1u);
    EXPECT_EQ(pixelAt(result.frames.front(), 15, 13), (std::array<std::uint8_t, 4>{0, 0, 0, 255}));
    EXPECT_EQ(pixelAt(result.frames.front(), 65, 45), (std::array<std::uint8_t, 4>{0, 0, 255, 255}));
}

TEST(AnnotationOverlay, SourceImageUsesTheSameCropAndOpacityForPaintingAndRecording)
{
    HydrocapSourceLayerVisual layer;
    layer.image = QImage(4, 2, QImage::Format_RGB32);
    layer.image.fill(Qt::red);
    for (int y = 0; y < 2; ++y) {
        layer.image.setPixelColor(2, y, Qt::blue);
        layer.image.setPixelColor(3, y, Qt::blue);
    }
    layer.canvasPlacement = QRectF(0, 0, 1, 1);
    layer.appearance.crop = QRectF(0.5, 0, 0.5, 1);
    layer.appearance.opacity = 0.5;
    QImage preview(16, 16, QImage::Format_RGB32);
    preview.fill(Qt::black);
    QPainter painter(&preview);
    paintSourceLayers(painter, preview.rect(), {layer});
    painter.end();

    CollectingSink sink;
    const auto processor = makeSourceLayers({layer});
    ASSERT_TRUE(processor->process(makeSolidBgra(16, 16, 0, 0, 0), sink).ok());
    ASSERT_EQ(sink.frames.size(), 1u);
    const auto painted = preview.pixelColor(8, 8);
    const auto output = pixelAt(sink.frames.front(), 8, 8);
    EXPECT_EQ(painted.red(), 0);
    EXPECT_NEAR(painted.blue(), 128, 2);
    EXPECT_NEAR(output[0], painted.blue(), 2);
    EXPECT_EQ(output[2], 0);
}

TEST(AnnotationOverlay, ScreenPlacementMovesTheCaptureWithinTheOriginalOutputSize)
{
    CollectingSink sink;
    auto processor = makeScreenPlacement(QRectF(0.25, 0.25, 0.5, 0.5));
    ASSERT_TRUE(processor->process(makeSolidBgra(100, 80, 10, 80, 200), sink).ok());
    ASSERT_EQ(sink.frames.size(), 1u);
    const auto& frame = sink.frames.front();
    EXPECT_EQ(frame.format().width, 100);
    EXPECT_EQ(frame.format().height, 80);
    EXPECT_EQ(pixelAt(frame, 0, 0), (std::array<std::uint8_t, 4>{0, 0, 0, 255}));
    EXPECT_EQ(pixelAt(frame, 50, 40), (std::array<std::uint8_t, 4>{10, 80, 200, 255}));
    EXPECT_EQ(pixelAt(frame, 75, 40), (std::array<std::uint8_t, 4>{0, 0, 0, 255}));
}

TEST(AnnotationOverlay, ScreenPlacementKeepsNv12ChromaPairsAligned)
{
    const QSize size(8, 8);
    auto buffer = HydrocapFrameBuffer::allocate(96);
    std::fill_n(buffer->data(), 64, 180);
    for (int i = 64; i < 96; i += 2) {
        buffer->data()[i] = 200;
        buffer->data()[i + 1] = 70;
    }
    std::array<HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = {buffer->data(), 8};
    planes[1] = {buffer->data() + 64, 8};
    const HydrocapVideoFormat format{size.width(), size.height(), HydrocapPixelFormat::Nv12, {30, 1}};
    const HydrocapVideoFrame input{format, media::HydrocapMediaTime{0}, buffer, planes, 2,
                                media::HydrocapMediaTime::zero()};
    CollectingSink sink;
    auto processor = makeScreenPlacement(QRectF(0.25, 0.25, 0.5, 0.5));
    ASSERT_TRUE(processor->process(input, sink).ok());
    ASSERT_EQ(sink.frames.size(), 1u);
    const auto output = sink.frames.front().planes();
    EXPECT_EQ(output[0].data[0], 16);
    EXPECT_EQ(output[0].data[18], 180);
    EXPECT_EQ(output[1].data[0], 128);
    EXPECT_EQ(output[1].data[10], 200);
    EXPECT_EQ(output[1].data[11], 70);
}

TEST(AnnotationOverlay, CompositionUsesTheUnionOfOpaqueLayersAndClipsToTheCanvas)
{
    const QRect canvas(0, 0, 100, 60);
    HydrocapSourceLayerVisual image;
    image.image = QImage(20, 20, QImage::Format_RGB32);
    image.image.fill(Qt::white);
    const auto left = sourceLayerFootprint(image, QRect(0, 0, 50, 60));
    auto right = sourceLayerFootprint(image, QRect(50, 0, 50, 60));
    const HydrocapLayerFootprint bottom{QRect(-20, 0, 120, 60), {}};
    EXPECT_EQ(visibleCompositionLayers(canvas, {bottom, left, right}), (QList<bool>{false, true, true}));
    image.appearance.opacity = 0.5;
    right = sourceLayerFootprint(image, QRect(50, 0, 50, 60));
    EXPECT_EQ(visibleCompositionLayers(canvas, {bottom, left, right}), (QList<bool>{true, true, true}));
    image.appearance.opacity = 1;
    image.rotation = 15;
    const auto rotated = sourceLayerFootprint(image, canvas);
    EXPECT_TRUE(rotated.opaque.contains(canvas.center()));
    EXPECT_FALSE(rotated.opaque.contains(rotated.extent.topLeft()));
    image.rotation = 0;
    image.image = image.image.convertToFormat(QImage::Format_ARGB32);
    EXPECT_TRUE(sourceLayerFootprint(image, canvas).opaque.isEmpty());
}

TEST(AnnotationOverlay, OpaqueStaticCanvasReusesItsOutputAcrossFrames)
{
    const HydrocapVideoFormat format{32, 24, HydrocapPixelFormat::Bgra, {60, 1}};
    const auto pixels = HydrocapFrameBuffer::allocate(32 * 24 * 4);
    std::array<HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = {pixels->data(), 32 * 4};
    HydrocapSourceLayerVisual source;
    source.canvasPlacement = QRectF(0, 0, 1, 1);
    source.image = QImage(32, 24, QImage::Format_RGB32);
    source.image.fill(Qt::red);
    auto stage = makeSourceLayers({source});
    CollectingSink sink;
    ASSERT_TRUE(stage->process(HydrocapVideoFrame(format, {}, pixels, planes, 1), sink).ok());
    ASSERT_TRUE(stage->process(HydrocapVideoFrame(format, std::chrono::milliseconds(17), pixels, planes, 1), sink).ok());
    ASSERT_EQ(sink.frames.size(), 2u);
    EXPECT_EQ(sink.frames[0].buffer(), sink.frames[1].buffer());
    EXPECT_EQ(sink.frames[1].pts(), std::chrono::milliseconds(17));
    EXPECT_EQ(sink.frames[0].planes()[0].data[2], 255);
}

TEST(AnnotationOverlay, RecordingMovesAndScalesAnNv12ScreenOverAReusableBlackCanvas)
{
    constexpr int width = 3072;
    constexpr int height = 1920;
    constexpr int lumaSize = width * height;
    const auto pixels = HydrocapFrameBuffer::allocate(lumaSize * 3 / 2);
    std::fill_n(pixels->data(), lumaSize, 180);
    for (int y = 0; y < 120; ++y) {
        for (int x = 0; x < 120; ++x) {
            pixels->data()[y * width + x] = static_cast<std::uint8_t>(x + y);
        }
    }
    for (int i = lumaSize; i < lumaSize * 3 / 2; i += 2) {
        pixels->data()[i] = 208;
        pixels->data()[i + 1] = 64;
    }
    std::array<HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = {pixels->data(), width};
    planes[1] = {pixels->data() + lumaSize, width};
    const HydrocapVideoFormat format{width, height, HydrocapPixelFormat::Nv12, {60, 1}};
    auto snapshot = std::make_shared<HydrocapScreenSnapshot>();
    HydrocapSourceLayerVisual screen;
    screen.sharedCapture = true;
    screen.canvasPlacement = QRectF(0.025, 0.025, 0.94, 0.94);
    auto background = makeSourceLayers({}, true);
    auto composite = makeScreenLayerBlit(snapshot, screen);
    CollectingSink blank;
    CollectingSink result;
    std::shared_ptr<const HydrocapFrameBuffer> blackBuffer;
    auto steadyTime = std::chrono::steady_clock::duration::zero();
    for (int i = 0; i <= 6; ++i) {
        const auto pts = std::chrono::milliseconds(17 * i);
        const HydrocapVideoFrame frame(format, pts, pixels, planes, 2);
        const auto start = std::chrono::steady_clock::now();
        snapshot->store(frame);
        ASSERT_TRUE(background->process(frame, blank).ok());
        if (i == 0) {
            blackBuffer = blank.frames.front().buffer();
        }
        EXPECT_EQ(blank.frames.front().buffer(), blackBuffer);
        ASSERT_TRUE(composite->process(blank.frames.front(), result).ok());
        if (i > 0) {
            steadyTime += std::chrono::steady_clock::now() - start;
        }
        ASSERT_EQ(result.frames.size(), 1u);
        EXPECT_EQ(result.frames.front().pts(), pts);
        const auto output = result.frames.front().planes();
        EXPECT_EQ(output[0].data[0], 16);
        EXPECT_EQ(output[1].data[0], 128);
        EXPECT_EQ(output[1].data[1], 128);
        EXPECT_EQ(output[0].data[100 * width + 100], 80);
        EXPECT_EQ(output[0].data[200 * width + 200], 180);
        EXPECT_EQ(output[1].data[100 * width + 100], 208);
        EXPECT_EQ(output[1].data[100 * width + 101], 64);
        blank.frames.clear();
        result.frames.clear();
    }
    RecordProperty("steadyFrameUs", std::to_string(
        std::chrono::duration_cast<std::chrono::microseconds>(steadyTime).count() / 6));

    const HydrocapVideoFrame gpuCanvas(format, {}, pixels, planes, 2, {}, true);
    ASSERT_TRUE(background->process(gpuCanvas, blank).ok());
    ASSERT_TRUE(composite->process(blank.frames.front(), result).ok());
    ASSERT_EQ(result.frames.size(), 1u);
    EXPECT_EQ(result.frames.front().buffer(), pixels);
}

TEST(AnnotationOverlay, SharedScreenLayersUseTheOriginalCaptureAndCropOverhang)
{
    const auto buffer = HydrocapFrameBuffer::allocate(32000);
    for (int y = 0; y < 80; ++y) {
        auto* row = buffer->data() + y * 400;
        for (int x = 0; x < 100; ++x) {
            row[x * 4] = x < 50 ? 0 : 255;
            row[x * 4 + 2] = x < 50 ? 255 : 0;
            row[x * 4 + 3] = 255;
        }
    }
    std::array<HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = {buffer->data(), 400};
    const HydrocapVideoFormat format{100, 80, HydrocapPixelFormat::Bgra, {30, 1}};
    const HydrocapVideoFrame input{format, media::HydrocapMediaTime{0}, buffer, planes, 1,
                                media::HydrocapMediaTime::zero()};
    const QList<HydrocapSourceLayerVisual> layers{
        {{}, QPointF(-0.10, 0.25), 1.0, 0.0, true, true},
        {{}, QPointF(0.70, 0.50), 1.0, 0.0, true, true}
    };
    auto processor = makeSharedScreenLayers({}, layers);
    CollectingSink sink;
    ASSERT_TRUE(processor->process(input, sink).ok());
    ASSERT_EQ(sink.frames.size(), 1u);
    const auto& frame = sink.frames.front();
    EXPECT_EQ(pixelAt(frame, 0, 25)[0], 255);
    EXPECT_EQ(pixelAt(frame, 6, 25)[0], 255);
    EXPECT_EQ(pixelAt(frame, 12, 25)[0], 0);
    EXPECT_EQ(pixelAt(frame, 73, 45)[2], 255);
    EXPECT_EQ(pixelAt(frame, 85, 45)[0], 255);
}

TEST(AnnotationOverlay, ProcessorsChainInOrderAndStopAtTheFinalSink)
{
    auto annotation = std::make_shared<HydrocapAnnotationOverlay>();
    annotation->resize(320, 240);
    annotation->setCompositing(false);

    auto camera = std::make_shared<HydrocapAnnotationOverlay>();
    camera->setCompositing(false);

    HydrocapVideoProcessorChain chain({annotation, camera});
    const HydrocapVideoFrame input = makeSolidBgra(320, 240, 1, 2, 3);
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

    HydrocapAnnotationOverlay overlay;
    overlay.resize(width, height);
    overlay.begin();
    overlay.setTool(HydrocapAnnotationTool::Pen);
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

    const auto makeFrame = [&](HydrocapPixelFormat pixelFormat) {
        const std::size_t bytes = pixelFormat == HydrocapPixelFormat::Bgra
                                      ? static_cast<std::size_t>(width) * height * 4
                                      : static_cast<std::size_t>(width) * height * 3 / 2;
        auto buffer = HydrocapFrameBuffer::allocateUninitialized(bytes);
        std::array<HydrocapPlaneView, 4> planes{};
        if (pixelFormat == HydrocapPixelFormat::Bgra) {
            planes[0] = HydrocapPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(width) * 4};
        } else {
            planes[0] = HydrocapPlaneView{buffer->data(), width};
            planes[1] = HydrocapPlaneView{buffer->data() + static_cast<std::ptrdiff_t>(width) * height,
                                        width / 2};
            planes[2] = HydrocapPlaneView{
                buffer->data() + static_cast<std::ptrdiff_t>(width) * height * 5 / 4, width / 2};
        }
        const HydrocapVideoFormat format{width, height, pixelFormat, {30, 1}};
        return HydrocapVideoFrame{format, media::HydrocapMediaTime{0}, buffer, planes,
                                pixelFormat == HydrocapPixelFormat::Bgra ? 1u : 3u,
                                media::HydrocapMediaTime::zero()};
    };

    for (const auto pixelFormat : {HydrocapPixelFormat::Bgra, HydrocapPixelFormat::Yuv420p}) {
        const HydrocapVideoFrame input = makeFrame(pixelFormat);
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

TEST(AnnotationOverlay, ProcessorChainReusesUniqueBufferInPlaceAcrossStages)
{
    QImage redBox(20, 20, QImage::Format_ARGB32);
    redBox.fill(Qt::red);
    QImage blueBox(20, 20, QImage::Format_ARGB32);
    blueBox.fill(Qt::blue);

    // 探针阶段：记录第一组图层交付下来的帧缓冲地址，并检验它处于链内可就地复用状态。
    const media::HydrocapFrameBuffer* stage1Buffer = nullptr;
    bool stage1Mutable = false;
    class ProbeStage final : public port::IHydrocapVideoProcessor {
    public:
        ProbeStage(const media::HydrocapFrameBuffer*& ptr, bool& mut)
            : m_ptr(ptr), m_mut(mut) {}
        std::string_view name() const noexcept override { return "probe"; }
        media::HydrocapVideoFormat outputFormat(const media::HydrocapVideoFormat& in) const override
        {
            return in;
        }
        HydrocapStatus process(const media::HydrocapVideoFrame& in,
                               port::IHydrocapVideoFrameSink& out) override
        {
            m_ptr = in.buffer().get();
            m_mut = canMutateFrameInPlace(in);
            return out.onVideoFrame(in);
        }
    private:
        const media::HydrocapFrameBuffer*& m_ptr;
        bool& m_mut;
    };

    auto group1 = makeSourceLayers({HydrocapSourceLayerVisual{redBox, QPointF(0.2, 0.2)}});
    auto probe = std::make_shared<ProbeStage>(stage1Buffer, stage1Mutable);
    auto group2 = makeSourceLayers({HydrocapSourceLayerVisual{blueBox, QPointF(0.7, 0.7)}});
    HydrocapVideoProcessorChain chain({group1, probe, group2});

    const auto input = makeSolidBgra(100, 80, 0, 0, 0);
    const auto* inputBuffer = input.buffer().get();
    CollectingSink sink;
    ASSERT_TRUE(chain.process(input, sink).ok());
    ASSERT_EQ(sink.frames.size(), 1u);

    // 1. 外部调用方的输入帧绝不能被修改。
    EXPECT_NE(sink.frames.front().buffer().get(), inputBuffer);
    EXPECT_EQ(pixelAt(input, 20, 16)[2], 0);
    EXPECT_EQ(pixelAt(input, 70, 56)[0], 0);
    // 2. 第一组后下游拿到链内独占可写缓冲，第二组直接就地混合而不再整帧拷贝。
    EXPECT_TRUE(stage1Mutable);
    EXPECT_EQ(sink.frames.front().buffer().get(), stage1Buffer);
    // 3. 两组图层都正确合入了同一输出帧。
    EXPECT_EQ(pixelAt(sink.frames.front(), 20, 16)[2], 255);
    EXPECT_EQ(pixelAt(sink.frames.front(), 70, 56)[0], 255);

    // 4. 即使末尾挂了 FrameTap（持续持有上一帧引用），多帧稳态运行仍复用 scratch 缓冲池且跨阶段零拷贝。
    auto tap = std::make_shared<HydrocapFrameTap>();
    HydrocapVideoProcessorChain tappedChain({group1, probe, group2, tap});
    std::set<const media::HydrocapFrameBuffer*> seenBuffers;
    struct LastFrameSink final : public port::IHydrocapVideoFrameSink {
        std::optional<media::HydrocapVideoFrame> latest;
        HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
        {
            latest = frame;
            return {};
        }
    } lastSink;
    for (int i = 0; i < 8; ++i) {
        stage1Buffer = nullptr;
        stage1Mutable = false;
        ASSERT_TRUE(tappedChain.process(input, lastSink).ok());
        ASSERT_TRUE(lastSink.latest.has_value());
        EXPECT_TRUE(stage1Mutable);
        EXPECT_EQ(lastSink.latest->buffer().get(), stage1Buffer);
        seenBuffers.insert(lastSink.latest->buffer().get());
    }
    EXPECT_LE(seenBuffers.size(), 3u)
        << "稳态下应复用 scratch 缓冲池，不应每帧重新分配新缓冲";
}

} // namespace
} // namespace hydrocap::gui
