/**
 * @file hydrocapwgcgrabber.cpp
 * @brief Windows Graphics Capture 抓屏实现。
 */

#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif

// windows.h 与 C++/WinRT 的顺序必须固定：base.h 要在 windows.h **之前**引入，
// 否则 windows.h 里的 `min/max`、`std::byte` 一类宏与名字会把 base.h 里同名的
// 声明吃掉，报出来的是莫名其妙的语法错。
#include <winrt/base.h>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include <windows.h>

#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <Windows.Graphics.Capture.Interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include "capture/hydrocapwgcgrabber.h"
#include "logging/hydrocaplog.h"

#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace hydrocap::capture {
namespace {

using Microsoft::WRL::ComPtr;
namespace captureapi = winrt::Windows::Graphics::Capture;
namespace directx = winrt::Windows::Graphics::DirectX;
namespace directx11 = winrt::Windows::Graphics::DirectX::Direct3D11;

/**
 * @brief 帧池里的缓冲数。
 * @note 1 个不够：`TryGetNextFrame` 拿到的帧在被 Close 之前一直占着缓冲，只有 1 个时
 *       系统会等它释放才产出下一帧，交帧节奏被压成"我们取一次它给一次"。3 个留出
 *       两帧余量，静止桌面或瞬时卡顿时不丢帧。
 */
constexpr int32_t g_bufferCount = 3;
/**
 * @brief 等首批帧的窗口，与 DDA 后端对齐。
 * @note WGC 刚 StartCapture 之后不会立刻有帧：第一帧要等合成器下一次提交。
 */
constexpr int g_firstFrameWaitMs = 500;
/** @brief 等首帧时的轮询间隔。 */
constexpr int g_firstFramePollMs = 5;

/**
 * @brief 把 C++/WinRT 异常翻译成项目状态。
 * @param[in] error 捕获到的异常。
 * @param[in] what  出错的动作，拼进消息里。
 * @return 带原始 HRESULT 的失败状态。
 */
HydrocapStatus fromWinrtError(const winrt::hresult_error& error, const char* what)
{
    const std::string detail = winrt::to_string(error.message());
    return {HydrocapErrorCode::DeviceUnavailable,
            std::string{what} + " 失败（0x"
                + std::to_string(static_cast<unsigned long>(error.code().value)) + "）：" + detail};
}

/**
 * @brief 确保当前线程初始化了 WinRT 套间。
 * @note 采集线程是我们自己建的，正常情况下没有套间，这里建 MTA。主线程若已被初始化
 *       成 STA（Qt 在某些平台上会），再要 MTA 会拿到 `RPC_E_CHANGED_MODE`——那不是
 *       错误，现有的 STA 照样能调 WinRT，所以只有这一种失败被吞掉，别的照常抛。
 */
void ensureApartment()
{
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (const winrt::hresult_error& error) {
        if (error.code() != winrt::hresult(RPC_E_CHANGED_MODE)) {
            throw;
        }
    }
}

/**
 * @brief 找出完整包含指定矩形的显示器。
 * @param[in]  region 要录的区域（虚拟桌面坐标）。
 * @param[out] rect   该显示器的矩形。
 * @return 显示器句柄；区域没有被任何一块显示器完整包含时返回 nullptr。
 */
HMONITOR monitorCoveringRegion(const HydrocapGrabRegion& region, RECT& rect) noexcept
{
    rect = RECT{};
    const POINT center{region.x + region.width / 2, region.y + region.height / 2};
    const HMONITOR monitor = MonitorFromPoint(center, MONITOR_DEFAULTTONULL);
    if (monitor == nullptr) {
        return nullptr;
    }
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info) == FALSE) {
        return nullptr;
    }
    // 中心点在但区域捅出了边界：跨屏录制。WGC 只能整屏捕获后裁剪，这样的形状给不出来。
    if (region.x < info.rcMonitor.left || region.y < info.rcMonitor.top
        || region.x + region.width > info.rcMonitor.right
        || region.y + region.height > info.rcMonitor.bottom) {
        return nullptr;
    }
    rect = info.rcMonitor;
    return monitor;
}

/**
 * @brief 用 interop 工厂按窗口/显示器造一个捕获项。
 * @param[in] target 捕获目标。
 * @return 捕获项；不支持时返回空。
 * @note 非 picker 路径（`CreateForWindow` / `CreateForMonitor`）是 Win10 1903 才有的。
 *       1809 上这两个方法不存在，`get_activation_factory` 之后调用会返回失败，
 *       本后端随之不可用。
 */
captureapi::GraphicsCaptureItem createItem(const HydrocapWgcTarget& target)
{
    const auto interop = winrt::get_activation_factory<captureapi::GraphicsCaptureItem,
                                                       IGraphicsCaptureItemInterop>();
    if (interop == nullptr) {
        return nullptr;
    }
    captureapi::GraphicsCaptureItem item{nullptr};
    HRESULT hr = E_FAIL;
    if (target.window != nullptr) {
        hr = interop->CreateForWindow(static_cast<HWND>(target.window),
                                      winrt::guid_of<captureapi::GraphicsCaptureItem>(),
                                      winrt::put_abi(item));
    } else if (target.monitor != nullptr) {
        hr = interop->CreateForMonitor(static_cast<HMONITOR>(target.monitor),
                                       winrt::guid_of<captureapi::GraphicsCaptureItem>(),
                                       winrt::put_abi(item));
    }
    if (FAILED(hr) || item == nullptr) {
        return nullptr;
    }
    return item;
}

/**
 * @brief WGC 抓屏后端实现。
 */
class HydrocapWgcScreenGrabber final : public HydrocapScreenGrabber {
public:
    explicit HydrocapWgcScreenGrabber(HydrocapWgcTarget target)
        : m_target(target)
    {
    }

    ~HydrocapWgcScreenGrabber() override { release(); }

    [[nodiscard]] std::string_view backendId() const noexcept override { return "wgc"; }

    /**
     * @brief WGC 拿的是 DWM 合成后的纹理，比 GDI 的 BitBlt 省。
     * @return 恒为 true。
     */
    [[nodiscard]] bool accelerated() const noexcept override { return true; }

    /**
     * @brief 点击高亮由本后端自己画进帧里。
     * @return 恒为 true。
     * @note 必须如实返回：采集源靠这个决定要不要给区域挂热点表。漏掉的话用户勾了
     *       "点击光圈"却一个圈都看不到——实测就是这么失效的。
     */
    [[nodiscard]] bool drawsClickHighlight() const noexcept override { return true; }

    /**
     * @brief 是否能把帧直接交付成指定像素格式。
     * @param[in] format 期望的输出格式。
     * @return 只有 `Nv12` 为 true，其余 false。
     * @note 为什么只答应 NV12：本后端已经握着 D3D11 设备，`ID3D11VideoProcessor` 能在
     *       **GPU 里**一步完成"裁剪 + 缩放 + BGRA→NV12"。这一步在 CPU 上要 11~13 ms
     *       （sws 单线程，实测 3072x1728 → 1920x1080），在 GPU 上只要 0.5 ms 的 CPU
     *       时间，而且读回的数据量从 21 MB 降到 3 MB。这是本后端相对 GDI/DDA 的
     *       主要优势，也是"录 60fps 时 CPU 占用能压到 OBS 那个量级"的关键。
     * @note 光圈开着时不答应：圆圈是按 BGRA 逐像素混合画的（见 `paintOverlays`），
     *       NV12 上一像素只有亮度与一对共用色度，画不出干净的圆边。这时老老实实
     *       退回 BGRA，由编码侧去转。
     */
    [[nodiscard]] bool supportsPixelFormat(media::HydrocapPixelFormat format) const noexcept override
    {
        return format == media::HydrocapPixelFormat::Nv12;
    }

    HydrocapStatus prepare(const HydrocapGrabRegion& region) override
    {
        if (!region.valid()) {
            return {HydrocapErrorCode::InvalidArgument, "抓屏区域宽高必须为正"};
        }
        // 区域没变且会话还在：只更新覆盖层设置，别重开会话（重开会丢几帧）。
        if (m_session != nullptr && sameRegion(region)) {
            m_region.drawCursor = region.drawCursor;
            m_region.clickHighlight = region.clickHighlight;
            m_region.clickHotspot = region.clickHotspot;
            applyCursorSetting();
            return {};
        }

        release();
        m_region = region;
        auto status = startSession();
        if (!status.ok() && m_previewDevice) {
            m_previewDevice.Reset();
            release();
            m_region = region;
            status = startSession();
        }
        if (status.ok() && nv12Output() && !m_previewDevice) {
            m_canvasRects = canvasRects();
        }
        return status;
    }

    bool setPreviewDevice(ID3D11Device* device) override
    {
        m_previewDevice = device;
        return true;
    }

    HydrocapStatus grab(const HydrocapGrabRegion& region, HydrocapGrabResult& result) override
    {
        result = HydrocapGrabResult{};
        if (m_session == nullptr || m_pool == nullptr) {
            return {HydrocapErrorCode::FailedPrecondition, "WGC 后端未 prepare"};
        }
        if (!sameRegion(region)) {
            // 区域变了：重建整套会话。正常流程里 start 之后不该改区域，
            // 这里只是不让调用方拿到错位的画面。
            const HydrocapStatus status = prepare(region);
            if (!status.ok()) {
                return status;
            }
        }
        m_region.drawCursor = region.drawCursor;
        m_region.clickHighlight = region.clickHighlight;
        m_region.clickHotspot = region.clickHotspot;

        // 窗口没了就没有帧可等，直接报错（与旧窗口后端同语义）。
        if (m_target.window != nullptr && IsWindow(static_cast<HWND>(m_target.window)) == FALSE) {
            return {HydrocapErrorCode::DeviceUnavailable, "要录的窗口已经不在了（可能已被关闭）"};
        }

        if (m_canvasRects && !m_canvasRects->visible()) {
            if (m_lastCompleted == nullptr) {
                const auto status = makeEmptyFrame(result, true);
                if (!status.ok()) {
                    return status;
                }
                m_lastCompleted = result.buffer;
                m_lastFramePlaced = true;
            }
            return copyLastFrame(result);
        }

        drainFrames();

        if (m_pending == nullptr) {
            if (m_lastPreview) {
                result.previewView = m_lastPreview;
                return {};
            }
            // 没有新帧。已经出过帧就复用上一张——静止桌面本来就不产生新帧，
            // 每秒几十次重新读回同一张图纯属浪费。
            if (m_lastCompleted != nullptr && !highlightActive()) {
                return copyLastFrame(result);
            }
            if (m_hasFrame && m_lastRaw != nullptr) {
                // 有点击光圈在动画：用上一次的干净画面重画，否则圈会冻在屏幕上。
                return renderFromRaw(result);
            }
            if (!waitForFirstFrame()) {
                if (m_lastCompleted != nullptr) {
                    return copyLastFrame(result);
                }
                return makeEmptyFrame(result);
            }
        } else if (contentSizeChanged()) {
            const HydrocapStatus status = recreatePool();
            if (!status.ok()) {
                return status;
            }
            drainFrames();
            if (m_pending == nullptr) {
                return m_lastCompleted != nullptr ? copyLastFrame(result) : makeEmptyFrame(result);
            }
        }

        return extractFrame(result);
    }

    void release() noexcept override
    {
        m_canvasRects.reset();
        m_lastFramePlaced = false;
        m_loggedCanvasPlacement = false;
        m_lastPreview.reset();
        m_previewPool = {};
        m_previewTexturesFailed = false;
        m_lastCompleted.reset();
        m_lastRaw.reset();
        m_poolBuffers.clear();
        if (m_pending != nullptr) {
            m_pending.Close();
            m_pending = nullptr;
        }
        m_session = nullptr;
        m_pool = nullptr;
        m_item = nullptr;
        m_direct3dDevice = nullptr;
        m_staging.Reset();
        m_regionTexture.Reset();
        // GPU 转换链路的资源必须一起清：枚举器与处理器绑在设备上，设备换了旧的就无效，
        // 留着会在下一次 prepare 后被当成"已经建好"而跳过重建。
        m_videoInputView.Reset();
        m_videoOutputView.Reset();
        m_videoProcessor.Reset();
        m_videoEnumerator.Reset();
        m_nv12Texture.Reset();
        m_nv12Staging.Reset();
        m_bgraOutputView.Reset();
        m_bgraTexture.Reset();
        m_bgraStaging.Reset();
        m_videoDevice.Reset();
        m_videoContext.Reset();
        m_videoOutWidth = 0;
        m_videoOutHeight = 0;
        m_context.Reset();
        m_device.Reset();
        m_region = HydrocapGrabRegion{};
        m_itemOriginX = 0;
        m_itemOriginY = 0;
        m_itemWidth = 0;
        m_itemHeight = 0;
        m_hasFrame = false;
    }

private:
    /** @brief 判断传入区域是否与当前会话的区域完全一致（含位置与输出格式）。 */
    [[nodiscard]] bool sameRegion(const HydrocapGrabRegion& region) const noexcept
    {
        return m_region.x == region.x && m_region.y == region.y
            && m_region.width == region.width && m_region.height == region.height
            && m_region.targetWidth == region.targetWidth
            && m_region.targetHeight == region.targetHeight
            && m_region.targetPixelFormat == region.targetPixelFormat
            && m_region.captureCanvasPlacement == region.captureCanvasPlacement;
    }

    /** @brief 本帧要交付的宽（未指定目标尺寸时等于区域宽）。 */
    [[nodiscard]] std::int32_t outputWidth() const noexcept
    {
        std::int32_t width = 0;
        std::int32_t height = 0;
        m_region.resolvedOutputSize(width, height);
        return width;
    }

    /** @brief 本帧要交付的高。 */
    [[nodiscard]] std::int32_t outputHeight() const noexcept
    {
        std::int32_t width = 0;
        std::int32_t height = 0;
        m_region.resolvedOutputSize(width, height);
        return height;
    }

    /** @brief 本帧是否走 GPU 直出 NV12。 */
    [[nodiscard]] bool nv12Output() const noexcept
    {
        return m_region.targetPixelFormat == media::HydrocapPixelFormat::Nv12;
    }

    /**
     * @brief 本帧是否走"GPU 只缩放、仍交 BGRA"。
     *
     * @note 两种情况走这条路：① 要画点击光圈（圆圈按 BGRA 逐像素混合，NV12 上画不干净）；
     *       ② 本机没有可用的 GPU 颜色转换，交不了 NV12。
     *       共同点是"输出尺寸与区域尺寸不同"——不在抓取阶段缩，差距就得由会话层的
     *       `sws_scale` 单线程补上（实测 11~13 ms/帧，正好吃掉 60 fps 的预算）。
     */
    [[nodiscard]] bool scaledBgraOutput() const noexcept
    {
        if (nv12Output()) {
            return false;
        }
        return outputWidth() != m_region.width || outputHeight() != m_region.height;
    }

    /**
     * @brief 按输出格式填好结果里的格式与行跨度。
     * @param[out] result 抓屏结果（只改元数据，不动 buffer）。
     * @note 三个填结果的函数（正常帧 / 复用上一帧 / 黑帧）都要调它，否则
     *       `result.pixelFormat` 会停在默认的 BGRA，采集源照着它装配平面就会读错。
     */
    void applyOutputMeta(HydrocapGrabResult& result) const noexcept
    {
        if (nv12Output()) {
            result.pixelFormat = media::HydrocapPixelFormat::Nv12;
            result.stride = static_cast<std::ptrdiff_t>(outputWidth());
            result.stride2 = static_cast<std::ptrdiff_t>(outputWidth());
        } else {
            // 缩放过的 BGRA 已经按目标尺寸交付，行跨度也得跟着变——还按区域宽度算会让
            // 下游每一行都错位（画面斜着一道道）。
            const std::int32_t width = scaledBgraOutput() ? outputWidth() : m_region.width;
            result.pixelFormat = media::HydrocapPixelFormat::Bgra;
            result.stride = static_cast<std::ptrdiff_t>(width) * 4;
            result.stride2 = 0;
        }
    }

    /**
     * @brief 建设备、造捕获项、开帧池与会话。
     * @return 成功返回空状态。
     */
    HydrocapStatus startSession()
    {
        try {
            ensureApartment();
        } catch (const winrt::hresult_error& error) {
            return fromWinrtError(error, "初始化 WinRT 套间");
        }

        const HydrocapStatus deviceStatus = createDevice();
        if (!deviceStatus.ok()) {
            return deviceStatus;
        }

        // 目标的桌面坐标。捕获项自己的原点与区域原点不一定重合：显示器模式是显示器
        // 左上角，窗口模式是窗口矩形左上角（而区域是客户区）。取像素时用这个原点换算，
        // 否则录窗口会把画面整体偏移一个标题栏的高度。
        if (m_target.window != nullptr) {
            const HWND window = static_cast<HWND>(m_target.window);
            if (IsWindow(window) == FALSE) {
                return {HydrocapErrorCode::DeviceUnavailable, "要录的窗口已经不在了（可能已被关闭）"};
            }
            RECT windowRect{};
            if (GetWindowRect(window, &windowRect) == FALSE) {
                return {HydrocapErrorCode::DeviceUnavailable, "取不到窗口的位置"};
            }
            m_itemOriginX = windowRect.left;
            m_itemOriginY = windowRect.top;
            // 记住"客户区相对窗口矩形"的偏移。窗口随后被拖到哪，这个偏移都不变，
            // 每帧按当前窗口位置重算就能一直裁到客户区（见 refreshWindowOrigin）。
            m_windowClientOffsetX = m_region.x - windowRect.left;
            m_windowClientOffsetY = m_region.y - windowRect.top;
        } else {
            RECT monitorRect{};
            if (monitorCoveringRegion(m_region, monitorRect) == nullptr) {
                return {HydrocapErrorCode::DeviceUnavailable,
                        "采集区域不在任何单块显示器内（WGC 只能整屏捕获后裁剪）。"
                        "改用 --backend dxgi 或 --backend gdi。"};
            }
            m_itemOriginX = monitorRect.left;
            m_itemOriginY = monitorRect.top;
        }

        try {
            m_item = createItem(m_target);
            if (m_item == nullptr) {
                return {HydrocapErrorCode::NotSupported,
                        "系统不支持按窗口/显示器直接捕获（Windows 10 1803 及更早，"
                        "或捕获功能被策略关闭）。改用 --backend dxgi 或 --backend gdi。"};
            }
            const auto itemSize = m_item.Size();
            m_itemWidth = itemSize.Width;
            m_itemHeight = itemSize.Height;

            // interop：把 DXGI 设备包成 WinRT 的 IDirect3DDevice。帧池只认后者。
            ComPtr<IDXGIDevice> dxgiDevice;
            if (FAILED(m_device.As(&dxgiDevice)) || dxgiDevice == nullptr) {
                return {HydrocapErrorCode::DeviceUnavailable, "取不到 IDXGIDevice"};
            }
            directx11::IDirect3DDevice direct3dDevice{nullptr};
            const HRESULT hr = CreateDirect3D11DeviceFromDXGIDevice(
                dxgiDevice.Get(),
                reinterpret_cast<IInspectable**>(winrt::put_abi(direct3dDevice)));
            if (FAILED(hr) || direct3dDevice == nullptr) {
                return {HydrocapErrorCode::DeviceUnavailable,
                        "把 D3D11 设备交给 Windows Graphics Capture 失败"};
            }
            m_direct3dDevice = direct3dDevice;

            // CreateFreeThreaded：采集线程没有 DispatcherQueue，Create 版会直接抛。
            m_pool = captureapi::Direct3D11CaptureFramePool::CreateFreeThreaded(
                direct3dDevice, directx::DirectXPixelFormat::B8G8R8A8UIntNormalized, g_bufferCount,
                m_item.Size());
            m_session = m_pool.CreateCaptureSession(m_item);
            applyBorderSetting();
            applyCursorSetting();
            m_session.StartCapture();
            m_hasFrame = false;

            // 请求 NV12 时把 GPU 转换链路一次性建好。放在这里而不是第一次 grab()：
            // 建不出来就是建不出来，早一点报给用户（"换 --backend dxgi"）比录到一半
            // 才发现要好。本机实测这条链路每帧只花 0.5 ms 的 CPU 时间。
            if (nv12Output()
                && (!ensureVideoProcessor(outputWidth(), outputHeight())
                    || !ensureNv12Output(outputWidth(), outputHeight()))) {
                return {HydrocapErrorCode::NotSupported,
                        "本机不支持 GPU 颜色转换（ID3D11VideoProcessor / NV12 输出），"
                        "请改用 --backend dxgi"};
            }
            return {};
        } catch (const winrt::hresult_error& error) {
            release();
            return fromWinrtError(error, "启动 Windows Graphics Capture 会话");
        }
    }

    /**
     * @brief 建 D3D11 设备。
     * @return 成功返回空状态。
     * @note 这里刻意用默认适配器而不像 DDA 那样先按显示器反查适配器：WGC 的帧由 DWM
     *       交给我们，跨适配器的合成由系统负责，设备建在哪块显卡上都能拿到内容。
     *       这正是它在双显卡机器上不会黑屏的原因。
     */
    HydrocapStatus createDevice()
    {
        if (m_previewDevice) {
            m_device = m_previewDevice;
            m_device->GetImmediateContext(&m_context);
            return {};
        }
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                            D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
        D3D_FEATURE_LEVEL obtained{};
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
                                       static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                       &m_device, &obtained, &m_context);
        if (FAILED(hr)) {
            // 虚拟机 / 无 3D 加速时退 WARP：WGC 接受软件设备，只是慢一些。
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels,
                                   static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                   &m_device, &obtained, &m_context);
        }
        if (FAILED(hr) || m_device == nullptr) {
            return {HydrocapErrorCode::DeviceUnavailable,
                    "无法创建 D3D11 设备（缺少 WDDM 驱动？）改用 --backend gdi"};
        }
        return {};
    }

    /**
     * @brief 尝试关掉系统画在屏幕上的捕获边框。
     * @note 那条边框**不会**出现在录制的画面里（它是系统在合成结果之上画的提示），
     *       关不掉只是录制时屏幕上多一圈线，属于观感问题。所以这里所有失败都静默忽略：
     *       Win10 上根本没有这个接口（`IGraphicsCaptureSession3` 要 20348+），
     *       Win11 上前置的授权请求在未打包应用里通常直接通过。
     */
    void applyBorderSetting() noexcept
    {
        try {
            const auto session3 = m_session.as<captureapi::IGraphicsCaptureSession3>();
            if (session3 != nullptr) {
                session3.IsBorderRequired(false);
            }
        } catch (...) {
            // Win10（< 20348）：没有 IsBorderRequired，边框保持系统默认。
        }
    }

    /**
     * @brief 按 drawCursor 开关系统的光标合成。
     * @note Win10 2004（19041）起才有 `IsCursorCaptureEnabled`。老系统上关不掉光标，
     *       由工厂在选后端阶段避开（见 `isWgcCursorExclusionSupported`）；走到这里
     *       还要求关光标，说明是用户强制指定了 WGC，此时如实带着光标录，不假装成功。
     */
    void applyCursorSetting() noexcept
    {
        try {
            const auto session2 = m_session.as<captureapi::IGraphicsCaptureSession2>();
            if (session2 != nullptr) {
                session2.IsCursorCaptureEnabled(m_region.drawCursor);
            }
        } catch (...) {
            // 没有这个接口：光标总是被合成进帧里。
        }
    }

    /**
     * @brief 把帧池里攒下的帧排空，只留最新一张。
     * @note 帧池只有 3 个缓冲：不关闭旧帧，系统就不再产出新帧（表现为画面卡死）。
     *       这里每轮都关掉旧的，只把最后一张留到 extract 用完再关。
     */
    void drainFrames()
    {
        try {
            for (;;) {
                auto frame = m_pool.TryGetNextFrame();
                if (frame == nullptr) {
                    break;
                }
                if (m_pending != nullptr) {
                    m_pending.Close();
                }
                m_pending = frame;
            }
        } catch (const winrt::hresult_error&) {
            // 会话正在关闭：当作没有新帧，让上层用上一帧或报错。
        }
    }

    /**
     * @brief 等第一帧到来。
     * @return true 表示等到了。
     */
    [[nodiscard]] bool waitForFirstFrame()
    {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(g_firstFrameWaitMs);
        while (std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(g_firstFramePollMs));
            drainFrames();
            if (m_pending != nullptr) {
                return true;
            }
        }
        return false;
    }

    /**
     * @brief 判断帧内容尺寸是否与建池时不同。
     * @return true 表示要重建帧池。
     * @note 窗口被拉大、显示器改了分辨率都会走到这里。不重建的话帧池按旧尺寸裁，
     *       画面会出现黑边或直接被拒。
     */
    [[nodiscard]] bool contentSizeChanged() const
    {
        if (m_pending == nullptr) {
            return false;
        }
        const auto size = m_pending.ContentSize();
        return size.Width != m_itemWidth || size.Height != m_itemHeight;
    }

    /**
     * @brief 按新尺寸重建帧池。
     * @return 成功返回空状态。
     */
    HydrocapStatus recreatePool()
    {
        try {
            const auto size = m_pending.ContentSize();
            m_pool.Recreate(m_direct3dDevice, directx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                            g_bufferCount, size);
            m_itemWidth = size.Width;
            m_itemHeight = size.Height;
            m_lastPreview.reset();
            m_regionTexture.Reset();
            m_staging.Reset();
            m_hasFrame = false;
            m_lastRaw.reset();
            m_lastCompleted.reset();
            return {};
        } catch (const winrt::hresult_error& error) {
            return fromWinrtError(error, "按新尺寸重建帧池");
        }
    }

    /**
     * @brief 把当前帧里区域那一块读回成紧凑 BGRA。
     * @param[out] result 抓屏结果。
     * @return 成功返回空状态。
     *
     * @note 读取路线与 DDA 后端一致：先把目标矩形 `CopySubresourceRegion` 到一张区域大小
     *       的纹理，再 `CopyResource` 到 STAGING 纹理 `Map` 读回，逐行拷进帧缓冲。
     *       直接 Map 整个捕获纹理的话，区域录制的每帧拷贝量会等于整块屏。
     */
    HydrocapStatus extractFrame(HydrocapGrabResult& result)
    {
        ComPtr<ID3D11Texture2D> source;
        {
            const auto status = textureOfPendingFrame(source);
            if (!status.ok()) {
                return status;
            }
        }

        // 区域换算到捕获项局部坐标。
        //
        // 窗口模式用事先记下的"客户区相对窗口矩形的偏移"。它在纯平移下与现算
        // `m_region.x - m_itemOriginX` 数值相同（两者是同一次 prepare 取的），
        // 但显式记成常量能钉住一条容易忘的前提：捕获项永远从**窗口矩形左上角**
        // 开始画，客户区比它往右下偏多少与窗口在屏幕上的位置无关。
        const std::int32_t localX =
            m_target.window != nullptr ? m_windowClientOffsetX : m_region.x - m_itemOriginX;
        const std::int32_t localY =
            m_target.window != nullptr ? m_windowClientOffsetY : m_region.y - m_itemOriginY;

        // 相交矩形（捕获项局部坐标）。
        const std::int32_t clipLeft = localX < 0 ? 0 : localX;
        const std::int32_t clipTop = localY < 0 ? 0 : localY;
        const std::int32_t clipRight = std::min(localX + m_region.width, m_itemWidth);
        const std::int32_t clipBottom = std::min(localY + m_region.height, m_itemHeight);

        // 完全不相交：目标已经整个离开画面，交一帧全黑，等它回来。
        if (clipRight <= clipLeft || clipBottom <= clipTop) {
            m_lastPreview.reset();
            closePending();
            return makeEmptyFrame(result);
        }

        // 交点在**区域内部**的位置：把裁到的那块贴到目标位置，周围留空。
        const std::int32_t pasteX = clipLeft - localX;
        const std::int32_t pasteY = clipTop - localY;

        D3D11_BOX box{};
        box.left = static_cast<UINT>(clipLeft);
        box.top = static_cast<UINT>(clipTop);
        box.front = 0;
        box.right = static_cast<UINT>(clipRight);
        box.bottom = static_cast<UINT>(clipBottom);
        box.back = 1;
        if (m_previewDevice && m_device.Get() == m_previewDevice.Get()
            && !m_previewTexturesFailed
            && copyPreviewTexture(source.Get(), box, static_cast<UINT>(pasteX),
                                  static_cast<UINT>(pasteY), result)) {
            closePending();
            return {};
        }
        if (!ensureTextures()) {
            closePending();
            return {HydrocapErrorCode::Internal, "创建区域纹理失败（显存不足？）"};
        }
        m_context->CopySubresourceRegion(m_regionTexture.Get(), 0, static_cast<UINT>(pasteX),
                                         static_cast<UINT>(pasteY), 0, source.Get(), 0, &box);
        closePending();

        const std::size_t rowBytes = static_cast<std::size_t>(m_region.width) * 4U;
        const std::size_t bytes = rowBytes * static_cast<std::size_t>(m_region.height);

        // GPU 直出 NV12：把"裁剪 + 缩放 + BGRA→NV12"整条链路交给 ID3D11VideoProcessor。
        // 这一步在 CPU 上（sws 单线程）要 11~13 ms，在 GPU 上只花 0.5 ms 的 CPU 时间，
        // 而且读回量从 21 MB 降到 3 MB。只在没有点击光圈时才走：圆圈是按 BGRA 逐像素
        // 混合画的，NV12 上画不干净（见 supportsPixelFormat 的说明）。
        if (nv12Output()) {
            const std::int32_t outWidth = outputWidth();
            const std::int32_t outHeight = outputHeight();
            const std::size_t nv12Bytes = static_cast<std::size_t>(outWidth)
                                        * static_cast<std::size_t>(outHeight) * 3U / 2U;
            auto target = acquireBuffer(nv12Bytes);
            if (target == nullptr) {
                return {HydrocapErrorCode::Internal, "帧缓冲分配失败"};
            }
            const auto cropWidth = clipRight - clipLeft;
            const auto cropHeight = clipBottom - clipTop;
            auto placement = pasteX == 0 && pasteY == 0 && cropWidth == m_region.width
                    && cropHeight == m_region.height ? m_canvasRects : std::nullopt;
            auto converted = convertToNv12(target->data(), target->size(), outWidth, outHeight,
                                            pasteX, pasteY, cropWidth, cropHeight, placement);
            if (!converted.ok() && placement) {
                m_canvasRects.reset();
                placement.reset();
                logging::log(logging::Level::Warn, "capture.wgc",
                             "GPU canvas placement failed; using recording compositor");
                converted = convertToNv12(target->data(), target->size(), outWidth, outHeight,
                                          pasteX, pasteY, cropWidth, cropHeight, std::nullopt);
            }
            if (!converted.ok()) {
                return converted;
            }
            // 注意这里**不**更新 m_lastRaw：那张图永远按 BGRA 解释（光圈动画期间要
            // 在它上面重画），把 NV12 塞进去会让 renderFromRaw 读到乱码。
            if (m_region.hasClickHighlight() && m_region.clickHotspot != nullptr) {
                const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count();
                // 光圈在目标矩形内绘制，沿用原采集区域坐标，并裁在屏幕层的边缘。
                const RECT pixels = placement ? placement->destination : RECT{0, 0, outWidth, outHeight};
                HydrocapGrabRegion clippedRegion;
                if (placement) {
                    const auto& sourceRect = placement->source;
                    clippedRegion.x = m_region.x + sourceRect.left;
                    clippedRegion.y = m_region.y + sourceRect.top;
                    clippedRegion.width = sourceRect.right - sourceRect.left;
                    clippedRegion.height = sourceRect.bottom - sourceRect.top;
                }
                const auto& clickRegion = placement ? clippedRegion : m_region;
                auto* luma = target->data() + static_cast<std::ptrdiff_t>(pixels.top) * outWidth + pixels.left;
                auto* chroma = target->data() + static_cast<std::ptrdiff_t>(outWidth) * outHeight
                    + static_cast<std::ptrdiff_t>(pixels.top / 2) * outWidth + pixels.left;
                const auto width = pixels.right - pixels.left;
                const auto height = pixels.bottom - pixels.top;
                const auto marks = m_region.clickHotspot->snapshot();
                const HydrocapStatus painted = HydrocapClickHighlightRenderer::drawOnNv12(
                    m_region.clickHighlight, marks, nowMs, clickRegion, luma, outWidth,
                    chroma, outWidth, width, height);
                if (!painted.ok()) {
                    return painted;
                }
                for (const HydrocapClickHighlightStyle& extra : m_region.extraClickHighlights) {
                    if (!extra.enabled) {
                        continue;
                    }
                    const HydrocapStatus extraPainted = HydrocapClickHighlightRenderer::drawOnNv12(
                        extra, marks, nowMs, clickRegion, luma, outWidth, chroma, outWidth, width, height);
                    if (!extraPainted.ok()) {
                        return extraPainted;
                    }
                }
            }
            m_lastCompleted = target;
            m_lastFramePlaced = placement.has_value();
            m_hasFrame = true;
            result.buffer = std::move(target);
            applyOutputMeta(result);
            result.captureCanvasPlaced = m_lastFramePlaced;
            if (placement && !m_loggedCanvasPlacement) {
                m_loggedCanvasPlacement = true;
                const auto& dst = placement->destination;
                const auto& src = placement->source;
                logging::log(logging::Level::Info, "capture.wgc",
                             "GPU canvas placement NV12 {}x{} rect=({},{},{},{}) source=({},{},{},{})",
                             outWidth, outHeight, dst.left, dst.top, dst.right, dst.bottom,
                             src.left, src.top, src.right, src.bottom);
            }
            return {};
        }

        // GPU 只缩放、仍交 BGRA（见 scaledBgraOutput()）：缩放留在 GPU 上做，光圈按
        // 帧内坐标画（draw() 会按缩放比例换算标记点与半径），会话层也就不会再 sws 一遍。
        if (scaledBgraOutput()) {
            const std::int32_t outWidth = outputWidth();
            const std::int32_t outHeight = outputHeight();
            const std::size_t outBytes = static_cast<std::size_t>(outWidth) * 4U
                                       * static_cast<std::size_t>(outHeight);
            auto target = acquireBuffer(outBytes);
            if (target == nullptr) {
                return {HydrocapErrorCode::Internal, "帧缓冲分配失败"};
            }
            const HydrocapStatus converted =
                convertToBgra(target->data(), target->size(), outWidth, outHeight, pasteX, pasteY,
                              clipRight - clipLeft, clipBottom - clipTop);
            if (!converted.ok()) {
                return converted;
            }
            m_lastRaw = target;
            m_hasFrame = true;
            if (!m_region.hasClickHighlight()) {
                m_lastCompleted = target;
                result.buffer = std::move(target);
                applyOutputMeta(result);
                return {};
            }
            HydrocapGrabResult rendered;
            const HydrocapStatus status = renderFromRaw(rendered);
            if (!status.ok()) {
                return status;
            }
            result = std::move(rendered);
            return {};
        }

        // 没有点击光圈时直接写进要交出去的缓冲，省掉一次整帧拷贝。
        if (!m_region.hasClickHighlight()) {
            auto target = acquireBuffer(bytes);
            if (target == nullptr || !readBack(target->data(), target->size(), rowBytes)) {
                return {HydrocapErrorCode::Internal, "读回捕获帧失败"};
            }
            // 区域纹理里越界的部分还是上一帧的旧像素，必须在这里刷掉，否则拖窗口时
            // 画面边缘会拖出一条冻结的"残影"。
            blankOutside(target->data(), rowBytes, pasteX, pasteY, clipRight - clipLeft,
                         clipBottom - clipTop);
            m_lastRaw = target;
            m_lastCompleted = target;
            m_hasFrame = true;
            result.buffer = std::move(target);
            result.stride = static_cast<std::ptrdiff_t>(m_region.width) * 4;
            return {};
        }

        // 有光圈：先留一张干净画面，再拷一份画圈。留干净图是为了光圈动画期间桌面上
        // 没有新帧时还能继续重画，不至于把圈冻在屏幕上。
        auto raw = acquireBuffer(bytes);
        if (raw == nullptr || !readBack(raw->data(), raw->size(), rowBytes)) {
            return {HydrocapErrorCode::Internal, "读回捕获帧失败"};
        }
        blankOutside(raw->data(), rowBytes, pasteX, pasteY, clipRight - clipLeft,
                     clipBottom - clipTop);
        m_lastRaw = raw;
        m_hasFrame = true;

        HydrocapGrabResult rendered;
        const HydrocapStatus status = renderFromRaw(rendered);
        if (!status.ok()) {
            return status;
        }
        result = std::move(rendered);
        return {};
    }

    /**
     * @brief 把"没被捕获项覆盖"的部分刷成黑色。
     * @param[in] pixels 整帧 BGRA 内存。
     * @param[in] rowBytes 每行字节数。
     * @param[in] pasteX  有效内容在帧内的左上角 X。
     * @param[in] pasteY  有效内容在帧内的左上角 Y。
     * @param[in] width   有效内容宽。
     * @param[in] height  有效内容高。
     * @note 只有窗口被拖到屏幕外或缩小时 `pasteX/pasteY/width/height` 才不等于整帧，
     *       此时那几行几列是上一帧的旧像素，不刷掉就会留下拖影。全帧有效时立刻返回，
     *       不产生任何额外开销。
     */
    void blankOutside(std::uint8_t* pixels, std::size_t rowBytes, std::int32_t pasteX,
                      std::int32_t pasteY, std::int32_t width, std::int32_t height)
    {
        if (pixels == nullptr) {
            return;
        }
        if (pasteX == 0 && pasteY == 0 && width == m_region.width && height == m_region.height) {
            return;
        }

        const std::size_t fullRow = rowBytes;
        const std::size_t leftBytes = static_cast<std::size_t>(pasteX) * 4U;
        const std::size_t rightStart = static_cast<std::size_t>(pasteX + width) * 4U;

        // 上边整行、下边整行。
        for (std::int32_t row = 0; row < pasteY; ++row) {
            std::memset(pixels + static_cast<std::size_t>(row) * fullRow, 0, fullRow);
        }
        for (std::int32_t row = pasteY + height; row < m_region.height; ++row) {
            std::memset(pixels + static_cast<std::size_t>(row) * fullRow, 0, fullRow);
        }
        // 中间的每一行只刷左右两条。
        for (std::int32_t row = pasteY; row < pasteY + height; ++row) {
            std::uint8_t* line = pixels + static_cast<std::size_t>(row) * fullRow;
            if (leftBytes > 0) {
                std::memset(line, 0, leftBytes);
            }
            if (rightStart < fullRow) {
                std::memset(line + rightStart, 0, fullRow - rightStart);
            }
        }
    }

    /**
     * @brief 从待处理帧里取出 D3D11 纹理。
     * @param[out] source 纹理。
     * @return 成功返回空状态。
     */
    HydrocapStatus textureOfPendingFrame(ComPtr<ID3D11Texture2D>& source)
    {
        if (m_pending == nullptr) {
            return {HydrocapErrorCode::FailedPrecondition, "WGC 没有待处理的帧"};
        }
        try {
            const auto surface = m_pending.Surface();
            IUnknown* unknown = reinterpret_cast<IUnknown*>(winrt::get_abi(surface));
            // IDirect3DDxgiInterfaceAccess 是 winrt 投影之外的原生 COM 接口（SDK 头里
            // 直接定义在 Windows::Graphics::DirectX::Direct3D11 命名空间下），所以要写全名。
            ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
            if (unknown != nullptr
                && SUCCEEDED(unknown->QueryInterface(
                    __uuidof(Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess),
                    reinterpret_cast<void**>(access.GetAddressOf())))) {
                (void)access->GetInterface(__uuidof(ID3D11Texture2D),
                                           reinterpret_cast<void**>(source.GetAddressOf()));
            }
            if (source == nullptr) {
                closePending();
                return {HydrocapErrorCode::DeviceUnavailable, "取不到捕获帧的纹理"};
            }
            const auto size = m_pending.ContentSize();
            m_itemWidth = size.Width;
            m_itemHeight = size.Height;
            return {};
        } catch (const winrt::hresult_error& error) {
            closePending();
            return fromWinrtError(error, "读取捕获帧");
        }
    }

    /**
     * @brief 用上次的干净画面重画叠加层。
     * @param[out] result 抓屏结果。
     * @return 成功返回空状态。
     */
    HydrocapStatus renderFromRaw(HydrocapGrabResult& result)
    {
        if (m_lastRaw == nullptr) {
            return {HydrocapErrorCode::FailedPrecondition, "WGC 尚未取到任何帧"};
        }
        // 干净画面可能是区域尺寸，也可能是 GPU 缩好的目标尺寸（见 scaledBgraOutput()）。
        // 两者都是紧凑 BGRA，只有宽高不同——按区域尺寸算会读越界。
        const std::int32_t outWidth = scaledBgraOutput() ? outputWidth() : m_region.width;
        const std::int32_t outHeight = scaledBgraOutput() ? outputHeight() : m_region.height;
        const std::size_t rowBytes = static_cast<std::size_t>(outWidth) * 4U;
        const std::size_t bytes = rowBytes * static_cast<std::size_t>(outHeight);
        auto target = acquireBuffer(bytes);
        if (target == nullptr) {
            return {HydrocapErrorCode::Internal, "帧缓冲分配失败"};
        }
        std::memcpy(target->data(), m_lastRaw->data(), bytes);
        if (!paintOverlays(target->data(), rowBytes, outWidth, outHeight)) {
            return {HydrocapErrorCode::Internal, "绘制点击高亮失败"};
        }
        m_lastCompleted = target;
        result.buffer = std::move(target);
        applyOutputMeta(result);
        return {};
    }

    /**
     * @brief 画点击光圈。
     * @param[in,out] pixels    帧首地址（BGRA）。
     * @param[in]     rowBytes  每行字节数。
     * @param[in]     width     帧宽。
     * @param[in]     height    帧高。
     * @return true 表示成功（没开光圈时也算成功）。
     * @note 光标**不在这里画**：WGC 的帧里已经按 `IsCursorCaptureEnabled` 合成了系统
     *       光标，再画一次会变成两个指针。
     */
    [[nodiscard]] bool paintOverlays(std::uint8_t* pixels, std::size_t rowBytes,
                                     std::int32_t width, std::int32_t height)
    {
        if (!m_region.hasClickHighlight() || m_region.clickHotspot == nullptr) {
            return true;
        }
        const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
        const HydrocapStatus status = HydrocapClickHighlightRenderer::draw(
            m_region.clickHighlight, m_region.clickHotspot->snapshot(), nowMs, m_region, pixels,
            rowBytes, width, height);
        if (!status.ok()) {
            return false;
        }
        for (const HydrocapClickHighlightStyle& extra : m_region.extraClickHighlights) {
            if (!extra.enabled) {
                continue;
            }
            const HydrocapStatus extraStatus = HydrocapClickHighlightRenderer::draw(
                extra, m_region.clickHotspot->snapshot(), nowMs, m_region, pixels, rowBytes,
                width, height);
            if (!extraStatus.ok()) {
                return false;
            }
        }
        return true;
    }

    /**
     * @brief 光圈是否还在动画期内。
     * @return true 表示每次都要重画，不能复用上一张成品帧。
     */
    [[nodiscard]] bool highlightActive() const
    {
        if (!m_region.hasClickHighlight() || m_region.clickHotspot == nullptr) {
            return false;
        }
        return m_region.clickHotspot->size() > 0;
    }

    /**
     * @brief 确保区域纹理与读回纹理存在。
     * @return true 表示可用。
     */
    [[nodiscard]] bool ensureTextures()
    {
        if (m_regionTexture != nullptr && m_staging != nullptr) {
            return true;
        }
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(m_region.width);
        desc.Height = static_cast<UINT>(m_region.height);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = 0;
        // DEFAULT 用途不能带 CPU_ACCESS：读回走下面那张 STAGING 纹理。
        desc.CPUAccessFlags = 0;
        if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_regionTexture))) {
            return false;
        }
        D3D11_TEXTURE2D_DESC stagingDesc = desc;
        stagingDesc.Usage = D3D11_USAGE_STAGING;
        stagingDesc.BindFlags = 0;
        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(m_device->CreateTexture2D(&stagingDesc, nullptr, &m_staging))) {
            return false;
        }
        // 输入视图绑在区域纹理上，纹理换了旧视图就失效。
        m_videoInputView.Reset();
        m_videoOutputView.Reset();
        return true;
    }

    /**
     * @brief 确保 GPU 转换链路（枚举器 + 处理器 + NV12 纹理）就绪。
     * @param[in] outWidth  输出宽。
     * @param[in] outHeight 输出高。
     * @return true 表示可用。
     *
     * @note 几条实测得来的硬约束，改动时别踩：
     *   1. NV12 目标纹理**必须**带 `D3D11_BIND_RENDER_TARGET`，否则
     *      `CreateVideoProcessorOutputView` 返回 E_INVALIDARG（0x80070057）。
     *   2. 颜色空间必须显式设：不设时 VideoProcessor 走 BT.709，而现有的 sws 路径
     *      走 BT.601 + 有限范围，两者在饱和色上差 9~28 个灰阶。设成
     *      输入 `_0_255` / 输出 `YCbCr_Matrix = 0`（BT.601）+ `_16_235` 之后，
     *      两条路径逐像素一致（实测差 0~1，纯舍入）。
     */
    [[nodiscard]] bool ensureVideoProcessor(std::int32_t outWidth, std::int32_t outHeight)
    {
        if (m_videoProcessor != nullptr && m_videoOutWidth == outWidth
            && m_videoOutHeight == outHeight) {
            return true;
        }
        m_videoInputView.Reset();
        m_videoOutputView.Reset();
        m_videoProcessor.Reset();
        m_videoEnumerator.Reset();
        m_nv12Texture.Reset();
        m_nv12Staging.Reset();
        // BGRA 输出视图绑在同一个枚举器上，输出尺寸一变它就失效了。
        m_bgraOutputView.Reset();
        m_bgraTexture.Reset();
        m_bgraStaging.Reset();
        m_videoOutWidth = outWidth;
        m_videoOutHeight = outHeight;

        if (m_videoDevice == nullptr || m_videoContext == nullptr) {
            if (FAILED(m_device.As(&m_videoDevice)) || FAILED(m_context.As(&m_videoContext))) {
                return false;
            }
        }

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate.Numerator = 60;
        content.InputFrameRate.Denominator = 1;
        content.InputWidth = static_cast<UINT>(m_region.width);
        content.InputHeight = static_cast<UINT>(m_region.height);
        content.OutputWidth = static_cast<UINT>(outWidth);
        content.OutputHeight = static_cast<UINT>(outHeight);
        content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        if (FAILED(m_videoDevice->CreateVideoProcessorEnumerator(&content, &m_videoEnumerator))) {
            return false;
        }
        if (FAILED(m_videoDevice->CreateVideoProcessor(m_videoEnumerator.Get(), 0,
                                                       &m_videoProcessor))) {
            return false;
        }

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inputSpace{};
        inputSpace.Usage = 0;
        inputSpace.RGB_Range = 0;
        inputSpace.YCbCr_Matrix = 1;
        inputSpace.YCbCr_xvYCC = 0;
        inputSpace.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        m_videoContext->VideoProcessorSetStreamColorSpace(m_videoProcessor.Get(), 0, &inputSpace);

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE outputSpace{};
        outputSpace.Usage = 0;
        outputSpace.RGB_Range = 0;
        outputSpace.YCbCr_Matrix = 0;
        outputSpace.YCbCr_xvYCC = 0;
        outputSpace.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        m_videoContext->VideoProcessorSetOutputColorSpace(m_videoProcessor.Get(), &outputSpace);
        m_videoContext->VideoProcessorSetStreamFrameFormat(
            m_videoProcessor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        return true;
    }

    /**
     * @brief 确保 NV12 输出纹理与暂存纹理存在（仅 NV12 输出路径调用，避免 BGRA 奇数尺寸失败）。
     */
    [[nodiscard]] bool ensureNv12Output(std::int32_t outWidth, std::int32_t outHeight)
    {
        if (m_nv12Texture != nullptr && m_nv12Staging != nullptr && m_videoOutWidth == outWidth
            && m_videoOutHeight == outHeight) {
            return true;
        }
        m_videoOutputView.Reset();
        m_nv12Texture.Reset();
        m_nv12Staging.Reset();

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(outWidth);
        desc.Height = static_cast<UINT>(outHeight);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        // 少了 RENDER_TARGET，CreateVideoProcessorOutputView 会返回 E_INVALIDARG。
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        desc.CPUAccessFlags = 0;
        if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_nv12Texture))) {
            return false;
        }
        D3D11_TEXTURE2D_DESC stagingDesc = desc;
        stagingDesc.Usage = D3D11_USAGE_STAGING;
        stagingDesc.BindFlags = 0;
        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(m_device->CreateTexture2D(&stagingDesc, nullptr, &m_nv12Staging))) {
            return false;
        }
        return true;
    }

    struct CanvasRects {
        RECT source{};
        RECT destination{};

        [[nodiscard]] bool visible() const noexcept
        {
            return destination.right > destination.left && destination.bottom > destination.top;
        }
    };

    [[nodiscard]] std::optional<CanvasRects> canvasRects() const noexcept
    {
        if (!m_region.captureCanvasPlacement) {
            return std::nullopt;
        }
        const auto& p = *m_region.captureCanvasPlacement;
        const int width = outputWidth();
        const int height = outputHeight();
        if (!(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.width) && std::isfinite(p.height)
              && p.width > 0 && p.height > 0 && width > 0 && height > 0)
            || (width & 1) != 0 || (height & 1) != 0) {
            return std::nullopt;
        }
        const auto left = std::max(0.0, p.x);
        const auto top = std::max(0.0, p.y);
        const auto right = std::min(1.0, p.x + p.width);
        const auto bottom = std::min(1.0, p.y + p.height);
        if (left >= right || top >= bottom) {
            return CanvasRects{};
        }
        // 先裁到画布内，再按 NV12 色度单元对齐。只剩细条时至少保留一个 2×2 色度单元。
        const auto aligned = [](double lo, double hi, int size) {
            auto start = 2 * std::lround(lo * size / 2);
            auto end = 2 * std::lround(hi * size / 2);
            if (start == end) {
                start = 2 * static_cast<long>(std::floor(lo * size / 2));
                end = start + 2;
            }
            return std::pair{start, end};
        };
        const auto [x1, x2] = aligned(left, right, width);
        const auto [y1, y2] = aligned(top, bottom, height);
        // 以未裁剪的目标矩形反算源像素，避免把整张采集图挤进剩下的区域。
        const auto sourceEdges = [](long lo, long hi, int outputSize, double origin, double extent, long inputSize) {
            const auto edge = [&](long pixel) {
                const double fraction = (double(pixel) / outputSize - origin) / extent;
                return std::lround(std::clamp(fraction, 0.0, 1.0) * inputSize);
            };
            const auto start = std::min(edge(lo), inputSize - 1);
            return std::pair{start, std::max(edge(hi), start + 1)};
        };
        const auto [sx1, sx2] = sourceEdges(x1, x2, width, p.x, p.width, m_region.width);
        const auto [sy1, sy2] = sourceEdges(y1, y2, height, p.y, p.height, m_region.height);
        return CanvasRects{RECT{sx1, sy1, sx2, sy2}, RECT{x1, y1, x2, y2}};
    }

    // placement 存在时，往完整 NV12 画布写入源裁剪区域，未覆盖部分由视频处理器填黑。
    HydrocapStatus convertToNv12(std::uint8_t* destination, std::size_t capacity,
                               std::int32_t outWidth, std::int32_t outHeight, std::int32_t cropX,
                               std::int32_t cropY, std::int32_t cropWidth, std::int32_t cropHeight,
                               const std::optional<CanvasRects>& placement)
    {
        if (destination == nullptr) {
            return {HydrocapErrorCode::Internal, "帧缓冲为空"};
        }
        if (m_region.width <= 0 || m_region.height <= 0) {
            return {HydrocapErrorCode::FailedPrecondition, "抓屏区域宽高必须为正"};
        }
        if (!ensureTextures() || !ensureVideoProcessor(outWidth, outHeight)
            || !ensureNv12Output(outWidth, outHeight)) {
            return {HydrocapErrorCode::Internal, "创建 GPU 颜色转换器失败"};
        }

        if (!ensureInputView()) {
            return {HydrocapErrorCode::Internal, "创建 GPU 输入视图失败"};
        }
        if (m_videoOutputView == nullptr) {
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc{};
            outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            outputDesc.Texture2D.MipSlice = 0;
            if (FAILED(m_videoDevice->CreateVideoProcessorOutputView(
                    m_nv12Texture.Get(), m_videoEnumerator.Get(), &outputDesc,
                    &m_videoOutputView))) {
                return {HydrocapErrorCode::Internal, "创建 GPU 输出视图失败"};
            }
        }

        const bool wholeRegion = cropX == 0 && cropY == 0 && cropWidth == m_region.width
                              && cropHeight == m_region.height;

        const RECT sourceRect = placement ? placement->source
            : RECT{cropX, cropY, cropX + cropWidth, cropY + cropHeight};
        m_videoContext->VideoProcessorSetStreamSourceRect(m_videoProcessor.Get(), 0, TRUE,
                                                          &sourceRect);
        m_videoContext->VideoProcessorSetStreamDestRect(m_videoProcessor.Get(), 0, placement.has_value(),
                                                       placement ? &placement->destination : nullptr);
        if (placement) {
            D3D11_VIDEO_COLOR black{};
            black.RGBA.A = 1.0F;
            m_videoContext->VideoProcessorSetOutputBackgroundColor(m_videoProcessor.Get(), FALSE, &black);
        }

        // 只有区域被裁掉时才需要显式的目标矩形；铺满时让驱动自己按比例填满。
        RECT targetRect{};
        if (!wholeRegion) {
            targetRect.left = static_cast<LONG>(static_cast<std::int64_t>(cropX) * outWidth
                                                / m_region.width);
            targetRect.top = static_cast<LONG>(static_cast<std::int64_t>(cropY) * outHeight
                                               / m_region.height);
            targetRect.right = static_cast<LONG>(static_cast<std::int64_t>(cropX + cropWidth)
                                                 * outWidth / m_region.width);
            targetRect.bottom = static_cast<LONG>(static_cast<std::int64_t>(cropY + cropHeight)
                                                  * outHeight / m_region.height);
            m_videoContext->VideoProcessorSetOutputTargetRect(m_videoProcessor.Get(), TRUE,
                                                              &targetRect);
        } else {
            m_videoContext->VideoProcessorSetOutputTargetRect(m_videoProcessor.Get(), FALSE,
                                                              nullptr);
        }

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = m_videoInputView.Get();
        if (FAILED(m_videoContext->VideoProcessorBlt(m_videoProcessor.Get(),
                                                     m_videoOutputView.Get(), 0, 1, &stream))) {
            return {HydrocapErrorCode::Internal, "GPU 颜色转换失败"};
        }

        if (!readBackNv12(destination, capacity, outWidth, outHeight, !wholeRegion)) {
            return {HydrocapErrorCode::Internal, "读回 NV12 帧失败"};
        }
        return {};
    }

    /**
     * @brief 用 GPU 把区域纹理缩放到目标尺寸的 BGRA 并读回内存（只缩放、不换格式）。
     * @param[out] destination 目标内存（紧凑 BGRA：`outWidth * 4 * outHeight`）。
     * @param[in]  capacity    目标容量。
     * @param[in]  outWidth    输出宽。
     * @param[in]  outHeight   输出高。
     * @param[in]  cropX/cropY/cropWidth/cropHeight 区域纹理里真正有效的那一块。
     * @return 成功返回空状态。
     *
     * @note 走这条路的两种情形见 `scaledBgraOutput()`。它替代的是会话层那段单线程
     *       `sws_scale`（实测 11~13 ms/帧），把"缩放"这件事留在 GPU 上，CPU 只付读回
     *       一趟显存的代价。区域被屏幕边缘裁掉时那几条旧像素在缩完后还要单独补黑，
     *       位置得按缩放比例换算，不能沿用区域坐标系。
     */
    HydrocapStatus convertToBgra(std::uint8_t* destination, std::size_t capacity,
                               std::int32_t outWidth, std::int32_t outHeight, std::int32_t cropX,
                               std::int32_t cropY, std::int32_t cropWidth,
                               std::int32_t cropHeight)
    {
        if (destination == nullptr) {
            return {HydrocapErrorCode::Internal, "帧缓冲为空"};
        }
        if (m_region.width <= 0 || m_region.height <= 0) {
            return {HydrocapErrorCode::FailedPrecondition, "抓屏区域宽高必须为正"};
        }
        if (!ensureTextures() || !ensureVideoProcessor(outWidth, outHeight)
            || !ensureBgraOutput(outWidth, outHeight)) {
            return {HydrocapErrorCode::Internal, "创建 GPU 缩放器失败"};
        }
        if (!ensureInputView()) {
            return {HydrocapErrorCode::Internal, "创建 GPU 输入视图失败"};
        }

        // 输出是 RGB（全范围）：这一路只做缩放，颜色空间必须"原样进出"。设成 16~235
        // 会让整幅画面发灰（白底变浅灰、深色变糊）。
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE outputSpace{};
        outputSpace.Usage = 0;
        outputSpace.RGB_Range = 0;
        outputSpace.YCbCr_Matrix = 1;
        outputSpace.YCbCr_xvYCC = 0;
        outputSpace.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        m_videoContext->VideoProcessorSetOutputColorSpace(m_videoProcessor.Get(), &outputSpace);

        const bool wholeRegion = cropX == 0 && cropY == 0 && cropWidth == m_region.width
                              && cropHeight == m_region.height;

        RECT sourceRect{};
        sourceRect.left = cropX;
        sourceRect.top = cropY;
        sourceRect.right = cropX + cropWidth;
        sourceRect.bottom = cropY + cropHeight;
        m_videoContext->VideoProcessorSetStreamSourceRect(m_videoProcessor.Get(), 0, TRUE,
                                                          &sourceRect);

        RECT targetRect{};
        if (!wholeRegion) {
            targetRect.left = static_cast<LONG>(static_cast<std::int64_t>(cropX) * outWidth
                                                / m_region.width);
            targetRect.top = static_cast<LONG>(static_cast<std::int64_t>(cropY) * outHeight
                                               / m_region.height);
            targetRect.right = static_cast<LONG>(static_cast<std::int64_t>(cropX + cropWidth)
                                                 * outWidth / m_region.width);
            targetRect.bottom = static_cast<LONG>(static_cast<std::int64_t>(cropY + cropHeight)
                                                  * outHeight / m_region.height);
            m_videoContext->VideoProcessorSetOutputTargetRect(m_videoProcessor.Get(), TRUE,
                                                              &targetRect);
        } else {
            m_videoContext->VideoProcessorSetOutputTargetRect(m_videoProcessor.Get(), FALSE,
                                                              nullptr);
        }

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = m_videoInputView.Get();
        if (FAILED(m_videoContext->VideoProcessorBlt(m_videoProcessor.Get(),
                                                     m_bgraOutputView.Get(), 0, 1, &stream))) {
            return {HydrocapErrorCode::Internal, "GPU 缩放失败"};
        }

        if (!readBackBgra(destination, capacity, outWidth, outHeight)) {
            return {HydrocapErrorCode::Internal, "读回 BGRA 帧失败"};
        }
        if (!wholeRegion) {
            blankOutsideBgra(destination, outWidth, outHeight, targetRect);
        }
        return {};
    }

    /**
     * @brief 把输出纹理里"没被有效内容覆盖"的部分刷成黑色（缩放后的坐标系）。
     * @param[in,out] pixels 紧凑 BGRA 目标内存。
     * @param[in]     width  输出宽。
     * @param[in]     height 输出高。
     * @param[in]     rect   有效内容在目标图里的位置。
     * @note 只有区域被屏幕边缘裁掉时才需要；全帧有效时调用方不会进来。
     */
    static void blankOutsideBgra(std::uint8_t* pixels, std::int32_t width, std::int32_t height,
                                 const RECT& rect) noexcept
    {
        const auto rowBytes = static_cast<std::size_t>(width) * 4U;
        const std::int32_t left = std::max<LONG>(0, rect.left);
        const std::int32_t top = std::max<LONG>(0, rect.top);
        const std::int32_t right = std::min<LONG>(width, rect.right);
        const std::int32_t bottom = std::min<LONG>(height, rect.bottom);
        const std::size_t rowSpan = right > left ? static_cast<std::size_t>(right - left) * 4U : 0U;
        for (std::int32_t row = 0; row < height; ++row) {
            std::uint8_t* line = pixels + static_cast<std::size_t>(row) * rowBytes;
            if (row < top || row >= bottom || rowSpan == 0U) {
                std::memset(line, 0, rowBytes);
                continue;
            }
            std::memset(line, 0, static_cast<std::size_t>(left) * 4U);
            std::memset(line + static_cast<std::size_t>(right) * 4U, 0,
                        static_cast<std::size_t>(width - right) * 4U);
        }
    }

    /**
     * @brief 确保 BGRA 输出纹理、暂存纹理与输出视图存在。
     * @param[in] outWidth  输出宽。
     * @param[in] outHeight 输出高。
     * @return true 表示可用。
     */
    [[nodiscard]] bool ensureBgraOutput(std::int32_t outWidth, std::int32_t outHeight)
    {
        if (m_bgraOutputView != nullptr && m_videoOutWidth == outWidth
            && m_videoOutHeight == outHeight) {
            return true;
        }
        m_bgraOutputView.Reset();
        m_bgraTexture.Reset();
        m_bgraStaging.Reset();
        m_videoOutWidth = outWidth;
        m_videoOutHeight = outHeight;

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(outWidth);
        desc.Height = static_cast<UINT>(outHeight);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        desc.CPUAccessFlags = 0;
        if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_bgraTexture))) {
            return false;
        }
        D3D11_TEXTURE2D_DESC stagingDesc = desc;
        stagingDesc.Usage = D3D11_USAGE_STAGING;
        stagingDesc.BindFlags = 0;
        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(m_device->CreateTexture2D(&stagingDesc, nullptr, &m_bgraStaging))) {
            return false;
        }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc{};
        outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        outputDesc.Texture2D.MipSlice = 0;
        if (FAILED(m_videoDevice->CreateVideoProcessorOutputView(
                m_bgraTexture.Get(), m_videoEnumerator.Get(), &outputDesc, &m_bgraOutputView))) {
            return false;
        }
        return true;
    }

    /**
     * @brief 把 BGRA 输出纹理读回内存。
     * @param[out] destination 目标内存（紧凑 BGRA）。
     * @param[in]  capacity    目标容量。
     * @param[in]  outWidth    宽。
     * @param[in]  outHeight   高。
     * @return true 表示成功。
     */
    [[nodiscard]] bool readBackBgra(std::uint8_t* destination, std::size_t capacity,
                                    std::int32_t outWidth, std::int32_t outHeight)
    {
        const auto rowBytes = static_cast<std::size_t>(outWidth) * 4U;
        const std::size_t bytes = rowBytes * static_cast<std::size_t>(outHeight);
        if (destination == nullptr || capacity < bytes || m_bgraStaging == nullptr) {
            return false;
        }
        m_context->CopyResource(m_bgraStaging.Get(), m_bgraTexture.Get());
        m_context->Flush();

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(m_context->Map(m_bgraStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            return false;
        }
        const auto* source = static_cast<const std::uint8_t*>(mapped.pData);
        for (std::int32_t row = 0; row < outHeight; ++row) {
            std::memcpy(destination + static_cast<std::size_t>(row) * rowBytes,
                        source + static_cast<std::size_t>(row) * mapped.RowPitch, rowBytes);
        }
        m_context->Unmap(m_bgraStaging.Get(), 0);
        return true;
    }

    /**
     * @brief 提供"区域纹理"的 GPU 输入视图（只建一次）。
     * @return true 表示可用。
     */
    [[nodiscard]] bool ensureInputView()
    {
        if (m_videoInputView != nullptr) {
            return true;
        }
        if (m_videoDevice == nullptr || m_videoEnumerator == nullptr || m_regionTexture == nullptr) {
            return false;
        }
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc{};
        inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        inputDesc.Texture2D.MipSlice = 0;
        inputDesc.Texture2D.ArraySlice = 0;
        return SUCCEEDED(m_videoDevice->CreateVideoProcessorInputView(
            m_regionTexture.Get(), m_videoEnumerator.Get(), &inputDesc, &m_videoInputView));
    }

    /**
     * @brief 把 NV12 纹理读回内存（紧凑两平面：先 Y 整幅，再 UV 半高）。
     * @param[out] destination 目标内存。
     * @param[in]  capacity    目标容量。
     * @param[in]  outWidth    宽。
     * @param[in]  outHeight   高。
     * @param[in]  clear       是否先把目标清成黑色（区域被裁时用）。
     * @return true 表示成功。
     *
     * @note NV12 在 D3D11 里是一张纹理：UV 平面从 `pData + RowPitch * height` 开始，
     *       每行 `width` 字节——不是独立的一张纹理，所以只有 `RowPitch` 一个跨度。
     */
    [[nodiscard]] bool readBackNv12(std::uint8_t* destination, std::size_t capacity,
                                    std::int32_t outWidth, std::int32_t outHeight, bool clear)
    {
        const std::size_t lumaBytes = static_cast<std::size_t>(outWidth)
                                    * static_cast<std::size_t>(outHeight);
        const std::size_t chromaBytes = static_cast<std::size_t>(outWidth)
                                      * (static_cast<std::size_t>(outHeight) / 2U);
        if (destination == nullptr || capacity < lumaBytes + chromaBytes) {
            return false;
        }
        if (clear) {
            std::memset(destination, 0, lumaBytes + chromaBytes);
        }
        m_context->CopyResource(m_nv12Staging.Get(), m_nv12Texture.Get());
        m_context->Flush();

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(m_context->Map(m_nv12Staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            return false;
        }
        const auto* source = static_cast<const std::uint8_t*>(mapped.pData);
        const auto rowBytes = static_cast<std::size_t>(outWidth);
        for (std::int32_t row = 0; row < outHeight; ++row) {
            std::memcpy(destination + static_cast<std::size_t>(row) * rowBytes,
                        source + static_cast<std::size_t>(row) * mapped.RowPitch, rowBytes);
        }
        const std::uint8_t* chroma = source + mapped.RowPitch * static_cast<std::size_t>(outHeight);
        for (std::int32_t row = 0; row < outHeight / 2; ++row) {
            std::memcpy(destination + lumaBytes + static_cast<std::size_t>(row) * rowBytes,
                        chroma + static_cast<std::size_t>(row) * mapped.RowPitch, rowBytes);
        }
        m_context->Unmap(m_nv12Staging.Get(), 0);
        return true;
    }

    /**
     * @brief 把区域纹理读回到内存。
     * @param[out] destination 目标内存。
     * @param[in]  capacity    目标容量（不足时直接失败，避免越界）。
     * @param[in]  rowBytes    每行字节数。
     * @return true 表示成功。
     */
    [[nodiscard]] bool readBack(std::uint8_t* destination, std::size_t capacity,
                                std::size_t rowBytes)
    {
        const std::size_t bytes = rowBytes * static_cast<std::size_t>(m_region.height);
        if (destination == nullptr || capacity < bytes) {
            return false;
        }
        m_context->CopyResource(m_staging.Get(), m_regionTexture.Get());
        // Flush 把命令推给 GPU，否则 Map 可能等不到这次拷贝完成。
        m_context->Flush();

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(m_context->Map(m_staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            return false;
        }
        const auto* source = static_cast<const std::uint8_t*>(mapped.pData);
        for (std::int32_t row = 0; row < m_region.height; ++row) {
            std::memcpy(destination + static_cast<std::size_t>(row) * rowBytes,
                        source + static_cast<std::size_t>(row) * mapped.RowPitch, rowBytes);
        }
        m_context->Unmap(m_staging.Get(), 0);
        return true;
    }

    /**
     * @brief 从池里拿一块够大的缓冲。
     * @param[in] bytes 需要的字节数。
     * @return 缓冲；分配失败时返回空。
     */
    [[nodiscard]] std::shared_ptr<media::HydrocapFrameBuffer> acquireBuffer(std::size_t bytes)
    {
        for (auto& buffer : m_poolBuffers) {
            if (buffer.use_count() == 1 && buffer->size() >= bytes) {
                return buffer;
            }
        }
        auto fresh = media::HydrocapFrameBuffer::allocateUninitialized(bytes);
        if (fresh == nullptr) {
            return nullptr;
        }
        if (m_poolBuffers.size() < 8) {
            m_poolBuffers.push_back(fresh);
        }
        return fresh;
    }

    /**
     * @brief 把上一张成品帧再交一次。
     * @param[out] result 抓屏结果。
     * @return 成功返回空状态。
     */
    HydrocapStatus copyLastFrame(HydrocapGrabResult& result)
    {
        if (m_lastCompleted == nullptr) {
            return {HydrocapErrorCode::FailedPrecondition, "WGC 尚未取到任何帧"};
        }
        result.buffer = m_lastCompleted;
        applyOutputMeta(result);
        result.captureCanvasPlaced = m_lastFramePlaced;
        return {};
    }

    /**
     * @brief 交一张全黑帧。
     * @param[out] result 抓屏结果。
     * @return 成功返回空状态。
     * @note 首帧窗口内一帧都没来（长时间静止的桌面、或目标窗口被最小化）：交黑帧让
     *       录制能起来，不要在这里把会话判死。与 DDA 后端同口径。
     */
    HydrocapStatus makeEmptyFrame(HydrocapGrabResult& result, bool placedCanvas = false)
    {
        const bool nv12 = nv12Output();
        const bool scaled = scaledBgraOutput();
        const std::size_t rowBytes = nv12
                                         ? static_cast<std::size_t>(outputWidth())
                                         : static_cast<std::size_t>(scaled ? outputWidth()
                                                                           : m_region.width)
                                               * 4U;
        const std::size_t rows = nv12
                                     ? static_cast<std::size_t>(outputHeight()) * 3U / 2U
                                     : static_cast<std::size_t>(scaled ? outputHeight()
                                                                       : m_region.height);
        const std::size_t bytes = rowBytes * rows;
        auto target = acquireBuffer(bytes);
        if (target == nullptr) {
            return {HydrocapErrorCode::Internal, "帧缓冲分配失败"};
        }
        if (placedCanvas) {
            const auto lumaBytes = rowBytes * static_cast<std::size_t>(outputHeight());
            std::memset(target->data(), 16, lumaBytes);
            std::memset(target->data() + lumaBytes, 128, bytes - lumaBytes);
        } else {
            std::memset(target->data(), 0, bytes);
        }
        result.buffer = std::move(target);
        applyOutputMeta(result);
        return {};
    }

    /** @brief 关掉待处理帧（每次取完像素都要调，否则帧池会被占满）。 */
    struct PreviewTexture {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> view;
        ComPtr<ID3D11RenderTargetView> target;
    };

    bool copyPreviewTexture(ID3D11Texture2D* source, const D3D11_BOX& box,
                            UINT x, UINT y, HydrocapGrabResult& result)
    {
        // Pool ownership plus an aliasing shared_ptr keeps a published slot immutable.
        // All copy and draw commands are ordered by the same immediate context.
        auto available = std::find_if(m_previewPool.begin(), m_previewPool.end(),
                                      [](const auto& slot) { return !slot || slot.use_count() == 1; });
        if (available == m_previewPool.end()) {
            result.previewView = m_lastPreview;
            return result.previewView != nullptr;
        }
        auto& slot = *available;
        const auto width = static_cast<UINT>(m_region.width);
        const auto height = static_cast<UINT>(m_region.height);
        if (!slot) {
            auto created = std::make_shared<PreviewTexture>();
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = width;
            desc.Height = height;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &created->texture))
                || FAILED(m_device->CreateShaderResourceView(created->texture.Get(), nullptr, &created->view))
                || FAILED(m_device->CreateRenderTargetView(created->texture.Get(), nullptr, &created->target))) {
                m_previewTexturesFailed = true;
                m_lastPreview.reset();
                m_previewPool = {};
                return false;
            }
            slot = std::move(created);
        }
        if (box.right - box.left != width || box.bottom - box.top != height) {
            constexpr float black[]{0.0f, 0.0f, 0.0f, 1.0f};
            m_context->ClearRenderTargetView(slot->target.Get(), black);
        }
        m_context->CopySubresourceRegion(slot->texture.Get(), 0, x, y, 0, source, 0, &box);
        m_lastPreview = std::shared_ptr<ID3D11ShaderResourceView>(slot, slot->view.Get());
        result.previewView = m_lastPreview;
        return true;
    }

    void closePending() noexcept
    {
        if (m_pending != nullptr) {
            m_pending.Close();
            m_pending = nullptr;
        }
    }

    ComPtr<ID3D11Device> m_previewDevice;
    std::array<std::shared_ptr<PreviewTexture>, 3> m_previewPool;
    std::shared_ptr<ID3D11ShaderResourceView> m_lastPreview;
    bool m_previewTexturesFailed{false};
    HydrocapWgcTarget m_target;                                          /**< 捕获目标。 */
    captureapi::GraphicsCaptureItem m_item{nullptr};                   /**< 捕获项。 */
    captureapi::Direct3D11CaptureFramePool m_pool{nullptr};            /**< 帧池。 */
    captureapi::GraphicsCaptureSession m_session{nullptr};             /**< 采集会话。 */
    captureapi::Direct3D11CaptureFrame m_pending{nullptr};             /**< 待处理的最新帧。 */
    directx11::IDirect3DDevice m_direct3dDevice{nullptr};              /**< WinRT 侧设备。 */
    ComPtr<ID3D11Device> m_device;                                     /**< DXGI 侧设备。 */
    ComPtr<ID3D11DeviceContext> m_context;                             /**< 立即上下文。 */
    ComPtr<ID3D11Texture2D> m_regionTexture;                           /**< 区域大小的中转纹理。 */
    ComPtr<ID3D11Texture2D> m_staging;                                 /**< 读回纹理。 */
    /** @brief GPU 颜色转换链路；只在请求 NV12 输出时才建。 */
    ComPtr<ID3D11VideoDevice> m_videoDevice;
    ComPtr<ID3D11VideoContext> m_videoContext;
    ComPtr<ID3D11VideoProcessorEnumerator> m_videoEnumerator;
    ComPtr<ID3D11VideoProcessor> m_videoProcessor;
    ComPtr<ID3D11VideoProcessorInputView> m_videoInputView;
    ComPtr<ID3D11VideoProcessorOutputView> m_videoOutputView;
    ComPtr<ID3D11Texture2D> m_nv12Texture;                             /**< 转换后的 NV12 纹理。 */
    ComPtr<ID3D11Texture2D> m_nv12Staging;                             /**< NV12 读回纹理。 */
    /**
     * @brief GPU 缩放链路（只缩不换格式）；走 `scaledBgraOutput()` 时才建。
     * @note 与 NV12 那条路共用 `m_videoProcessor`/`m_videoEnumerator`（同一个输入尺寸、
     *       同一个输出尺寸），只是输出纹理与输出视图换一套——所以输出宽高变化时两边
     *       都要重建，见 `ensureVideoProcessor()` / `ensureBgraOutput()`。
     */
    ComPtr<ID3D11Texture2D> m_bgraTexture;                             /**< 缩放后的 BGRA 纹理。 */
    ComPtr<ID3D11Texture2D> m_bgraStaging;                             /**< BGRA 读回纹理。 */
    ComPtr<ID3D11VideoProcessorOutputView> m_bgraOutputView;           /**< BGRA 输出视图。 */
    std::int32_t m_videoOutWidth{0};                                   /**< 当前转换器输出宽。 */
    std::int32_t m_videoOutHeight{0};                                  /**< 当前转换器输出高。 */
    HydrocapGrabRegion m_region{};                                       /**< 当前抓取区域。 */
    /** @brief 帧缓冲池，理由见 DDA 后端：分配一帧比 memcpy 一帧还贵。 */
    std::vector<std::shared_ptr<media::HydrocapFrameBuffer>> m_poolBuffers;
    /** @brief 最近一张画好叠加层的帧。 */
    std::shared_ptr<media::HydrocapFrameBuffer> m_lastCompleted;
    std::optional<CanvasRects> m_canvasRects;
    bool m_lastFramePlaced{false};
    bool m_loggedCanvasPlacement{false};
    /** @brief 最近一张**没画**叠加层的帧，光圈动画期间用它重画。 */
    std::shared_ptr<media::HydrocapFrameBuffer> m_lastRaw;
    /** @brief 捕获项在虚拟桌面里的原点（显示器左上角 / 窗口矩形左上角）。 */
    std::int32_t m_itemOriginX{0};
    std::int32_t m_itemOriginY{0};
    /**
     * @brief 客户区相对**窗口矩形**的偏移（窗口模式下有效）。
     * @note 窗口被拖动时窗口矩形原点会变、捕获项原点跟着变，但"客户区比窗口矩形
     *       往右下偏多少"不变（除非改了边框样式）。按这个偏移每帧重算区域，
     *       拖窗口时画面才不会整体串位。
     */
    std::int32_t m_windowClientOffsetX{0};
    std::int32_t m_windowClientOffsetY{0};
    /** @brief 捕获内容的宽高，随帧内容尺寸更新。 */
    std::int32_t m_itemWidth{0};
    std::int32_t m_itemHeight{0};
    /** @brief 是否拿到过至少一帧。 */
    bool m_hasFrame{false};
};

} // namespace

bool isWgcAvailable() noexcept
{
    try {
        if (!captureapi::GraphicsCaptureSession::IsSupported()) {
            return false;
        }
        // 光有 IsSupported 不够：非 picker 的 CreateForWindow/CreateForMonitor 是 Win10
        // 1903 才有的。1809 上还要经过用户交互选窗口，本程序给不出那个界面。
        const auto interop = winrt::get_activation_factory<captureapi::GraphicsCaptureItem,
                                                           IGraphicsCaptureItemInterop>();
        return interop != nullptr;
    } catch (...) {
        return false;
    }
}

bool isWgcRegionSupported(const HydrocapGrabRegion& region) noexcept
{
    if (!region.valid()) {
        return false;
    }
    RECT rect{};
    return monitorCoveringRegion(region, rect) != nullptr;
}

void* monitorForWgcRegion(const HydrocapGrabRegion& region) noexcept
{
    if (!region.valid()) {
        return nullptr;
    }
    RECT rect{};
    const HMONITOR monitor = monitorCoveringRegion(region, rect);
    return reinterpret_cast<void*>(monitor);
}

bool isWgcCursorExclusionSupported() noexcept
{
    // `IsCursorCaptureEnabled` 是 Win10 2004（19041）加到 IGraphicsCaptureSession2 上的。
    // 没有它的时候 WGC 一定把光标合成进帧里，`drawCursor == false` 就满足不了——
    // 工厂要在选后端之前知道这一点，才不会答应一个做不到的请求。
    try {
        return winrt::Windows::Foundation::Metadata::ApiInformation::IsMethodPresent(
            L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled");
    } catch (...) {
        return false;
    }
}

std::unique_ptr<HydrocapScreenGrabber> createWgcScreenGrabber(const HydrocapWgcTarget& target)
{
    if (target.monitor == nullptr && target.window == nullptr) {
        return nullptr;
    }
    return std::make_unique<HydrocapWgcScreenGrabber>(target);
}

} // namespace hydrocap::capture
