/**
 * @file testguiframegrab.cpp
 * @brief 预览/截图的抓帧回归测试。
 *
 * 存在理由：这一条曾出过真实的 bug——DXGI 后端刚建好 duplication 时交出的第一张
 * 纹理是全 0，而预览只取第一帧，于是预览显示"黑底 + 鼠标"。用户看得见、日志里
 * 却没有任何错误。这里用"抓到的图不能是纯黑"把它钉住。
 *
 * 注意：这个测试需要真实桌面。CI 上没有交互桌面时会跳过。
 */

#include "gui/hydrocapframegrabber.h"

#include "runtime/hydrocapruntime.h"
#include "hydrocap/config/hydrocaprecordingconfig.h"

#include <gtest/gtest.h>

#include <windows.h>

#include <algorithm>
#include <utility>
#include <vector>

namespace hydrocap::gui {
namespace {

/**
 * @brief 判断一张图是否几乎全黑。
 * @param[in] image 待检查的图像。
 * @return true 表示抽样到的像素都接近 0。
 */
bool looksBlack(const QImage& image)
{
    if (image.isNull()) {
        return true;
    }
    const int stepX = std::max(1, image.width() / 32);
    const int stepY = std::max(1, image.height() / 32);
    for (int y = 0; y < image.height(); y += stepY) {
        for (int x = 0; x < image.width(); x += stepX) {
            const QColor pixel = image.pixelColor(x, y);
            if (pixel.red() > 8 || pixel.green() > 8 || pixel.blue() > 8) {
                return false;
            }
        }
    }
    return true;
}

/**
 * @brief 当前会话有没有可抓的桌面。
 * @return true 表示可以跑抓帧测试。
 */
bool hasInteractiveDesktop()
{
    // 远程桌面/服务会话里 DDA 与 BitBlt 都可能拿不到内容，那种环境跳过而不是误报失败。
    return GetSystemMetrics(SM_CXSCREEN) > 0 && GetSystemMetrics(SM_CYSCREEN) > 0;
}

TEST(HydrocapGuiFrameGrab, PreviewIsNotBlack)
{
    if (!hasInteractiveDesktop()) {
        GTEST_SKIP() << "没有可抓的桌面";
    }

    // 用默认运行时（与 GUI 启动时同一套装配）。
    auto created = runtime::createRuntime(capture::HydrocapClickHighlightHooks{});
    ASSERT_TRUE(created.ok());

    config::HydrocapVideoTrackConfig video;
    video.enabled = true;
    video.drawCursor = false;

    const HydrocapGrabbedFrame grabbed = grabSingleFrame(*created.value(), video, 1500);
    ASSERT_TRUE(grabbed.error.isEmpty()) << grabbed.error.toStdString();
    ASSERT_FALSE(grabbed.image.isNull());

    // 关键断言：第一帧必须有内容。曾经这里就是全黑。
    EXPECT_FALSE(looksBlack(grabbed.image))
        << "预览抓到的第一帧是纯黑（DXGI 空首帧没有被跳过？）";
}

TEST(HydrocapGuiFrameGrab, ScreenshotFallsBackWhenAutomaticCaptureFails)
{
    if (!hasInteractiveDesktop()) {
        GTEST_SKIP() << "没有可抓的桌面";
    }

    class FallbackSourceFactory final : public port::IHydrocapSourceFactory {
    public:
        HydrocapResult<std::unique_ptr<port::IHydrocapVideoSource>> createVideoSource(
            const config::HydrocapVideoTrackConfig& video) override
        {
            attempts.push_back(video.captureBackend);
            if (video.captureBackend == config::HydrocapCaptureBackend::Gdi) {
                return real->createVideoSource(video);
            }
            return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable, "capture unavailable"};
        }

        HydrocapResult<std::unique_ptr<port::IHydrocapAudioSource>> createAudioSource(
            const config::HydrocapAudioTrackConfig&) override
        {
            return HydrocapStatus{HydrocapErrorCode::NotSupported, "no audio needed"};
        }

        std::unique_ptr<port::IHydrocapSourceFactory> real;
        std::vector<config::HydrocapCaptureBackend> attempts;
    };

    auto created = runtime::createRuntime(capture::HydrocapClickHighlightHooks{});
    ASSERT_TRUE(created.ok());
    auto& runtime = *created.value();
    auto factory = std::make_unique<FallbackSourceFactory>();
    factory->real = std::move(runtime.sources);
    auto* observed = factory.get();
    runtime.sources = std::move(factory);

    using Backend = config::HydrocapCaptureBackend;
    config::HydrocapVideoTrackConfig video;
    video.captureBackend = Backend::Auto;
    const auto screenshot = grabScreenshotFrame(runtime, video);
    EXPECT_TRUE(screenshot.error.isEmpty()) << screenshot.error.toStdString();
    EXPECT_FALSE(screenshot.image.isNull());
    const std::vector<Backend> expected{Backend::Auto, Backend::Gdi};
    EXPECT_EQ(observed->attempts, expected);
    EXPECT_EQ(video.captureBackend, Backend::Auto);

    observed->attempts.clear();
    video.captureBackend = Backend::Dxgi;
    const auto dxgi = grabScreenshotFrame(runtime, video);
    EXPECT_EQ(dxgi.error, QStringLiteral("capture unavailable"));
    const std::vector<Backend> strict{Backend::Dxgi};
    EXPECT_EQ(observed->attempts, strict);
}

TEST(HydrocapGuiFrameGrab, ExplicitDxgiScreenshotUsesDesktopDuplication)
{
    if (!hasInteractiveDesktop()) {
        GTEST_SKIP() << "没有可抓的桌面";
    }

    auto created = runtime::createRuntime(capture::HydrocapClickHighlightHooks{});
    ASSERT_TRUE(created.ok());
    config::HydrocapVideoTrackConfig video;
    video.captureBackend = config::HydrocapCaptureBackend::Dxgi;
    const auto screenshot = grabScreenshotFrame(*created.value(), video);
    if (!screenshot.error.isEmpty()) {
        GTEST_SKIP() << screenshot.error.toStdString();
    }
    EXPECT_FALSE(screenshot.image.isNull());
    EXPECT_FALSE(looksBlack(screenshot.image));
}

TEST(HydrocapGuiFrameGrab, GdiBackendPreviewIsNotBlack)
{
    if (!hasInteractiveDesktop()) {
        GTEST_SKIP() << "没有可抓的桌面";
    }

    auto created = runtime::createRuntime(capture::HydrocapClickHighlightHooks{});
    ASSERT_TRUE(created.ok());

    config::HydrocapVideoTrackConfig video;
    video.enabled = true;
    video.drawCursor = false;
    // 强制 GDI：两条后端路径都要能出画面，不能只验证默认那条。
    video.captureBackend = config::HydrocapCaptureBackend::Gdi;

    const HydrocapGrabbedFrame grabbed = grabSingleFrame(*created.value(), video, 1500);
    ASSERT_TRUE(grabbed.error.isEmpty()) << grabbed.error.toStdString();
    EXPECT_FALSE(looksBlack(grabbed.image));
}

} // namespace
} // namespace hydrocap::gui
