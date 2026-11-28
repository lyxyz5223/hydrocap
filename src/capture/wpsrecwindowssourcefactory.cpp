#include "capture/wpsrecwindowssourcefactory.h"

#include "capture/wpsrecdesktopvideosource.h"
#include "capture/wpsrecgdiscreengrabber.h"
#include "capture/wpsrecscreengrabber.h"
#include "capture/wpsrecwasapiaudiosource.h"
#include "capture/wpsrecwindowgrabber.h"

#include <windows.h>
#include <dwmapi.h>

#include <cstdlib>
#include <string>
#include <utility>

namespace wpsrec::capture {

std::uintptr_t parseWindowHandleText(const std::string& text) noexcept
{
    // 进制只认两种：`0x` 前缀按十六进制，其余一律十进制。
    // 不交给 `strtoull(..., 0)` 自己判定——那会把前导 0 当八进制，`"0755"` 解成 493，
    // 静悄悄指向另一个窗口。写错格式应当解不出来，而不是解成别的东西。
    if (text.empty()) {
        return 0;
    }
    // `strtoull` 会接受负号并按无符号回绕（"-1" 变成 ULLONG_MAX）。句柄没有负数，
    // 与其让它解成一个巨大的值去撞运气，不如在入口就拒掉。
    if (text[0] == '-' || text[0] == '+') {
        return 0;
    }
    const bool hex = text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
    const char* digits = hex ? text.c_str() + 2 : text.c_str();
    char* end = nullptr;
    const unsigned long long value = std::strtoull(digits, &end, hex ? 16 : 10);
    if (end == nullptr || end == digits || *end != '\0' || value == 0) {
        return 0;
    }
    return static_cast<std::uintptr_t>(value);
}

namespace {

/**
 * @brief 把点击高亮的配置搬进抓屏区域。
 * @param[in]  track  视频轨道配置。
 * @param[out] region 抓屏区域。
 */
void applyClickHighlight(const config::WpsRecVideoTrackConfig& track, WpsRecGrabRegion& region)
{
    region.clickHighlight.enabled = track.clickHighlight;
    region.clickHighlight.radiusPx = track.clickHighlightRadius;
    region.clickHighlight.durationMs = track.clickHighlightDurationMs;
    region.clickHighlight.red = track.clickHighlightRed;
    region.clickHighlight.green = track.clickHighlightGreen;
    region.clickHighlight.blue = track.clickHighlightBlue;
}

/**
 * @brief 把配置里的 `windowId` 解析成窗口句柄。
 * @param[in] text 形如 `"0x1a2b3c"` 或 `"1721868"`；空串返回 nullptr。
 * @return 句柄；格式不对返回 nullptr。
 * @note 用 `strtoull(text, &end, 0)`：基数写 0 让它同时认 `0x` 前缀与十进制。
 */
HWND parseWindowId(const std::string& text)
{
    return reinterpret_cast<HWND>(parseWindowHandleText(text));
}

/**
 * @brief 取窗口的物理像素矩形。
 * @param[in]  window 目标窗口。
 * @param[out] rect   写入虚拟桌面坐标下的矩形。
 * @return true 表示取到了非空矩形。
 * @note 优先 `DwmGetWindowAttribute(DWMWA_EXTENDED_FRAME_BOUNDS)`：`GetWindowRect` 含
 *       玻璃边框与不可见阴影，1080p 上左右各多出 8 像素左右的黑边。DWM 取不到时（部分
 *       远程会话）退回 `GetWindowRect`。
 */
bool resolveWindowRect(HWND window, RECT& rect)
{
    constexpr DWORD kExtendedFrameBounds = 9; // DWMWA_EXTENDED_FRAME_BOUNDS
    if (SUCCEEDED(DwmGetWindowAttribute(window, kExtendedFrameBounds, &rect, sizeof(rect)))) {
        return rect.right > rect.left && rect.bottom > rect.top;
    }
    if (GetWindowRect(window, &rect) == FALSE) {
        return false;
    }
    return rect.right > rect.left && rect.bottom > rect.top;
}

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
    applyClickHighlight(track, region);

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
    WpsRecWin32SourceFactory(port::IWpsRecClock& clock, WpsRecClickHighlightHooks clickHooks)
        : m_clock(clock)
        , m_clickHooks(std::move(clickHooks))
    {
    }

    WpsRecResult<std::unique_ptr<port::IWpsRecVideoSource>> createVideoSource(
        const config::WpsRecVideoTrackConfig& config) override
    {
        if (!config.enabled) {
            return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "视频轨道未启用"};
        }

        // 窗口优先：用户点名了窗口就以窗口为准，deviceId 与区域都不再看。
        if (!config.windowId.empty()) {
            (void)enablePerMonitorDpiAwareness();
            const HWND window = parseWindowId(config.windowId);
            if (window == nullptr || IsWindow(window) == FALSE) {
                return WpsRecStatus{WpsRecErrorCode::DeviceUnavailable,
                                    "要录的窗口已经不在了（可能已被关闭）"};
            }

            RECT rect{};
            if (!resolveWindowRect(window, rect)) {
                return WpsRecStatus{WpsRecErrorCode::DeviceUnavailable, "取不到窗口的尺寸"};
            }

            WpsRecGrabRegion region;
            region.drawCursor = config.drawCursor;
            applyClickHighlight(config, region);
            region.x = rect.left;
            region.y = rect.top;
            // 宽高取偶：H.264 的 yuv420p 要偶数尺寸，采集层不替调用方补边（与区域录制同口径）。
            region.width = (rect.right - rect.left) & ~1;
            region.height = (rect.bottom - rect.top) & ~1;
            if (!region.valid()) {
                return WpsRecStatus{WpsRecErrorCode::DeviceUnavailable,
                                    "窗口太小，宽高取偶之后不足 2 像素"};
            }

            WpsRecDesktopSourceOptions options;
            options.region = region;
            options.sourceId = "window:" + config.windowId;
            if (config.format.frameRate.valid()) {
                options.frameRate = config.format.frameRate;
            }

            auto grabber = createWindowScreenGrabber(window);
            if (grabber == nullptr) {
                return WpsRecStatus{WpsRecErrorCode::DeviceUnavailable, "创建窗口抓屏后端失败"};
            }
            return std::unique_ptr<port::IWpsRecVideoSource>(new WpsRecDesktopVideoSource(
                std::move(grabber), m_clock, std::move(options), {}, m_clickHooks.onStart,
                m_clickHooks.onStop, WpsRecSourceClickWiring{m_clickHooks.hotspot}));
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
        return std::unique_ptr<port::IWpsRecVideoSource>(new WpsRecDesktopVideoSource(
            std::move(grabber), m_clock, std::move(options), {}, m_clickHooks.onStart,
            m_clickHooks.onStop, WpsRecSourceClickWiring{m_clickHooks.hotspot}));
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
    port::IWpsRecClock& m_clock;              /**< 采集源共用的单调时钟。 */
    WpsRecClickHighlightHooks m_clickHooks;   /**< 点击来源接线，转交给每个采集源。 */
};

} // namespace

std::unique_ptr<port::IWpsRecSourceFactory> createWin32SourceFactory(
    port::IWpsRecClock& clock, WpsRecClickHighlightHooks clickHooks)
{
    return std::make_unique<WpsRecWin32SourceFactory>(clock, std::move(clickHooks));
}

} // namespace wpsrec::capture
