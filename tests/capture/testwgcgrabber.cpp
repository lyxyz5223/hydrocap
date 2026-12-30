/**
 * @file testwgcgrabber.cpp
 * @brief WGC 后端的契约：标识、区域换算、失效目标，以及真从屏幕取一帧。
 *
 * **为什么这里敢真抓像素，而 `testwindowcapture.cpp` 不敢**：那边踩的是
 * `PrintWindow` 打自己进程窗口会崩（0xC0000005）；WGC 走的是 DWM 合成结果，
 * 不碰窗口的 GDI 后备，所以"本进程抓本进程"没有那个坑。屏幕模式更是与窗口无关。
 *
 * 取帧用例在无交互桌面（服务、已断开的 RDP）上会失败，此时按环境跳过，
 * 不把"这台机器没有桌面"当成后端坏了。
 */

#include "capture/hydrocapclickhighlight.h"
#include "capture/hydrocapsteadyclock.h"
#include "capture/hydrocapwgcgrabber.h"
#include "capture/hydrocapwindowssourcefactory.h"

#include "hydrocap/config/hydrocaprecordingconfig.h"
#include "hydrocap/port/ihydrocapfactories.h"

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>

namespace hydrocap {
namespace {

/**
 * @brief 主显示器整屏组成的抓屏区域。
 * @return 整屏区域；拿不到屏幕尺寸时宽高为 0。
 */
capture::HydrocapGrabRegion primaryMonitorRegion()
{
    capture::HydrocapGrabRegion region;
    region.x = 0;
    region.y = 0;
    region.width = GetSystemMetrics(SM_CXSCREEN);
    region.height = GetSystemMetrics(SM_CYSCREEN);
    return region;
}

/**
 * @brief 统计一帧里非零像素的字节数，用来识破"全黑"。
 * @param[in] result 抓取结果。
 * @return 非零字节数。
 */
std::size_t countNonZeroBytes(const capture::HydrocapGrabResult& result)
{
    if (result.buffer == nullptr) {
        return 0;
    }
    const std::uint8_t* data = result.buffer->data();
    const std::size_t size = result.buffer->size();
    std::size_t nonZero = 0;
    for (std::size_t i = 0; i < size; ++i) {
        if (data[i] != 0) {
            ++nonZero;
        }
    }
    return nonZero;
}

TEST(WgcGrabber, EmptyTargetIsRejected)
{
    // 两个目标都空：没有可捕获的东西，造出后端只会到 prepare 才炸。
    EXPECT_EQ(capture::createWgcScreenGrabber(capture::HydrocapWgcTarget{}), nullptr);
}

TEST(WgcGrabber, BackendIdentifiesItselfAsSystemCapture)
{
    const capture::HydrocapGrabRegion region = primaryMonitorRegion();
    if (!region.valid()) {
        GTEST_SKIP() << "拿不到主显示器尺寸";
    }

    capture::HydrocapWgcTarget target;
    target.monitor = capture::monitorForWgcRegion(region);
    auto grabber = capture::createWgcScreenGrabber(target);
    ASSERT_NE(grabber, nullptr);

    // 标识符是给 `--status` 与日志用的：写成 "wgc" 才能一眼看出走的是系统捕获。
    EXPECT_EQ(grabber->backendId(), "wgc");
    // WGC 的帧本来就在显存里，不需要 CPU 参与合成——加速链上的后端才这么报。
    EXPECT_TRUE(grabber->accelerated());
    // 点击光圈由本后端自己画进帧里；报 false 会让用户勾了却看不到圈。
    EXPECT_TRUE(grabber->drawsClickHighlight());
}

TEST(WgcGrabber, RegionInsideOneMonitorIsSupported)
{
    const capture::HydrocapGrabRegion region = primaryMonitorRegion();
    if (!region.valid()) {
        GTEST_SKIP() << "拿不到主显示器尺寸";
    }

    EXPECT_TRUE(capture::isWgcRegionSupported(region)) << "整屏是最自然的情况";
    EXPECT_NE(capture::monitorForWgcRegion(region), nullptr);

    // 屏幕里的一个小矩形也该支持：WGC 抓整屏再裁。
    capture::HydrocapGrabRegion piece = region;
    piece.width = 320;
    piece.height = 240;
    piece.x += 16;
    piece.y += 16;
    EXPECT_TRUE(capture::isWgcRegionSupported(piece));
}

TEST(WgcGrabber, InvalidRegionIsNotSupported)
{
    // 宽或高为 0 不是"跨屏"，是参数错；两条都不该被放行。
    capture::HydrocapGrabRegion region;
    region.width = 0;
    region.height = 100;
    EXPECT_FALSE(capture::isWgcRegionSupported(region));
    EXPECT_EQ(capture::monitorForWgcRegion(region), nullptr);
}

TEST(WgcGrabber, RegionSpanningTwoMonitorsIsNotSupported)
{
    // 跨屏是 WGC 唯一支持的形状之外的那一种：捕获单位是整块显示器，裁不出来。
    // 两块屏一左一右时，横跨交界处的区域必然跨屏；只有一块屏时装不出来，跳过。
    const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (width <= GetSystemMetrics(SM_CXSCREEN) && height <= GetSystemMetrics(SM_CYSCREEN)) {
        GTEST_SKIP() << "这台机器只有一块显示器，构造不出跨屏区域";
    }

    capture::HydrocapGrabRegion region;
    region.x = left;
    region.y = top;
    region.width = width;
    region.height = height;
    EXPECT_FALSE(capture::isWgcRegionSupported(region)) << "整个虚拟桌面横跨所有屏，必须判不可用";
    EXPECT_EQ(capture::monitorForWgcRegion(region), nullptr);
}

TEST(WgcGrabber, PrepareRejectsAnInvalidRegion)
{
    const capture::HydrocapGrabRegion region = primaryMonitorRegion();
    if (!region.valid()) {
        GTEST_SKIP() << "拿不到主显示器尺寸";
    }

    capture::HydrocapWgcTarget target;
    target.monitor = capture::monitorForWgcRegion(region);
    auto grabber = capture::createWgcScreenGrabber(target);
    ASSERT_NE(grabber, nullptr);

    capture::HydrocapGrabRegion bad = region;
    bad.width = 0;
    EXPECT_EQ(grabber->prepare(bad).code(), HydrocapErrorCode::InvalidArgument)
        << "参数错就是参数错，不能报成设备不可用";
}

TEST(WgcGrabber, PrepareReportsADeadWindow)
{
    // 建一个窗口再立刻销毁：句柄只会失效，不会被系统重新分配给别的窗口骗过我们。
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"hydrocap-wgc-dead-window";
    (void)RegisterClassExW(&wc);

    const HWND doomed = CreateWindowExW(0, wc.lpszClassName, L"gone", WS_OVERLAPPEDWINDOW, 0, 0,
                                        120, 90, nullptr, nullptr, GetModuleHandleW(nullptr),
                                        nullptr);
    if (doomed == nullptr) {
        GTEST_SKIP() << "当前会话建不出窗口（没有窗口站）";
    }

    capture::HydrocapWgcTarget target;
    target.window = doomed;
    auto grabber = capture::createWgcScreenGrabber(target);
    ASSERT_NE(grabber, nullptr) << "后端本身照常造得出来，失效是运行时事实";

    DestroyWindow(doomed);

    capture::HydrocapGrabRegion region;
    region.width = 80;
    region.height = 60;
    EXPECT_EQ(grabber->prepare(region).code(), HydrocapErrorCode::DeviceUnavailable)
        << "要录的窗口没了，含义是设备不可用，不是参数写错";
}

TEST(WgcGrabber, ClickHighlightPreviewCanReturnATextureOnTheConsumerDevice)
{
    auto region = primaryMonitorRegion();
    region.clickHighlight.enabled = true;
    if (!region.valid() || !capture::isWgcAvailable()) {
        GTEST_SKIP() << "No WGC desktop";
    }
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                &device, nullptr, &context))) {
        GTEST_SKIP() << "No D3D11 hardware device";
    }
    Microsoft::WRL::ComPtr<ID3D11Multithread> threading;
    ASSERT_TRUE(SUCCEEDED(context.As(&threading)));
    threading->SetMultithreadProtected(TRUE);

    capture::HydrocapWgcTarget target;
    target.monitor = capture::monitorForWgcRegion(region);
    auto grabber = capture::createWgcScreenGrabber(target);
    ASSERT_NE(grabber, nullptr);
    ASSERT_TRUE(grabber->setPreviewDevice(device.Get()));
    const auto prepared = grabber->prepare(region);
    if (!prepared.ok()) {
        GTEST_SKIP() << prepared.message();
    }
    capture::HydrocapGrabResult frame;
    for (int attempt = 0; attempt < 40; ++attempt) {
        const auto status = grabber->grab(region, frame);
        ASSERT_TRUE(status.ok()) << status.message();
        if (frame.previewView || countNonZeroBytes(frame) > 0) {
            break;
        }
        Sleep(10);
    }
    if (!frame.previewView && countNonZeroBytes(frame) == 0) {
        GTEST_SKIP() << "WGC did not deliver a desktop frame";
    }
    ASSERT_NE(frame.previewView, nullptr);
    EXPECT_EQ(frame.buffer, nullptr);
    Microsoft::WRL::ComPtr<ID3D11Device> owner;
    frame.previewView->GetDevice(&owner);
    EXPECT_EQ(owner.Get(), device.Get());
    grabber->release();
    Microsoft::WRL::ComPtr<ID3D11Resource> retained;
    frame.previewView->GetResource(&retained);
    EXPECT_NE(retained.Get(), nullptr);
}

TEST(WgcGrabber, GrabReturnsRealDesktopPixels)
{
    // 整条链的真实验证：这正是"DXGI 双显卡录出全黑"会失败、而 WGC 该成功的地方。
    if (!capture::isWgcAvailable()) {
        GTEST_SKIP() << "这个系统不提供 WGC（需要 Win10 1903+ 且未被策略关闭）";
    }

    const capture::HydrocapGrabRegion region = primaryMonitorRegion();
    if (!region.valid()) {
        GTEST_SKIP() << "拿不到主显示器尺寸";
    }

    capture::HydrocapWgcTarget target;
    target.monitor = capture::monitorForWgcRegion(region);
    auto grabber = capture::createWgcScreenGrabber(target);
    ASSERT_NE(grabber, nullptr);

    const HydrocapStatus prepared = grabber->prepare(region);
    if (!prepared.ok()) {
        GTEST_SKIP() << "这个会话抓不了屏：" << prepared.message();
    }

    capture::HydrocapGrabResult result;
    bool got = false;
    HydrocapStatus status{};
    // 首帧要等系统合成一次，宽限 2 秒；期间每次 grab 都可能还是空帧。
    for (int attempt = 0; attempt < 200 && !got; ++attempt) {
        status = grabber->grab(region, result);
        if (!status.ok()) {
            break;
        }
        got = result.buffer != nullptr && countNonZeroBytes(result) > 0;
        if (!got) {
            Sleep(10);
        }
    }
    ASSERT_TRUE(status.ok()) << status.message();
    ASSERT_TRUE(got) << "等了两秒仍是全零画面：要么没有交互桌面，要么后端真的没取到像素";

    // 输出契约：紧凑 BGRA，字节数必须正好等于 宽×4×高。
    ASSERT_NE(result.buffer, nullptr);
    EXPECT_EQ(result.buffer->size(),
              static_cast<std::size_t>(region.width) * 4U
                  * static_cast<std::size_t>(region.height));
    EXPECT_EQ(result.stride, static_cast<std::ptrdiff_t>(region.width) * 4);

    grabber->release();
}

TEST(WgcGrabber, PlacesNv12CaptureOnABlackCanvasBeforeReadback)
{
    auto region = primaryMonitorRegion();
    if (!region.valid() || !capture::isWgcAvailable()) {
        GTEST_SKIP() << "No WGC desktop";
    }
    region.targetWidth = 320;
    region.targetHeight = 180;
    region.targetPixelFormat = media::HydrocapPixelFormat::Nv12;
    region.captureCanvasPlacement = config::HydrocapCanvasPlacement{0.125, 0.25, 0.75, 0.5};
    capture::HydrocapWgcTarget target;
    target.monitor = capture::monitorForWgcRegion(region);
    auto grabber = capture::createWgcScreenGrabber(target);
    ASSERT_NE(grabber, nullptr);
    const auto prepared = grabber->prepare(region);
    if (!prepared.ok()) {
        GTEST_SKIP() << prepared.message();
    }

    capture::HydrocapGrabResult frame;
    for (int attempt = 0; attempt < 15 && !frame.captureCanvasPlaced; ++attempt) {
        ASSERT_TRUE(grabber->grab(region, frame).ok());
        if (!frame.captureCanvasPlaced) Sleep(10);
    }
    ASSERT_TRUE(frame.captureCanvasPlaced);
    ASSERT_NE(frame.buffer, nullptr);
    ASSERT_EQ(frame.pixelFormat, media::HydrocapPixelFormat::Nv12);
    ASSERT_EQ(frame.stride, 320);
    const auto* pixels = frame.buffer->data();
    for (const auto offset : {0, 100 * 320, 100 * 320 + 319, 179 * 320 + 160}) {
        EXPECT_NEAR(pixels[offset], 16, 1);
    }
    EXPECT_NEAR(pixels[320 * 180], 128, 1);
    EXPECT_NEAR(pixels[320 * 180 + 1], 128, 1);
}

LRESULT CALLBACK paintClipTestWindow(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message != WM_PAINT) {
        return DefWindowProcW(window, message, wparam, lparam);
    }
    PAINTSTRUCT paint{};
    const auto dc = BeginPaint(window, &paint);
    RECT client{};
    GetClientRect(window, &client);
    FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
    client.right /= 4;
    const auto red = CreateSolidBrush(RGB(255, 0, 0));
    FillRect(dc, &client, red);
    DeleteObject(red);
    EndPaint(window, &paint);
    return 0;
}

TEST(WgcGrabber, ClipsNv12CanvasPlacementWithoutSqueezingTheCapture)
{
    if (!capture::isWgcAvailable()) {
        GTEST_SKIP() << "No WGC desktop";
    }
    struct RestoreDpi {
        DPI_AWARENESS_CONTEXT previous;
        ~RestoreDpi() { if (previous) SetThreadDpiAwarenessContext(previous); }
    } dpi{SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)};
    if (!dpi.previous) {
        GTEST_SKIP() << "Cannot create a test window in physical pixels";
    }
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = &paintClipTestWindow;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpszClassName = L"hydrocap-wgc-clip-test";
    if (RegisterClassW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        GTEST_SKIP() << "Cannot register test window";
    }
    const auto destroyWindow = [](HWND hwnd) { DestroyWindow(hwnd); };
    std::unique_ptr<std::remove_pointer_t<HWND>, decltype(destroyWindow)> window{
        CreateWindowExW(WS_EX_TOPMOST, windowClass.lpszClassName, L"wgc-clip-test", WS_POPUP | WS_VISIBLE,
                       80, 80, 320, 160, nullptr, nullptr, windowClass.hInstance, nullptr), destroyWindow};
    if (!window) {
        GTEST_SKIP() << "Cannot create test window";
    }
    UpdateWindow(window.get());

    POINT origin{};
    ASSERT_TRUE(ClientToScreen(window.get(), &origin));
    capture::HydrocapGrabRegion region;
    region.x = origin.x;
    region.y = origin.y;
    region.width = region.targetWidth = 320;
    region.height = region.targetHeight = 160;
    region.targetPixelFormat = media::HydrocapPixelFormat::Nv12;
    capture::HydrocapWgcTarget target;
    target.window = window.get();
    auto grabber = capture::createWgcScreenGrabber(target);
    ASSERT_NE(grabber, nullptr);

    capture::HydrocapClickHotspot hotspot;
    for (const double x : {-1.0 / 320, -0.25, 0.75, 1.125}) {
        SCOPED_TRACE(x);
        const double y = x == 0.75 ? 0.75 : 0.25;
        region.captureCanvasPlacement = config::HydrocapCanvasPlacement{x, y, 0.75, 0.5};
        const auto status = grabber->prepare(region);
        if (!status.ok()) {
            GTEST_SKIP() << status.message();
        }
        if (x == -0.25) {
            region.clickHighlight = {true, 16, 5000, 0, 0, 0};
            region.clickHotspot = &hotspot;
            const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            // -80 + 240 × 0.75 = 100，光圈应和同一点的画面一起缩放及裁切。
            hotspot.noteClick({region.x + 240, region.y + 80, now - 60});
        }
        capture::HydrocapGrabResult frame;
        for (int i = 0; i < 15 && !frame.captureCanvasPlaced; ++i) {
            ASSERT_TRUE(grabber->grab(region, frame).ok());
            if (!frame.captureCanvasPlaced) Sleep(10);
        }
        ASSERT_TRUE(frame.captureCanvasPlaced);
        ASSERT_NE(frame.buffer, nullptr);
        const auto* row = frame.buffer->data() + (x == 0.75 ? 140 : 80) * frame.stride;
        if (x == -1.0 / 320) {
            EXPECT_NEAR(row[16], 82, 4);
            EXPECT_GT(row[80], 220);
            EXPECT_NEAR(row[244], 16, 1);
        } else if (x == -0.25) {
            EXPECT_GT(row[16], 220);
            EXPECT_GT(row[150], 220);
            EXPECT_NEAR(row[164], 16, 1);
            std::uint8_t darkest = 255;
            for (int dy = -14; dy <= 14; ++dy) {
                darkest = std::min(darkest, row[dy * frame.stride + 100]);
            }
            EXPECT_LT(darkest, 180);
            region.clickHighlight.enabled = false;
            region.clickHotspot = nullptr;
        } else if (x == 0.75) {
            EXPECT_NEAR(frame.buffer->data()[118 * frame.stride + 314], 16, 1);
            EXPECT_NEAR(row[238], 16, 1);
            EXPECT_NEAR(row[270], 82, 4);
            EXPECT_GT(row[314], 220);
        } else {
            const auto lumaSize = 320 * 160;
            const auto* pixels = frame.buffer->data();
            EXPECT_TRUE(std::all_of(pixels, pixels + lumaSize, [](auto y) { return y == 16; }));
            EXPECT_TRUE(std::all_of(pixels + lumaSize, pixels + lumaSize * 3 / 2, [](auto uv) { return uv == 128; }));
            capture::HydrocapGrabResult repeated;
            ASSERT_TRUE(grabber->grab(region, repeated).ok());
            EXPECT_EQ(repeated.buffer, frame.buffer);
        }
    }
}

TEST(WgcGrabber, FactoryPrefersWgcForTheWholeScreen)
{
    // Auto 的语义就是一整条降级链，顺序 WGC → DXGI → GDI。这台机器上 WGC 可用，
    // 所以 sourceId 必须报 wgc；报 ddi 说明顺序又回到了老的 DXGI 优先。
    if (!capture::isWgcAvailable()) {
        GTEST_SKIP() << "这个系统不提供 WGC";
    }
    const capture::HydrocapGrabRegion region = primaryMonitorRegion();
    if (!region.valid() || !capture::isWgcRegionSupported(region)) {
        GTEST_SKIP() << "当前屏幕布局走不了 WGC";
    }

    auto clock = capture::createSteadyClock();
    ASSERT_NE(clock, nullptr);
    const auto factory = capture::createWin32SourceFactory(*clock);

    config::HydrocapVideoTrackConfig track;
    track.captureBackend = config::HydrocapCaptureBackend::Auto;
    const auto created = factory->createVideoSource(track);
    ASSERT_TRUE(created.ok()) << created.status().message();
    EXPECT_EQ(created.value()->sourceId(), "wgc:primary")
        << "Auto 应该先试系统捕获，而不是先试会黑屏的桌面复制";
}

TEST(WgcGrabber, ForcedWgcIsHonoured)
{
    auto clock = capture::createSteadyClock();
    ASSERT_NE(clock, nullptr);
    const auto factory = capture::createWin32SourceFactory(*clock);

    config::HydrocapVideoTrackConfig track;
    track.captureBackend = config::HydrocapCaptureBackend::Wgc;
    const auto created = factory->createVideoSource(track);
    if (!capture::isWgcAvailable()) {
        ASSERT_FALSE(created.ok()) << "强制 WGC 却在系统不支持时造出了采集源";
        EXPECT_EQ(created.status().code(), HydrocapErrorCode::NotSupported);
        return;
    }
    ASSERT_TRUE(created.ok()) << created.status().message();
    EXPECT_EQ(created.value()->sourceId(), "wgc:primary");
}

TEST(WgcGrabber, CapturesOwnWindowClientAreaWithCorrectOffset)
{
    // 这条用例专门钉"客户区起点换算"：WGC 的捕获项是**整扇窗口**（含标题栏与边框），
    // 而要的画面从客户区开始。换算错了就会整体偏一个标题栏的高度——肉眼看是"画面往上
    // 串了一点"，报表上却一切正常。做法是给窗口客户区刷成纯色，再验证取到的帧是那个色。
    //
    // 敢在本进程内抓自己建的窗口：WGC 走 DWM 合成结果，不碰窗口的 GDI 后备，
    // 所以没有 `PrintWindow` 那条 0xC0000005 的坑（见 testwindowcapture.cpp 文件头）。
    if (!capture::isWgcAvailable()) {
        GTEST_SKIP() << "这个系统不提供 WGC";
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hbrBackground = CreateSolidBrush(RGB(0, 0, 255));
    wc.lpszClassName = L"hydrocap-wgc-own-window";
    if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        GTEST_SKIP() << "注册窗口类失败";
    }

    // 带标题栏的普通窗口：这样"整窗"与"客户区"才会差出一个非客户区，换算错误才暴露得出来。
    const HWND window = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"wgc-probe",
                                        WS_OVERLAPPEDWINDOW | WS_VISIBLE, 80, 80, 420, 320, nullptr,
                                        nullptr, GetModuleHandleW(nullptr), nullptr);
    if (window == nullptr) {
        GTEST_SKIP() << "当前会话建不出窗口（没有窗口站）";
    }

    RECT client{};
    RECT full{};
    GetClientRect(window, &client);
    GetWindowRect(window, &full);
    const int clientWidth = static_cast<int>(client.right - client.left);
    const int clientHeight = static_cast<int>(client.bottom - client.top);
    if (clientWidth == static_cast<int>(full.right - full.left)
        || clientHeight == static_cast<int>(full.bottom - full.top)) {
        DestroyWindow(window);
        GTEST_SKIP() << "这个窗口没有非客户区，区分不出整窗与客户区";
    }

    POINT clientOrigin{0, 0};
    ClientToScreen(window, &clientOrigin);

    capture::HydrocapGrabRegion region;
    region.x = clientOrigin.x;
    region.y = clientOrigin.y;
    region.width = clientWidth & ~1;
    region.height = clientHeight & ~1;

    capture::HydrocapWgcTarget target;
    target.window = window;
    auto grabber = capture::createWgcScreenGrabber(target);
    ASSERT_NE(grabber, nullptr);

    const HydrocapStatus prepared = grabber->prepare(region);
    if (!prepared.ok()) {
        DestroyWindow(window);
        GTEST_SKIP() << "这个会话抓不了窗口：" << prepared.message();
    }

    capture::HydrocapGrabResult result;
    bool got = false;
    HydrocapStatus status{};
    for (int attempt = 0; attempt < 100 && !got; ++attempt) {
        status = grabber->grab(region, result);
        if (!status.ok()) {
            break;
        }
        got = result.buffer != nullptr && countNonZeroBytes(result) > 0;
        if (!got) {
            Sleep(20);
        }
    }
    if (!status.ok()) {
        DestroyWindow(window);
        GTEST_SKIP() << "这个会话取不到窗口帧：" << status.message();
    }
    ASSERT_TRUE(got) << "等了两秒仍是全零画面";
    ASSERT_NE(result.buffer, nullptr);

    // 客户区被刷成纯蓝（RGB(0,0,255) → BGRA 里 B 分量最高）。取帧正中的像素验证：
    //   * 若是蓝色，说明裁的确实是客户区；
    //   * 若拿到的是标题栏区域，那里通常是主题色/白色，蓝色分量不会占主导。
    const int midX = region.width / 2;
    const int midY = region.height / 2;
    const std::uint8_t* pixel = result.buffer->data()
        + static_cast<std::ptrdiff_t>(midY) * result.stride + midX * 4;
    EXPECT_GT(static_cast<int>(pixel[0]), 180) << "客户区中心的 B 分量应该是满的（纯蓝背景）";
    EXPECT_LT(static_cast<int>(pixel[2]), 60) << "客户区中心的 R 分量应该接近 0";

    grabber->release();
    DestroyWindow(window);
}

TEST(WgcGrabber, ClientAreaStaysCorrectAfterWindowIsMoved)
{
    // 钉住"录窗口时窗口可以随便拖"这条性质：捕获项永远从窗口矩形左上角开始画，
    // 客户区比它往右下偏多少是常量，所以窗口纯平移后取到的仍应是客户区那块内容。
    // 这条是防止有人把偏移改成"记住绝对桌面坐标"——那样一拖窗口就整个串位。
    if (!capture::isWgcAvailable()) {
        GTEST_SKIP() << "这个系统不提供 WGC";
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hbrBackground = CreateSolidBrush(RGB(0, 0, 255));
    wc.lpszClassName = L"hydrocap-wgc-move-window";
    if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        GTEST_SKIP() << "注册窗口类失败";
    }

    // 避开屏幕左上角：移动前后都必须完整落在屏幕内，否则"留黑"逻辑会干扰判断。
    const HWND window = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"wgc-move",
                                        WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 360, 280,
                                        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (window == nullptr) {
        GTEST_SKIP() << "当前会话建不出窗口（没有窗口站）";
    }

    RECT client{};
    RECT full{};
    GetClientRect(window, &client);
    GetWindowRect(window, &full);
    const int clientWidth = static_cast<int>(client.right - client.left);
    const int clientHeight = static_cast<int>(client.bottom - client.top);
    if (clientWidth == static_cast<int>(full.right - full.left)
        || clientHeight == static_cast<int>(full.bottom - full.top)) {
        DestroyWindow(window);
        GTEST_SKIP() << "这个窗口没有非客户区，区分不出整窗与客户区";
    }

    POINT origin{0, 0};
    ClientToScreen(window, &origin);

    capture::HydrocapGrabRegion region;
    region.x = origin.x;
    region.y = origin.y;
    region.width = clientWidth & ~1;
    region.height = clientHeight & ~1;

    capture::HydrocapWgcTarget target;
    target.window = window;
    auto grabber = capture::createWgcScreenGrabber(target);
    ASSERT_NE(grabber, nullptr);

    const HydrocapStatus prepared = grabber->prepare(region);
    if (!prepared.ok()) {
        DestroyWindow(window);
        GTEST_SKIP() << "这个会话抓不了窗口：" << prepared.message();
    }

    // 取一帧，等它变成纯蓝（窗口刚显示时 DWM 可能还没画出背景）。
    const auto grabBlue = [&](capture::HydrocapGrabResult& out) -> bool {
        for (int attempt = 0; attempt < 100; ++attempt) {
            const HydrocapStatus status = grabber->grab(region, out);
            if (!status.ok()) {
                return false;
            }
            if (out.buffer == nullptr) {
                Sleep(20);
                continue;
            }
            const int midX = region.width / 2;
            const int midY = region.height / 2;
            const std::uint8_t* pixel =
                out.buffer->data() + static_cast<std::ptrdiff_t>(midY) * out.stride + midX * 4;
            if (pixel[0] > 180 && pixel[2] < 60) {
                return true;
            }
            Sleep(20);
        }
        return false;
    };

    capture::HydrocapGrabResult before;
    if (!grabBlue(before)) {
        grabber->release();
        DestroyWindow(window);
        GTEST_SKIP() << "移动前就没抓到纯蓝客户区，本机合成器可能不给静态窗口出新帧";
    }

    // 挪到一个明显不同的位置。捕获项是"跟随窗口"的，原点随之改变。
    ASSERT_NE(MoveWindow(window, 500, 380, 360, 280, TRUE), FALSE);
    Sleep(200);

    capture::HydrocapGrabResult after;
    EXPECT_TRUE(grabBlue(after)) << "窗口移动后画面不再是客户区内容——客户区偏移算错了";
    if (after.buffer != nullptr) {
        EXPECT_EQ(after.stride, static_cast<std::ptrdiff_t>(region.width) * 4);
    }

    grabber->release();
    DestroyWindow(window);
}

/**
 * @brief 请求缩放 + 开光圈时，后端应自己缩到目标尺寸并仍交 BGRA。
 *
 * @note 这条路径的意义是**把缩放留在 GPU 上**：交出去之前就已经是目标尺寸，
 *       会话层就不会再建 `HydrocapLibavScaler`，那段单线程 `sws_scale`（实测
 *       11~13 ms/帧）也就整个消失了。断言三件事：格式仍是 BGRA、行跨度按
 *       输出宽算（不是区域宽）、光圈按缩放比例画在画面中心附近。
 */
TEST(WgcGrabber, ScaledBgraWithHighlightDrawsTheRingAtOutputSize)
{
    const capture::HydrocapGrabRegion desktop = primaryMonitorRegion();
    if (!desktop.valid()) {
        GTEST_SKIP() << "拿不到主显示器尺寸";
    }

    capture::HydrocapGrabRegion region = desktop;
    const std::int32_t outWidth = std::max<std::int32_t>(64, desktop.width / 2);
    const std::int32_t outHeight = std::max<std::int32_t>(64, desktop.height / 2);
    region.targetWidth = outWidth;
    region.targetHeight = outHeight;
    region.targetPixelFormat = media::HydrocapPixelFormat::Bgra;
    region.clickHighlight.enabled = true;
    region.clickHighlight.radiusPx = 24;
    region.clickHighlight.durationMs = 5000;
    // 用一个屏幕上几乎不会出现的颜色，免得把桌面本身的像素当成画上去的圈。
    region.clickHighlight.red = 255;
    region.clickHighlight.green = 0;
    region.clickHighlight.blue = 255;
    region.clickHighlight.shadowRed = 0;
    region.clickHighlight.shadowGreen = 255;
    region.clickHighlight.shadowBlue = 0;

    capture::HydrocapClickHotspot hotspot;
    region.clickHotspot = &hotspot;
    // 点在区域中心：缩放之后它应该落在输出图的正中间偏一点。
    capture::HydrocapClickMark mark;
    mark.x = region.x + region.width / 2;
    mark.y = region.y + region.height / 2;
    mark.timeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();
    hotspot.noteClick(mark);

    capture::HydrocapWgcTarget target;
    target.monitor = capture::monitorForWgcRegion(region);
    auto grabber = capture::createWgcScreenGrabber(target);
    ASSERT_NE(grabber, nullptr);
    ASSERT_EQ(grabber->supportsPixelFormat(media::HydrocapPixelFormat::Nv12), true);
    ASSERT_TRUE(grabber->prepare(region).ok());

    capture::HydrocapGrabResult result;
    const std::int64_t deadline = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch())
                                      .count()
                              + 2000;
    bool painted = false;
    while (std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
               .count()
           < deadline) {
        const HydrocapStatus grabbed = grabber->grab(region, result);
        ASSERT_TRUE(grabbed.ok()) << grabbed.message();
        ASSERT_NE(result.buffer, nullptr);
        EXPECT_EQ(result.pixelFormat, media::HydrocapPixelFormat::Bgra);
        EXPECT_EQ(result.stride, static_cast<std::ptrdiff_t>(outWidth) * 4)
            << "行跨度必须按输出宽算：按区域宽算会让下游每行都错位";
        const std::size_t expected = static_cast<std::size_t>(outWidth) * 4U
                                   * static_cast<std::size_t>(outHeight);
        ASSERT_GE(result.buffer->size(), expected);

        const std::uint8_t* pixels = result.buffer->data();
        const std::int32_t centerX = outWidth / 2;
        const std::int32_t centerY = outHeight / 2;
        for (std::int32_t y = centerY - 24; y <= centerY + 24 && !painted; ++y) {
            for (std::int32_t x = centerX - 24; x <= centerX + 24 && !painted; ++x) {
                if (x < 0 || y < 0 || x >= outWidth || y >= outHeight) {
                    continue;
                }
                const std::uint8_t* pixel =
                    pixels + static_cast<std::size_t>(y) * static_cast<std::size_t>(outWidth) * 4U
                    + static_cast<std::size_t>(x) * 4U;
                if (pixel[1] < 40 && pixel[0] > 200 && pixel[2] > 200) {
                    painted = true;
                }
            }
        }
        if (painted) {
            break;
        }
        Sleep(20);
    }
    EXPECT_TRUE(painted) << "缩放后没在输出图中心附近找到光圈像素——圆心没按比例换算";

    grabber->release();
}

} // namespace
} // namespace hydrocap
