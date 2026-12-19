/**
 * @file testwindowcapture.cpp
 * @brief 窗口采集的后端契约：句柄解析、失效句柄的报错、窗口优先于屏幕字段。
 *
 * **为什么这里没有"真抓一帧像素"的用例**（写清楚，免得以后有人以为是漏了）：
 * 在本进程里用 `CreateWindowExW` 建一个窗口、再对它 `PrintWindow`，实测会把进程打崩
 * （0xC0000005）。用一段不含本项目任何代码的裸 Win32 脚本复现，同样崩；把窗口换成
 * `GetDesktopWindow()` 也一样崩——所以不是抓屏实现的问题，而是"本进程自己建的窗口 +
 * 同进程 `PrintWindow`"这个组合在 Windows 上的行为。
 *
 * 真实录制不走这条路：GUI 与 CLI 都是对**别的进程**的窗口抓，且跑在有消息循环的线程上。
 * 像素正确性因此由真机目视保证（见 `docs/02` §9.3），这里只钉不依赖 `PrintWindow` 的部分。
 */

#include "capture/hydrocapsteadyclock.h"
#include "capture/hydrocapwindowgrabber.h"
#include "capture/hydrocapwindowssourcefactory.h"

#include "hydrocap/config/hydrocaprecordingconfig.h"
#include "hydrocap/port/ihydrocapfactories.h"

#include <windows.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

namespace hydrocap {
namespace {

/**
 * @brief 只丢弃帧的测试出口：本用例只关心停止回调，不检查像素。
 */
class DiscardingVideoSink final : public port::IHydrocapVideoFrameSink {
public:
    /**
     * @brief 丢弃一帧。
     * @return 恒为成功。
     */
    HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame&) override { return {}; }
};

/**
 * @brief 把一个句柄写成配置里那种十进制字符串。
 * @param[in] window 窗口句柄。
 * @return 十进制文本。
 */
std::string windowIdOf(HWND window)
{
    return std::to_string(static_cast<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(window)));
}

/**
 * @brief 建一个立刻销毁的窗口，返回它的句柄字符串。
 * @return 已失效的句柄文本；建不出窗口（没有窗口站）时返回空串。
 * @note 只用来造"确定不存在"的句柄。不用假数字：句柄值的合法性只有系统说了算，
 *       而"刚被销毁"是唯一能保证它一定无效的办法。
 */
std::string makeDeadWindowId(const wchar_t* className)
{
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = className;
    (void)RegisterClassExW(&wc); // 重复注册返回 0 且 LASTERROR=CLASS_ALREADY_EXISTS，无妨

    const HWND doomed = CreateWindowExW(0, className, L"gone", WS_OVERLAPPEDWINDOW, 0, 0, 80, 60,
                                        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (doomed == nullptr) {
        return {};
    }
    const std::string id = windowIdOf(doomed);
    DestroyWindow(doomed);
    return id;
}

TEST(WindowCapture, NullHandleIsRejected)
{
    EXPECT_EQ(capture::createWindowScreenGrabber(nullptr), nullptr)
        << "空句柄应当在造后端这一步就挡掉，而不是等到 start() 再说";
}

TEST(WindowCapture, BackendIdentifiesItselfAsWindowPath)
{
    // 句柄的有效性要到 prepare()/grab() 才用，所以这里随便给一个非空值即可：
    // 本用例只验后端的自描述，不碰目标窗口。
    auto grabber = capture::createWindowScreenGrabber(reinterpret_cast<void*>(std::uintptr_t{1}));
    ASSERT_NE(grabber, nullptr);
    EXPECT_EQ(grabber->backendId(), "window");
    EXPECT_FALSE(grabber->accelerated()) << "PrintWindow 是 CPU 路径";
    EXPECT_TRUE(grabber->drawsClickHighlight()) << "窗口路径要能把点击光圈画进帧里";
}

TEST(WindowCapture, PrepareRejectsAnInvalidRegion)
{
    // 句柄故意给一个无效值：这里要钉的是**校验顺序**——参数错必须优先于"窗口没了"。
    // 反过来的话，用户填错了区域尺寸却被告知"要录的窗口已经不在了"，会去换窗口白折腾。
    auto grabber = capture::createWindowScreenGrabber(reinterpret_cast<void*>(
        static_cast<std::uintptr_t>(1)));
    ASSERT_NE(grabber, nullptr);

    capture::HydrocapGrabRegion region;
    region.width = 0;
    region.height = 100;
    EXPECT_EQ(grabber->prepare(region).code(), HydrocapErrorCode::InvalidArgument)
        << "宽为 0 是调用方的错，不该报成设备不可用";
}

TEST(WindowCapture, PrepareReportsADeadWindow)
{
    const std::string deadId = makeDeadWindowId(L"hydrocap-dead-window");
    if (deadId.empty()) {
        GTEST_SKIP() << "当前会话建不出窗口（没有窗口站）";
    }

    auto grabber = capture::createWindowScreenGrabber(reinterpret_cast<void*>(
        static_cast<std::uintptr_t>(std::stoull(deadId))));
    ASSERT_NE(grabber, nullptr) << "后端本身照常造得出来，失效是运行时事实";

    capture::HydrocapGrabRegion region;
    region.width = 80;
    region.height = 60;
    EXPECT_EQ(grabber->prepare(region).code(), HydrocapErrorCode::DeviceUnavailable)
        << "要录的窗口没了，含义是设备不可用，不是参数写错";
}

TEST(WindowCapture, FactoryUsesTheClientArea)
{
    // 录窗口时输出尺寸必须是**客户区**，不是整窗：整窗会把标题栏、左边白边、上面主题色边
    // 一起算进来。这里用真窗口的 GetClientRect 对一下源格式，不碰 PrintWindow。
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"hydrocap-client-area-window";
    (void)RegisterClassExW(&wc);

    const HWND window = CreateWindowExW(0, wc.lpszClassName, L"client", WS_OVERLAPPEDWINDOW,
                                        100, 100, 400, 300, nullptr, nullptr,
                                        GetModuleHandleW(nullptr), nullptr);
    if (window == nullptr) {
        GTEST_SKIP() << "当前会话建不出窗口（没有窗口站）";
    }

    RECT client{};
    RECT full{};
    ASSERT_NE(GetClientRect(window, &client), FALSE);
    ASSERT_NE(GetWindowRect(window, &full), FALSE);
    const int clientWidth = static_cast<int>(client.right - client.left);
    const int clientHeight = static_cast<int>(client.bottom - client.top);
    if (clientWidth == static_cast<int>(full.right - full.left)
        || clientHeight == static_cast<int>(full.bottom - full.top)) {
        DestroyWindow(window);
        GTEST_SKIP() << "这个窗口没有非客户区，区分不出整窗与客户区";
    }

    auto clock = capture::createSteadyClock();
    ASSERT_NE(clock, nullptr);
    const auto factory = capture::createWin32SourceFactory(*clock);

    config::HydrocapVideoTrackConfig track;
    track.windowId = windowIdOf(window);
    const auto created = factory->createVideoSource(track);
    ASSERT_TRUE(created.ok()) << created.status().message();
    const auto format = created.value()->format();
    EXPECT_EQ(format.width, clientWidth & ~1) << "窗口录制应只算客户区宽";
    EXPECT_EQ(format.height, clientHeight & ~1) << "窗口录制应只算客户区高";

    DestroyWindow(window);
}

TEST(WindowCapture, StopForwarderWaitsForStop)
{
    // 回归：工厂曾把 onStop 放在“生成停止回调”的那一刻直接调用。start() 只负责装钩子，
    // 这里提前卸掉，点击高亮会在录制开始前就失效；必须等 stop() 才调用。
    int startCalls = 0;
    int stopCalls = 0;
    capture::HydrocapClickHighlightHooks hooks;
    hooks.onStart = [&startCalls](capture::HydrocapClickHotspot&) {
        ++startCalls;
        return HydrocapStatus{};
    };
    hooks.onStop = [&stopCalls] { ++stopCalls; };

    auto clock = capture::createSteadyClock();
    ASSERT_NE(clock, nullptr);
    const auto factory = capture::createWin32SourceFactory(*clock, hooks);

    config::HydrocapVideoTrackConfig track;
    auto created = factory->createVideoSource(track);
    ASSERT_TRUE(created.ok()) << created.status().message();

    auto source = std::move(created.value());
    DiscardingVideoSink sink;
    const auto started = source->start(sink);
    ASSERT_TRUE(started.ok()) << started.message();
    EXPECT_EQ(startCalls, 1) << "start() 应该装上点击钩子";
    EXPECT_EQ(stopCalls, 0) << "start() 不能提前卸钩子";

    ASSERT_TRUE(source->stop().ok());
    EXPECT_EQ(stopCalls, 1) << "stop() 才应该卸钩子";
}

TEST(WindowCapture, FactoryRejectsADeadWindow)
{
    const std::string deadId = makeDeadWindowId(L"hydrocap-dead-window-factory");
    if (deadId.empty()) {
        GTEST_SKIP() << "当前会话建不出窗口（没有窗口站）";
    }

    auto clock = capture::createSteadyClock();
    ASSERT_NE(clock, nullptr);
    const auto factory = capture::createWin32SourceFactory(*clock);

    config::HydrocapVideoTrackConfig track;
    track.windowId = deadId;

    const auto created = factory->createVideoSource(track);
    ASSERT_FALSE(created.ok()) << "窗口没了还造出采集源，只会录到一片黑";
    EXPECT_EQ(created.status().code(), HydrocapErrorCode::DeviceUnavailable);
}

TEST(WindowCapture, FactoryRejectsAMalformedWindowId)
{
    auto clock = capture::createSteadyClock();
    ASSERT_NE(clock, nullptr);
    const auto factory = capture::createWin32SourceFactory(*clock);

    for (const char* bad : {"not-a-handle", "0", "123abc"}) {
        config::HydrocapVideoTrackConfig track;
        track.windowId = bad;
        const auto created = factory->createVideoSource(track);
        ASSERT_FALSE(created.ok()) << "坏句柄 " << bad << " 不该被当成一个窗口";
        EXPECT_EQ(created.status().code(), HydrocapErrorCode::DeviceUnavailable);
    }
}

TEST(WindowCapture, WindowTargetWinsOverScreenAndRegion)
{
    // 窗口优先：同时配了显示器与区域，只要 windowId 非空就以窗口为准。
    // 用一个已失效的句柄来区分两条路——退化成整屏的话会成功，走窗口这条路才会报错。
    const std::string deadId = makeDeadWindowId(L"hydrocap-dead-window-priority");
    if (deadId.empty()) {
        GTEST_SKIP() << "当前会话建不出窗口（没有窗口站）";
    }

    auto clock = capture::createSteadyClock();
    ASSERT_NE(clock, nullptr);
    const auto factory = capture::createWin32SourceFactory(*clock);

    config::HydrocapVideoTrackConfig track;
    track.deviceId = "monitor:0";
    track.regionEnabled = true;
    track.regionX = 0;
    track.regionY = 0;
    track.regionWidth = 320;
    track.regionHeight = 240;
    track.windowId = deadId;

    const auto created = factory->createVideoSource(track);
    ASSERT_FALSE(created.ok()) << "配了窗口还退化成区域，录出来的就不是用户点的那个窗口";
    EXPECT_EQ(created.status().code(), HydrocapErrorCode::DeviceUnavailable);
}

TEST(WindowCapture, ClickHighlightIsValidatedOnlyWhenEnabled)
{
    std::string reason;
    config::HydrocapRecordingConfig config;
    config.output.directory = "C:/Temp";

    // 关着的时候半径/时长为 0 不该拦住录制。
    config.video.clickHighlight = false;
    config.video.clickHighlightRadius = 0;
    config.video.clickHighlightDurationMs = 0;
    ASSERT_TRUE(config::validate(config, &reason)) << reason;

    // 开着就必须是正数，否则光圈根本画不出来。
    config.video.clickHighlight = true;
    EXPECT_FALSE(config::validate(config, &reason));
    EXPECT_NE(reason.find("半径"), std::string::npos) << reason;

    config.video.clickHighlightRadius = 36;
    EXPECT_FALSE(config::validate(config, &reason));
    EXPECT_NE(reason.find("时长"), std::string::npos) << reason;

    config.video.clickHighlightDurationMs = 500;
    EXPECT_TRUE(config::validate(config, &reason)) << reason;
}

TEST(WindowCapture, WindowIdTextIsParsedAsDecimalOrHexPrefix)
{
    // 纯算术，不依赖任何真窗口，所以能确定性断言"这段文本解成哪个数"。
    using capture::parseWindowHandleText;

    // 十进制是 GUI 写出去的官方口径。
    EXPECT_EQ(parseWindowHandleText("196717"), 196717U);
    // `0x` 前缀十六进制是手写配置时的方便写法。
    EXPECT_EQ(parseWindowHandleText("0x3006d"), 196717U);
    EXPECT_EQ(parseWindowHandleText("0X3006D"), 196717U);
}

TEST(WindowCapture, WindowIdTextRejectsLeadingZeroAsOctal)
{
    // 这条是整个用例组存在的理由：`strtoull(..., 0)` 会把 "0755" 解成八进制的 493。
    // 那个值是一个合法句柄值，于是"写错格式"变成"悄悄录另一个窗口"。
    using capture::parseWindowHandleText;

    // 现在的规则：按十进制解，"0755" 就是 755，与八进制的 493 不同。
    EXPECT_EQ(parseWindowHandleText("0755"), 755U);
    EXPECT_NE(parseWindowHandleText("0755"), 493U) << "被当成八进制解了，正是要排除的行为";
    EXPECT_EQ(parseWindowHandleText("0123"), 123U);
}

TEST(WindowCapture, WindowIdTextRejectsGarbage)
{
    using capture::parseWindowHandleText;

    EXPECT_EQ(parseWindowHandleText(""), 0U);
    EXPECT_EQ(parseWindowHandleText("not-a-handle"), 0U);
    EXPECT_EQ(parseWindowHandleText("123abc"), 0U) << "尾部有垃圾必须整段拒掉，不能截断成 123";
    EXPECT_EQ(parseWindowHandleText("0"), 0U) << "0 不是合法句柄值";
    EXPECT_EQ(parseWindowHandleText("0x"), 0U) << "只剩前缀没有数字";
    EXPECT_EQ(parseWindowHandleText("-1"), 0U) << "负号不该被当成合法句柄";
}

} // namespace
} // namespace hydrocap
