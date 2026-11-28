#include "capture/wpsrecwindowgrabber.h"

#include "capture/wpsrecgdiscreengrabber.h"

#include <windows.h>

#include <chrono>
#include <cstring>
#include <utility>
#include <vector>

namespace wpsrec::capture {
namespace {

/**
 * @brief 窗口抓屏实现。
 */
class WpsRecWindowScreenGrabber final : public WpsRecScreenGrabber {
public:
    explicit WpsRecWindowScreenGrabber(HWND window) : m_window(window)
    {
        enablePerMonitorDpiAwareness();
    }

    ~WpsRecWindowScreenGrabber() override { release(); }

    [[nodiscard]] std::string_view backendId() const noexcept override { return "window"; }

    [[nodiscard]] bool accelerated() const noexcept override { return false; }

    [[nodiscard]] bool drawsClickHighlight() const noexcept override { return true; }

    WpsRecStatus prepare(const WpsRecGrabRegion& region) override
    {
        // 先验参数再验窗口：参数错是调用方的错，报成"设备没了"会把人引到换窗口上去。
        if (!region.valid()) {
            return {WpsRecErrorCode::InvalidArgument, "抓屏区域宽高必须为正"};
        }
        if (m_window == nullptr || IsWindow(m_window) == FALSE) {
            return {WpsRecErrorCode::DeviceUnavailable, "要录的窗口已经不在了"};
        }
        if (m_readyWidth == region.width && m_readyHeight == region.height && m_memoryDc != nullptr) {
            return {};
        }
        release();

        m_memoryDc = CreateCompatibleDC(nullptr);
        if (m_memoryDc == nullptr) {
            return {WpsRecErrorCode::DeviceUnavailable, "创建兼容 DC 失败"};
        }

        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = region.width;
        // 负高度：自上而下的 DIB，与帧内存顺序一致
        info.bmiHeader.biHeight = -region.height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        m_bitmap = CreateDIBSection(m_memoryDc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (m_bitmap == nullptr || bits == nullptr) {
            release();
            return {WpsRecErrorCode::DeviceUnavailable, "创建 DIB 段失败（显存/内存不足？）"};
        }
        m_bits = bits;
        m_previous = SelectObject(m_memoryDc, m_bitmap);
        m_readyWidth = region.width;
        m_readyHeight = region.height;

        // 上一帧缓存与目标尺寸可能不同：按新尺寸重新开一块，避免每帧分配。
        m_lastFrame.assign(static_cast<std::size_t>(region.width) * 4U
                               * static_cast<std::size_t>(region.height),
                           0);
        m_haveLastFrame = false;
        return {};
    }

    WpsRecStatus grab(const WpsRecGrabRegion& region, WpsRecGrabResult& result) override
    {
        result = WpsRecGrabResult{};
        // 与 prepare 同序：参数错误优先于"窗口没了"。
        if (!region.valid()) {
            return {WpsRecErrorCode::InvalidArgument, "抓屏区域宽高必须为正"};
        }
        if (m_window == nullptr || IsWindow(m_window) == FALSE) {
            return {WpsRecErrorCode::DeviceUnavailable, "要录的窗口已经不在了"};
        }
        if (m_memoryDc == nullptr || m_readyWidth != region.width || m_readyHeight != region.height) {
            const WpsRecStatus prepared = prepare(region);
            if (failed(prepared)) {
                return prepared;
            }
        }

        // 先把 DIB 刷一遍。这块内存是 CreateDIBSection 给的、值未定义，而 PrintWindow
        // （尤其是不带 PW_RENDERFULLCONTENT 的那条降级路径）只填它画到的部分，剩下的保持
        // 原样。不清的话，拷贝出来的"没被填过的角落"就是一片随机字节——落到编码器里是花屏，
        // 落到预览里是彩条。
        //
        // **矩形必须显式给，不能传 nullptr**：`FillRect(hdc, nullptr, brush)` 会把 nullptr
        // 当成 RECT* 解引用，本机实测直接 0xC0000005 崩溃（最小复现见
        // `tests/capture` 里的说明）。这一行曾经就是窗口录制一帧不出、进程直接没了的原因。
        RECT all{0, 0, region.width, region.height};
        FillRect(m_memoryDc, &all, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));

        const BOOL drew = PrintWindow(m_window, m_memoryDc, PW_RENDERFULLCONTENT);

        if (drew == FALSE) {
            // DWM 被关掉（经典主题、部分远程会话）时 PW_RENDERFULLCONTENT 会直接失败。
            // 此时退回 WM_PRINT：至少还能拿到窗口自己画的内容，虽然不含 DWM 合成效果。
            const BOOL printed = PrintWindow(m_window, m_memoryDc, 0);
            if (printed == FALSE) {
                return {WpsRecErrorCode::DeviceUnavailable, "窗口内容抓不出来（窗口可能已最小化或销毁）"};
            }
        }
        GdiFlush();

        const std::size_t rowBytes = static_cast<std::size_t>(region.width) * 4U;
        const std::size_t totalBytes = rowBytes * static_cast<std::size_t>(region.height);

        // 窗口最小化：PrintWindow 给的是残影或纯黑，留着它当画面比"冻住上一帧"更糟。
        // 这一帧改成返回上一帧的内容（第一帧就只好给黑），录出来是一段静止画面，
        // 而不是一片闪烁的黑。
        if (IsIconic(m_window) != FALSE) {
            if (m_haveLastFrame) {
                std::memcpy(m_bits, m_lastFrame.data(), totalBytes);
            }
        } else {
            std::memcpy(m_lastFrame.data(), m_bits, totalBytes);
            m_haveLastFrame = true;
        }

        // 光标与圆圈都画在 DIB 上，画在拷贝之前：两者都是"这一帧的装饰"，
        // 拷进帧缓冲之后同一块内存不会再被写。
        if (region.drawCursor) {
            drawCursor(region);
        }
        if (region.clickHighlight.enabled && region.clickHotspot != nullptr) {
            const std::int64_t nowMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count();
            (void)WpsRecClickHighlightRenderer::draw(
                region.clickHighlight, region.clickHotspot->snapshot(), nowMs, region,
                static_cast<std::uint8_t*>(m_bits), static_cast<std::ptrdiff_t>(rowBytes),
                region.width, region.height);
        }
        GdiFlush();

        auto buffer = media::WpsRecFrameBuffer::allocateUninitialized(totalBytes);
        if (buffer == nullptr || buffer->data() == nullptr) {
            return {WpsRecErrorCode::Internal, "帧缓冲分配失败"};
        }
        std::memcpy(buffer->data(), m_bits, totalBytes);

        result.buffer = std::move(buffer);
        result.stride = static_cast<std::ptrdiff_t>(rowBytes);
        return {};
    }

    void release() noexcept override
    {
        if (m_memoryDc != nullptr && m_previous != nullptr) {
            SelectObject(m_memoryDc, m_previous);
        }
        if (m_bitmap != nullptr) {
            DeleteObject(m_bitmap);
        }
        if (m_memoryDc != nullptr) {
            DeleteDC(m_memoryDc);
        }
        m_memoryDc = nullptr;
        m_bitmap = nullptr;
        m_previous = nullptr;
        m_bits = nullptr;
        m_readyWidth = 0;
        m_readyHeight = 0;
        m_lastFrame.clear();
        m_haveLastFrame = false;
    }

private:
    /**
     * @brief 把鼠标指针画进帧缓冲。
     * @param[in] region 当前抓屏区域。
     * @note 与 GDI 后端同一套规则：用 `DrawIconEx(DI_NORMAL)`，靠系统合成阴影与半透明边。
     *       GDI 后端能直接画在内存 DC 上，这里画在 DIB 上再和帧一起拷——顺序上先拷帧再叠圈，
     *       所以光标要画在 DIB 上（在 `grab()` 里 `PrintWindow` 之后、`memcpy` 之前）。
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
        DrawIconEx(m_memoryDc, x, y, cursor.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
    }

    HWND m_window{nullptr};    /**< 目标窗口，不拥有。 */
    HDC m_memoryDc{nullptr};   /**< 兼容 DC。 */
    HBITMAP m_bitmap{nullptr}; /**< DIB 段。 */
    HGDIOBJ m_previous{nullptr}; /**< 选入 DIB 前的原位图。 */
    void* m_bits{nullptr};     /**< DIB 像素首地址。 */
    std::int32_t m_readyWidth{0};  /**< 资源准备时的宽。 */
    std::int32_t m_readyHeight{0}; /**< 资源准备时的高。 */
    std::vector<std::uint8_t> m_lastFrame; /**< 上一帧，最小化时用它顶替。 */
    bool m_haveLastFrame{false}; /**< m_lastFrame 是否装着一帧真实内容。 */
};

} // namespace

std::unique_ptr<WpsRecScreenGrabber> createWindowScreenGrabber(void* windowHandle)
{
    if (windowHandle == nullptr) {
        return nullptr;
    }
    return std::make_unique<WpsRecWindowScreenGrabber>(static_cast<HWND>(windowHandle));
}

} // namespace wpsrec::capture
