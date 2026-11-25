#include "capture/wpsrecwindowssourcefactory.h"

#include "capture/wpsrecdesktopvideosource.h"
#include "capture/wpsrecgdiscreengrabber.h"
#include "capture/wpsrecscreengrabber.h"
#include "capture/wpsrecwasapiaudiosource.h"

#include <windows.h>

#include <string>
#include <utility>

namespace wpsrec::capture {
namespace {

/**
 * @brief 查找显示器的物理矩形。
 * @param[in]  deviceId 形如 "monitor:0"；为空表示主屏。
 * @param[out] rect     找到时写入虚拟桌面坐标下的矩形。
 * @return true 表示找到了目标显示器。
 * @note 必须在 DPI 感知之后调用；否则 200% 缩放下拿到的是缩放后的尺寸。
 */
bool findMonitorRect(const std::string& deviceId, RECT& rect)
{
    struct WpsRecMonitorSearch {
        std::string deviceId; /**< 目标 id，空表示主屏。 */
        RECT rect{};          /**< 命中结果。 */
        int index{0};         /**< 当前序号。 */
        bool found{false};    /**< 是否已命中。 */
    };

    WpsRecMonitorSearch search;
    search.deviceId = deviceId;

    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR monitor, HDC unusedDc, LPRECT unusedRect, LPARAM param) -> BOOL {
            (void)unusedDc;
            (void)unusedRect;
            auto* state = reinterpret_cast<WpsRecMonitorSearch*>(param);
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            if (GetMonitorInfoW(monitor, &info) == FALSE) {
                return TRUE;
            }

            const bool isPrimary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
            const std::string candidate = "monitor:" + std::to_string(state->index);
            ++state->index;

            const bool matched = state->deviceId.empty() ? isPrimary : state->deviceId == candidate;
            if (!matched) {
                return TRUE;
            }
            state->rect = info.rcMonitor;
            state->found = true;
            return FALSE; // 命中即停止枚举
        },
        reinterpret_cast<LPARAM>(&search));

    rect = search.rect;
    return search.found;
}

/**
 * @brief 把配置里的区域字段翻译成抓屏区域。
 * @param[in] track 视频轨道配置。
 * @return 抓屏区域；宽高为 0 表示无法确定（调用方据此报 DeviceUnavailable）。
 */
WpsRecGrabRegion resolveRegion(const config::WpsRecVideoTrackConfig& track)
{
    WpsRecGrabRegion region;
    region.drawCursor = track.drawCursor;

    if (track.regionEnabled) {
        region.x = track.regionX;
        region.y = track.regionY;
        region.width = track.regionWidth;
        region.height = track.regionHeight;
        return region;
    }

    (void)enablePerMonitorDpiAwareness();

    RECT rect{};
    if (findMonitorRect(track.deviceId, rect)) {
        region.x = rect.left;
        region.y = rect.top;
        region.width = rect.right - rect.left;
        region.height = rect.bottom - rect.top;
        return region;
    }

    // 用户点名了某个显示器但枚举里没有它（设备被拔掉、序号过期）：返回宽高为 0 的区域，
    // 让上层按 DeviceUnavailable 报错。不能退到主屏——那等于静默录了错误的目标。
    if (!track.deviceId.empty()) {
        region.x = 0;
        region.y = 0;
        region.width = 0;
        region.height = 0;
        return region;
    }

    // 只想要主屏却枚举失败：目标本身没有歧义，系统仍能给出主屏尺寸，用 GetSystemMetrics 兜底。
    region.x = 0;
    region.y = 0;
    region.width = GetSystemMetrics(SM_CXSCREEN);
    region.height = GetSystemMetrics(SM_CYSCREEN);
    return region;
}

/**
 * @brief Win32 采集源工厂。
 */
class WpsRecWin32SourceFactory final : public port::IWpsRecSourceFactory {
public:
    explicit WpsRecWin32SourceFactory(port::IWpsRecClock& clock)
        : m_clock(clock)
    {
    }

    WpsRecResult<std::unique_ptr<port::IWpsRecVideoSource>> createVideoSource(
        const config::WpsRecVideoTrackConfig& config) override
    {
        if (!config.enabled) {
            return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "视频轨道未启用"};
        }

        const WpsRecGrabRegion region = resolveRegion(config);
        if (!region.valid()) {
            return WpsRecStatus{WpsRecErrorCode::DeviceUnavailable, "无法确定采集区域"};
        }

        WpsRecDesktopSourceOptions options;
        options.region = region;
        options.sourceId = config.deviceId.empty() ? "gdi:primary" : "gdi:" + config.deviceId;
        if (config.format.frameRate.valid()) {
            options.frameRate = config.format.frameRate;
        }

        // 本轮固定 GDI；DXGI 落地后这里换成"探测可用性 → 优先 DDA，失败降级 GDI"
        auto grabber = createGdiScreenGrabber();
        return std::unique_ptr<port::IWpsRecVideoSource>(
            new WpsRecDesktopVideoSource(std::move(grabber), m_clock, std::move(options)));
    }

    WpsRecResult<std::unique_ptr<port::IWpsRecAudioSource>> createAudioSource(
        const config::WpsRecAudioTrackConfig& config) override
    {
        if (!config.enabled) {
            return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "音频轨道未启用"};
        }

        WpsRecWasapiSourceOptions options;
        options.deviceId = config.deviceId;
        options.loopback = config.loopback;
        const char* direction = config.loopback ? "loopback" : "capture";
        options.sourceId = config.deviceId.empty()
                               ? std::string{"wasapi:"} + direction + ":default"
                               : std::string{"wasapi:"} + direction + ":" + config.deviceId;

        return std::unique_ptr<port::IWpsRecAudioSource>(
            new WpsRecWasapiAudioSource(std::move(options)));
    }

private:
    port::IWpsRecClock& m_clock; /**< 采集源共用的单调时钟。 */
};

} // namespace

std::unique_ptr<port::IWpsRecSourceFactory> createWin32SourceFactory(port::IWpsRecClock& clock)
{
    return std::make_unique<WpsRecWin32SourceFactory>(clock);
}

} // namespace wpsrec::capture
