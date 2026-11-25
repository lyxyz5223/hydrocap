#include "capture/wpsrecgdiscreengrabber.h"

#include <windows.h>

#include <cstddef>
#include <cstring>
#include <utility>

namespace wpsrec::capture {
namespace {

/**
 * @brief GDI 侧需要长期持有的资源，集中在一个结构里便于一次性释放。
 */
struct WpsRecGdiResources {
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
        *this = WpsRecGdiResources{};
    }
};

/**
 * @brief GDI 抓屏实现。
 */
class WpsRecGdiScreenGrabber final : public WpsRecScreenGrabber {
public:
    WpsRecGdiScreenGrabber() { enablePerMonitorDpiAwareness(); }

    ~WpsRecGdiScreenGrabber() override { release(); }

    [[nodiscard]] std::string_view backendId() const noexcept override { return "gdi"; }

    [[nodiscard]] bool accelerated() const noexcept override { return false; }

    WpsRecStatus prepare(const WpsRecGrabRegion& region) override
    {
        if (!region.valid()) {
            return {WpsRecErrorCode::InvalidArgument, "抓屏区域宽高必须为正"};
        }
        // 尺寸没变就复用 DIB：prepare 在采集开始与窗口尺寸变化时才会被调用
        if (m_res.bits != nullptr && m_res.width == region.width && m_res.height == region.height) {
            return {};
        }
        release();

        m_res.screenDc = GetDC(nullptr);
        if (m_res.screenDc == nullptr) {
            return {WpsRecErrorCode::DeviceUnavailable, "取桌面 DC 失败"};
        }
        m_res.memoryDc = CreateCompatibleDC(m_res.screenDc);
        if (m_res.memoryDc == nullptr) {
            release();
            return {WpsRecErrorCode::DeviceUnavailable, "创建兼容 DC 失败"};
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
            return {WpsRecErrorCode::DeviceUnavailable, "创建 DIB 段失败（显存/内存不足？）"};
        }
        m_res.bits = bits;
        m_res.previousBitmap = SelectObject(m_res.memoryDc, m_res.bitmap);
        m_res.width = region.width;
        m_res.height = region.height;
        return {};
    }

    WpsRecStatus grab(const WpsRecGrabRegion& region, WpsRecGrabResult& result) override
    {
        result = WpsRecGrabResult{};
        if (!region.valid()) {
            return {WpsRecErrorCode::InvalidArgument, "抓屏区域宽高必须为正"};
        }
        if (m_res.bits == nullptr || m_res.width != region.width || m_res.height != region.height) {
            const auto prepared = prepare(region);
            if (failed(prepared)) {
                return prepared;
            }
        }

        // CAPTUREBLT：把分层窗口（含带阴影的菜单、部分覆盖层）也合成进来。
        // 不加它，托盘图标、工具提示之类会抓成黑块；代价是每次拷贝要经过一次窗口合成。
        if (BitBlt(m_res.memoryDc, 0, 0, region.width, region.height, m_res.screenDc, region.x,
                   region.y, SRCCOPY | CAPTUREBLT)
            == FALSE) {
            return {WpsRecErrorCode::DeviceUnavailable,
                    "BitBlt 抓屏失败（会话已锁定或桌面不可访问）"};
        }
        if (region.drawCursor) {
            drawCursor(region);
        }

        // GDI 写入的是同一块内存，读之前冲刷一次，保证看到完整像素
        GdiFlush();

        const std::size_t rowBytes = static_cast<std::size_t>(region.width) * 4U;
        const std::size_t totalBytes = rowBytes * static_cast<std::size_t>(region.height);
        // 整块都会被 memcpy 覆盖，用未初始化分配省掉一次 23MB 级清零
        auto buffer = media::WpsRecFrameBuffer::allocateUninitialized(totalBytes);
        if (buffer == nullptr || buffer->data() == nullptr) {
            return {WpsRecErrorCode::Internal, "帧缓冲分配失败"};
        }
        std::memcpy(buffer->data(), m_res.bits, totalBytes);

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
    void drawCursor(const WpsRecGrabRegion& region) const
    {
        CURSORINFO cursor{};
        cursor.cbSize = sizeof(cursor);
        if (GetCursorInfo(&cursor) == FALSE || (cursor.flags & CURSOR_SHOWING) == 0) {
            return;
        }
        const int x = static_cast<int>(cursor.ptScreenPos.x) - region.x;
        const int y = static_cast<int>(cursor.ptScreenPos.y) - region.y;
        DrawIconEx(m_res.memoryDc, x, y, cursor.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
    }

    WpsRecGdiResources m_res; /**< GDI 资源。 */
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

std::unique_ptr<WpsRecScreenGrabber> createGdiScreenGrabber()
{
    return std::make_unique<WpsRecGdiScreenGrabber>();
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

} // namespace wpsrec::capture
