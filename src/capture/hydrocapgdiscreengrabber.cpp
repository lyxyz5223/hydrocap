#include "capture/hydrocapgdiscreengrabber.h"

#include <windows.h>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <utility>

namespace hydrocap::capture {
namespace {

/**
 * @brief GDI 侧需要长期持有的资源，集中在一个结构里便于一次性释放。
 */
struct HydrocapGdiResources {
    HDC screenDc{nullptr};          /**< 桌面 DC。 */
    HDC memoryDc{nullptr};          /**< 兼容 DC。 */
    HBITMAP bitmap{nullptr};        /**< DIB 段。 */
    HGDIOBJ previousBitmap{nullptr};/**< 选入 DIB 前 memoryDc 里的原位图。 */
    void* bits{nullptr};            /**< DIB 像素首地址。 */
    std::int32_t width{0};          /**< 当前位图宽。 */
    std::int32_t height{0};         /**< 当前位图高。 */

    /**
     * @brief 释放全部资源，可重复调用。
     */
    void reset() noexcept
    {
        if (memoryDc != nullptr && previousBitmap != nullptr) {
            SelectObject(memoryDc, previousBitmap);
        }
        if (bitmap != nullptr) {
            DeleteObject(bitmap);
        }
        if (memoryDc != nullptr) {
            DeleteDC(memoryDc);
        }
        if (screenDc != nullptr) {
            ReleaseDC(nullptr, screenDc);
        }
        *this = HydrocapGdiResources{};
    }
};

/**
 * @brief GDI 抓屏实现。
 */
class HydrocapGdiScreenGrabber final : public HydrocapScreenGrabber {
public:
    HydrocapGdiScreenGrabber() { enablePerMonitorDpiAwareness(); }

    ~HydrocapGdiScreenGrabber() override { release(); }

    [[nodiscard]] std::string_view backendId() const noexcept override { return "gdi"; }

    [[nodiscard]] bool accelerated() const noexcept override { return false; }

    [[nodiscard]] bool drawsClickHighlight() const noexcept override { return true; }

    HydrocapStatus prepare(const HydrocapGrabRegion& region) override
    {
        if (!region.valid()) {
            return {HydrocapErrorCode::InvalidArgument, "抓屏区域宽高必须为正"};
        }
        // 尺寸没变就复用 DIB：prepare 在采集开始与窗口尺寸变化时才会被调用
        if (m_res.bits != nullptr && m_res.width == region.width && m_res.height == region.height) {
            return {};
        }
        release();

        m_res.screenDc = GetDC(nullptr);
        if (m_res.screenDc == nullptr) {
            return {HydrocapErrorCode::DeviceUnavailable, "取桌面 DC 失败"};
        }
        m_res.memoryDc = CreateCompatibleDC(m_res.screenDc);
        if (m_res.memoryDc == nullptr) {
            release();
            return {HydrocapErrorCode::DeviceUnavailable, "创建兼容 DC 失败"};
        }

        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = region.width;
        // 负高度表示自上而下的 DIB：像素顺序与帧内存一致，省掉一次整体翻转
        info.bmiHeader.biHeight = -region.height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        m_res.bitmap = CreateDIBSection(m_res.screenDc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (m_res.bitmap == nullptr || bits == nullptr) {
            release();
            return {HydrocapErrorCode::DeviceUnavailable, "创建 DIB 段失败（显存/内存不足？）"};
        }
        m_res.bits = bits;
        m_res.previousBitmap = SelectObject(m_res.memoryDc, m_res.bitmap);
        m_res.width = region.width;
        m_res.height = region.height;
        return {};
    }

    HydrocapStatus grab(const HydrocapGrabRegion& region, HydrocapGrabResult& result) override
    {
        result = HydrocapGrabResult{};
        if (!region.valid()) {
            return {HydrocapErrorCode::InvalidArgument, "抓屏区域宽高必须为正"};
        }
        if (m_res.bits == nullptr || m_res.width != region.width || m_res.height != region.height) {
            const auto prepared = prepare(region);
            if (failed(prepared)) {
                return prepared;
            }
        }

        // 不能用 CAPTUREBLT：它会让合成引擎在每次抓屏前隐藏鼠标光标、抓完再恢复，
        // 30 fps 下就是每秒把光标藏起来 30 次——用户看到的就是鼠标闪烁
        // （Raymond Chen《The Case of the Disappearing Cursor》）。FFmpeg 的 gdigrab 后来
        // 也专门加了 use_captureblt 开关来关掉它。
        //
        // 这里不需要它：目标平台（Windows 10 1809+ / Windows 11）DWM 强制开启，桌面 DC
        // 读到的本来就是合成后的结果，分层窗口已经在里面。实测一个 alpha=128 的分层窗口，
        // 带与不带 CAPTUREBLT 抓到的像素完全相同（244,117,248）。
        //
        // 光标由下面的 drawCursor() 自己画进画面，也不依赖这个标志——CAPTUREBLT 本来
        // 就会先把光标藏起来再抓，指望它抓光标是抓不到的。
        if (BitBlt(m_res.memoryDc, 0, 0, region.width, region.height, m_res.screenDc, region.x,
                   region.y, SRCCOPY)
            == FALSE) {
            return {HydrocapErrorCode::DeviceUnavailable,
                    "BitBlt 抓屏失败（会话已锁定或桌面不可访问）"};
        }
        if (region.drawCursor) {
            drawGdiCursor(m_res.memoryDc, region.x, region.y, region);
        }

        // GDI 写入的是同一块内存，读之前冲刷一次，保证看到完整像素
        GdiFlush();

        const std::size_t rowBytes = static_cast<std::size_t>(region.width) * 4U;
        const std::size_t totalBytes = rowBytes * static_cast<std::size_t>(region.height);
        // 整块都会被 memcpy 覆盖，用未初始化分配省掉一次 23MB 级清零
        auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(totalBytes);
        if (buffer == nullptr || buffer->data() == nullptr) {
            return {HydrocapErrorCode::Internal, "帧缓冲分配失败"};
        }
        std::memcpy(buffer->data(), m_res.bits, totalBytes);

        // 点击高亮画在拷贝之后：圆圈属于"录出来的画面"，不该被下一次 BitBlt 覆盖，
        // 也不该进 m_res.bits（那是屏幕内容的镜像，留下圈会让下一帧的源像素已经是脏的）。
        // 时刻取 steady_clock，与采集源推 pts 用的是同一条单调时间轴。
        if (region.hasClickHighlight() && region.clickHotspot != nullptr) {
            const std::int64_t nowMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count();
            (void)HydrocapClickHighlightRenderer::draw(
                region.clickHighlight, region.clickHotspot->snapshot(), nowMs, region,
                buffer->data(), static_cast<std::ptrdiff_t>(rowBytes), region.width,
                region.height);
            for (const HydrocapClickHighlightStyle& extra : region.extraClickHighlights) {
                if (extra.enabled) {
                    (void)HydrocapClickHighlightRenderer::draw(
                        extra, region.clickHotspot->snapshot(), nowMs, region,
                        buffer->data(), static_cast<std::ptrdiff_t>(rowBytes), region.width,
                        region.height);
                }
            }
        }

        result.buffer = std::move(buffer);
        result.stride = static_cast<std::ptrdiff_t>(rowBytes);
        return {};
    }

    void release() noexcept override { m_res.reset(); }

private:
    /**
     * @brief 把鼠标指针画进内存 DC。
     * @param[in] region 当前抓屏区域，用于把屏幕坐标换算成区域坐标。
     * @note 用 DrawIconEx(DI_NORMAL) 而不是手写 AND/XOR 蒙版：光标带阴影与半透明边缘时
     *       只有系统那套合成规则能画对，也是 gdigrab 的做法。
     */

    HydrocapGdiResources m_res; /**< GDI 资源。 */
};

/**
 * @brief 执行实际的 DPI 感知切换。
 * @return true 表示设置成功或此前已由别处设置过；false 表示系统不支持。
 * @note 只被 enablePerMonitorDpiAwareness() 的静态初始化调用一次，故内部不做并发保护。
 */
bool applyPerMonitorDpiAwareness() noexcept
{
    // Windows 10 1703+ 才有 PER_MONITOR_AWARE_V2；更老的系统退到系统级 DPI 感知。
    using SetContextFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);

    if (const HMODULE user32 = GetModuleHandleW(L"user32.dll"); user32 != nullptr) {
        const auto setContext = reinterpret_cast<SetContextFn>(
            reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDpiAwarenessContext")));
        if (setContext != nullptr
            && setContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE) {
            return true;
        }
        // 已经感知过时返回 ACCESS_DENIED，这不是失败
        if (GetLastError() == ERROR_ACCESS_DENIED) {
            return true;
        }
    }

    return SetProcessDPIAware() != FALSE;
}

} // namespace

void drawGdiCursor(HDC target, int originX, int originY, const HydrocapGrabRegion& region)
{
    CURSORINFO cursor{sizeof(CURSORINFO)};
    if (!GetCursorInfo(&cursor) || !(cursor.flags & CURSOR_SHOWING)) {
        return;
    }
    const int x = cursor.ptScreenPos.x - originX;
    const int y = cursor.ptScreenPos.y - originY;
    if (region.cursorEffects.empty()) {
        DrawIconEx(target, x, y, cursor.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
        return;
    }
    for (const auto& effect : region.cursorEffects) {
        const int centerX = x + effect.offsetX, centerY = y + effect.offsetY;
        if (effect.style == 1) {
            const int radius = std::max(2, static_cast<int>(std::lround(6 * effect.scale)));
            const auto brush = SelectObject(target, GetStockObject(WHITE_BRUSH));
            const auto pen = SelectObject(target, GetStockObject(BLACK_PEN));
            Ellipse(target, centerX - radius, centerY - radius, centerX + radius, centerY + radius);
            SelectObject(target, pen);
            SelectObject(target, brush);
            continue;
        }
        const auto handle = effect.style == 2 ? LoadCursorW(nullptr, MAKEINTRESOURCEW(32515)) : cursor.hCursor;
        ICONINFO info{};
        int width = GetSystemMetrics(SM_CXCURSOR), height = GetSystemMetrics(SM_CYCURSOR);
        if (GetIconInfo(handle, &info)) {
            BITMAP bitmap{};
            if (GetObjectW(info.hbmColor ? info.hbmColor : info.hbmMask, sizeof(bitmap), &bitmap)) {
                width = bitmap.bmWidth;
                height = info.hbmColor ? bitmap.bmHeight : bitmap.bmHeight / 2;
            }
            if (info.hbmColor) DeleteObject(info.hbmColor);
            if (info.hbmMask) DeleteObject(info.hbmMask);
        }
        DrawIconEx(target, centerX - static_cast<int>(std::lround(info.xHotspot * effect.scale)),
            centerY - static_cast<int>(std::lround(info.yHotspot * effect.scale)), handle,
            std::max(1, static_cast<int>(std::lround(width * effect.scale))),
            std::max(1, static_cast<int>(std::lround(height * effect.scale))), 0, nullptr, DI_NORMAL);
    }
}

std::unique_ptr<HydrocapScreenGrabber> createGdiScreenGrabber()
{
    return std::make_unique<HydrocapGdiScreenGrabber>();
}

bool enablePerMonitorDpiAwareness() noexcept
{
    // 进程级 DPI 感知只能设置一次，结果在进程生命周期内不变，因此"只尝试一次、之后复用结果"
    // 正好对应函数内 static 的一次性初始化：C++11 起该初始化由编译器保证线程安全，
    // 并发首次进入时只有一个线程执行 applyPerMonitorDpiAwareness()，其余线程等它结束后直接读结果；
    // 初始化完成之后每次调用只是一次普通读，不持锁。故这里不引入互斥量：本函数在采集源构造路径上，
    // 不该有全局锁。失败也不重试，与原先 s_attempted 先置位的语义一致。
    static const bool s_enabled = applyPerMonitorDpiAwareness();
    return s_enabled;
}

} // namespace hydrocap::capture
