#include "capture/hydrocapwindowssourcefactory.h"

#include "capture/hydrocapdesktopvideosource.h"
#include "capture/hydrocapdxgigrabber.h"
#include "capture/hydrocapgdiscreengrabber.h"
#include "capture/hydrocapscreengrabber.h"
#include "capture/hydrocapwasapiaudiosource.h"
#include "capture/hydrocapwgcgrabber.h"
#include "capture/hydrocapwindowgrabber.h"

#include <windows.h>

#include <cstdlib>
#include <string>
#include <utility>

namespace hydrocap::capture {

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
 * @brief 把点击钩子里的停止回调包成采集源要的"停止钩子生成器"。
 * @param[in] onStop 点击钩子的停止回调，可为空。
 * @return 生成器；`onStop` 为空时返回空生成器。
 * @note 采集源要求**生成器**（每次 start 现场生成一份，好把本次预热耗时绑进去），
 *       而点击钩子的停止回调只关心"卸钩子"，不需要那个数。真正要用这个数的是会话层，
 *       它走 `startupDelayNs()` 单独读。
 */
HydrocapMakeStopFn makeStopForwarder(std::function<void()> onStop)
{
    if (!onStop) {
        return {};
    }
    // 这个 lambda 是**生成器**：start() 只调用它拿到"本次的停止钩子"，不能在这里卸钩子，
    // 否则采集还没开始钩子就没了。真正的 onStop 要放进返回的那份回调里，等 stop() 再调。
    return [onStop = std::move(onStop)](std::int64_t startupDelayNs) -> HydrocapStopFn {
        // 采集源在 start() 里已经把本次耗时绑进来；点击钩子这边不需要，原样丢掉。
        (void)startupDelayNs;
        return [onStop](std::int64_t) { onStop(); };
    };
}

/**
 * @brief 把点击高亮的配置搬进抓屏区域。
 * @param[in]  track  视频轨道配置。
 * @param[out] region 抓屏区域。
 */
void applyClickHighlight(const config::HydrocapVideoTrackConfig& track, HydrocapGrabRegion& region)
{
    region.cursorEffects = track.cursorEffects;
    region.clickHighlight.enabled = track.clickHighlight;
    region.clickHighlight.radiusPx = track.clickHighlightRadius;
    region.clickHighlight.ringWidthPx = track.clickHighlightWidth;
    region.clickHighlight.durationMs = track.clickHighlightDurationMs;
    region.clickHighlight.red = track.clickHighlightRed;
    region.clickHighlight.green = track.clickHighlightGreen;
    region.clickHighlight.blue = track.clickHighlightBlue;
    region.clickHighlight.shadowRed = track.clickHighlightShadowRed;
    region.clickHighlight.shadowGreen = track.clickHighlightShadowGreen;
    region.clickHighlight.shadowBlue = track.clickHighlightShadowBlue;
    region.extraClickHighlights.clear();
    for (const config::HydrocapClickHighlightConfig& extra : track.extraClickHighlights) {
        if (!extra.enabled) {
            continue;
        }
        HydrocapClickHighlightStyle style;
        style.enabled = true;
        style.radiusPx = extra.radius;
        style.ringWidthPx = extra.width;
        style.durationMs = extra.durationMs;
        style.red = extra.red;
        style.green = extra.green;
        style.blue = extra.blue;
        style.shadowRed = extra.shadowRed;
        style.shadowGreen = extra.shadowGreen;
        style.shadowBlue = extra.shadowBlue;
        style.buttonMask = extra.buttonMask;
        style.rightColor = extra.rightColor;
        style.middleColor = extra.middleColor;
        style.offsetX = extra.offsetX;
        style.offsetY = extra.offsetY;
        region.extraClickHighlights.push_back(style);
    }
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
 * @brief 取窗口**客户区**的物理像素矩形。
 * @param[in]  window 目标窗口。
 * @param[out] rect   写入虚拟桌面坐标下的客户区矩形。
 * @return true 表示取到了非空矩形。
 * @note 这里录的是客户区，不是整窗：`PrintWindow` 默认会把标题栏/边框/主题色边一起画进来，
 *       用户看到的就是左边一条白边、上边一条主题色边。客户区从 `ClientToScreen(0,0)` 开始，
 *       宽高由 `GetClientRect` 给出，标题栏与边框自然被排除。
 */
bool resolveWindowClientRect(HWND window, RECT& rect)
{
    RECT client{};
    if (GetClientRect(window, &client) == FALSE) {
        return false;
    }
    POINT origin{0, 0};
    if (ClientToScreen(window, &origin) == FALSE) {
        return false;
    }
    const LONG width = client.right - client.left;
    const LONG height = client.bottom - client.top;
    if (width <= 0 || height <= 0) {
        return false;
    }
    rect.left = origin.x;
    rect.top = origin.y;
    rect.right = origin.x + width;
    rect.bottom = origin.y + height;
    return true;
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
    struct HydrocapMonitorSearch {
        std::string deviceId; /**< 目标 id，空表示主屏。 */
        RECT rect{};          /**< 命中结果。 */
        int index{0};         /**< 当前序号。 */
        bool found{false};    /**< 是否已命中。 */
    };

    HydrocapMonitorSearch search;
    search.deviceId = deviceId;

    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR monitor, HDC unusedDc, LPRECT unusedRect, LPARAM param) -> BOOL {
            (void)unusedDc;
            (void)unusedRect;
            auto* state = reinterpret_cast<HydrocapMonitorSearch*>(param);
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
/**
 * @brief 按目标宽高比裁掉屏幕边缘的多余部分（居中）。
 * @param[in,out] region 整屏区域；只在**宽高比不一致**时缩小宽或高。
 * @param[in] track      视频轨道配置，取 format 里的目标宽高。
 *
 * @note **它不是"缩放到目标尺寸"**，只保证抓到的画面宽高比与目标一致，尺寸仍是
 *       屏幕的物理像素量：3072×1920 屏选 1280×720，裁完是 3072×1728（少 10% 面积），
 *       不是 1280×720。屏幕本来与目标同比例（如 2560×1440 对 720p）时一个像素都不裁。
 *       所以下面几点都不能当它的收益：
 *         - 编码器**仍要做缩放**：会话层的判据是"配置尺寸 ≠ 采集源报回的尺寸"，
 *           3072≠1280 依然成立，缩放处理器照插；
 *         - 抓取量只降约 10%，解决不了帧率。帧率达标靠的是 DDA 的 GPU 路径（少搬
 *           面积）+ 采集/编码解耦，不是这个函数。
 *
 * @note 保留它只有一条理由：宽高比与目标不同时，直接缩放会把画面拉变形
 *       （16:9 的目标塞进 16:10 的屏幕）。裁掉一点边缘比变形更符合录屏预期，
 *       与 OBS"缩放滤镜：裁切"同义。收益就是"不变形"，值这点裁剪。
 */
void cropRegionToTargetAspect(HydrocapGrabRegion& region,
                             const config::HydrocapVideoTrackConfig& track)
{
    // 区域录制的人已经自己指定了矩形，不再裁。
    if (track.regionEnabled) {
        return;
    }
    if (config::scaleToNativeSize(track)) {
        return;
    }
    const std::int32_t targetWidth = track.format.width;
    const std::int32_t targetHeight = track.format.height;
    if (targetWidth <= 0 || targetHeight <= 0 || !region.valid()) {
        return;
    }
    if (targetWidth >= region.width && targetHeight >= region.height) {
        // 目标比屏幕还大：没有可裁的，保持整屏（由编码侧放大）。
        return;
    }

    // 按目标宽高比算出在屏幕里能放下的最大矩形，再居中对齐。
    const double targetAspect = static_cast<double>(targetWidth) / static_cast<double>(targetHeight);
    const double screenAspect = static_cast<double>(region.width) / static_cast<double>(region.height);

    std::int32_t cropWidth = region.width;
    std::int32_t cropHeight = region.height;
    if (targetAspect > screenAspect) {
        // 目标更宽：宽度占满，高度裁短。
        cropHeight = static_cast<std::int32_t>(static_cast<double>(region.width) / targetAspect);
    } else {
        cropWidth = static_cast<std::int32_t>(static_cast<double>(region.height) * targetAspect);
    }
    // 偶数对齐：H.264 的 4:2:0 色度采样要求宽高是偶数。
    cropWidth &= ~1;
    cropHeight &= ~1;
    if (cropWidth <= 0 || cropHeight <= 0) {
        return;
    }

    region.x += (region.width - cropWidth) / 2;
    region.y += (region.height - cropHeight) / 2;
    region.width = cropWidth;
    region.height = cropHeight;
}

HydrocapGrabRegion resolveRegion(const config::HydrocapVideoTrackConfig& track)
{
    HydrocapGrabRegion region;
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
class HydrocapWin32SourceFactory final : public port::IHydrocapSourceFactory {
public:
    HydrocapWin32SourceFactory(port::IHydrocapClock& clock, HydrocapClickHighlightHooks clickHooks)
        : m_clock(clock)
        , m_clickHooks(std::move(clickHooks))
    {
    }

    HydrocapResult<std::unique_ptr<port::IHydrocapVideoSource>> createVideoSource(
        const config::HydrocapVideoTrackConfig& config) override
    {
        if (!config.enabled) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "视频轨道未启用"};
        }

        // 窗口优先：用户点名了窗口就以窗口为准，deviceId 与区域都不再看。
        if (!config.windowId.empty()) {
            (void)enablePerMonitorDpiAwareness();
            const HWND window = parseWindowId(config.windowId);
            if (window == nullptr || IsWindow(window) == FALSE) {
                return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable,
                                    "要录的窗口已经不在了（可能已被关闭）"};
            }

            RECT rect{};
            if (!resolveWindowClientRect(window, rect)) {
                return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable, "取不到窗口的尺寸"};
            }

            HydrocapGrabRegion region;
            region.drawCursor = config.drawCursor;
            applyClickHighlight(config, region);
            region.x = rect.left;
            region.y = rect.top;
            // 宽高取偶：H.264 的 yuv420p 要偶数尺寸，采集层不替调用方补边（与区域录制同口径）。
            region.width = (rect.right - rect.left) & ~1;
            region.height = (rect.bottom - rect.top) & ~1;
            if (!region.valid()) {
                return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable,
                                    "窗口太小，宽高取偶之后不足 2 像素"};
            }

            HydrocapDesktopSourceOptions options;
            options.region = region;
            options.sourceId = "window:" + config.windowId;
            options.maxQueueBytes = config.queueMemoryLimitBytes;
            if (config.format.frameRate.valid()) {
                options.frameRate = config.format.frameRate;
            }

            // ── 窗口也优先走 WGC ─────────────────────────────────────────────
            // 旧路径用 `PrintWindow(PW_RENDERFULLCONTENT)`，它的毛病是抓不到显卡直出的
            // 内容：浏览器、视频播放器、D3D 游戏这些窗口会录成一片空白或黑块，因为那些
            // 像素根本不在窗口的 GDI 后备里。WGC 拿的是 DWM 合成结果，这类窗口一并覆盖。
            //
            // WGC 的捕获项是**整扇窗口**（含标题栏与边框），而这里要的是客户区：区域
            // 从客户区原点起算，后端按"窗口矩形原点 → 区域"裁剪，裁出来的正好是客户区。
            // 窗口被移动时采集源按帧重取区域，后端的 grab() 也会重算局部坐标。
            const bool wgcWanted = config.cursorEffects.empty()
                && (config.captureBackend == config::HydrocapCaptureBackend::Auto
                    || config.captureBackend == config::HydrocapCaptureBackend::Wgc);
            if (wgcWanted && isWgcAvailable()
                && (config.drawCursor || isWgcCursorExclusionSupported())) {
                HydrocapWgcTarget target;
                target.window = window;
                auto wgcGrabber = createWgcScreenGrabber(target);
                if (wgcGrabber != nullptr) {
                    return std::unique_ptr<port::IHydrocapVideoSource>(new HydrocapDesktopVideoSource(
                        std::move(wgcGrabber), m_clock, std::move(options), {},
                        m_clickHooks.onStart, makeStopForwarder(m_clickHooks.onStop),
                        HydrocapSourceClickWiring{m_clickHooks.hotspot}));
                }
                if (config.captureBackend == config::HydrocapCaptureBackend::Wgc) {
                    return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable,
                                        "创建 Windows Graphics Capture 后端失败"};
                }
            }
            if (config.cursorEffects.empty() && config.captureBackend == config::HydrocapCaptureBackend::Wgc) {
                // 强制 WGC 却用不了：说清楚是哪一条没满足。
                if (!isWgcAvailable()) {
                    return HydrocapStatus{HydrocapErrorCode::NotSupported,
                                        "已指定 Windows Graphics Capture，但当前系统不支持"
                                        "（需要 Windows 10 1903 及以上，且捕获功能未被策略关闭）。"
                                        "改用 --backend auto 或 --backend gdi"};
                }
                return HydrocapStatus{HydrocapErrorCode::NotSupported,
                                    "已指定 Windows Graphics Capture，但当前系统关不掉内置光标"
                                    "（需要 Windows 10 2004 及以上）。改用 --backend auto，"
                                    "或打开\"录制鼠标指针\""};
            }

            auto grabber = createWindowScreenGrabber(window);
            if (grabber == nullptr) {
                return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable, "创建窗口抓屏后端失败"};
            }
            return std::unique_ptr<port::IHydrocapVideoSource>(new HydrocapDesktopVideoSource(
                std::move(grabber), m_clock, std::move(options), {}, m_clickHooks.onStart,
                makeStopForwarder(m_clickHooks.onStop), HydrocapSourceClickWiring{m_clickHooks.hotspot}));
        }

        HydrocapGrabRegion region = resolveRegion(config);
        if (!region.valid()) {
            return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable, "无法确定采集区域"};
        }
        // 只裁宽高比、不改尺寸：让画面不变形，别的收益没有。见 cropRegionToTargetAspect()。
        cropRegionToTargetAspect(region, config);
        // 把目标尺寸告诉后端：支持抓取阶段缩放的（DDA 的 GPU 路径）先把画面缩到
        // 目标尺寸再读回，每帧搬的像素从整屏 21 MB 降到目标尺寸那么大。
        // 不支持的后端忽略这两个字段，此时采集尺寸仍等于区域尺寸，会话层看到
        // "配置尺寸 ≠ 源尺寸"就照常在编码前缩放——行为与以前完全一致。
        if (!config::scaleToNativeSize(config)) {
            region.targetWidth = config.format.width;
            region.targetHeight = config.format.height;
        }

        HydrocapDesktopSourceOptions options;
        options.region = region;
        options.maxQueueBytes = config.queueMemoryLimitBytes;
        if (config.format.frameRate.valid()) {
            options.frameRate = config.format.frameRate;
        }

        // ── 选抓屏后端 ────────────────────────────────────────────────────────
        // 三个后端并存，由配置显式控制（Auto / Wgc / Dxgi / Gdi）：
        //   * Auto：WGC 可用就用，其次 DXGI，都不行静默回落 GDI —— 绝大多数用户的选择；
        //   * Wgc ：强制 WGC，环境不支持时报错；
        //   * Dxgi：强制 DXGI，环境不支持时报错；
        //   * Gdi ：强制 GDI，兼容性优先。
        // "强制"档不回落：用户点明了要哪个后端，偷偷换成别的只会让"为什么还是这么卡"
        // 变成查不出原因的问题。
        //
        // 为什么 Auto 把 WGC 排在 DXGI 前面（与 OBS 的显示捕获相反）：
        //   * DXGI 的可用性在当前这种机器上**探测不出来**。它是"DuplicateOutput 成功、
        //     AcquireNextFrame 也成功，但纹理全黑"，而 `LastPresentTime` 同样非零，
        //     所有现成判据都识别不了；探测阶段又不能靠读像素判断（全黑桌面本身是合法
        //     画面，且读回一次要 8.8~9.6 ms，不值得在探测里付）。只能等录完才发现是
        //     一条全黑的片子。
        //   * DXGI 还有一条硬限制：同一块屏同时最多 4 个进程能复制。OBS、会议软件开着
        //     就抢不到。
        //   * 本实现在 DXGI 上一条相对优势都没用上（脏矩形、指针形状、同屏 GPU 拷贝都
        //     没走），而 WGC 拿的就是 DWM 合成好的画面，成本更低、覆盖面更广。
        // 反过来 DDA 在 WGC 不可用时仍有价值：Win10 1809 没有非 picker 的捕获入口。
        const auto backend = config.cursorEffects.empty() ? config.captureBackend : config::HydrocapCaptureBackend::Gdi;
        std::unique_ptr<HydrocapScreenGrabber> grabber;
        std::string prefix = "gdi";

        // WGC：系统支持 + 区域不跨屏 + （要求不画光标时）系统能关掉内置光标。
        const bool wgcWanted = backend == config::HydrocapCaptureBackend::Auto
            || backend == config::HydrocapCaptureBackend::Wgc;
        const bool wgcUsable = wgcWanted && isWgcAvailable()
            && isWgcRegionSupported(region)
            && (config.drawCursor || isWgcCursorExclusionSupported());
        if (wgcUsable) {
            HydrocapWgcTarget target;
            target.monitor = monitorForWgcRegion(region);
            grabber = createWgcScreenGrabber(target);
            if (grabber == nullptr) {
                return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable,
                                    "创建 Windows Graphics Capture 后端失败"};
            }
            prefix = "wgc";
            options.sourceId = prefix + ":"
                + (config.deviceId.empty() ? std::string{"primary"} : config.deviceId);
            if (config.captureCanvasPlacement) {
                std::int32_t width = 0, height = 0;
                options.region.resolvedOutputSize(width, height);
                if (!config.captureCanvasVisible || config.captureCanvasVisible(width, height)) {
                    options.region.captureCanvasPlacement = config.captureCanvasPlacement;
                }
            }
            // 区域比整块屏小：WGC 先抓整屏再裁，这里把目标尺寸一并交给它没有意义
            // （本后端不做抓取阶段缩放），由编码侧照常缩放。
            return std::unique_ptr<port::IHydrocapVideoSource>(new HydrocapDesktopVideoSource(
                std::move(grabber), m_clock, std::move(options), {}, m_clickHooks.onStart,
                makeStopForwarder(m_clickHooks.onStop),
                HydrocapSourceClickWiring{m_clickHooks.hotspot}));
        }
        if (backend == config::HydrocapCaptureBackend::Wgc) {
            // 强制 WGC 却用不了：说清楚是哪一条没满足，别让用户去猜。
            if (!isWgcAvailable()) {
                return HydrocapStatus{HydrocapErrorCode::NotSupported,
                                    "已指定 Windows Graphics Capture，但当前系统不支持"
                                    "（需要 Windows 10 1903 及以上，且捕获功能未被策略关闭）。"
                                    "改用 --backend auto 或 --backend dxgi"};
            }
            if (!isWgcRegionSupported(region)) {
                return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                                    "已指定 Windows Graphics Capture，但采集区域跨了多块显示器"
                                    "（WGC 只能整屏捕获后裁剪）。缩小区域，或改用 --backend dxgi"};
            }
            return HydrocapStatus{HydrocapErrorCode::NotSupported,
                                "已指定 Windows Graphics Capture，但当前系统关不掉内置光标"
                                "（需要 Windows 10 2004 及以上）。改用 --backend auto 或"
                                " --backend dxgi，或打开\"录制鼠标指针\""};
        }

        // 自动模式需要探测以决定是否回退。显式 DXGI 直接由实际采集源初始化，
        // 让调用方拿到设备、复制接口或首帧的真实错误。
        if (backend == config::HydrocapCaptureBackend::Dxgi
            || (backend == config::HydrocapCaptureBackend::Auto
                && isDxgiDuplicationAvailable(region))) {
            grabber = createDxgiScreenGrabber();
            prefix = "ddi";
        } else {
            // Auto 模式下 WGC 与 DXGI 都不可用：回落 GDI 是正常路径，不是错误。
            grabber = createGdiScreenGrabber();
        }
        options.sourceId = prefix + ":"
            + (config.deviceId.empty() ? std::string{"primary"} : config.deviceId);

        return std::unique_ptr<port::IHydrocapVideoSource>(new HydrocapDesktopVideoSource(
            std::move(grabber), m_clock, std::move(options), {}, m_clickHooks.onStart,
            makeStopForwarder(m_clickHooks.onStop), HydrocapSourceClickWiring{m_clickHooks.hotspot}));
    }

    HydrocapResult<std::unique_ptr<port::IHydrocapAudioSource>> createAudioSource(
        const config::HydrocapAudioTrackConfig& config) override
    {
        if (!config.enabled) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "音频轨道未启用"};
        }

        HydrocapWasapiSourceOptions options;
        options.deviceId = config.deviceId;
        options.loopback = config.loopback;
        options.loopbackProcessId = config.loopbackProcessId;
        options.loopbackProcessPath = config.loopbackProcessPath;
        const char* direction = config.loopback ? "loopback" : "capture";
        options.sourceId = config.deviceId.empty()
                               ? std::string{"wasapi:"} + direction + ":default"
                               : std::string{"wasapi:"} + direction + ":" + config.deviceId;
        if (options.loopbackProcessId) {
            options.sourceId = "wasapi:process:" + std::to_string(options.loopbackProcessId);
        }

        return std::unique_ptr<port::IHydrocapAudioSource>(
            new HydrocapWasapiAudioSource(std::move(options)));
    }

private:
    port::IHydrocapClock& m_clock;              /**< 采集源共用的单调时钟。 */
    HydrocapClickHighlightHooks m_clickHooks;   /**< 点击来源接线，转交给每个采集源。 */
};

} // namespace

std::unique_ptr<port::IHydrocapSourceFactory> createWin32SourceFactory(
    port::IHydrocapClock& clock, HydrocapClickHighlightHooks clickHooks)
{
    return std::make_unique<HydrocapWin32SourceFactory>(clock, std::move(clickHooks));
}

} // namespace hydrocap::capture
