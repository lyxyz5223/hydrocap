/**
 * @file testguicamera.cpp
 * @brief 摄像头画中画几何：等比、四角、边界与非法尺寸。
 *
 * 真实摄像头在 CI/无设备机器上不可用，所以这里只测合成器的纯几何部分。像素合成的
 * 正确性由 `HydrocapCameraOverlay::process()` 复用同一个矩形来保证；这条不变量是
 * "窗口/区域换尺寸时画面不被拉伸"的唯一依据。
 */

#include "gui/hydrocapcamera.h"
#include "gui/hydrocappipwindow.h"
#include "gui/hydrocapframegrabber.h"

#include "hydrocap/media/hydrocapframebuffer.h"
#include "hydrocap/media/hydrocapvideoframe.h"
#include "hydrocap/port/ihydrocapframesink.h"

#include <gtest/gtest.h>

#include <QElapsedTimer>
#include <QImage>
#include <QPainter>
#include <QTimer>
#include <QVideoFrame>
#include <QVideoFrameFormat>
#include <QVideoSink>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>

namespace hydrocap::gui {
namespace {

TEST(HydrocapGuiCamera, PreviewUsesTheConfiguredPictureInPictureRectangle)
{
    QImage canvas(240, 160, QImage::Format_RGB32);
    canvas.fill(Qt::black);
    QImage camera(80, 40, QImage::Format_RGB32);
    camera.fill(Qt::green);
    HydrocapCameraOptions options;
    options.corner = HydrocapCameraCorner::TopLeft;
    options.scale = 0.4;

    const QRect viewport(20, 10, 200, 140);
    const auto expected = computeCameraRect(viewport.width(), viewport.height(),
                                            camera.width(), camera.height(), options);
    QPainter painter(&canvas);
    paintCameraPreview(painter, viewport, camera, options);
    painter.end();
    EXPECT_EQ(canvas.pixelColor(viewport.x() + expected.x + expected.width / 2,
                                viewport.y() + expected.y + expected.height / 2), QColor(Qt::green));
    EXPECT_EQ(canvas.pixelColor(viewport.right(), viewport.bottom()), QColor(Qt::black));
    EXPECT_EQ(canvas.pixelColor(0, 0), QColor(Qt::black));
}

TEST(HydrocapGuiCamera, CanvasPlacementPreservesRelativePositionAndSizeAtRecordingResolution)
{
    HydrocapCameraOptions options;
    const QRectF viewport(11, 23, 400, 300);
    const QRectF edited(111, 83, 160, 80);
    ASSERT_TRUE(applyCameraPlacement(options, edited, viewport));
    EXPECT_TRUE(options.hasCustomRect);
    EXPECT_DOUBLE_EQ(options.rectX, 0.25);
    EXPECT_DOUBLE_EQ(options.rectY, 0.20);
    EXPECT_DOUBLE_EQ(options.rectWidth, 0.40);
    const auto output = computeCameraRect(800, 600, 80, 40, options);
    EXPECT_EQ(output.x, 200);
    EXPECT_EQ(output.y, 120);
    EXPECT_EQ(output.width, 320);
    EXPECT_EQ(output.height, 160);
}

using media::HydrocapFrameBuffer;
using media::HydrocapPlaneView;
using media::HydrocapVideoFormat;
using media::HydrocapVideoFrame;
using media::HydrocapPixelFormat;

/** @brief 收集处理器输出的 sink。 */
class CollectingSink final : public port::IHydrocapVideoFrameSink {
public:
    HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
    {
        frames.push_back(frame);
        return HydrocapStatus{};
    }

    std::vector<HydrocapVideoFrame> frames;
};

/** @brief 造一帧纯色 BGRA。 */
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

/** @brief 把一张纯色图送进合成器，模拟摄像头首帧。 */
void pushCameraFrame(HydrocapCameraOverlay& overlay, QColor color)
{
    QImage image(64, 48, QImage::Format_RGBA8888);
    image.fill(color);
    overlay.submitFrame(image);
}

/** @brief 取 BGRA 帧里一个像素。 */
std::array<std::uint8_t, 4> pixelAt(const HydrocapVideoFrame& frame, int x, int y)
{
    const auto* plane = frame.planes()[0].data;
    const auto* pixel = plane + static_cast<std::ptrdiff_t>(y) * frame.planes()[0].stride + x * 4;
    return {pixel[0], pixel[1], pixel[2], pixel[3]};
}

TEST(PipWindow, ConvertsItsScreenGeometryIntoANormalizedRect)
{
    HydrocapPipWindow window;
    window.setGeometry(300, 200, 400, 225);

    const QRectF rect = window.normalizedRect(QRect(100, 100, 1000, 500));
    EXPECT_NEAR(rect.x(), 0.2, 1e-6);
    EXPECT_NEAR(rect.y(), 0.2, 1e-6);
    EXPECT_NEAR(rect.width(), 0.4, 1e-6);
}

TEST(PipWindow, NormalizedRectIsEmptyWithoutARecordableFrame)
{
    HydrocapPipWindow window;
    window.setGeometry(0, 0, 100, 100);
    EXPECT_FALSE(window.normalizedRect(QRect()).isValid());
    EXPECT_FALSE(window.normalizedRect(QRect(0, 0, 0, 100)).isValid());
}

TEST(PipWindow, ApplyNormalizedRectPlacesTheWindowInsideTheFrame)
{
    HydrocapPipWindow window;
    window.applyNormalizedRect(QRect(0, 0, 1000, 500), QRectF(0.5, 0.5, 0.25, 0.0));

    const QRect geometry = window.geometry();
    EXPECT_EQ(geometry.x(), 500);
    EXPECT_EQ(geometry.y(), 250);
    EXPECT_EQ(geometry.width(), 250);
    EXPECT_GT(geometry.height(), 0);
}

TEST(PipWindow, PaintsTheCameraFrameInsteadOfAnEmptyRoundedBox)
{
    HydrocapPipWindow window;
    window.resize(320, 180);
    window.setImageProvider([] {
        QImage image(64, 36, QImage::Format_RGBA8888);
        image.fill(QColor(10, 200, 30));
        return image;
    });

    QImage rendered(window.size(), QImage::Format_ARGB32_Premultiplied);
    rendered.fill(Qt::transparent);
    window.render(&rendered);

    const QColor center = rendered.pixelColor(rendered.width() / 2, rendered.height() / 2);
    EXPECT_GT(center.green(), 120);
    EXPECT_LT(center.red(), 90);
    // 圆角之外应该还是透明的：四角不属于画中画。
    EXPECT_EQ(rendered.pixelColor(0, 0).alpha(), 0);
}

TEST(PipWindow, RefreshTimerRunsOnlyWhileVisible)
{
    HydrocapPipWindow window;
    auto* timer = window.findChild<QTimer*>();
    ASSERT_NE(timer, nullptr);
    // 构造后是隐藏的，定时器不能先跑起来。
    EXPECT_FALSE(timer->isActive());
    window.show();
    EXPECT_TRUE(timer->isActive());
    window.hide();
    EXPECT_FALSE(timer->isActive());
}

TEST(PipWindow, ClickThroughIsOffUntilTheUserAsksForIt)
{
    HydrocapPipWindow window;
    EXPECT_FALSE(window.clickThrough());
    window.setClickThrough(true);
    EXPECT_TRUE(window.clickThrough());
    window.setClickThrough(false);
    EXPECT_FALSE(window.clickThrough());
}

TEST(CameraGeometry, KeepsCameraAspectRatioAcrossFinalFrameSizes)
{
    constexpr std::array<std::array<int, 2>, 5> kFrames{{
        {1920, 1080},
        {1366, 768},
        {800, 600},
        {3840, 2160},
        {1080, 1920}, // 竖屏
    }};

    HydrocapCameraOptions options;
    options.scale = 0.22;
    options.margin = 0.02;
    const double cameraAspect = 1280.0 / 720.0;

    for (const auto& frame : kFrames) {
        const HydrocapCameraRect rect =
            computeCameraRect(frame[0], frame[1], 1280, 720, options);
        ASSERT_GT(rect.width, 0) << frame[0] << "x" << frame[1];
        ASSERT_GT(rect.height, 0) << frame[0] << "x" << frame[1];
        // 允许一像素的取整误差：height 最多差 0.5 px，换算成比例约 0.5/height。
        EXPECT_NEAR(static_cast<double>(rect.width) / rect.height, cameraAspect, 0.01)
            << frame[0] << "x" << frame[1];
        EXPECT_GE(rect.x, 0);
        EXPECT_GE(rect.y, 0);
        EXPECT_LE(rect.x + rect.width, frame[0]);
        EXPECT_LE(rect.y + rect.height, frame[1]);
    }
}

TEST(CameraGeometry, FourCornersRespectMargin)
{
    HydrocapCameraOptions options;
    options.scale = 0.2;  // 1920 * 0.2 = 384
    options.margin = 0.02; // round(1080 * 0.02) = 22

    options.corner = HydrocapCameraCorner::BottomRight;
    HydrocapCameraRect rect = computeCameraRect(1920, 1080, 640, 480, options);
    EXPECT_EQ(rect.width, 384);
    EXPECT_EQ(rect.height, 288);
    EXPECT_EQ(rect.x, 1920 - 22 - 384);
    EXPECT_EQ(rect.y, 1080 - 22 - 288);

    options.corner = HydrocapCameraCorner::BottomLeft;
    rect = computeCameraRect(1920, 1080, 640, 480, options);
    EXPECT_EQ(rect.x, 22);
    EXPECT_EQ(rect.y, 1080 - 22 - 288);

    options.corner = HydrocapCameraCorner::TopRight;
    rect = computeCameraRect(1920, 1080, 640, 480, options);
    EXPECT_EQ(rect.x, 1920 - 22 - 384);
    EXPECT_EQ(rect.y, 22);

    options.corner = HydrocapCameraCorner::TopLeft;
    rect = computeCameraRect(1920, 1080, 640, 480, options);
    EXPECT_EQ(rect.x, 22);
    EXPECT_EQ(rect.y, 22);
}

TEST(CameraGeometry, ScaleIsClampedAndBoxNeverLeavesFrame)
{
    HydrocapCameraOptions options;
    options.margin = 0.02;

    options.scale = -1.0;
    HydrocapCameraRect tiny = computeCameraRect(1920, 1080, 640, 480, options);
    EXPECT_EQ(tiny.width, 96); // 0.05 * 1920

    options.scale = 2.0;
    HydrocapCameraRect huge = computeCameraRect(1920, 1080, 640, 480, options);
    EXPECT_LE(huge.width, 1920 - 2 * 22);
    EXPECT_LE(huge.height, 1080 - 2 * 22);
    EXPECT_GE(huge.x, 0);
    EXPECT_GE(huge.y, 0);
}

TEST(CameraGeometry, CustomRectPlacesTheBoxWhereThePreviewWindowWasDropped)
{
    // 用户在屏幕上把画中画窗口拖到左上角附近、并放大约一倍：成片里就该在那个相对位置。
    HydrocapCameraOptions options;
    options.hasCustomRect = true;
    options.rectX = 0.10;
    options.rectY = 0.20;
    options.rectWidth = 0.40;

    const HydrocapCameraRect rect = computeCameraRect(1920, 1080, 640, 480, options);
    EXPECT_EQ(rect.x, 192);
    EXPECT_EQ(rect.y, 216);
    EXPECT_EQ(rect.width, 768);
    // 高度仍按摄像头画面比例算，不能被拉扁。
    EXPECT_EQ(rect.height, 576);
}

TEST(CameraGeometry, CustomRectKeepsItsPositionWhenDraggedPastTheFrame)
{
    HydrocapCameraOptions options;
    options.hasCustomRect = true;
    options.rectX = 0.95;
    options.rectY = 0.95;
    options.rectWidth = 0.5;

    const HydrocapCameraRect rect = computeCameraRect(1920, 1080, 640, 480, options);
    EXPECT_EQ(rect.x, 1824);
    EXPECT_EQ(rect.y, 1026);
    EXPECT_GT(rect.x + rect.width, 1920);
    EXPECT_GT(rect.y + rect.height, 1080);
}

TEST(CameraGeometry, CustomRectIsIgnoredUntilTheUserMovesTheWindow)
{
    // 没碰过画中画窗口时仍按角落 + 比例摆放，行为与老版本一致。
    HydrocapCameraOptions corner;
    corner.corner = HydrocapCameraCorner::BottomRight;
    corner.scale = 0.22;
    corner.margin = 0.02;

    HydrocapCameraOptions custom = corner;
    custom.hasCustomRect = true;
    custom.rectX = 0.0;
    custom.rectY = 0.0;
    custom.rectWidth = 0.22;

    const HydrocapCameraRect a = computeCameraRect(1920, 1080, 640, 480, corner);
    const HydrocapCameraRect b = computeCameraRect(1920, 1080, 640, 480, custom);
    EXPECT_GT(a.x, 1000);
    EXPECT_EQ(b.x, 0);
    EXPECT_EQ(a.width, b.width);
}

TEST(CameraGeometry, TinyFrameStillProducesAValidBox)
{
    HydrocapCameraOptions options;
    options.scale = 0.22;
    options.margin = 0.02;

    const HydrocapCameraRect rect = computeCameraRect(100, 80, 640, 480, options);
    EXPECT_GT(rect.width, 0);
    EXPECT_GT(rect.height, 0);
    EXPECT_LE(rect.x + rect.width, 100);
    EXPECT_LE(rect.y + rect.height, 80);
}

TEST(CameraGeometry, InvalidSizesProduceEmptyBox)
{
    HydrocapCameraOptions options;
    EXPECT_EQ(computeCameraRect(0, 0, 640, 480, options).width, 0);
    EXPECT_EQ(computeCameraRect(1920, 1080, 0, 0, options).width, 0);
    EXPECT_EQ(computeCameraRect(-10, 1080, 640, 480, options).width, 0);
}

TEST(CameraGeometry, PortraitCameraKeepsItsOwnAspectRatio)
{
    HydrocapCameraOptions options;
    options.scale = 0.25;
    options.margin = 0.02;

    const HydrocapCameraRect rect = computeCameraRect(1920, 1080, 720, 1280, options);
    ASSERT_GT(rect.height, 0);
    EXPECT_NEAR(static_cast<double>(rect.width) / rect.height, 720.0 / 1280.0, 0.01);
    EXPECT_LE(rect.y + rect.height, 1080);
}

TEST(CameraOverlay, SharedCaptureKeepsEachInstancesMirrorSetting)
{
    HydrocapCameraOverlay producer;
    HydrocapCameraOverlay first;
    HydrocapCameraOverlay second;
    HydrocapCameraOptions options;
    options.mirror = false;
    first.setOptions(options);
    options.mirror = true;
    second.setOptions(options);
    first.shareCapture(producer);
    second.shareCapture(producer);

    QImage image(2, 1, QImage::Format_RGBA8888);
    image.setPixelColor(0, 0, Qt::red);
    image.setPixelColor(1, 0, Qt::blue);
    producer.cameraFrameReady(image);
    EXPECT_EQ(first.latestImage().pixelColor(0, 0), QColor(Qt::red));
    EXPECT_EQ(second.latestImage().pixelColor(0, 0), QColor(Qt::blue));

    first.stop();
    producer.cameraFrameReady(image);
    EXPECT_TRUE(first.latestImage().isNull());
    EXPECT_EQ(second.latestImage().pixelColor(0, 0), QColor(Qt::blue));
}

TEST(CameraOverlay, PassesTheInputThroughBeforeTheFirstCameraFrame)
{
    HydrocapCameraOverlay overlay;
    const HydrocapVideoFrame input = makeSolidBgra(64, 48, 10, 20, 30);
    CollectingSink sink;

    ASSERT_EQ(overlay.process(input, sink).code(), HydrocapErrorCode::Ok);
    ASSERT_EQ(sink.frames.size(), 1U);
    // 没有摄像头帧时应当原样放行，而不是产出一块黑。
    EXPECT_EQ(sink.frames[0].buffer(), input.buffer());
    EXPECT_EQ(pixelAt(sink.frames[0], 0, 0)[0], 10);
}

TEST(CameraOverlay, DrawsTheCameraIntoTheCornerWithoutTouchingTheInput)
{
    HydrocapCameraOverlay overlay;
    HydrocapCameraOptions options;
    options.corner = HydrocapCameraCorner::TopLeft;
    options.scale = 0.25; // 320 * 0.25 = 80 宽、60 高
    options.margin = 0.0;
    options.mirror = false;
    overlay.setOptions(options);
    pushCameraFrame(overlay, QColor(0, 255, 0));

    const HydrocapVideoFrame input = makeSolidBgra(320, 240, 32, 32, 32);
    CollectingSink sink;
    ASSERT_EQ(overlay.process(input, sink).code(), HydrocapErrorCode::Ok);
    ASSERT_EQ(sink.frames.size(), 1U);

    const HydrocapVideoFrame& output = sink.frames[0];
    // 左上角框内（留出 1px 描边）是摄像头画面的绿色。
    const auto inside = pixelAt(output, 10, 10);
    EXPECT_GT(inside[1], 200) << "绿色通道应当来自摄像头";
    EXPECT_LT(inside[0], 80);
    // 框外右下角保持输入底色。
    const auto outside = pixelAt(output, 319, 239);
    EXPECT_EQ(outside[0], 32);
    EXPECT_EQ(outside[1], 32);
    EXPECT_EQ(outside[2], 32);
    // 输入帧是只读的，必须没被改写。
    EXPECT_EQ(pixelAt(input, 10, 10)[1], 32);
    EXPECT_NE(output.buffer(), input.buffer());
}

TEST(CameraOverlay, CropsTheOverhangingPartWithoutMovingTheCamera)
{
    HydrocapCameraOverlay overlay;
    HydrocapCameraOptions options;
    options.hasCustomRect = true;
    options.rectX = -0.125;
    options.rectY = -0.1;
    options.rectWidth = 0.25;
    overlay.setOptions(options);
    pushCameraFrame(overlay, QColor(0, 255, 0));

    const auto input = makeSolidBgra(320, 240, 32, 32, 32);
    CollectingSink sink;
    ASSERT_EQ(overlay.process(input, sink).code(), HydrocapErrorCode::Ok);
    ASSERT_EQ(sink.frames.size(), 1U);
    EXPECT_GT(pixelAt(sink.frames.front(), 10, 10)[1], 200);
    EXPECT_EQ(pixelAt(sink.frames.front(), 45, 10)[1], 32);
}

TEST(CameraOverlay, FollowsTheFinalFrameSizeInsteadOfStretching)
{
    HydrocapCameraOverlay overlay;
    HydrocapCameraOptions options;
    options.corner = HydrocapCameraCorner::BottomRight;
    options.scale = 0.25;
    options.margin = 0.02;
    overlay.setOptions(options);
    pushCameraFrame(overlay, QColor(0, 0, 255));

    // 同一台 4:3 摄像头，最终帧从 640×480 换成 1280×720：框的宽高比必须仍是 4:3。
    for (const QSize frameSize : {QSize(640, 480), QSize(1280, 720)}) {
        const HydrocapCameraRect expected =
            computeCameraRect(frameSize.width(), frameSize.height(), 64, 48, options);
        const HydrocapVideoFrame input =
            makeSolidBgra(frameSize.width(), frameSize.height(), 0, 0, 0);
        CollectingSink sink;
        ASSERT_EQ(overlay.process(input, sink).code(), HydrocapErrorCode::Ok);
        ASSERT_EQ(sink.frames.size(), 1U);

        // 框中心是摄像头蓝色；取整误差最多一像素，允许采样到框内任意点。
        const int centerX = expected.x + expected.width / 2;
        const int centerY = expected.y + expected.height / 2;
        const auto center = pixelAt(sink.frames[0], centerX, centerY);
        EXPECT_GT(center[0], 200) << frameSize.width() << "x" << frameSize.height();
        EXPECT_NEAR(static_cast<double>(expected.width) / expected.height, 64.0 / 48.0, 0.01);
    }
}

TEST(CameraOverlay, HandlesYuv420pWithoutCorruptingPlaneOffsets)
{
    HydrocapCameraOverlay overlay;
    HydrocapCameraOptions options;
    options.corner = HydrocapCameraCorner::BottomRight;
    options.scale = 0.25;
    options.margin = 0.02;
    overlay.setOptions(options);
    pushCameraFrame(overlay, QColor(0, 255, 0));

    const int width = 320;
    const int height = 240;
    const std::size_t ySize = static_cast<std::size_t>(width) * height;
    const std::size_t chromaSize = ySize / 4;
    auto buffer = HydrocapFrameBuffer::allocate(ySize + chromaSize * 2);
    std::memset(buffer->data(), 16, ySize);
    std::memset(buffer->data() + ySize, 128, chromaSize * 2);
    std::array<HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = HydrocapPlaneView{buffer->data(), width};
    planes[1] = HydrocapPlaneView{buffer->data() + ySize, width / 2};
    planes[2] = HydrocapPlaneView{buffer->data() + ySize + chromaSize, width / 2};
    const HydrocapVideoFormat format{width, height, HydrocapPixelFormat::Yuv420p, {30, 1}};
    const HydrocapVideoFrame input{format, media::HydrocapMediaTime{0}, buffer, planes, 3,
                                 media::HydrocapMediaTime::zero()};

    CollectingSink sink;
    ASSERT_EQ(overlay.process(input, sink).code(), HydrocapErrorCode::Ok);
    ASSERT_EQ(sink.frames.size(), 1U);

    const auto& out = sink.frames[0];
    const auto rect = computeCameraRect(width, height, 64, 48, options);
    const auto luma = out.planes()[0].data[static_cast<std::ptrdiff_t>(rect.y + 2) *
                                              out.planes()[0].stride
                                          + rect.x + 2];
    // 绿色在 BT.601 limited 下的 Y 约 150，明显高于背景的 16。
    EXPECT_GT(luma, 100);
    // 框外的 luma 与色度保持原值。
    EXPECT_EQ(out.planes()[0].data[0], 16);
    EXPECT_EQ(out.planes()[1].data[0], 128);
    EXPECT_EQ(input.planes()[0].data[0], 16);
}

TEST(FrameToImage, ConvertsNv12InsteadOfFailingOnScaledRecordings)
{
    const int width = 4;
    const int height = 4;
    const std::size_t ySize = static_cast<std::size_t>(width) * height;
    auto buffer = HydrocapFrameBuffer::allocate(ySize + ySize / 2);
    std::memset(buffer->data(), 235, ySize);             // 有限范围的"白"
    std::memset(buffer->data() + ySize, 128, ySize / 2); // 中性色度
    std::array<HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = HydrocapPlaneView{buffer->data(), width};
    planes[1] = HydrocapPlaneView{buffer->data() + ySize, width};
    const HydrocapVideoFormat format{width, height, HydrocapPixelFormat::Nv12, {30, 1}};
    const HydrocapVideoFrame frame{format, media::HydrocapMediaTime{0}, buffer, planes, 2,
                                 media::HydrocapMediaTime::zero()};

    const HydrocapGrabbedFrame grabbed = frameToImage(frame);
    ASSERT_TRUE(grabbed.error.isEmpty()) << grabbed.error.toStdString();
    ASSERT_EQ(grabbed.image.size(), QSize(width, height));
    const QColor pixel = grabbed.image.pixelColor(2, 2);
    EXPECT_GT(pixel.red(), 240);
    EXPECT_GT(pixel.green(), 240);
    EXPECT_GT(pixel.blue(), 240);
}

TEST(CameraOverlay, DoesNotHoldTheFrameLockWhileDownstreamRuns)
{
    // 摄像头处理器在链里位于标注之前。如果它持锁调用 out.onVideoFrame()，那么
    // 标注处理多久，采集线程写最新帧、预览线程读最新帧就会被堵多久——表现就是
    // “一开标注，屏幕上的画中画就不动了”。
    class SlowSink final : public port::IHydrocapVideoFrameSink {
    public:
        HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame&) override
        {
            entered.store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            return HydrocapStatus{};
        }

        std::atomic<bool> entered{false};
    };

    HydrocapCameraOverlay overlay;
    overlay.setOptions(HydrocapCameraOptions{});
    pushCameraFrame(overlay, QColor(0, 255, 0));
    const HydrocapVideoFrame input = makeSolidBgra(64, 48, 10, 20, 30);

    SlowSink slow;
    std::thread worker([&] { (void)overlay.process(input, slow); });
    for (int i = 0; i < 200 && !slow.entered.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(slow.entered.load()) << "下游没有收到帧";

    QElapsedTimer timer;
    timer.start();
    const QImage latest = overlay.latestImage();
    const qint64 elapsed = timer.elapsed();
    worker.join();

    EXPECT_FALSE(latest.isNull());
    EXPECT_LT(elapsed, 100) << "下游还在处理时 latestImage() 被锁住了 " << elapsed << " ms";
}

} // namespace
} // namespace hydrocap::gui
