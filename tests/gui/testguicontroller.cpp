/**
 * @file testguicontroller.cpp
 * @brief GUI 会话控制器的状态机测试。
 *
 * 这一组用例针对的是"必须跑起来才看得见"的那类缺陷，全部来自真机复核：
 *   * `start()` 失败后，已经排队的 Preparing / onError / Failed 不能再送到界面
 *     （否则界面倒回"正在准备…"，并且多弹一个窗）；
 *   * 成功路径上状态必须是 Preparing → Recording 各一次，且顺序不能倒；
 *   * 录制锁只在录制期间持有——空闲时也得让 `--recover` 能跑；
 *   * 录制期失败只报一次，原因优先取 onError，取不到就退回 stop() 的返回值。
 *
 * 控制器里还有一条"保存线程存活期间不 reset m_session"的不变量，它是生命周期
 * 约束而不是可观测行为，靠代码结构（先 join 再 reset）保证，这里不做时序竞态测试。
 */

#include "guieventpump.h"
#include "guifakesession.h"

#include "gui/wpsrecsessioncontroller.h"
#include "ipc/wpsreclisessionfile.h"
#include "ipc/wpsreclisessionlock.h"
#include "runtime/wpsrecruntime.h"

#include <QApplication>
#include <QString>

#include <gtest/gtest.h>
#include <windows.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace {

using wpsrec::gui::WpsRecSessionController;
using wpsrec::port::WpsRecSessionState;
using wpsrec::test::pumpEvents;
using wpsrec::test::spinUntil;
using wpsrec::test::WpsRecFakeGuiSession;
using wpsrec::test::WpsRecFakeGuiSessionFactory;

/**
 * @brief 一个控制器 + 假工厂 + 信号记录器。
 *
 * 成员声明顺序即析构顺序的逆序：`controller` 必须比 `runtime` 先析构，
 * 所以 `runtime` 写在前面。
 */
struct Harness {
    explicit Harness(WpsRecFakeGuiSession::Mode mode)
        : factory(new WpsRecFakeGuiSessionFactory(mode))
    {
        runtime.sessions.reset(factory);
        controller = std::make_unique<WpsRecSessionController>(runtime);

        QObject::connect(controller.get(), &WpsRecSessionController::stateChanged,
                         [this](WpsRecSessionState state) { states.push_back(state); });
        QObject::connect(controller.get(), &WpsRecSessionController::failed,
                         [this](const QString& message) { errors.push_back(message); });
        QObject::connect(controller.get(), &WpsRecSessionController::finished,
                         [this](const QString& path) { outputs.push_back(path); });
    }

    /** @brief 一份最简配置；假会话不看它，只有真内核需要。 */
    [[nodiscard]] wpsrec::config::WpsRecRecordingConfig config() const
    {
        wpsrec::config::WpsRecRecordingConfig value;
        value.video.enabled = true;
        value.audio.enabled = false;
        return value;
    }

    wpsrec::runtime::WpsRecRuntime runtime;
    WpsRecFakeGuiSessionFactory* factory{nullptr}; /**< runtime 拥有，测试借用。 */
    std::unique_ptr<WpsRecSessionController> controller;
    std::vector<WpsRecSessionState> states;
    std::vector<QString> errors;
    std::vector<QString> outputs;
};

/**
 * @brief 判断会话记录文件此刻是否存在。
 * @return true 表示 session.json 还在。
 */
bool sessionRecordExists()
{
    std::error_code error;
    const bool exists = std::filesystem::exists(wpsrec::ipc::sessionFilePath(), error);
    return !error && exists;
}

// ── 1. prepare：倒计时前装配好，start 只负责起采集 ────────────────────
TEST(WpsRecGuiController, PrepareThenStartDoesNotReopenThePipeline)
{
    Harness harness(WpsRecFakeGuiSession::Mode::Succeed);

    ASSERT_TRUE(harness.controller->prepare(harness.config()).isEmpty());
    EXPECT_TRUE(harness.controller->isBusy()) << "prepare 成功后设备/编码器已被占住";
    ASSERT_NE(harness.factory->last(), nullptr);
    EXPECT_EQ(harness.factory->last()->prepareCalls(), 1);
    EXPECT_EQ(harness.factory->last()->startCalls(), 0);

    ASSERT_TRUE(harness.controller->start(harness.config()).isEmpty());
    pumpEvents();

    EXPECT_EQ(harness.factory->last()->prepareCalls(), 1) << "start 不能重新 prepare 一次";
    EXPECT_EQ(harness.factory->last()->startCalls(), 1);
    EXPECT_TRUE(harness.controller->isBusy());
}

TEST(WpsRecGuiController, DiscardPreparedReleasesTheLockWithoutStarting)
{
    Harness harness(WpsRecFakeGuiSession::Mode::Succeed);

    ASSERT_TRUE(harness.controller->prepare(harness.config()).isEmpty());
    harness.controller->discardPrepared();

    EXPECT_FALSE(harness.controller->isBusy());
    wpsrec::ipc::WpsRecSessionLock probe;
    EXPECT_EQ(probe.acquire(), wpsrec::ipc::WpsRecSessionLock::Outcome::Acquired)
        << "取消倒计时后必须放掉录制锁，否则下一次开始会被自己挡住";
}

TEST(WpsRecGuiController, PreparedStartFailureRemovesThePartialFile)
{
    Harness harness(WpsRecFakeGuiSession::Mode::FailOnStart);
    const std::filesystem::path partial = "fake-output.mp4.part";
    {
        std::ofstream header(partial, std::ios::binary);
        ASSERT_TRUE(header.good()) << "先把 prepare() 会建出的 .part 文件头放好";
        header << "header";
    }
    ASSERT_TRUE(std::filesystem::exists(partial));

    ASSERT_TRUE(harness.controller->prepare(harness.config()).isEmpty());
    const QString error = harness.controller->start(harness.config());

    EXPECT_FALSE(error.isEmpty()) << "起采集失败必须由返回值报出原因";
    EXPECT_FALSE(std::filesystem::exists(partial))
        << "prepare 阶段建出的空 .part 不能在 start 失败后留在目录里";
    EXPECT_FALSE(harness.controller->isBusy());
    std::error_code ignored;
    std::filesystem::remove(partial, ignored);
}

// ── 2. start 失败：不许留下任何排队事件 ────────────────────────────────
TEST(WpsRecGuiController, StartFailureLeavesNoQueuedEvents)
{
    Harness harness(WpsRecFakeGuiSession::Mode::FailOnStart);

    const QString error = harness.controller->start(harness.config());
    pumpEvents();

    EXPECT_FALSE(error.isEmpty()) << "开始失败必须由返回值报出原因";
    EXPECT_TRUE(harness.states.empty())
        << "失败的 start 不该把界面推到 Preparing/Failed——那会让状态倒退并多弹一个窗";
    EXPECT_TRUE(harness.errors.empty()) << "开始失败只报一次，不能既返回字符串又发 failed";
    EXPECT_FALSE(harness.controller->isBusy());

    // 锁必须已经放掉，否则用户修好目录后再点"开始"会一直报"上一次录制还在保存，请稍候"。
    wpsrec::ipc::WpsRecSessionLock probe;
    EXPECT_EQ(probe.acquire(), wpsrec::ipc::WpsRecSessionLock::Outcome::Acquired);
}

// ── 2. 成功路径：Preparing → Recording，各一次且顺序正确 ──────────────
TEST(WpsRecGuiController, StartEmitsPreparingThenRecordingExactlyOnce)
{
    Harness harness(WpsRecFakeGuiSession::Mode::Succeed);

    ASSERT_TRUE(harness.controller->start(harness.config()).isEmpty());
    pumpEvents();

    ASSERT_EQ(harness.states.size(), 2u) << "首次状态只由回调给出，控制器不该补发一次";
    EXPECT_EQ(harness.states[0], WpsRecSessionState::Preparing);
    EXPECT_EQ(harness.states[1], WpsRecSessionState::Recording);
    EXPECT_TRUE(harness.controller->isBusy());
    EXPECT_TRUE(sessionRecordExists()) << "录制期间 --status 要能读到同一条记录";
}

// ── 3. 停止：Finalizing → Completed，发一次 finished，锁与记录都清掉 ──
TEST(WpsRecGuiController, StopFinalizesEmitsOnceAndReleasesLock)
{
    Harness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.controller->start(harness.config()).isEmpty());
    pumpEvents();

    harness.controller->stop();
    ASSERT_TRUE(spinUntil([&] { return !harness.outputs.empty(); })) << "保存没有完成";
    pumpEvents();

    ASSERT_EQ(harness.outputs.size(), 1u);
    EXPECT_TRUE(harness.errors.empty());
    ASSERT_GE(harness.states.size(), 4u);
    EXPECT_EQ(harness.states[harness.states.size() - 2], WpsRecSessionState::Finalizing);
    EXPECT_EQ(harness.states.back(), WpsRecSessionState::Completed);
    EXPECT_FALSE(harness.controller->isBusy());
    EXPECT_FALSE(sessionRecordExists());

    {
        wpsrec::ipc::WpsRecSessionLock probe;
        EXPECT_EQ(probe.acquire(), wpsrec::ipc::WpsRecSessionLock::Outcome::Acquired)
            << "空闲的 GUI 不能占着录制锁，否则 --record/--recover 全被挡死";
    }

    // 同一个控制器要能接着录第二次（会话重建）。
    ASSERT_TRUE(harness.controller->start(harness.config()).isEmpty());
    pumpEvents();
    EXPECT_TRUE(harness.controller->isBusy());
    EXPECT_EQ(harness.factory->created(), 2);
}

// ── 4. 锁被占时根本不造会话 ───────────────────────────────────────────
TEST(WpsRecGuiController, StartReportsBusyWithoutCreatingSession)
{
    wpsrec::ipc::WpsRecSessionLock held;
    ASSERT_EQ(held.acquire(), wpsrec::ipc::WpsRecSessionLock::Outcome::Acquired);

    Harness harness(WpsRecFakeGuiSession::Mode::Succeed);
    const QString error = harness.controller->start(harness.config());
    pumpEvents();

    EXPECT_FALSE(error.isEmpty());
    EXPECT_EQ(harness.factory->created(), 0) << "锁被占时不该先开设备再报错";
    EXPECT_TRUE(harness.states.empty());
    EXPECT_FALSE(harness.controller->isBusy());
}

// ── 5. 录制期失败：只报一次，原因取 onError ───────────────────────────
TEST(WpsRecGuiController, MidRecordingFailureReportsOnce)
{
    Harness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.controller->start(harness.config()).isEmpty());
    pumpEvents();

    ASSERT_NE(harness.factory->last(), nullptr);
    harness.factory->last()->failNow(
        wpsrec::WpsRecStatus{wpsrec::WpsRecErrorCode::IoError, "fake: 磁盘写满"});

    // 失败后的 teardown 现在跑在后台线程，failed 要等它回来才发。
    ASSERT_TRUE(spinUntil([&] { return !harness.errors.empty(); })) << "失败没有报到界面";

    ASSERT_EQ(harness.errors.size(), 1u) << "失败只能报一次；多发一次就是两个弹窗";
    EXPECT_EQ(harness.errors.front().toStdString(), std::string("fake: 磁盘写满"));
    EXPECT_FALSE(harness.controller->isBusy());
    EXPECT_FALSE(sessionRecordExists());

    wpsrec::ipc::WpsRecSessionLock probe;
    EXPECT_EQ(probe.acquire(), wpsrec::ipc::WpsRecSessionLock::Outcome::Acquired);
}

// ── 6. onError 没送到时，用 stop() 的首个错误补上原因 ─────────────────
TEST(WpsRecGuiController, MidRecordingFailureFallsBackToStopStatus)
{
    Harness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.controller->start(harness.config()).isEmpty());
    pumpEvents();

    ASSERT_NE(harness.factory->last(), nullptr);
    harness.factory->last()->failNow(
        wpsrec::WpsRecStatus{wpsrec::WpsRecErrorCode::IoError, "fake: 首个错误在 stop() 里"},
        /*reportError=*/false);

    ASSERT_TRUE(spinUntil([&] { return !harness.errors.empty(); }));

    ASSERT_EQ(harness.errors.size(), 1u);
    EXPECT_EQ(harness.errors.front().toStdString(), std::string("fake: 首个错误在 stop() 里"))
        << "onError 缺席时不能退化成一句笼统的'录制过程中出错'";
}

// ── 7. 保存很快时，记录取的是回调带来的状态，不是现读的会话状态 ──────────
TEST(WpsRecGuiController, StopPublishesCallbackStateNotLiveSessionState)
{
    Harness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.controller->start(harness.config()).isEmpty());
    pumpEvents();

    WpsRecFakeGuiSession* session = harness.factory->last();
    ASSERT_NE(session, nullptr);
    session->blockNextStop();

    harness.controller->stop();
    ASSERT_TRUE(session->waitStopEntered()) << "控制器没有派出保存线程";

    // 前提：内核发完 Finalizing 就 transition(Completed)，此刻会话已经是 Completed，
    // 而 Finalizing 那条事件还压在 UI 队列里。记录若去读 state()，会写成 completed。
    ASSERT_EQ(session->state(), WpsRecSessionState::Completed);

    // stop() 一进来就停了 poll 定时器，此后状态只能由状态回调写进记录。
    const bool published = spinUntil([&] {
        wpsrec::ipc::WpsRecSessionRecord record;
        return wpsrec::ipc::readSessionRecord(wpsrec::ipc::sessionFilePath(), record)
               && record.state == "finalizing";
    });
    EXPECT_TRUE(published)
        << "界面在保存，记录却不是 finalizing——八成是写了 m_session->state() 的当前值";

    session->releaseStop();
    ASSERT_TRUE(spinUntil([&] { return !harness.outputs.empty(); }));
    EXPECT_FALSE(sessionRecordExists()) << "保存完成后记录要删掉";
}

// ── 8. 空闲的 GUI 关窗，不许删别人（CLI 前台录制）写的记录 ──────────────
TEST(WpsRecGuiController, ShutdownLeavesForeignSessionRecordAlone)
{
    // 模拟"CLI 前台正在录"：磁盘上有一条记录，而本进程一次录制都没开过。
    wpsrec::ipc::WpsRecSessionRecord foreign;
    foreign.pid = wpsrec::ipc::currentProcessId();
    foreign.output = std::filesystem::path{L"cli-is-recording.mp4"};
    foreign.state = "recording";
    foreign.foreground = true;
    ASSERT_TRUE(wpsrec::ipc::writeSessionRecord(wpsrec::ipc::sessionFilePath(), foreign).ok());

    {
        Harness harness(WpsRecFakeGuiSession::Mode::Succeed);
        pumpEvents();
    } // 析构 → shutdown()，与用户直接关掉 GUI 走同一条路径

    wpsrec::ipc::WpsRecSessionRecord after;
    ASSERT_TRUE(wpsrec::ipc::readSessionRecord(wpsrec::ipc::sessionFilePath(), after))
        << "没录过东西的 GUI 关窗，删掉了 CLI 正在用的 session.json";
    EXPECT_EQ(after.pid, foreign.pid);
    EXPECT_EQ(after.state, std::string("recording"));

    wpsrec::ipc::removeSessionRecord(wpsrec::ipc::sessionFilePath());
}

// ── 9. 失败后的 teardown 不许压在 UI 线程上 ───────────────────────────
TEST(WpsRecGuiController, FailureTeardownRunsOffUiThread)
{
    Harness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.controller->start(harness.config()).isEmpty());
    pumpEvents();

    WpsRecFakeGuiSession* session = harness.factory->last();
    ASSERT_NE(session, nullptr);

    // 真内核在失败态下的 stop() 走 teardown()：join 两条采集线程、关两个编码器、
    // abort 封装器——全是同步等待，和正常停止同一类。按住这一步，看它会不会把
    // UI 线程一起拦住。
    session->blockNextStop();
    const auto began = std::chrono::steady_clock::now();
    session->failNow(wpsrec::WpsRecStatus{wpsrec::WpsRecErrorCode::IoError, "fake: 磁盘写满"});
    pumpEvents(); // 处理 Failed 那条事件；如果 teardown 在 UI 线程上，这里会卡住
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - began);

    EXPECT_LT(waited.count(), 200)
        << "失败后的 teardown 压在了 UI 线程上（正常停止是放后台的），实际卡了 "
        << waited.count() << " ms";
    EXPECT_TRUE(harness.errors.empty()) << "teardown 还没做完就报 failed：用户会先看到失败提示，"
                                           "再撞上「上一次录制还在保存，请稍候」";

    session->releaseStop();
    ASSERT_TRUE(spinUntil([&] { return !harness.errors.empty(); })) << "teardown 结束后要报一次 failed";
    EXPECT_EQ(harness.errors.front().toStdString(), std::string("fake: 磁盘写满"));
    EXPECT_FALSE(harness.controller->isBusy());

    wpsrec::ipc::WpsRecSessionLock probe;
    EXPECT_EQ(probe.acquire(), wpsrec::ipc::WpsRecSessionLock::Outcome::Acquired)
        << "报完 failed 之后锁必须已经放掉";
}

} // namespace

/**
 * @brief 测试入口：先建 QApplication，再跑 gtest。
 *
 * 用 QApplication 而不是 QCoreApplication：`testguimainwindow.cpp` 的用例要构造
 * QWidget 与 QMessageBox，只有 QCoreApplication 起不来。控制器那几条只用到事件
 * 循环，QApplication 是它的子类，完全覆盖。
 *
 * 平台插件（qwindows.dll）由 CMake 里的 windeployqt 步骤部署到本 exe 旁边。
 */
int main(int argc, char** argv)
{
    // 界面测试默认离屏运行；需要验证 Win32 事件/真实窗口行为的用例可以显式
    // 用 WPSREC_GUI_TEST_PLATFORM=windows 在桌面上单独跑（不要作为默认）。
    const QByteArray platform = qgetenv("WPSREC_GUI_TEST_PLATFORM");
    qputenv("QT_QPA_PLATFORM",
            platform.isEmpty() ? QByteArrayLiteral("offscreen") : platform);
    // 离屏插件用 FreeType 字体库，Windows 上不会自己找系统字体；不指定目录时
    // 所有文字都会退化成同一个方框，按键帽等文字相关的断言就没法区分内容。
    if (qEnvironmentVariableIsEmpty("QT_QPA_FONTDIR")) {
        wchar_t windowsDir[MAX_PATH]{};
        const UINT length = GetWindowsDirectoryW(windowsDir, MAX_PATH);
        if (length > 0 && length < MAX_PATH) {
            const std::filesystem::path fonts = std::filesystem::path{windowsDir} / L"Fonts";
            qputenv("QT_QPA_FONTDIR", QString::fromWCharArray(fonts.c_str()).toLocal8Bit());
        }
    }
    QApplication app(argc, argv);

    // session.json 指到临时目录：测试不该覆盖用户真正在用的那一条记录。
    wchar_t tempRoot[MAX_PATH]{};
    if (GetTempPathW(MAX_PATH, tempRoot) > 0) {
        const std::filesystem::path directory =
            std::filesystem::path{tempRoot}
            / (std::string{"wpsrec_gui_test_"} + std::to_string(GetCurrentProcessId()));
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (!error) {
            SetEnvironmentVariableW(L"LOCALAPPDATA", directory.c_str());
        }
    }

    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
