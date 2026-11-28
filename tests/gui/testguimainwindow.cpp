/**
 * @file testguimainwindow.cpp
 * @brief 主窗口这一层的用例：控件使能、状态文案、成品展示、弹框数量。
 *
 * 与 `testguicontroller.cpp` 的分工：那边测"事件该不该送到界面"（靠信号记录器），
 * 这边测"送到之后界面长什么样"（只能看控件本身）。这些正是上一轮只能靠临时探针 +
 * UI 自动化手工验证的部分。
 *
 * 两条约定：
 *   * **不 show() 窗口**。`setEnabled` / `setText` / `hide` 都不依赖可见性，断言可见性
 *     用 `isHidden()`（它反映"显式隐藏"，与父窗口是否显示无关）。真 show 会让窗口在
 *     桌面上闪，还会把点击塞进真实的窗口消息队列。
 *   * **弹框必须有人关**。`QMessageBox::warning` 是同步阻塞的，用例里先用
 *     `WpsRecMessageBoxCloser` 挂一个定时器，框一出现就点掉并记下正文；否则测试会一直
 *     卡在模态循环里。
 */

#include "guieventpump.h"
#include "guifakesession.h"

#include "gui/wpsrecmainwindow.h"
#include "gui/wpsrecsettingsstore.h"
#include "runtime/wpsrecruntime.h"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QRect>
#include <QPushButton>
#include <QSpinBox>
#include <QString>
#include <QSystemTrayIcon>
#include <QTemporaryDir>
#include <QTimer>

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace {

using wpsrec::gui::WpsRecMainWindow;
using wpsrec::test::pumpEvents;
using wpsrec::test::spinUntil;
using wpsrec::test::WpsRecFakeGuiSession;
using wpsrec::test::WpsRecFakeGuiSessionFactory;

/**
 * @brief 自动点掉接下来弹出的模态消息框。
 *
 * 每 10 ms 检查一次有没有模态框；有就按构造时指定的答案处理，并把正文留下来。
 * 定时器在 `QMessageBox::exec()` 的嵌套事件循环里照样跑，所以能在调用方阻塞期间生效。
 */
class WpsRecMessageBoxCloser {
public:
    /**
     * @brief 构造并启动监听。
     * @param[in] answer 要点哪个按钮；`NoButton` 表示直接 `close()`（等价于 Esc /
     *                   右上角关闭，`QMessageBox::question` 会返回它的默认按钮）。
     */
    explicit WpsRecMessageBoxCloser(QMessageBox::StandardButton answer = QMessageBox::NoButton)
        : m_answer(answer)
    {
        m_timer.setInterval(10);
        QObject::connect(&m_timer, &QTimer::timeout, [this] { dismissOne(); });
        m_timer.start();
    }

    /** @brief 已经点掉的框的正文，按出现顺序。 */
    [[nodiscard]] const std::vector<QString>& texts() const noexcept { return m_texts; }

private:
    void dismissOne()
    {
        auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (box == nullptr) {
            return;
        }
        m_texts.push_back(box->text());

        if (m_answer != QMessageBox::NoButton) {
            if (auto* button = box->button(m_answer); button != nullptr) {
                button->click();
                return;
            }
        }
        box->close();
    }

    QMessageBox::StandardButton m_answer;
    QTimer m_timer;
    std::vector<QString> m_texts;
};

/**
 * @brief 一个主窗口 + 假工厂 + 已经取好的控件指针。
 *
 * 成员声明顺序即析构的逆序：`window` 必须比 `runtime` 先析构，所以 `runtime` 写在前面。
 */
struct WindowHarness {
    /**
     * @brief 点击热点表。
     * @note 声明在 `window` 之前：窗口借用它，必须比窗口活得久。里面不会被填任何东西——
     *       钩子是要真鼠标事件才写它的，而且窗口自己就负责 attach/detach，不去碰它。
     */
    wpsrec::capture::WpsRecClickHotspot clickHotspot;

    explicit WindowHarness(WpsRecFakeGuiSession::Mode mode, const QString& settingsPath = QString())
        : factory(new WpsRecFakeGuiSessionFactory(mode))
    {
        runtime.sessions.reset(factory);

        // 参数文件默认落在本对象的临时目录里：用例不该读写本机真正的 settings.ini，
        // 否则"上一个用例改过的参数"会变成下一个用例的初始状态。
        // 传同一个路径给两个 harness，就能模拟"关掉程序再打开"。
        settingsFilePath = settingsPath.isEmpty()
                               ? tempDir.filePath(QStringLiteral("settings.ini"))
                               : settingsPath;
        // 与入口一样：先读一次盘，再把结果交给窗口（窗口自己不再读）。
        wpsrec::gui::WpsRecSettingsStore store(settingsFilePath);
        wpsrec::gui::WpsRecLoadedSettings loaded;
        loaded.settings = store.load();
        loaded.error = store.lastError();
        window = std::make_unique<WpsRecMainWindow>(runtime, store, loaded, clickHotspot);

        // 控件都是窗口的私有成员，只能靠 objectName 找。找不到说明界面结构变了、
        // 用例该跟着改——所以在这里统一检查一次，失败时下面的用例会直接 ASSERT 掉。
        start = require<QPushButton>(QStringLiteral("startButton"));
        stop = require<QPushButton>(QStringLiteral("stopButton"));
        pause = require<QPushButton>(QStringLiteral("pauseButton"));
        browse = require<QPushButton>(QStringLiteral("browseButton"));
        openFolder = require<QPushButton>(QStringLiteral("openFolderButton"));
        directoryEdit = require<QLineEdit>(QStringLiteral("directoryEdit"));
        stateDot = require<QLabel>(QStringLiteral("stateDot"));
        stateText = require<QLabel>(QStringLiteral("stateText"));
        elapsed = require<QLabel>(QStringLiteral("elapsedLabel"));
        metrics = require<QLabel>(QStringLiteral("metricsLabel"));
        result = require<QLabel>(QStringLiteral("resultLabel"));
        resolution = require<QLabel>(QStringLiteral("resolutionLabel"));
    }

    /** @brief 十个控件是否都找到了。 */
    [[nodiscard]] bool ready() const noexcept
    {
        return start != nullptr && stop != nullptr && pause != nullptr && browse != nullptr
               && openFolder != nullptr
               && directoryEdit != nullptr && stateDot != nullptr && stateText != nullptr
               && elapsed != nullptr && metrics != nullptr && result != nullptr;
    }

    template <typename T>
    [[nodiscard]] T* require(const QString& name) const
    {
        T* widget = window->findChild<T*>(name);
        EXPECT_NE(widget, nullptr) << "主窗口里找不到控件 " << name.toStdString();
        return widget;
    }

    wpsrec::runtime::WpsRecRuntime runtime;
    WpsRecFakeGuiSessionFactory* factory{nullptr}; /**< runtime 拥有，测试借用。 */
    QTemporaryDir tempDir;                         /**< 参数文件的家；传了外部路径时它空着。 */
    QString settingsFilePath;                      /**< 实际传给窗口的配置文件路径。 */
    std::unique_ptr<WpsRecMainWindow> window;

    QPushButton* start{nullptr};
    QPushButton* stop{nullptr};
    QPushButton* pause{nullptr};
    QPushButton* browse{nullptr};
    QPushButton* openFolder{nullptr};
    QLineEdit* directoryEdit{nullptr};
    QLabel* stateDot{nullptr};
    QLabel* stateText{nullptr};
    QLabel* elapsed{nullptr};
    QLabel* metrics{nullptr};
    QLabel* result{nullptr};
    QLabel* resolution{nullptr};
};

/**
 * @brief 造一组有辨识度的统计值。
 * @param[in] elapsedMs 已录制毫秒数。
 * @param[in] frames    已写帧数。
 * @return 统计值。
 */
wpsrec::port::WpsRecSessionStats statsOf(long long elapsedMs, std::uint64_t frames)
{
    wpsrec::port::WpsRecSessionStats stats;
    stats.elapsed = std::chrono::duration_cast<wpsrec::media::WpsRecMediaTime>(
        std::chrono::milliseconds(elapsedMs));
    stats.frameCount = frames;
    stats.droppedFrames = 3;
    stats.bytesWritten = 5ull * 1024ull * 1024ull;
    stats.fps = 29.8;
    return stats;
}

// ── 1. 初始：就绪，只有"开始"能点 ──────────────────────────────────────
TEST(WpsRecGuiWindow, StartsIdleWithOnlyStartEnabled)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    EXPECT_EQ(harness.stateText->text(), QStringLiteral("就绪"));
    EXPECT_TRUE(harness.start->isEnabled());
    EXPECT_FALSE(harness.stop->isEnabled()) << "还没开始录制，停止不该能点";
    EXPECT_TRUE(harness.directoryEdit->isEnabled());
    EXPECT_TRUE(harness.browse->isEnabled());
    EXPECT_TRUE(harness.openFolder->isHidden()) << "没有成品，不给'打开文件夹'";
    EXPECT_TRUE(harness.result->isHidden());
    EXPECT_EQ(harness.window->windowTitle(), QStringLiteral("wpsrecorder — 屏幕录制"));
    EXPECT_TRUE(harness.stateDot->styleSheet().contains(QStringLiteral("#9e9e9e")))
        << "就绪状态灯应当是灰色";
}

// ── 2. 点开始：输入被锁，状态与标题都转成录制中 ────────────────────────
TEST(WpsRecGuiWindow, StartLocksInputsAndShowsRecording)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.start->click();
    pumpEvents();

    EXPECT_EQ(harness.stateText->text(), QStringLiteral("正在录制"));
    EXPECT_FALSE(harness.start->isEnabled()) << "录制中不能再点开始";
    EXPECT_TRUE(harness.stop->isEnabled());
    EXPECT_FALSE(harness.directoryEdit->isEnabled()) << "录制中改目录只会误导用户";
    EXPECT_FALSE(harness.browse->isEnabled());
    EXPECT_EQ(harness.window->windowTitle(), QStringLiteral("wpsrecorder — 正在录制"));
    EXPECT_TRUE(harness.stateDot->styleSheet().contains(QStringLiteral("#e53935")));
}

// ── 3. 计时与指标跟着会话统计走 ────────────────────────────────────────
TEST(WpsRecGuiWindow, ElapsedAndMetricsFollowSessionStats)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.start->click();
    pumpEvents();
    ASSERT_NE(harness.factory->last(), nullptr);

    harness.factory->last()->setStats(statsOf(65'500, 120));

    ASSERT_TRUE(spinUntil([&] { return harness.elapsed->text() != QStringLiteral("00:00:00"); }))
        << "200 ms 的 poll 没有把计时刷出来";
    EXPECT_EQ(harness.elapsed->text(), QStringLiteral("00:01:05"));
    EXPECT_EQ(harness.metrics->text(), QStringLiteral("帧 120 · 丢帧 3 · 5.0 MB · 29.8 fps"));
}

// ── 4. 停止后展示成品，统计行不被"正在收尾"卡住 ────────────────────────
TEST(WpsRecGuiWindow, StopShowsResultAndRestoresMetrics)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.start->click();
    pumpEvents();
    ASSERT_NE(harness.factory->last(), nullptr);

    harness.factory->last()->setStats(statsOf(12'000, 88));
    ASSERT_TRUE(spinUntil([&] { return harness.metrics->text().contains(QStringLiteral("88")); }));
    const QString beforeStop = harness.metrics->text();

    harness.stop->click();
    // stopRecording() 同步把那一行改成收尾提示；这条提示不能在收尾结束后留在屏幕上。
    EXPECT_EQ(harness.metrics->text(), QStringLiteral("正在收尾，请稍候…"));

    ASSERT_TRUE(spinUntil([&] { return !harness.result->isHidden(); })) << "收尾没有走到 onFinished";

    EXPECT_FALSE(harness.openFolder->isHidden());
    EXPECT_TRUE(harness.result->text().contains(QStringLiteral("fake-output.mp4")));
    EXPECT_EQ(harness.metrics->text(), beforeStop) << "收尾结束后要换回最后一组统计";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("已完成"));
    EXPECT_TRUE(harness.start->isEnabled());
    EXPECT_FALSE(harness.stop->isEnabled());
    EXPECT_TRUE(harness.directoryEdit->isEnabled());
    EXPECT_EQ(harness.window->windowTitle(), QStringLiteral("wpsrecorder — 屏幕录制"));
}

// ── 5. 开始失败：只弹一个框，界面回到就绪 ──────────────────────────────
TEST(WpsRecGuiWindow, StartFailureReturnsToIdleWithOneWarning)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::FailOnStart);
    ASSERT_TRUE(harness.ready());

    WpsRecMessageBoxCloser closer;
    harness.start->click();
    pumpEvents(12);

    ASSERT_EQ(closer.texts().size(), 1u) << "开始失败只该弹一个框（曾经会弹两个）";
    EXPECT_EQ(closer.texts().front(), QStringLiteral("fake: 输出目录不可写（start 阶段失败）"));
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("就绪")) << "失败的 start 不该把状态留在准备中";
    EXPECT_TRUE(harness.start->isEnabled());
    EXPECT_FALSE(harness.stop->isEnabled());
    EXPECT_TRUE(harness.directoryEdit->isEnabled());
}

// ── 6. 目录建不出来：提示，且根本不建会话 ──────────────────────────────
TEST(WpsRecGuiWindow, DirectoryFailureWarnsWithoutCreatingSession)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    // 拿一个普通文件当父路径：`mkpath` 在"父级是文件"时必然失败，比赌一个不存在的
    // 盘符可靠（盘符可能被 SUBST / 网络映射占着）。
    std::error_code ec;
    const std::filesystem::path blocker =
        std::filesystem::temp_directory_path(ec) / "wpsrec_gui_blocker_file";
    if (ec) {
        GTEST_SKIP() << "取临时目录失败";
    }
    {
        std::ofstream out(blocker, std::ios::binary | std::ios::trunc);
        out << 'x';
    }

    const std::filesystem::path impossible = blocker / "sub";
    harness.directoryEdit->setText(QDir::toNativeSeparators(
        QString::fromStdWString(impossible.wstring())));

    WpsRecMessageBoxCloser closer;
    harness.start->click();
    pumpEvents(12);

    std::error_code removeError;
    std::filesystem::remove(blocker, removeError);

    ASSERT_EQ(closer.texts().size(), 1u);
    EXPECT_TRUE(closer.texts().front().contains(QStringLiteral("创建失败")))
        << "文案要看得出是目录问题，实际是：" << closer.texts().front().toStdString();
    EXPECT_EQ(harness.factory->created(), 0) << "目录都建不出来，不该去开设备";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("就绪"));
    EXPECT_TRUE(harness.start->isEnabled());
}

// ── 7. 录制中失败：一个框，指标行改成失败，按钮解锁 ────────────────────
TEST(WpsRecGuiWindow, MidRecordingFailureShowsFailedState)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.start->click();
    pumpEvents();
    ASSERT_NE(harness.factory->last(), nullptr);

    WpsRecMessageBoxCloser closer;
    harness.factory->last()->failNow(
        wpsrec::WpsRecStatus{wpsrec::WpsRecErrorCode::IoError, "fake: 磁盘写满"});

    // 失败后的 teardown 在后台线程，失败提示要等它交回结果才弹。
    ASSERT_TRUE(spinUntil([&] { return !closer.texts().empty(); })) << "失败没有报到界面";

    ASSERT_EQ(closer.texts().size(), 1u) << "录制期失败只该报一次";
    EXPECT_EQ(closer.texts().front(), QStringLiteral("fake: 磁盘写满"));
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("失败"));
    EXPECT_EQ(harness.metrics->text(), QStringLiteral("已停止（失败）"));
    EXPECT_TRUE(harness.start->isEnabled()) << "失败是终态，用户要能直接重来";
    EXPECT_FALSE(harness.stop->isEnabled());
}

// ── 8. 录制中关窗：先问；选"否"就什么都不做 ────────────────────────────
TEST(WpsRecGuiWindow, CloseWhileRecordingAsksAndCanBeCancelled)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.start->click();
    pumpEvents();

    WpsRecMessageBoxCloser closer; // 默认按"关闭"，question 会返回它的默认按钮 No
    EXPECT_FALSE(harness.window->close()) << "用户选了'否'，窗口不能关";
    EXPECT_EQ(closer.texts().size(), 1u) << "正在录制时关窗必须先问一句";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("正在录制")) << "取消之后录制要继续";

    // 收尾留给析构（controller 的 shutdown 是同步的），这里只确认录制还在。
    EXPECT_NE(harness.factory->last(), nullptr);
}

// ── 9. 界面先显示"已完成"、finished 还没到：开始按钮必须仍禁用 ─────────
TEST(WpsRecGuiWindow, StartStaysDisabledUntilFinishArrives)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.start->click();
    pumpEvents();
    ASSERT_NE(harness.factory->last(), nullptr);

    // 假会话在"已经 Completed、还没返回结果"处按一下：此时收尾线程还活着，
    // 控制器的 m_stopThread 仍 joinable、录制锁还没放——这正是真内核收尾很快时的瞬间。
    harness.factory->last()->blockNextStop();
    harness.stop->click();
    ASSERT_TRUE(harness.factory->last()->waitStopEntered()) << "控制器没有派出收尾线程";

    pumpEvents();
    ASSERT_EQ(harness.stateText->text(), QStringLiteral("已完成"))
        << "前置条件：Completed 那条状态事件已经被界面处理掉了";
    EXPECT_FALSE(harness.start->isEnabled())
        << "收尾线程还没 join、录制锁还没放，此刻点开始只会弹"
           "「上一次录制还没有收尾完成」，然后再跳出一条「已保存」";
    EXPECT_FALSE(harness.directoryEdit->isEnabled()) << "收尾没确认完成之前，输入同样不该放开";

    harness.factory->last()->releaseStop();
    ASSERT_TRUE(spinUntil([&] { return !harness.result->isHidden(); })) << "finished 没有到达";

    EXPECT_TRUE(harness.start->isEnabled()) << "finished 到了才允许录下一次";
    EXPECT_TRUE(harness.directoryEdit->isEnabled());
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("已完成"));
}

// ── 10. 冲突提示里的命令必须带着窗口刚扫过的那个目录 ─────────────────
TEST(WpsRecGuiWindow, RecoveryHintCarriesScannedDirectory)
{
    // 回归的是"提示能跑却扫错地方"：`--recover` 不给 `--dir` 时默认当前工作目录，
    // 用户照着不含目录的命令敲，扫的是终端所在目录，报告 recovered=0。
    const QString directory = QStringLiteral("D:/Videos/wpsrecorder");
    const QString hint = wpsrec::gui::recoveryCommandHint(directory);

    EXPECT_TRUE(hint.contains(QStringLiteral("--recover")));
    EXPECT_TRUE(hint.contains(QStringLiteral("--rename")));
    EXPECT_TRUE(hint.contains(QStringLiteral("--dir \"%1\"")
                                 .arg(QDir::toNativeSeparators(directory))))
        << "命令里没有目录就等于扫错地方，实际提示：" << hint.toStdString();
}

// ── 11. 失败后的 teardown 期间：开始禁用，重来要等 failed ──────────────
TEST(WpsRecGuiWindow, FailureTeardownKeepsStartDisabled)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.start->click();
    pumpEvents();
    WpsRecFakeGuiSession* session = harness.factory->last();
    ASSERT_NE(session, nullptr);

    // 失败态的 stop() 就是内核的 teardown（join 采集线程、关编码器、abort 封装），
    // 让它停在那儿：此时录制锁还在控制器手里，界面显示"失败"但还不该让人重来。
    session->blockNextStop();
    WpsRecMessageBoxCloser closer;
    session->failNow(wpsrec::WpsRecStatus{wpsrec::WpsRecErrorCode::IoError, "fake: 磁盘写满"});
    pumpEvents();

    EXPECT_EQ(harness.stateText->text(), QStringLiteral("失败"));
    EXPECT_FALSE(harness.start->isEnabled())
        << "teardown 还没 join 完、录制锁没放，此时点开始只会撞出"
           "「上一次录制还没有收尾完成」";

    session->releaseStop();
    ASSERT_TRUE(spinUntil([&] { return !closer.texts().empty(); })) << "failed 没有报到界面";

    EXPECT_EQ(closer.texts().front(), QStringLiteral("fake: 磁盘写满"));
    EXPECT_TRUE(harness.start->isEnabled()) << "failed 到了才允许重来";
}

// ── 12. 点过"停止"后关窗：不再问"当前正在录制，停止并退出？" ─────────────
TEST(WpsRecGuiWindow, CloseAfterStopDoesNotAskAgain)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.start->click();
    pumpEvents();
    WpsRecFakeGuiSession* session = harness.factory->last();
    ASSERT_NE(session, nullptr);

    // 按在 Finalizing：内核此刻仍在收尾，isBusy() 为真——这正是"关窗还问一遍"的现场。
    session->blockNextStop(WpsRecFakeGuiSession::StopHold::AtFinalizing);
    harness.stop->click();
    ASSERT_TRUE(session->waitStopEntered()) << "控制器没有派出收尾线程";
    pumpEvents();
    ASSERT_EQ(harness.stateText->text(), QStringLiteral("正在收尾…"));

    WpsRecMessageBoxCloser closer;
    EXPECT_TRUE(harness.window->close()) << "停止已经确认过，关窗不该再问一次";
    EXPECT_TRUE(closer.texts().empty())
        << "多余的「当前正在录制，停止并退出？」会让用户以为刚才的停止没生效";

    // 注意：close() 里的 shutdown() 已经把会话收掉、让控制器 reset 了它，
    // 这里不能再碰 session 指针。闸门那 1 秒上限正好让 shutdown 自己走过去。
}

// ── 悬浮条必须跟着"暂停/恢复"两跳一起变 ────────────────────────────
//
// 缺陷现场：点"停止"以外，窗口在录制一开始就被 hide()；恢复录制时内核发的是
// Recording，而同步悬浮条的那几行当时写在 if (isVisible()) 里，于是被跳过——
// 悬浮条停在"已暂停/继续"，而窗口的 m_paused 已经变回 false。用户再点一次"继续"，
// togglePause() 读到 false，走的是 pause()：点继续反而又暂停一次。
TEST(WpsRecGuiWindow, FloatingBarFollowsPauseAndResume)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* barPause = harness.require<QPushButton>(QStringLiteral("floatingPauseButton"));
    auto* barState = harness.require<QLabel>(QStringLiteral("floatingStateLabel"));
    ASSERT_NE(barPause, nullptr);
    ASSERT_NE(barState, nullptr);

    harness.start->click();
    pumpEvents();
    EXPECT_EQ(barState->text(), QStringLiteral("正在录制"));

    harness.pause->click();
    pumpEvents();
    ASSERT_EQ(barState->text(), QStringLiteral("已暂停"));
    ASSERT_EQ(barPause->text(), QStringLiteral("继续"));

    // 从悬浮条"继续"。测试里窗口没 show 过，走的正是"窗口不可见"那条路径。
    barPause->click();
    pumpEvents();

    EXPECT_EQ(barState->text(), QStringLiteral("正在录制"))
        << "恢复后悬浮条必须回到录制态；否则下一次点它会被当成 pause()";
    EXPECT_EQ(barPause->text(), QStringLiteral("暂停"));
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("正在录制"));
}

// ── 托盘的"开始录制"不能在录制中把界面复位成"就绪" ─────────────────
//
// 托盘 action 与按钮连的是同一个槽，但按钮有 applyState() 在忙时禁用，托盘没有。
// 没有守卫时，录制中从托盘点"开始"会撞上控制器"上一次还没收尾完成"，界面被复位成
// "就绪"：按钮全亮、参数可改，而录制、计时、悬浮条都还在跑。
TEST(WpsRecGuiWindow, TrayStartIsIgnoredWhileRecording)
{
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        GTEST_SKIP() << "本机没有系统托盘，这条用例没有触发路径";
    }

    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.start->click();
    pumpEvents();
    ASSERT_EQ(harness.stateText->text(), QStringLiteral("正在录制"));

    auto* tray = harness.window->findChild<QSystemTrayIcon*>();
    ASSERT_NE(tray, nullptr) << "托盘没建出来";
    ASSERT_NE(tray->contextMenu(), nullptr);

    QAction* startAction = nullptr;
    for (QAction* action : tray->contextMenu()->actions()) {
        if (action->text() == QStringLiteral("开始录制")) {
            startAction = action;
            break;
        }
    }
    ASSERT_NE(startAction, nullptr) << "托盘菜单里没有'开始录制'";

    WpsRecMessageBoxCloser closer;
    startAction->trigger();
    pumpEvents();

    EXPECT_TRUE(closer.texts().empty())
        << "不该弹出「上一次录制还没有收尾完成」——那说明请求被送到了控制器";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("正在录制"))
        << "录制中被拒绝后界面不能被复位";
    EXPECT_FALSE(harness.start->isEnabled()) << "仍在录制，'开始'不该变成可点";
}

// ── 倒计时期间从托盘点"开始"不能把计数重置 ─────────────────────────
//
// 倒计时这一段控制器还没 start()，isBusy() 与 m_teardownPending 都是 false，
// 只看忙碌状态的守卫挡不住它：10 秒数到 2 秒时误点一次，会退回 10 秒。
TEST(WpsRecGuiWindow, TrayStartDoesNotRestartCountdown)
{
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        GTEST_SKIP() << "本机没有系统托盘，这条用例没有触发路径";
    }

    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* countdown = harness.require<QComboBox>(QStringLiteral("countdownCombo"));
    ASSERT_NE(countdown, nullptr);
    const int fiveSeconds = countdown->findData(5);
    ASSERT_GE(fiveSeconds, 0) << "倒计时下拉里没有 5 秒档";
    countdown->setCurrentIndex(fiveSeconds);

    harness.start->click();
    ASSERT_TRUE(harness.stateText->text().contains(QStringLiteral("秒后开始")))
        << harness.stateText->text().toStdString();
    EXPECT_TRUE(harness.stop->isEnabled()) << "倒计时期间必须能用'停止'取消";

    // 等它真走掉一秒（5 → 4）：只有文字真的变了，"有没有被重置"才可区分。
    ASSERT_TRUE(spinUntil(
        [&] { return harness.stateText->text().startsWith(QStringLiteral("4")); }, 3000))
        << "倒计时没有按秒推进，当前：" << harness.stateText->text().toStdString();

    auto* tray = harness.window->findChild<QSystemTrayIcon*>();
    ASSERT_NE(tray, nullptr) << "托盘没建出来";
    ASSERT_NE(tray->contextMenu(), nullptr);

    QAction* startAction = nullptr;
    for (QAction* action : tray->contextMenu()->actions()) {
        if (action->text() == QStringLiteral("开始录制")) {
            startAction = action;
            break;
        }
    }
    ASSERT_NE(startAction, nullptr) << "托盘菜单里没有'开始录制'";

    startAction->trigger();
    pumpEvents(2);

    EXPECT_TRUE(harness.stateText->text().startsWith(QStringLiteral("4")))
        << "托盘再点一次把倒计时重置了；当前：" << harness.stateText->text().toStdString();

    // 收尾：用"停止"取消倒计时，别让定时器活到用例结束（那样会打印 no QApplication）。
    harness.stop->click();
    pumpEvents();
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("就绪"));
    EXPECT_TRUE(harness.start->isEnabled());
}

// ── 参数持久化（AC-21）─────────────────────────────────────────────
//
// 需求口径是"改完参数、关掉、再打开还是那一套"。这里走完整条路：控件改动 → 关窗时
// collectSettings() → 写盘；第二个窗口构造时 load() → 回填控件。只测 store 的往返
// 覆盖不到"窗口有没有把控件值收进配置、有没有把配置填回控件"。

TEST(WpsRecGuiWindow, SettingsSurviveRestart)
{
    QTemporaryDir outputRoot;
    ASSERT_TRUE(outputRoot.isValid());
    // 配置文件必须放在两个 harness 都活不到的地方：`WindowHarness` 自己的临时目录
    // 会随对象析构删掉，把路径传过去等于让第二个窗口读一个已被删掉的文件。
    const QString settingsPath = QDir(outputRoot.path()).filePath(QStringLiteral("settings.ini"));
    const QString outputDirectory = QDir::toNativeSeparators(
        QDir(outputRoot.path()).filePath(QStringLiteral("recordings")));

    {
        WindowHarness first(WpsRecFakeGuiSession::Mode::Succeed, settingsPath);
        ASSERT_TRUE(first.ready());

        auto* fps = first.require<QComboBox>(QStringLiteral("fpsCombo"));
        auto* quality = first.require<QComboBox>(QStringLiteral("qualityCombo"));
        auto* bitrate = first.require<QSpinBox>(QStringLiteral("bitrateSpin"));
        auto* audioMode = first.require<QComboBox>(QStringLiteral("audioModeCombo"));
        auto* countdown = first.require<QComboBox>(QStringLiteral("countdownCombo"));
        auto* container = first.require<QComboBox>(QStringLiteral("containerCombo"));
        auto* nameTemplate = first.require<QLineEdit>(QStringLiteral("templateEdit"));
        ASSERT_NE(fps, nullptr);
        ASSERT_NE(quality, nullptr);
        ASSERT_NE(bitrate, nullptr);
        ASSERT_NE(audioMode, nullptr);
        ASSERT_NE(countdown, nullptr);
        ASSERT_NE(container, nullptr);
        ASSERT_NE(nameTemplate, nullptr);

        const int fps60 = fps->findData(60);
        // 画质下拉的项数据就是 CRF：自定义码率那一项的数据是 0。
        const int customBitrate = quality->findData(0);
        const int systemAudio =
            audioMode->findData(static_cast<int>(wpsrec::gui::WpsRecAudioMode::System));
        const int fiveSeconds = countdown->findData(5);
        const int mkv = container->findData(QStringLiteral("mkv"));
        ASSERT_GE(fps60, 0);
        ASSERT_GE(customBitrate, 0) << "画质下拉里找不到'自定义码率'那一项";
        ASSERT_GE(systemAudio, 0);
        ASSERT_GE(fiveSeconds, 0);
        ASSERT_GE(mkv, 0);

        fps->setCurrentIndex(fps60);
        quality->setCurrentIndex(customBitrate);
        bitrate->setValue(9000);
        audioMode->setCurrentIndex(systemAudio);
        countdown->setCurrentIndex(fiveSeconds);
        container->setCurrentIndex(mkv);
        nameTemplate->setText(QStringLiteral("keep_{date}"));
        first.directoryEdit->setText(outputDirectory);
        pumpEvents(2);

        // 关窗是最后写配置的时机；用户可能一次都没录。
        EXPECT_TRUE(first.window->close());
        pumpEvents(2);
    }

    WindowHarness second(WpsRecFakeGuiSession::Mode::Succeed, settingsPath);
    ASSERT_TRUE(second.ready());

    auto* fps = second.require<QComboBox>(QStringLiteral("fpsCombo"));
    auto* quality = second.require<QComboBox>(QStringLiteral("qualityCombo"));
    auto* bitrate = second.require<QSpinBox>(QStringLiteral("bitrateSpin"));
    auto* audioMode = second.require<QComboBox>(QStringLiteral("audioModeCombo"));
    auto* countdown = second.require<QComboBox>(QStringLiteral("countdownCombo"));
    auto* container = second.require<QComboBox>(QStringLiteral("containerCombo"));
    auto* nameTemplate = second.require<QLineEdit>(QStringLiteral("templateEdit"));
    ASSERT_NE(fps, nullptr);
    ASSERT_NE(quality, nullptr);
    ASSERT_NE(bitrate, nullptr);
    ASSERT_NE(audioMode, nullptr);
    ASSERT_NE(countdown, nullptr);
    ASSERT_NE(container, nullptr);
    ASSERT_NE(nameTemplate, nullptr);

    EXPECT_EQ(fps->currentData().toInt(), 60);
    EXPECT_EQ(quality->currentData().toInt(), 0) << "上次选的是'自定义码率'";
    EXPECT_EQ(bitrate->value(), 9000);
    EXPECT_EQ(audioMode->currentData().toInt(),
              static_cast<int>(wpsrec::gui::WpsRecAudioMode::System));
    EXPECT_EQ(countdown->currentData().toInt(), 5);
    EXPECT_EQ(container->currentData().toString(), QStringLiteral("mkv"));
    EXPECT_EQ(nameTemplate->text(), QStringLiteral("keep_{date}"));
    EXPECT_EQ(second.directoryEdit->text(), outputDirectory);
}

// 保存失败必须被看见。这条提示曾经写在 persistSettings() 里，紧接着被 startRecording()
// 的 `setHint(QString())` 抹掉，关窗那次更是随窗口一起消失——等于写了一句永远读不到的话。
TEST(WpsRecGuiWindow, SaveFailureIsVisibleInHintLine)
{
    QTemporaryDir root;
    ASSERT_TRUE(root.isValid());

    // 拿一个普通文件当"配置目录"：建目录必然失败，走的正是 %LOCALAPPDATA% 写不进去那条分支。
    const QString blockerPath = QDir(root.path()).filePath(QStringLiteral("blocked"));
    {
        QFile blocker(blockerPath);
        ASSERT_TRUE(blocker.open(QIODevice::WriteOnly));
        ASSERT_EQ(blocker.write("x", 1), 1);
    }
    const QString settingsPath = QDir(blockerPath).filePath(QStringLiteral("settings.ini"));

    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, settingsPath);
    ASSERT_TRUE(harness.ready());

    auto* hint = harness.require<QLabel>(QStringLiteral("hintLabel"));
    ASSERT_NE(hint, nullptr);
    EXPECT_TRUE(hint->text().isEmpty()) << "第一次启动没有配置文件，不是错误";

    harness.directoryEdit->setText(QDir::toNativeSeparators(
        QDir(root.path()).filePath(QStringLiteral("recordings"))));

    harness.start->click();
    pumpEvents(2);

    EXPECT_FALSE(hint->isHidden()) << "保存失败后提示行必须出现";
    EXPECT_TRUE(hint->text().contains(QStringLiteral("参数未能保存")))
        << "提示行内容：" << hint->text().toStdString();
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("正在录制"))
        << "存不下配置不影响录制本身";

    harness.stop->click();
    pumpEvents();
}

TEST(WpsRecGuiWindow, RegionTargetSurvivesRestart)
{
    QTemporaryDir root;
    ASSERT_TRUE(root.isValid());
    const QString settingsPath = QDir(root.path()).filePath(QStringLiteral("settings.ini"));

    wpsrec::gui::WpsRecRecordingSettings saved;
    saved.directory = QDir(root.path()).filePath(QStringLiteral("out"));
    saved.regionEnabled = true;
    saved.region = QRect(-800, 100, 800, 600);
    wpsrec::gui::WpsRecSettingsStore store(settingsPath);
    ASSERT_TRUE(store.save(saved)) << store.lastError().toStdString();

    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, settingsPath);
    ASSERT_TRUE(harness.ready());

    auto* target = harness.require<QComboBox>(QStringLiteral("targetCombo"));
    ASSERT_NE(target, nullptr);
    EXPECT_EQ(target->currentData().toString(), QStringLiteral("region"))
        << "上次录的是区域，重启后目标应停在'自定义区域'";
    EXPECT_TRUE(harness.resolution->text().contains(QStringLiteral("800")))
        << harness.resolution->text().toStdString();
    EXPECT_TRUE(harness.resolution->text().contains(QStringLiteral("600")))
        << harness.resolution->text().toStdString();
}

TEST(WpsRecGuiWindow, SwitchingAwayFromWindowDropsTheSavedWindowId)
{
    // 从"窗口"切到某台具体显示器，再让它落盘：配置里不能再有 windowId。
    // 早先只在切到"区域"时清，于是"我明明选了 2 号屏，怎么在录那个窗口"——
    // 下次启动 restoreDeviceSelection() 会按窗口分支恢复。
    //
    // 这条走"存盘 → 读回"而不是读窗口内存：`collectSettings()` 是私有的，为一条用例
    // 放开它不划算；而存盘用的正是同一份 collectSettings() 结果，验文件等价于验它。
    QTemporaryDir root;
    ASSERT_TRUE(root.isValid());
    const QString settingsPath = QDir(root.path()).filePath(QStringLiteral("settings.ini"));

    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, settingsPath);
    ASSERT_TRUE(harness.ready());

    auto* target = harness.require<QComboBox>(QStringLiteral("targetCombo"));
    ASSERT_NE(target, nullptr);

    // 下拉项顺序：显示器若干 + "窗口…" + "自定义区域"。切到第 0 项 = 第一台显示器。
    ASSERT_GT(target->count(), 0);
    target->setCurrentIndex(0);
    QCoreApplication::processEvents();

    // 关窗触发一次保存（与用户点"确定/关窗"同一条路径）。
    harness.window->close();
    QCoreApplication::processEvents();

    wpsrec::gui::WpsRecSettingsStore store(settingsPath);
    const wpsrec::gui::WpsRecRecordingSettings saved = store.load();
    EXPECT_TRUE(saved.windowId.isEmpty())
        << "切到显示器之后配置里还留着 windowId：" << saved.windowId.toStdString();
    EXPECT_FALSE(saved.regionEnabled);
}

TEST(WpsRecGuiWindow, CountdownCancelReleasesTheClickHook)
{
    // 钩子在倒计时**之前**就挂上（否则倒计时那 10 秒的点击全丢），所以取消那条路
    // 必须把它摘掉——否则视频根本没开始，钩子却一直往热点表里写。
    // 这里只能验"取消之后能正常再开始"，钩子本身的状态在窗口外面看不到。
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* highlight = harness.require<QCheckBox>(QStringLiteral("clickHighlightCheck"));
    auto* countdown = harness.require<QComboBox>(QStringLiteral("countdownCombo"));
    ASSERT_NE(highlight, nullptr);
    ASSERT_NE(countdown, nullptr);

    highlight->setChecked(true);
    const int fiveSeconds = countdown->findData(5);
    if (fiveSeconds < 0) {
        GTEST_SKIP() << "倒计时下拉里没有 5 秒这一项";
    }
    countdown->setCurrentIndex(fiveSeconds);

    harness.start->click();
    pumpEvents();
    ASSERT_TRUE(harness.stop->isEnabled()) << "倒计时期间「停止」必须是可用的取消入口";

    harness.stop->click(); // 取消
    pumpEvents();

    // 取消之后界面回到就绪，可以再点开始——若钩子残留，第二次 attach 会失败并被拒。
    EXPECT_TRUE(harness.start->isEnabled()) << "取消之后应当能重新开始";
    EXPECT_EQ(harness.factory->created(), 0) << "取消的那一次不该真的建出会话";
}

TEST(WpsRecGuiWindow, ClickHighlightOffDoesNotInstallTheHook)
{
    // 没勾高亮就不该去碰鼠标钩子：装不上也不该拦住录制。
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* highlight = harness.require<QCheckBox>(QStringLiteral("clickHighlightCheck"));
    ASSERT_NE(highlight, nullptr);
    highlight->setChecked(false);

    harness.start->click();
    pumpEvents();

    EXPECT_GE(harness.factory->created(), 1) << "高亮关着的时候录制照常开始";
}


TEST(WpsRecGuiWindow, BrokenSavedValuesDoNotLeaveBlankControls)
{
    QTemporaryDir root;
    ASSERT_TRUE(root.isValid());
    const QString settingsPath = QDir(root.path()).filePath(QStringLiteral("settings.ini"));

    // 手改坏的配置。窗口拿到 currentIndex == -1 不会报错，只会让那一栏空白，
    // 然后 currentData() 给出无效 QVariant——这条用例就是钉住"不出现这种界面"。
    QFile raw(settingsPath);
    ASSERT_TRUE(raw.open(QIODevice::WriteOnly | QIODevice::Truncate));
    const QByteArray text = QByteArrayLiteral(
        "[recording]\n"
        "frameRate=7\n"
        "quality=99\n"
        "countdownSeconds=7\n"
        "container=avi\n"
        "audioMode=42\n");
    ASSERT_EQ(raw.write(text), text.size());
    raw.close();

    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, settingsPath);
    ASSERT_TRUE(harness.ready());

    auto* fps = harness.require<QComboBox>(QStringLiteral("fpsCombo"));
    auto* quality = harness.require<QComboBox>(QStringLiteral("qualityCombo"));
    auto* countdown = harness.require<QComboBox>(QStringLiteral("countdownCombo"));
    auto* container = harness.require<QComboBox>(QStringLiteral("containerCombo"));
    auto* audioMode = harness.require<QComboBox>(QStringLiteral("audioModeCombo"));
    ASSERT_NE(fps, nullptr);
    ASSERT_NE(quality, nullptr);
    ASSERT_NE(countdown, nullptr);
    ASSERT_NE(container, nullptr);
    ASSERT_NE(audioMode, nullptr);

    EXPECT_EQ(fps->currentData().toInt(), 30);
    EXPECT_EQ(quality->currentIndex(), wpsrec::gui::g_defaultQualityLevel)
        << "quality=99 应退回'标准'(23)";
    EXPECT_EQ(countdown->currentData().toInt(), 0);
    EXPECT_EQ(container->currentData().toString(), QStringLiteral("mp4"));
    EXPECT_EQ(audioMode->currentData().toInt(),
              static_cast<int>(wpsrec::gui::WpsRecAudioMode::None));
}

} // namespace
