#include "capture/hydrocapwindowgrabber.h"

#include "capture/hydrocapgdiscreengrabber.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>

namespace hydrocap::capture {
namespace {

/**
 * @brief 一块自管的 32 位 DIB（兼容 DC + 位图 + 像素指针）。
 *
 * 窗口录制现在要三块尺寸不同的画布：固定输出、当前客户区、以及尺寸没变时的直接输出。
 * 手动 SelectObject/DeleteObject 很容易漏，收进一个小结构里。
 */
struct ManagedDib {
    HDC dc{nullptr};
    HBITMAP bitmap{nullptr};
    HGDIOBJ previous{nullptr};
    void* bits{nullptr};
    int width{0};
    int height{0};

    ManagedDib() = default;
    ManagedDib(const ManagedDib&) = delete;
    ManagedDib& operator=(const ManagedDib&) = delete;
    ~ManagedDib() { release(); }

    void release() noexcept
    {
        if (dc != nullptr && previous != nullptr) {
            SelectObject(dc, previous);
        }
        if (bitmap != nullptr) {
            DeleteObject(bitmap);
        }
        if (dc != nullptr) {
            DeleteDC(dc);
        }
        dc = nullptr;
        bitmap = nullptr;
        previous = nullptr;
        bits = nullptr;
        width = 0;
        height = 0;
    }

    bool ensure(int wantedWidth, int wantedHeight)
    {
        if (wantedWidth <= 0 || wantedHeight <= 0) {
            return false;
        }
        if (dc != nullptr && width == wantedWidth && height == wantedHeight) {
            return true;
        }
        release();

        HDC newDc = CreateCompatibleDC(nullptr);
        if (newDc == nullptr) {
            return false;
        }
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = wantedWidth;
        // 负高度：自上而下的 DIB，与帧内存顺序一致
        info.bmiHeader.biHeight = -wantedHeight;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;

        void* newBits = nullptr;
        HBITMAP newBitmap =
            CreateDIBSection(newDc, &info, DIB_RGB_COLORS, &newBits, nullptr, 0);
        if (newBitmap == nullptr || newBits == nullptr) {
            if (newBitmap != nullptr) {
                DeleteObject(newBitmap);
            }
            DeleteDC(newDc);
            return false;
        }
        HGDIOBJ newPrevious = SelectObject(newDc, newBitmap);
        if (newPrevious == nullptr || newPrevious == HGDI_ERROR) {
            DeleteObject(newBitmap);
            DeleteDC(newDc);
            return false;
        }

        dc = newDc;
        bitmap = newBitmap;
        previous = newPrevious;
        bits = newBits;
        width = wantedWidth;
        height = wantedHeight;
        return true;
    }

    void clearBlack() noexcept
    {
        if (dc == nullptr) {
            return;
        }
        RECT all{0, 0, width, height};
        FillRect(dc, &all, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
    }
};

/**
 * @brief 窗口抓屏实现。
 *
 * 录的是**客户区**，不是整窗：整窗会把标题栏、左边白边、上面主题色边一起录进去。
 * 每帧重新取客户区矩形；客户区尺寸变了就把当前内容等比缩到固定输出画布里（必要时
 * 上下/左右留黑边），所以视频帧尺寸不变，但画面会跟着窗口大小走。
 */
class HydrocapWindowScreenGrabber final : public HydrocapScreenGrabber {
public:
    explicit HydrocapWindowScreenGrabber(HWND window) : m_window(window)
    {
        enablePerMonitorDpiAwareness();
    }

    ~HydrocapWindowScreenGrabber() override { release(); }

    [[nodiscard]] std::string_view backendId() const noexcept override { return "window"; }

    [[nodiscard]] bool accelerated() const noexcept override { return false; }

    [[nodiscard]] bool drawsClickHighlight() const noexcept override { return true; }

    HydrocapStatus prepare(const HydrocapGrabRegion& region) override
    {
        // 先验参数再验窗口：参数错是调用方的错，报成"设备没了"会把人引到换窗口上去。
        if (!region.valid()) {
            return {HydrocapErrorCode::InvalidArgument, "抓屏区域宽高必须为正"};
        }
        if (m_window == nullptr || IsWindow(m_window) == FALSE) {
            return {HydrocapErrorCode::DeviceUnavailable, "要录的窗口已经不在了"};
        }
        if (m_output.dc != nullptr && m_output.width == region.width
            && m_output.height == region.height) {
            return {};
        }
        m_output.release();
        m_client.release();
        if (!m_output.ensure(region.width, region.height)) {
            return {HydrocapErrorCode::DeviceUnavailable, "创建 DIB 段失败（显存/内存不足？）"};
        }
        m_output.clearBlack();

        // 上一帧缓存与目标尺寸可能不同：按新尺寸重新开一块，避免每帧分配。
        m_lastFrame.assign(static_cast<std::size_t>(region.width) * 4U
                               * static_cast<std::size_t>(region.height),
                           0);
        m_haveLastFrame = false;
        return {};
    }

    HydrocapStatus grab(const HydrocapGrabRegion& region, HydrocapGrabResult& result) override
    {
        result = HydrocapGrabResult{};
        // 与 prepare 同序：参数错误优先于"窗口没了"。
        if (!region.valid()) {
            return {HydrocapErrorCode::InvalidArgument, "抓屏区域宽高必须为正"};
        }
        if (m_window == nullptr || IsWindow(m_window) == FALSE) {
            return {HydrocapErrorCode::DeviceUnavailable, "要录的窗口已经不在了"};
        }
        if (m_output.dc == nullptr || m_output.width != region.width
            || m_output.height != region.height) {
            const HydrocapStatus prepared = prepare(region);
            if (failed(prepared)) {
                return prepared;
            }
        }

        const std::size_t outputRowBytes = static_cast<std::size_t>(m_output.width) * 4U;
        const std::size_t outputBytes = outputRowBytes * static_cast<std::size_t>(m_output.height);

        // 窗口最小化：PrintWindow 给的是残影或纯黑，留着它当画面比"冻住上一帧"更糟。
        if (IsIconic(m_window) != FALSE) {
            if (m_haveLastFrame) {
                std::memcpy(m_output.bits, m_lastFrame.data(), outputBytes);
            } else {
                m_output.clearBlack();
            }
            return finishFrame(outputBytes, result);
        }

        RECT client{};
        POINT clientOrigin{0, 0};
        if (!queryClient(client, clientOrigin)) {
            return {HydrocapErrorCode::DeviceUnavailable, "取不到窗口客户区尺寸"};
        }
        const int clientWidth = static_cast<int>(client.right - client.left);
        const int clientHeight = static_cast<int>(client.bottom - client.top);
        if (clientWidth <= 0 || clientHeight <= 0) {
            return {HydrocapErrorCode::DeviceUnavailable, "窗口客户区尺寸无效"};
        }

        // 客户区尺寸与固定输出一致时直接画进输出；变了就先画进当前客户区画布，再等比缩放。
        const bool resized = clientWidth != m_output.width || clientHeight != m_output.height;
        ManagedDib& target = resized ? m_client : m_output;
        if (!target.ensure(clientWidth, clientHeight)) {
            return {HydrocapErrorCode::DeviceUnavailable, "创建当前客户区 DIB 失败"};
        }
        target.clearBlack();

        if (!printClientArea(target.dc)) {
            return {HydrocapErrorCode::DeviceUnavailable,
                    "窗口内容抓不出来（窗口可能已最小化或销毁）"};
        }

        drawOverlays(target, clientOrigin, region);

        if (resized) {
            // 固定输出尺寸不能变（编码器 open() 时已定死），把新客户区等比缩进去，留黑边。
            m_output.clearBlack();
            stretchClientIntoOutput(target);
        }
        GdiFlush();

        std::memcpy(m_lastFrame.data(), m_output.bits, outputBytes);
        m_haveLastFrame = true;
        return finishFrame(outputBytes, result);
    }

    void release() noexcept override
    {
        m_output.release();
        m_client.release();
        m_lastFrame.clear();
        m_haveLastFrame = false;
    }

private:
    /** @brief 取窗口客户区矩形与客户区左上角的屏幕坐标。 */
    [[nodiscard]] bool queryClient(RECT& client, POINT& origin) const noexcept
    {
        if (GetClientRect(m_window, &client) == FALSE) {
            return false;
        }
        origin = POINT{0, 0};
        if (ClientToScreen(m_window, &origin) == FALSE) {
            return false;
        }
        return client.right > client.left && client.bottom > client.top;
    }

    /** @brief 只把客户区画进 dc（dc 必须正好是客户区尺寸）。 */
    [[nodiscard]] bool printClientArea(HDC dc) const noexcept
    {
        if (PrintWindow(m_window, dc, PW_CLIENTONLY | PW_RENDERFULLCONTENT) != FALSE) {
            return true;
        }
        // DWM 被关掉（经典主题、部分远程会话）时 PW_RENDERFULLCONTENT 会失败；
        // 退回 PW_CLIENTONLY 至少还能拿到窗口自己画的内容。
        return PrintWindow(m_window, dc, PW_CLIENTONLY) != FALSE;
    }

    /** @brief 在客户区画布上叠光标与点击光圈。 */
    void drawOverlays(const ManagedDib& target, const POINT& clientOrigin,
                      const HydrocapGrabRegion& region) const
    {
        if (region.drawCursor) {
            drawCursor(target.dc, clientOrigin);
        }
        if (region.hasClickHighlight() && region.clickHotspot != nullptr) {
            const std::int64_t nowMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count();
            // 热点坐标是虚拟桌面的；渲染器会减去 region.x/y，所以这里换成当前客户区原点，
            // 宽高换成当前客户区尺寸（缩放前画在客户区画布上，随内容一起缩放）。
            HydrocapGrabRegion mapped = region;
            mapped.x = clientOrigin.x;
            mapped.y = clientOrigin.y;
            mapped.width = target.width;
            mapped.height = target.height;
            (void)HydrocapClickHighlightRenderer::draw(
                region.clickHighlight, region.clickHotspot->snapshot(), nowMs, mapped,
                static_cast<std::uint8_t*>(target.bits), target.width * 4, target.width,
                target.height);
            for (const HydrocapClickHighlightStyle& extra : region.extraClickHighlights) {
                if (extra.enabled) {
                    (void)HydrocapClickHighlightRenderer::draw(
                        extra, region.clickHotspot->snapshot(), nowMs, mapped,
                        static_cast<std::uint8_t*>(target.bits), target.width * 4, target.width,
                        target.height);
                }
            }
        }
    }

    /** @brief 把当前客户区等比缩到固定输出画布中央，四周黑边。 */
    void stretchClientIntoOutput(const ManagedDib& client) const
    {
        const double scale = std::min(static_cast<double>(m_output.width) / client.width,
                                      static_cast<double>(m_output.height) / client.height);
        const int targetWidth = std::max(1, static_cast<int>(std::lround(client.width * scale)));
        const int targetHeight =
            std::max(1, static_cast<int>(std::lround(client.height * scale)));
        const int targetX = (m_output.width - targetWidth) / 2;
        const int targetY = (m_output.height - targetHeight) / 2;

        SetStretchBltMode(m_output.dc, HALFTONE);
        SetBrushOrgEx(m_output.dc, 0, 0, nullptr);
        StretchBlt(m_output.dc, targetX, targetY, targetWidth, targetHeight, client.dc, 0, 0,
                   client.width, client.height, SRCCOPY);
    }

    /** @brief 把鼠标指针画进客户区画布。 */
    void drawCursor(HDC dc, const POINT& clientOrigin) const
    {
        CURSORINFO cursor{};
        cursor.cbSize = sizeof(cursor);
        if (GetCursorInfo(&cursor) == FALSE || (cursor.flags & CURSOR_SHOWING) == 0) {
            return;
        }
        const int x = static_cast<int>(cursor.ptScreenPos.x) - clientOrigin.x;
        const int y = static_cast<int>(cursor.ptScreenPos.y) - clientOrigin.y;
        DrawIconEx(dc, x, y, cursor.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
    }

    /** @brief 把固定输出拷进 result，返回成功。 */
    [[nodiscard]] HydrocapStatus finishFrame(std::size_t outputBytes,
                                           HydrocapGrabResult& result) const
    {
        auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(outputBytes);
        if (buffer == nullptr || buffer->data() == nullptr) {
            return {HydrocapErrorCode::Internal, "帧缓冲分配失败"};
        }
        std::memcpy(buffer->data(), m_output.bits, outputBytes);
        result.buffer = std::move(buffer);
        result.stride = static_cast<std::ptrdiff_t>(m_output.width) * 4;
        return {};
    }

    HWND m_window{nullptr};       /**< 目标窗口，不拥有。 */
    ManagedDib m_output;          /**< 固定输出画布（初始客户区尺寸，编码器按它打开）。 */
    ManagedDib m_client;          /**< 当前客户区画布；只在窗口尺寸变了时使用。 */
    std::vector<std::uint8_t> m_lastFrame; /**< 上一帧输出，最小化时用它顶替。 */
    bool m_haveLastFrame{false};  /**< m_lastFrame 是否装着一帧真实内容。 */
};

} // namespace

std::unique_ptr<HydrocapScreenGrabber> createWindowScreenGrabber(void* windowHandle)
{
    if (windowHandle == nullptr) {
        return nullptr;
    }
    return std::make_unique<HydrocapWindowScreenGrabber>(static_cast<HWND>(windowHandle));
}

} // namespace hydrocap::capture
