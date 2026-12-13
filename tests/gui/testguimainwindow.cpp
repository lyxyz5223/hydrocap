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
#include "../fake/fakesources.h"

#include "gui/wpsreccountdownoverlay.h"
#include "gui/wpsrecfloatingbar.h"
#include "gui/wpsrecmainwindow.h"
#include "gui/wpsrecsettingsstore.h"
#include "runtime/wpsrecruntime.h"

#include <QAction>
#include <QDockWidget>
#include <QTabWidget>
#include <QListWidget>
#include <QMouseEvent>
#include <QKeyEvent>
#include <QContextMenuEvent>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPlainTextEdit>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDialog>
#include <QFile>
#include <QGuiApplication>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QRect>
#include <QPushButton>
#include <QScreen>
#include <QSettings>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QSpinBox>
#include <QString>
#include <QSystemTrayIcon>
#include <QTemporaryDir>
#include <QTimer>
#include <QToolButton>
#include <QWidget>
#include <QTimer>

#include <gtest/gtest.h>

#include <windows.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using wpsrec::gui::WpsRecMainWindow;
using wpsrec::test::pumpEvents;
using wpsrec::test::spinUntil;
using wpsrec::test::WpsRecFakeGuiSession;
using wpsrec::test::WpsRecFakeGuiSessionFactory;

/**
 * @brief 固定返回一块 1920×1080 显示器的设备枚举器。
 *
 * 窗口测试不接真实采集设备，但"录制模式"下拉至少要有"整屏"这一项，否则默认会落到
 * 区域/窗口项上，测试与真机行为就不一致了。
 */
class WpsRecFakeDeviceEnumerator final : public wpsrec::port::IWpsRecDeviceEnumerator {
public:
    wpsrec::WpsRecResult<std::vector<wpsrec::port::WpsRecDeviceInfo>> videoDevices() const override
    {
        wpsrec::port::WpsRecDeviceInfo monitor;
        monitor.id = "monitor:0";
        monitor.displayName = "\\\\.\\DISPLAY1";
        monitor.kind = wpsrec::media::WpsRecMediaKind::Video;
        monitor.isDefault = true;
        monitor.width = 1920;
        monitor.height = 1080;
        return std::vector<wpsrec::port::WpsRecDeviceInfo>{monitor};
    }

    wpsrec::WpsRecResult<std::vector<wpsrec::port::WpsRecDeviceInfo>> audioDevices() const override
    {
        return std::vector<wpsrec::port::WpsRecDeviceInfo>{};
    }

    wpsrec::WpsRecStatus subscribeChanges(void (*)(void*), void*) override
    {
        return {};
    }
};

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
 * @brief 在顶层窗口里找控件。
 *
 * 悬浮条与倒计时是**没有 Qt 父窗口**的顶层工具窗（有父窗口就会跟着主窗口一起被
 * 最小化），所以 `window->findChild()` 找不到它们；用例仍按 objectName 查找。
 */
template <typename T>
T* findTopLevelWidget(const QString& name)
{
    for (QWidget* top : QApplication::topLevelWidgets()) {
        if (auto* typed = qobject_cast<T*>(top);
            typed != nullptr && (name.isEmpty() || top->objectName() == name)) {
            return typed;
        }
        if (!name.isEmpty()) {
            if (auto* child = top->findChild<T*>(name)) {
                return child;
            }
        }
    }
    return nullptr;
}

/**
 * @brief 测试用临时目录：优先 QTemporaryDir；受限沙箱里临时目录不可写时，
 *        退到可执行文件目录下的唯一子目录（测试进程对那里有写权限）。
 */
class TestDir {
public:
    TestDir()
    {
        if (m_temp.isValid()) {
            m_path = m_temp.path();
            return;
        }
        static int serial = 0;
        m_path = QDir(QCoreApplication::applicationDirPath())
                     .filePath(QStringLiteral("wpsrec-test-dir-%1-%2")
                                   .arg(QCoreApplication::applicationPid())
                                   .arg(++serial));
        if (QDir().mkpath(m_path)) {
            m_fallback = true;
        }
    }

    ~TestDir()
    {
        if (m_fallback) {
            QDir(m_path).removeRecursively();
        }
    }

    TestDir(const TestDir&) = delete;
    TestDir& operator=(const TestDir&) = delete;

    [[nodiscard]] bool isValid() const { return !m_path.isEmpty() && QDir(m_path).exists(); }
    [[nodiscard]] QString path() const { return m_path; }
    [[nodiscard]] QString filePath(const QString& name) const
    {
        return QDir(m_path).filePath(name);
    }

private:
    QTemporaryDir m_temp;
    QString m_path;
    bool m_fallback{false};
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
        runtime.devices = std::make_unique<WpsRecFakeDeviceEnumerator>();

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
        // 测试进程未必能写 Movies（受限沙箱/文件夹保护）；默认用例的输出目录改到
        // TestDir 下，调用方显式给了 settingsPath 的持久化用例保持它们自己的路径。
        if (settingsPath.isEmpty()) {
            loaded.settings.directory = tempDir.filePath(QStringLiteral("recordings"));
        }
        window = std::make_unique<WpsRecMainWindow>(runtime, store, loaded, clickHotspot);

        // 控件都是窗口的私有成员，只能靠 objectName 找。找不到说明界面结构变了、
        // 用例该跟着改——所以在这里统一检查一次，失败时下面的用例会直接 ASSERT 掉。
        start = require<QPushButton>(QStringLiteral("startButton"));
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
    /**
     * @brief 点开始并等到后台 prepare 返回。
     * @note prepare 现在跑在后台线程，点击返回时状态仍是“正在准备…”；测试要断言的是
     *       准备之后的状态（录制/倒计时/失败复位），这里统一等这一跳。
     */
    void clickStart()
    {
        if (start == nullptr) {
            return;
        }
        start->click();
        spinUntil(
            [this] {
                return stateText != nullptr && stateText->text() != QStringLiteral("正在准备…");
            },
            3000);
    }

    [[nodiscard]] bool ready() const noexcept
    {
        return start != nullptr && pause != nullptr && browse != nullptr
               && openFolder != nullptr
               && directoryEdit != nullptr && stateDot != nullptr && stateText != nullptr
               && elapsed != nullptr && metrics != nullptr && result != nullptr;
    }

    template <typename T>
    [[nodiscard]] T* require(const QString& name) const
    {
        T* widget = window->findChild<T*>(name);
        if (widget == nullptr) {
            // 悬浮条/倒计时没有 Qt 父窗口，只能在顶层窗口里找。
            widget = findTopLevelWidget<T>(name);
        }
        EXPECT_NE(widget, nullptr) << "主窗口里找不到控件 " << name.toStdString();
        return widget;
    }

    /** @brief 切到简洁/高级模式（点右上角按钮，走真实路径）。 */
    void setAdvancedMode(bool advanced)
    {
        auto* mode = require<QToolButton>(QStringLiteral("modeButton"));
        if (mode == nullptr) {
            return;
        }
        // 按钮只放图标，tooltip 是"点了会去哪"：高级模式下写着"切换到简洁模式"。
        const bool currentlyAdvanced = mode->toolTip() == QStringLiteral("切换到简洁模式");
        if (currentlyAdvanced != advanced) {
            mode->click();
            pumpEvents();
        }
    }

    wpsrec::runtime::WpsRecRuntime runtime;
    WpsRecFakeGuiSessionFactory* factory{nullptr}; /**< runtime 拥有，测试借用。 */
    TestDir tempDir;                              /**< 参数文件的家；传了外部路径时它空着。 */
    QString settingsFilePath;                      /**< 实际传给窗口的配置文件路径。 */
    std::unique_ptr<WpsRecMainWindow> window;

    QPushButton* start{nullptr};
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
    EXPECT_EQ(harness.start->text(), QStringLiteral("开始录制"));
    EXPECT_TRUE(harness.pause->isHidden()) << "不录制时暂停按钮不该出现";
    EXPECT_TRUE(harness.directoryEdit->isEnabled());
    EXPECT_TRUE(harness.browse->isEnabled());
    EXPECT_FALSE(harness.openFolder->isHidden()) << "简洁模式也保留'打开文件夹'";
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

    harness.clickStart();
    pumpEvents();

    EXPECT_EQ(harness.stateText->text(), QStringLiteral("正在录制"));
    EXPECT_TRUE(harness.start->isEnabled()) << "录制中主按钮要能点停止";
    EXPECT_EQ(harness.start->text(), QStringLiteral("停止"));
    EXPECT_FALSE(harness.pause->isHidden()) << "录制中暂停按钮要出现";
    EXPECT_TRUE(harness.pause->isEnabled());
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

    harness.clickStart();
    pumpEvents();
    ASSERT_NE(harness.factory->last(), nullptr);

    harness.factory->last()->setStats(statsOf(65'500, 120));

    ASSERT_TRUE(spinUntil([&] { return harness.elapsed->text() != QStringLiteral("00:00:00"); }))
        << "200 ms 的 poll 没有把计时刷出来";
    EXPECT_EQ(harness.elapsed->text(), QStringLiteral("00:01:05"));
    EXPECT_EQ(harness.metrics->text(), QStringLiteral("帧 120 · 丢帧 3 · 5.0 MB · 29.8 fps"));
}

// ── 3.1 编码统计停住时，录制计时仍按墙钟走 ─────────────────────────────
//
// 标注合成会让编码线程变慢，`stats.elapsed` 跟着停；录制工具上的计时不该
// 因此卡死——它坏掉会让用户以为整场录制停了。
TEST(WpsRecGuiWindow, ElapsedKeepsTickingWhenEncodeStatsStall)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.clickStart();
    pumpEvents();
    ASSERT_NE(harness.factory->last(), nullptr);

    harness.factory->last()->setStats(statsOf(2'000, 60));
    ASSERT_TRUE(spinUntil([&] { return harness.elapsed->text() == QStringLiteral("00:00:02"); }));

    // 之后不再更新 stats：旧实现会永远停在 2 秒。
    QElapsedTimer clock;
    clock.start();
    ASSERT_TRUE(spinUntil([&] { return harness.elapsed->text() != QStringLiteral("00:00:02"); },
                          3000))
        << "编码统计停住后，计时也停住了";
    EXPECT_GE(clock.elapsed(), 500);

    harness.start->click();
    pumpEvents();
}

// ── 3.2 暂停时墙钟也要停 ───────────────────────────────────────────────
TEST(WpsRecGuiWindow, ElapsedStopsWhilePaused)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.clickStart();
    pumpEvents();
    ASSERT_NE(harness.factory->last(), nullptr);
    harness.factory->last()->setStats(statsOf(1'000, 30));
    ASSERT_TRUE(spinUntil([&] { return harness.elapsed->text() == QStringLiteral("00:00:01"); }));

    harness.pause->click();
    pumpEvents();
    const QString paused = harness.elapsed->text();
    QElapsedTimer wait;
    wait.start();
    while (wait.elapsed() < 700) {
        pumpEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    pumpEvents();
    EXPECT_EQ(harness.elapsed->text(), paused) << "暂停期间计时不能继续走";

    harness.pause->click(); // 继续
    pumpEvents();
    ASSERT_TRUE(spinUntil([&] { return harness.elapsed->text() != paused; }, 2500))
        << "继续后计时没有恢复";

    harness.start->click();
    pumpEvents();
}

// ── 4. 停止后展示成品，统计行不被"正在保存"卡住 ────────────────────────
TEST(WpsRecGuiWindow, StopShowsResultAndRestoresMetrics)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);

    harness.clickStart();
    pumpEvents();
    ASSERT_NE(harness.factory->last(), nullptr);

    harness.factory->last()->setStats(statsOf(12'000, 88));
    ASSERT_TRUE(spinUntil([&] { return harness.metrics->text().contains(QStringLiteral("88")); }));
    const QString beforeStop = harness.metrics->text();

    harness.start->click(); // 录制中主按钮已变成"停止"；这里不等 prepare，直接验证同步提示
    // stopRecording() 同步把那一行改成保存提示；这条提示不能在保存结束后留在屏幕上。
    EXPECT_EQ(harness.metrics->text(), QStringLiteral("正在保存录制，请稍候…"));

    ASSERT_TRUE(spinUntil([&] { return !harness.result->isHidden(); })) << "保存没有走到 onFinished";

    EXPECT_FALSE(harness.openFolder->isHidden());
    EXPECT_TRUE(harness.result->text().contains(QStringLiteral("fake-output.mp4")));
    EXPECT_EQ(harness.metrics->text(), beforeStop) << "保存结束后要换回最后一组统计";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("已完成"));
    EXPECT_TRUE(harness.start->isEnabled());
    EXPECT_EQ(harness.start->text(), QStringLiteral("开始录制"));
    EXPECT_TRUE(harness.pause->isHidden()) << "保存后暂停按钮要收起";
    EXPECT_TRUE(harness.directoryEdit->isEnabled());
    EXPECT_EQ(harness.window->windowTitle(), QStringLiteral("wpsrecorder — 屏幕录制"));
}

// ── 4.1 点"停止"：悬浮条立刻收起、主窗口立刻回来，保存状态显示在主窗口 ──
//
// 这是用户能感知的顺序问题：以前悬浮条和窗口都要等 onFinished 才回来，保存要几百
// 毫秒到几秒，用户看着一个点不动的悬浮条，不知道程序是在干活还是卡死了。
TEST(WpsRecGuiWindow, StopShowsSavingInMainWindowBeforeFinish)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    // 简洁模式下成品路径是藏起来的；这条用例要看"保存完成后回到成品展示"，所以开高级模式。
    harness.setAdvancedMode(true);

    // 默认是"最小化到托盘"：窗口先摆在屏幕上，录制一开始才真正藏掉。
    harness.window->show();
    pumpEvents();
    ASSERT_TRUE(harness.window->isVisible());
    const auto handle = reinterpret_cast<HWND>(harness.window->winId());
    DWORD affinity = WDA_EXCLUDEFROMCAPTURE;
    ASSERT_TRUE(GetWindowDisplayAffinity(handle, &affinity));
    EXPECT_EQ(affinity, WDA_NONE) << "完整模式空闲时应允许其他程序截图";

    harness.clickStart();
    pumpEvents();
    WpsRecFakeGuiSession* session = harness.factory->last();
    ASSERT_NE(session, nullptr);
    EXPECT_FALSE(harness.window->isVisible()) << "录制开始时主窗口要按设置收起";

    auto* bar = findTopLevelWidget<wpsrec::gui::WpsRecFloatingBar>(
        QStringLiteral("floatingBar"));
    ASSERT_NE(bar, nullptr);
    EXPECT_TRUE(bar->isVisible()) << "录制期间悬浮条要能看见";

    // 按在 Finalizing：保存还没结束，正是要观察的瞬间。
    session->blockNextStop(WpsRecFakeGuiSession::StopHold::AtFinalizing);
    harness.clickStart(); // 录制中主按钮已变成"停止"
    ASSERT_TRUE(session->waitStopEntered()) << "控制器没有派出保存线程";
    pumpEvents();

    EXPECT_FALSE(bar->isVisible()) << "点停止后悬浮条要立刻收起，不能等保存结束";
    EXPECT_TRUE(harness.window->isVisible()) << "主窗口要立刻回到用户面前，而不是等保存完";
    EXPECT_FALSE(harness.window->isMinimized());
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("正在保存…"));
    EXPECT_EQ(harness.metrics->text(), QStringLiteral("正在保存录制，请稍候…"));

    session->releaseStop();
    ASSERT_TRUE(spinUntil([&] { return !harness.result->isHidden(); }));

    EXPECT_FALSE(bar->isVisible());
    EXPECT_TRUE(harness.window->isVisible());
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("已完成"));
    EXPECT_TRUE(harness.openFolder->isVisible());
    ASSERT_TRUE(GetWindowDisplayAffinity(handle, &affinity));
    EXPECT_EQ(affinity, WDA_NONE) << "录制结束后应恢复主窗口的截图权限";

    harness.window->close();
}

// ── 5. 开始失败：只弹一个框，界面回到就绪 ──────────────────────────────
TEST(WpsRecGuiWindow, StartFailureReturnsToIdleWithOneWarning)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::FailOnStart);
    ASSERT_TRUE(harness.ready());

    WpsRecMessageBoxCloser closer;
    harness.clickStart();
    pumpEvents(12);

    ASSERT_EQ(closer.texts().size(), 1u) << "开始失败只该弹一个框（曾经会弹两个）";
    EXPECT_EQ(closer.texts().front(), QStringLiteral("fake: 输出目录不可写（start 阶段失败）"));
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("就绪")) << "失败的 start 不该把状态留在准备中";
    EXPECT_TRUE(harness.start->isEnabled());
    EXPECT_EQ(harness.start->text(), QStringLiteral("开始录制"));
    EXPECT_TRUE(harness.pause->isHidden());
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
    harness.clickStart();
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

    harness.clickStart();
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
    EXPECT_EQ(harness.start->text(), QStringLiteral("开始录制"));
    EXPECT_TRUE(harness.pause->isHidden());
}

// ── 4.2 录制中失败：同样要立刻收起悬浮条、把主窗口叫回来 ────────────────
//
// 失败后控制器还要在后台 teardown（join 采集线程、关编码器、abort 封装器），
// 这段时间与"保存中"一样长。主动停止已经立刻回主窗口，失败却还挂着一条点不动的
// 悬浮条、窗口不见，用户会以为程序死了。
TEST(WpsRecGuiWindow, MidRecordingFailureBringsTheWindowBack)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.window->show();
    pumpEvents();
    harness.clickStart();
    pumpEvents();

    WpsRecFakeGuiSession* session = harness.factory->last();
    ASSERT_NE(session, nullptr);
    ASSERT_TRUE(spinUntil([&] { return harness.stateText->text() == QStringLiteral("正在录制"); }));
    EXPECT_FALSE(harness.window->isVisible()) << "录制开始时主窗口要按设置收起";

    auto* bar = findTopLevelWidget<wpsrec::gui::WpsRecFloatingBar>(
        QStringLiteral("floatingBar"));
    ASSERT_NE(bar, nullptr);
    ASSERT_TRUE(bar->isVisible());

    // 按在 Finalizing：teardown 卡在 session->stop() 里，Failed 状态已经送到窗口，
    // 正是要观察的瞬间。
    session->blockNextStop(WpsRecFakeGuiSession::StopHold::AtFinalizing);
    session->failNow(
        wpsrec::WpsRecStatus{wpsrec::WpsRecErrorCode::IoError, "fake: 磁盘写满"});
    // Failed 状态事件要先进主线程事件队列，控制器处理它时才会派出 teardown。
    ASSERT_TRUE(spinUntil([&] { return harness.stateText->text() == QStringLiteral("失败"); }));
    ASSERT_TRUE(session->waitStopEntered()) << "失败后控制器没有派出 teardown";

    EXPECT_FALSE(bar->isVisible()) << "失败后悬浮条要立刻收起，不能等 teardown 结束";
    EXPECT_TRUE(harness.window->isVisible()) << "失败后主窗口要立刻回来";
    EXPECT_FALSE(harness.window->isMinimized());
    EXPECT_FALSE(harness.start->isEnabled()) << "teardown 没结束前不许开始下一次";

    session->releaseStop();
    WpsRecMessageBoxCloser closer;
    ASSERT_TRUE(spinUntil([&] { return !closer.texts().empty(); }));
    EXPECT_EQ(closer.texts().front(), QStringLiteral("fake: 磁盘写满"));
    EXPECT_EQ(harness.metrics->text(), QStringLiteral("已停止（失败）"));
    EXPECT_TRUE(harness.start->isEnabled()) << "失败是终态，用户要能直接重来";

    harness.window->close();
}

// ── 8. 录制中关窗：先问；选"否"就什么都不做 ────────────────────────────
TEST(WpsRecGuiWindow, CloseWhileRecordingAsksAndCanBeCancelled)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.clickStart();
    pumpEvents();

    WpsRecMessageBoxCloser closer; // 默认按"关闭"，question 会返回它的默认按钮 No
    EXPECT_FALSE(harness.window->close()) << "用户选了'否'，窗口不能关";
    EXPECT_EQ(closer.texts().size(), 1u) << "正在录制时关窗必须先问一句";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("正在录制")) << "取消之后录制要继续";

    // 保存留给析构（controller 的 shutdown 是同步的），这里只确认录制还在。
    EXPECT_NE(harness.factory->last(), nullptr);
}

// ── 9. 界面先显示"已完成"、finished 还没到：开始按钮必须仍禁用 ─────────
TEST(WpsRecGuiWindow, StartStaysDisabledUntilFinishArrives)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.clickStart();
    pumpEvents();
    ASSERT_NE(harness.factory->last(), nullptr);

    // 假会话在"已经 Completed、还没返回结果"处按一下：此时保存线程还活着，
    // 控制器的 m_stopThread 仍 joinable、录制锁还没放——这正是真内核保存很快时的瞬间。
    harness.factory->last()->blockNextStop();
    harness.clickStart();
    ASSERT_TRUE(harness.factory->last()->waitStopEntered()) << "控制器没有派出保存线程";

    pumpEvents();
    ASSERT_EQ(harness.stateText->text(), QStringLiteral("已完成"))
        << "前置条件：Completed 那条状态事件已经被界面处理掉了";
    EXPECT_FALSE(harness.start->isEnabled())
        << "保存线程还没 join、录制锁还没放，此刻点开始只会弹"
           "「上一次录制还在保存，请稍候」，然后再跳出一条「已保存」";
    EXPECT_FALSE(harness.directoryEdit->isEnabled()) << "保存没确认完成之前，输入同样不该放开";

    harness.factory->last()->releaseStop();
    ASSERT_TRUE(spinUntil([&] { return harness.start->isEnabled(); })) << "finished 没有到达";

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

    harness.clickStart();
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
           "「上一次录制还在保存，请稍候」";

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

    harness.clickStart();
    pumpEvents();
    WpsRecFakeGuiSession* session = harness.factory->last();
    ASSERT_NE(session, nullptr);

    // 按在 Finalizing：内核此刻仍在保存，isBusy() 为真——这正是"关窗还问一遍"的现场。
    session->blockNextStop(WpsRecFakeGuiSession::StopHold::AtFinalizing);
    harness.clickStart();
    ASSERT_TRUE(session->waitStopEntered()) << "控制器没有派出保存线程";
    pumpEvents();
    ASSERT_EQ(harness.stateText->text(), QStringLiteral("正在保存…"));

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

    harness.clickStart();
    pumpEvents();
    EXPECT_EQ(barState->text(), QStringLiteral("正在录制"));

    harness.pause->click();
    pumpEvents();
    ASSERT_EQ(barState->text(), QStringLiteral("已暂停"));
    // 悬浮条只放图标（深色底），文案在 tooltip 里。
    ASSERT_EQ(barPause->toolTip(), QStringLiteral("继续"));

    // 从悬浮条"继续"。测试里窗口没 show 过，走的正是"窗口不可见"那条路径。
    barPause->click();
    pumpEvents();

    EXPECT_EQ(barState->text(), QStringLiteral("正在录制"))
        << "恢复后悬浮条必须回到录制态；否则下一次点它会被当成 pause()";
    EXPECT_EQ(barPause->toolTip(), QStringLiteral("暂停"));
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("正在录制"));
}

TEST(WpsRecGuiWindow, FloatingBarIsIndependentAndSitsInsideCaptureArea)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.clickStart();
    pumpEvents();

    auto* bar = findTopLevelWidget<wpsrec::gui::WpsRecFloatingBar>(
        QStringLiteral("floatingBar"));
    ASSERT_NE(bar, nullptr);
    EXPECT_EQ(bar->parentWidget(), nullptr)
        << "有父窗口的 tool window 会跟着主窗口一起最小化";
    EXPECT_EQ(GetWindow(reinterpret_cast<HWND>(bar->winId()), GW_OWNER), nullptr)
        << "Win32 owner 也会跟着 owner 最小化";

    // 当前目标是整屏遥测器里的 monitor:0，与主屏几何一致。
    const QRect target = QGuiApplication::primaryScreen()->geometry();
    EXPECT_NEAR(bar->geometry().center().x(), target.center().x(), 1)
        << "悬浮条要在录制区域水平居中";
    EXPECT_GE(bar->y(), target.top()) << "不能跑到区域上方外面";
    EXPECT_LE(bar->y() + bar->height(), target.bottom() + 1)
        << "不能跑到区域下方";
    EXPECT_LT(bar->y(), target.center().y()) << "要在区域内的上方，而不是中间或底部";

    // 最小化主窗口：悬浮条是独立的顶层窗口，必须仍然可见。
    harness.window->showMinimized();
    pumpEvents();
    EXPECT_TRUE(harness.window->isMinimized());
    EXPECT_TRUE(IsWindowVisible(reinterpret_cast<HWND>(bar->winId())))
        << "主窗口最小化后悬浮条被一起最小化了";

    harness.clickStart();
    pumpEvents();
}

// ── 托盘的"开始录制"不能在录制中把界面复位成"就绪" ─────────────────
//
// 托盘 action 与按钮连的是同一个槽，但按钮有 applyState() 在忙时禁用，托盘没有。
// 没有守卫时，录制中从托盘点"开始"会撞上控制器"上一次录制还在保存，请稍候"，界面被复位成
// "就绪"：按钮全亮、参数可改，而录制、计时、悬浮条都还在跑。
TEST(WpsRecGuiWindow, TrayStartIsIgnoredWhileRecording)
{
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        GTEST_SKIP() << "本机没有系统托盘，这条用例没有触发路径";
    }

    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.clickStart();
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
        << "不该弹出「上一次录制还在保存，请稍候」——那说明请求被送到了控制器";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("正在录制"))
        << "录制中被拒绝后界面不能被复位";
    EXPECT_TRUE(harness.start->isEnabled()) << "主按钮仍然是可点的'停止'";
    EXPECT_EQ(harness.start->text(), QStringLiteral("停止"));
    EXPECT_FALSE(harness.pause->isHidden()) << "暂停按钮也要还在";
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

    harness.clickStart();
    ASSERT_TRUE(harness.stateText->text().contains(QStringLiteral("秒后开始")))
        << harness.stateText->text().toStdString();
    EXPECT_TRUE(harness.start->isEnabled()) << "倒计时期间主按钮必须是可用的取消入口";
    EXPECT_EQ(harness.start->text(), QStringLiteral("停止"));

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

    // 清理：用"停止"取消倒计时，别让定时器活到用例结束（那样会打印 no QApplication）。
    harness.clickStart();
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
    TestDir outputRoot;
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
// 提示行可能被后续状态覆盖，所以开始录制时还要弹一次框，确保用户当下就知道。
TEST(WpsRecGuiWindow, SaveFailureIsVisibleInHintAndWarning)
{
    TestDir root;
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

    WpsRecMessageBoxCloser closer;
    harness.clickStart();
    pumpEvents(2);

    ASSERT_EQ(closer.texts().size(), 1u) << "保存失败必须弹框提醒，不能只写一行容易被忽略的提示";
    EXPECT_TRUE(closer.texts().front().contains(QStringLiteral("未能写入配置文件")))
        << "弹框内容：" << closer.texts().front().toStdString();
    EXPECT_FALSE(hint->isHidden()) << "保存失败后提示行必须出现";
    EXPECT_TRUE(hint->text().contains(QStringLiteral("参数未能保存")))
        << "提示行内容：" << hint->text().toStdString();
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("正在录制"))
        << "存不下配置不影响录制本身";

    harness.clickStart();
    pumpEvents();
}

TEST(WpsRecGuiWindow, ImmediatePrepareFailureKeepsTheWindowVisible)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    // 立即开始（倒计时 0）也必须先 prepare 再收窗口：prepare 失败时窗口不能已经藏起来。
    harness.window->show();
    pumpEvents();
    ASSERT_TRUE(harness.window->isVisible());

    harness.factory->setMode(WpsRecFakeGuiSession::Mode::FailOnPrepare);

    WpsRecMessageBoxCloser closer;
    harness.clickStart();
    pumpEvents(2);

    EXPECT_TRUE(harness.window->isVisible())
        << "prepare 失败时应留在主窗口，而不是先隐藏再弹错";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("就绪"));
    EXPECT_FALSE(closer.texts().empty()) << "prepare 失败必须提示";
}

TEST(WpsRecGuiWindow, PrepareKeepsTheUiResponsive)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::SlowPrepare);
    ASSERT_TRUE(harness.ready());

    // prepare 在后台阻塞 300 ms；如果它还跑在 UI 线程，点击会卡住，20 ms 的定时器
    // 一个都来不及触发。这里用定时器计数证明事件循环在准备期间仍在转。
    QTimer heartbeat;
    int ticks = 0;
    QObject::connect(&heartbeat, &QTimer::timeout, [&ticks] { ++ticks; });
    heartbeat.start(20);

    harness.start->click();
    ASSERT_EQ(harness.stateText->text(), QStringLiteral("正在准备…"));
    ASSERT_TRUE(spinUntil([&] { return ticks >= 3; }, 1000))
        << "准备期间 UI 事件循环被阻塞了，定时器没有触发";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("正在准备…"))
        << "假会话应仍在 prepare 中";

    ASSERT_TRUE(spinUntil(
        [&] { return harness.stateText->text() == QStringLiteral("正在录制"); }, 3000));
    harness.start->click();
    pumpEvents();
}

TEST(WpsRecGuiWindow, CameraStartFailureStopsBeforePrepare)
{
    TestDir root;
    ASSERT_TRUE(root.isValid());
    const QString settingsPath = QDir(root.path()).filePath(QStringLiteral("settings.ini"));

    wpsrec::gui::WpsRecRecordingSettings saved;
    saved.directory = QDir(root.path()).filePath(QStringLiteral("out"));
    saved.cameraEnabled = true;
    saved.cameraDeviceId = QStringLiteral("wpsrec-test-camera-that-does-not-exist");
    wpsrec::gui::WpsRecSettingsStore store(settingsPath);
    ASSERT_TRUE(store.save(saved)) << store.lastError().toStdString();

    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, settingsPath);
    ASSERT_TRUE(harness.ready());
    harness.window->show();
    pumpEvents();

    // 摄像头打不开属于"准备失败"：不能 prepare、不能收窗口，必须停在主窗口并弹框。
    WpsRecMessageBoxCloser closer;
    harness.clickStart();
    pumpEvents(12);

    ASSERT_FALSE(closer.texts().empty()) << "摄像头失败必须弹框";
    EXPECT_TRUE(closer.texts().front().contains(QStringLiteral("摄像头画中画无法启动")))
        << "弹框内容：" << closer.texts().front().toStdString();
    EXPECT_TRUE(harness.window->isVisible()) << "摄像头失败时窗口不能已经隐藏";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("就绪"));
    EXPECT_EQ(harness.factory->created(), 0) << "摄像头失败时不该去 prepare 会话";
}

TEST(WpsRecGuiWindow, RegionTargetSurvivesRestart)
{
    TestDir root;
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
    TestDir root;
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

    harness.clickStart();
    pumpEvents();
    ASSERT_TRUE(harness.start->isEnabled()) << "倒计时期间主按钮必须是可用的取消入口";

    harness.clickStart(); // 取消
    pumpEvents();

    // 取消之后界面回到就绪，可以再点开始——若钩子残留，第二次 attach 会失败并被拒。
    EXPECT_TRUE(harness.start->isEnabled()) << "取消之后应当能重新开始";
    // 倒计时开始前就要建出会话并把编码器准备好，取消时再丢弃；这里建出 1 个才是对的。
    EXPECT_EQ(harness.factory->created(), 1) << "倒计时前应当先准备好会话，取消时再丢弃";
}

TEST(WpsRecGuiWindow, ClickHighlightOffDoesNotInstallTheHook)
{
    // 没勾高亮就不该去碰鼠标钩子：装不上也不该拦住录制。
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* highlight = harness.require<QCheckBox>(QStringLiteral("clickHighlightCheck"));
    ASSERT_NE(highlight, nullptr);
    highlight->setChecked(false);

    harness.clickStart();
    pumpEvents();

    EXPECT_GE(harness.factory->created(), 1) << "高亮关着的时候录制照常开始";
}


TEST(WpsRecGuiWindow, BrokenSavedValuesDoNotLeaveBlankControls)
{
    TestDir root;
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
        "container=webm\n"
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

TEST(WpsRecGuiWindow, MixModeKeepsDeviceSelectionInSettings)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* audioMode = harness.require<QComboBox>(QStringLiteral("audioModeCombo"));
    auto* audioDevice = harness.require<QComboBox>(QStringLiteral("audioDeviceCombo"));
    auto* audioDevice2 = harness.require<QComboBox>(QStringLiteral("audioDevice2Combo"));
    ASSERT_NE(audioMode, nullptr);
    ASSERT_NE(audioDevice, nullptr);
    ASSERT_NE(audioDevice2, nullptr);

    const int mix = audioMode->findData(static_cast<int>(wpsrec::gui::WpsRecAudioMode::Mix));
    ASSERT_GE(mix, 0) << "音源下拉里应该有'麦克风 + 系统声音'";

    harness.setAdvancedMode(true);
    pumpEvents();

    // 单路时第二路设备毫无意义：留着这一行只会让人以为"选了却不生效"。
    audioMode->setCurrentIndex(audioMode->findData(
        static_cast<int>(wpsrec::gui::WpsRecAudioMode::Microphone)));
    pumpEvents();
    EXPECT_TRUE(audioDevice2->isHidden()) << "麦克风模式下不该显示第二路设备";

    audioMode->setCurrentIndex(mix);
    pumpEvents();
    EXPECT_TRUE(audioDevice2->isHidden()) << "设备选择集中在设置窗口";
    EXPECT_TRUE(audioDevice2->isEnabled()) << "混音模式下第二路设备应该可选";
    // 第一路在混音时固定是麦克风，列表不能混进回环设备。
    EXPECT_EQ(audioDevice->count(), 1) << "假设备表里没有麦克风，只剩'默认麦克风'";
    EXPECT_EQ(audioDevice->itemText(0), QStringLiteral("默认麦克风"));

    audioMode->setCurrentIndex(audioMode->findData(
        static_cast<int>(wpsrec::gui::WpsRecAudioMode::None)));
    pumpEvents();
    EXPECT_TRUE(audioDevice2->isHidden()) << "不录声音时也不该显示第二路";
}

TEST(WpsRecGuiWindow, SimpleModeKeepsOnlyTheRequestedControls)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* fps = harness.require<QComboBox>(QStringLiteral("fpsCombo"));
    auto* audio = harness.require<QComboBox>(QStringLiteral("audioModeCombo"));
    auto* resolution = harness.require<QComboBox>(QStringLiteral("resolutionCombo"));
    auto* countdown = harness.require<QComboBox>(QStringLiteral("countdownCombo"));
    auto* container = harness.require<QComboBox>(QStringLiteral("containerCombo"));
    auto* mode = harness.require<QToolButton>(QStringLiteral("modeButton"));
    auto* preview = harness.require<QWidget>(QStringLiteral("previewBox"));
    auto* screenshot = harness.require<QPushButton>(QStringLiteral("screenshotButton"));
    auto* openFolder = harness.require<QPushButton>(QStringLiteral("openFolderButton"));
    auto* result = harness.require<QLabel>(QStringLiteral("resultLabel"));
    auto* refreshTargets = harness.require<QPushButton>(QStringLiteral("refreshTargetsButton"));
    auto* resolutionLabel = harness.require<QLabel>(QStringLiteral("resolutionLabel"));
    auto* listButton = harness.require<QPushButton>(QStringLiteral("recordingListButton"));
    auto* settingsButton = harness.require<QPushButton>(QStringLiteral("settingsButton"));
    auto* selectTarget = harness.require<QPushButton>(QStringLiteral("selectTargetButton"));
    ASSERT_NE(fps, nullptr);
    ASSERT_NE(audio, nullptr);
    ASSERT_NE(resolution, nullptr);
    ASSERT_NE(countdown, nullptr);
    ASSERT_NE(container, nullptr);
    ASSERT_NE(mode, nullptr);
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(screenshot, nullptr);
    ASSERT_NE(openFolder, nullptr);
    ASSERT_NE(result, nullptr);
    ASSERT_NE(refreshTargets, nullptr);
    ASSERT_NE(resolutionLabel, nullptr);
    ASSERT_NE(listButton, nullptr);
    ASSERT_NE(settingsButton, nullptr);
    ASSERT_NE(selectTarget, nullptr);

    // 简洁模式只留用户点名的项：录制/暂停/停止、截图、格式、区域、分辨率、倒计时、
    // 录制历史按钮、设置、状态/计时。预览、上次成品、菜单栏都不显示。
    EXPECT_FALSE(resolution->parentWidget()->isHidden()) << "分辨率属于简洁模式";
    EXPECT_FALSE(countdown->isHidden()) << "倒计时属于简洁模式";
    EXPECT_FALSE(container->isHidden()) << "视频格式属于简洁模式";
    EXPECT_FALSE(listButton->isHidden()) << "录制历史按钮属于简洁模式";
    EXPECT_EQ(listButton->text(), QStringLiteral("录制历史"));
    EXPECT_FALSE(settingsButton->isHidden()) << "设置按钮属于简洁模式";
    EXPECT_FALSE(selectTarget->isHidden()) << "选择按钮属于录制模式";
    EXPECT_TRUE(fps->isHidden()) << "简洁模式不显示帧率";
    EXPECT_TRUE(audio->isHidden()) << "简洁模式不显示音源";
    EXPECT_TRUE(preview->isHidden()) << "简洁模式不显示预览";
    EXPECT_FALSE(screenshot->isHidden()) << "截图在简洁模式也必须能点";
    EXPECT_TRUE(screenshot->isEnabled()) << "空闲时截图可用";
    EXPECT_FALSE(openFolder->isHidden()) << "简洁模式也保留打开文件夹";
    EXPECT_EQ(openFolder->text(), QStringLiteral("打开文件夹"));
    EXPECT_TRUE(result->isHidden()) << "简洁模式不显示成品路径";
    EXPECT_TRUE(refreshTargets->isHidden()) << "简洁模式不显示刷新目标";
    EXPECT_TRUE(resolutionLabel->isHidden()) << "简洁模式不显示原生尺寸提示";
    EXPECT_TRUE(harness.window->menuBar()->isHidden()) << "简洁模式不显示菜单栏";
    EXPECT_LE(harness.window->width(), 560) << "简洁模式应该是小工具，不能铺满屏幕";
    EXPECT_LE(harness.window->height(), 480) << "简洁模式不应该占满屏幕高度";

    // 完整模式保留采集操作，详细输出参数在设置中。
    harness.setAdvancedMode(true);
    EXPECT_TRUE(fps->isHidden());
    EXPECT_TRUE(audio->isHidden());
    EXPECT_FALSE(preview->isHidden());
    EXPECT_FALSE(screenshot->isHidden());
    EXPECT_FALSE(refreshTargets->isHidden());
    EXPECT_FALSE(resolutionLabel->isHidden());
    EXPECT_FALSE(harness.window->menuBar()->isHidden());
    EXPECT_TRUE(resolution->parentWidget()->isHidden());
    EXPECT_TRUE(countdown->isHidden());
    EXPECT_TRUE(container->isHidden());
    EXPECT_FALSE(listButton->isHidden());
    EXPECT_FALSE(settingsButton->isHidden());
    // 打开文件夹跟有没有成品无关：还没录过也应该能先看看文件放哪；结果行仍只在录完后出现。
    EXPECT_FALSE(openFolder->isHidden()) << "高级模式打开文件夹应始终可见";
    EXPECT_EQ(openFolder->text(), QStringLiteral("打开文件夹"));
    EXPECT_TRUE(result->isHidden());

    harness.setAdvancedMode(false);
    EXPECT_TRUE(fps->isHidden()) << "切回简洁应重新收起";
    EXPECT_TRUE(preview->isHidden());
    EXPECT_TRUE(harness.window->menuBar()->isHidden());
}

TEST(WpsRecGuiWindow, PreviewUpdatesContinuouslyWithoutARefreshButton)
{
    if (QGuiApplication::platformName() != QStringLiteral("windows")) {
        GTEST_SKIP() << "Requires an interactive Windows desktop";
    }
    class PreviewSourceFactory final : public wpsrec::port::IWpsRecSourceFactory {
    public:
        PreviewSourceFactory()
        {
            m_timer.setTimerType(Qt::PreciseTimer);
            QObject::connect(&m_timer, &QTimer::timeout, [&] {
                m_pts += std::chrono::milliseconds(16);
                (void)m_source->emitFrame(m_pts);
            });
        }

        wpsrec::WpsRecResult<std::unique_ptr<wpsrec::port::IWpsRecVideoSource>> createVideoSource(
            const wpsrec::config::WpsRecVideoTrackConfig& track) override
        {
            auto format = track.format;
            format.width = 640;
            format.height = 360;
            format.pixelFormat = wpsrec::media::WpsRecPixelFormat::Bgra;
            auto source = std::make_unique<wpsrec::test::WpsRecFakeVideoSource>(format);
            m_source = source.get();
            source->setStartHook([this] { m_timer.start(16); });
            source->setStopHook([this] {
                m_timer.stop();
                m_source = nullptr;
            });
            return std::unique_ptr<wpsrec::port::IWpsRecVideoSource>{std::move(source)};
        }

        wpsrec::WpsRecResult<std::unique_ptr<wpsrec::port::IWpsRecAudioSource>> createAudioSource(
            const wpsrec::config::WpsRecAudioTrackConfig&) override
        {
            return wpsrec::WpsRecStatus{wpsrec::WpsRecErrorCode::NotSupported, "video preview only"};
        }

    private:
        QTimer m_timer;
        wpsrec::test::WpsRecFakeVideoSource* m_source{nullptr};
        wpsrec::media::WpsRecMediaTime m_pts{};
    };

    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    const QString stickerPath = files.filePath(QStringLiteral("sticker.png"));
    QImage sticker(48, 48, QImage::Format_ARGB32);
    sticker.fill(Qt::red);
    ASSERT_TRUE(sticker.save(stickerPath));
    wpsrec::gui::WpsRecRecordingSettings settings;
    settings.directory = files.path();
    settings.fullSourceLayers = QStringList{QStringLiteral("image"), stickerPath};
    wpsrec::gui::WpsRecSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.runtime.sources = std::make_unique<PreviewSourceFactory>();
    auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
    ASSERT_NE(preview, nullptr);
    EXPECT_EQ(harness.window->findChild<QPushButton*>(QStringLiteral("previewButton")), nullptr);
    harness.setAdvancedMode(true);
    harness.window->setWindowFlag(Qt::WindowStaysOnTopHint);
    harness.window->show();
    harness.window->raise();
    ASSERT_TRUE(spinUntil([&] { return !preview->pixmap().isNull(); }))
        << preview->text().toStdString() << ' ' << preview->toolTip().toStdString();

    const auto paintSize = preview->pixmap().deviceIndependentSize().toSize();
    QRect frame(QPoint(), paintSize);
    frame.moveCenter(preview->contentsRect().center());
    const auto boxes = wpsrec::gui::sourceLayerRects(paintSize, {{sticker, std::nullopt}});
    const QPoint start = frame.topLeft() + boxes.front().center();
    const QPoint finish = start + QPoint(frame.width() / 3, frame.height() / 3);
    const auto sendPointer = [&](QEvent::Type type, const QPoint& point,
                                 Qt::MouseButton button, Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, preview->mapToGlobal(point), button, buttons, Qt::NoModifier);
        QCoreApplication::sendEvent(preview, &event);
    };
    const auto beforeDrag = preview->pixmap().cacheKey();
    sendPointer(QEvent::MouseButtonPress, start, Qt::LeftButton, Qt::LeftButton);
    sendPointer(QEvent::MouseMove, finish, Qt::NoButton, Qt::LeftButton);
    sendPointer(QEvent::MouseButtonRelease, finish, Qt::LeftButton, Qt::NoButton);
    EXPECT_EQ(preview->pixmap().cacheKey(), beforeDrag);
    const auto positions = store.load().fullSourcePositions;
    ASSERT_EQ(positions.size(), 1);
    const auto coordinates = positions.front().split(',');
    ASSERT_EQ(coordinates.size(), 2);
    EXPECT_GT(coordinates[0].toDouble(), 0.3);
    EXPECT_GT(coordinates[1].toDouble(), 0.3);
    const QPointF savedPosition(coordinates[0].toDouble(), coordinates[1].toDouble());
    const auto boundsFor = [&](qreal scale) {
        return QRectF(wpsrec::gui::sourceLayerRects(paintSize, {{sticker, savedPosition, scale}})
                          .front().translated(frame.topLeft()));
    };
    const auto bounds = boundsFor(1.0);
    const auto bottomRight = bounds.bottomRight().toPoint();
    const QPoint resizeTo = bottomRight + QPoint(20, 20);
    sendPointer(QEvent::MouseButtonPress, bottomRight, Qt::LeftButton, Qt::LeftButton);
    sendPointer(QEvent::MouseMove, resizeTo, Qt::NoButton, Qt::LeftButton);
    sendPointer(QEvent::MouseButtonRelease, resizeTo, Qt::LeftButton, Qt::NoButton);
    const auto resized = QJsonDocument::fromJson(store.load().fullSourceProperties.value(0).toUtf8()).object();
    const auto scale = resized.value(QStringLiteral("scale")).toDouble();
    ASSERT_GT(scale, 1.0);
    const auto grown = boundsFor(scale);
    const auto rotationHandle = QPointF(grown.center().x(), grown.top() - 19.0).toPoint();
    const auto rotateTo = (grown.center() + QPointF(55, -2)).toPoint();
    sendPointer(QEvent::MouseButtonPress, rotationHandle, Qt::LeftButton, Qt::LeftButton);
    sendPointer(QEvent::MouseMove, rotateTo, Qt::NoButton, Qt::LeftButton);
    sendPointer(QEvent::MouseButtonRelease, rotateTo, Qt::LeftButton, Qt::NoButton);
    const auto rotated = QJsonDocument::fromJson(store.load().fullSourceProperties.value(0).toUtf8()).object();
    EXPECT_DOUBLE_EQ(rotated.value(QStringLiteral("rotation")).toDouble(), 90.0);

    qint64 lastKey = preview->pixmap().cacheKey();
    int newFrames = 0;
    QEventLoop measurement;
    QTimer sampler;
    sampler.setTimerType(Qt::PreciseTimer);
    QObject::connect(&sampler, &QTimer::timeout, &measurement, [&] {
        const qint64 key = preview->pixmap().cacheKey();
        if (key != lastKey) {
            lastKey = key;
            ++newFrames;
        }
    });
    sampler.start(2);
    QTimer::singleShot(1000, Qt::PreciseTimer, &measurement, &QEventLoop::quit);
    measurement.exec();
    RecordProperty("displayed_frames", newFrames);
    EXPECT_GE(newFrames, 14) << "Preview update count over one second";
}

TEST(WpsRecGuiWindow, SourcesPanelSupportsAddingRemovingAndDocking)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);

    auto* sources = harness.require<QDockWidget>(QStringLiteral("sourcesDock"));
    auto* list = harness.require<QListWidget>(QStringLiteral("sourcesList"));
    auto* add = harness.require<QPushButton>(QStringLiteral("addSourceButton"));
    auto* edit = harness.require<QPushButton>(QStringLiteral("editSourceButton"));
    auto* remove = harness.require<QPushButton>(QStringLiteral("removeSourceButton"));
    auto* params = harness.require<QWidget>(QStringLiteral("paramsScroll"));
    ASSERT_NE(sources, nullptr);
    ASSERT_NE(list, nullptr);
    ASSERT_NE(add, nullptr);
    ASSERT_NE(edit, nullptr);
    ASSERT_NE(remove, nullptr);
    ASSERT_NE(params, nullptr);
    ASSERT_NE(add->menu(), nullptr);
    const int originalCount = list->count();
    for (auto* action : add->menu()->actions()) {
        if (action->text() == QStringLiteral("麦克风")) {
            action->trigger();
            break;
        }
    }
    EXPECT_EQ(list->count(), originalCount + 1);
    ASSERT_NE(list->currentItem(), nullptr);
    EXPECT_EQ(list->currentItem()->text(), QStringLiteral("麦克风"));
    QTimer::singleShot(0, harness.window.get(), [] {
        auto* editor = QApplication::activeModalWidget();
        EXPECT_NE(editor, nullptr);
        if (editor != nullptr) {
            EXPECT_EQ(editor->windowTitle(), QStringLiteral("麦克风设置"));
            auto* device = editor->findChild<QComboBox*>(QStringLiteral("settingsAudioDeviceCombo"));
            EXPECT_TRUE(device != nullptr && device->isVisible());
            editor->close();
        }
    });
    edit->click();
    remove->click();
    EXPECT_EQ(list->count(), originalCount);
    list->setCurrentRow(0);
    EXPECT_TRUE(params->isHidden());
    EXPECT_FALSE(sources->isAncestorOf(params));
    QTimer::singleShot(0, harness.window.get(), [&] {
        auto* editor = QApplication::activeModalWidget();
        EXPECT_NE(editor, nullptr);
        if (editor != nullptr) {
            EXPECT_EQ(editor->objectName(), QStringLiteral("screenSourceEditor"));
            EXPECT_GE(editor->height(), 280);
            EXPECT_TRUE(editor->isAncestorOf(params));
            editor->close();
        }
    });
    edit->click();
    EXPECT_TRUE(params->isHidden());
    EXPECT_EQ(harness.window->dockWidgetArea(sources), Qt::LeftDockWidgetArea);
    EXPECT_TRUE(sources->isAreaAllowed(Qt::BottomDockWidgetArea));
    sources->close();
    EXPECT_TRUE(sources->isHidden());
    sources->toggleViewAction()->trigger();
    EXPECT_FALSE(sources->isHidden());
    harness.setAdvancedMode(false);
    EXPECT_TRUE(sources->isHidden());
}

TEST(WpsRecGuiWindow, SourceSelectionCollapsesAndTogglesAndCanBeEditedAsAGroup)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    const QString stickerPath = files.filePath(QStringLiteral("sticker.png"));
    QImage sticker(36, 36, QImage::Format_ARGB32);
    sticker.fill(Qt::red);
    ASSERT_TRUE(sticker.save(stickerPath));
    wpsrec::gui::WpsRecRecordingSettings settings;
    settings.directory = files.path();
    settings.previewSnapping = false;
    settings.fullSourceLayers = QStringList{QStringLiteral("image"), stickerPath,
                                            QStringLiteral("image"), stickerPath};
    settings.fullSourcePositions = QStringList{QStringLiteral("0.2,0.2"), QStringLiteral("0.55,0.45")};
    wpsrec::gui::WpsRecSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    harness.window->show();
    auto* list = harness.require<QListWidget>(QStringLiteral("sourcesList"));
    auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
    auto* edit = harness.require<QPushButton>(QStringLiteral("editSourceButton"));
    ASSERT_TRUE(list && preview && edit);
    QPixmap frame(320, 180);
    frame.fill(Qt::black);
    preview->setPixmap(frame);
    pumpEvents();
    EXPECT_TRUE(list->selectedItems().isEmpty());
    EXPECT_FALSE(edit->isEnabled());

    auto* first = list->item(list->count() - 1);
    auto* second = list->item(list->count() - 2);
    const auto sendMouse = [](QWidget* widget, QEvent::Type type, QPoint point,
                              Qt::MouseButton button, Qt::MouseButtons buttons,
                              Qt::KeyboardModifiers modifiers) {
        QMouseEvent event(type, point, widget->mapToGlobal(point), button, buttons, modifiers);
        QCoreApplication::sendEvent(widget, &event);
    };
    const auto click = [&](QListWidgetItem* row, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
        const auto point = list->visualItemRect(row).topLeft() + QPoint(12, 12);
        sendMouse(list->viewport(), QEvent::MouseButtonPress, point, Qt::LeftButton, Qt::LeftButton, modifiers);
        sendMouse(list->viewport(), QEvent::MouseButtonRelease, point, Qt::LeftButton, Qt::NoButton, modifiers);
    };
    click(first);
    ASSERT_EQ(list->selectedItems(), QList<QListWidgetItem*>{first});
    click(first);
    EXPECT_TRUE(list->selectedItems().isEmpty());
    click(first);
    click(second, Qt::ControlModifier);
    ASSERT_EQ(list->selectedItems().size(), 2);
    click(second);
    ASSERT_EQ(list->selectedItems(), QList<QListWidgetItem*>{second});
    click(first, Qt::ShiftModifier);
    ASSERT_EQ(list->selectedItems().size(), 2);

    QRect canvas(QPoint(), frame.size());
    canvas.moveCenter(preview->contentsRect().center());
    const QPoint from = canvas.topLeft() + QPoint(74, 48);
    const QPoint to = from + QPoint(16, 18);
    sendMouse(preview, QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    sendMouse(preview, QEvent::MouseMove, to, Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    sendMouse(preview, QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    EXPECT_EQ(list->selectedItems().size(), 2);
    const auto positions = store.load().fullSourcePositions;
    ASSERT_EQ(positions.size(), 2);
    EXPECT_NEAR(positions[0].section(',', 0, 0).toDouble(), 0.25, 0.002);
    EXPECT_NEAR(positions[1].section(',', 0, 0).toDouble(), 0.60, 0.002);

    const QPoint secondCenter = canvas.topLeft() + QPoint(210, 117);
    for (const qsizetype count : {qsizetype(1), qsizetype(2)}) {
        sendMouse(preview, QEvent::MouseButtonPress, secondCenter, Qt::LeftButton, Qt::LeftButton,
                  Qt::ControlModifier);
        sendMouse(preview, QEvent::MouseButtonRelease, secondCenter, Qt::LeftButton, Qt::NoButton,
                  Qt::ControlModifier);
        EXPECT_EQ(list->selectedItems().size(), count);
    }

    const auto drag = [&](QPoint begin, QPoint end) {
        sendMouse(preview, QEvent::MouseButtonPress, begin, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        sendMouse(preview, QEvent::MouseMove, end, Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        sendMouse(preview, QEvent::MouseButtonRelease, end, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    };
    const QPoint groupCorner = canvas.topLeft() + QPoint(228, 135);
    drag(groupCorner, groupCorner + QPoint(74, 41));
    auto transformed = store.load();
    for (const auto& entry : transformed.fullSourceProperties) {
        EXPECT_NEAR(QJsonDocument::fromJson(entry.toUtf8()).object()
                        .value(QStringLiteral("scale")).toDouble(), 1.5, 0.015);
    }
    QList<wpsrec::gui::WpsRecSourceLayerVisual> visuals;
    for (qsizetype i = 0; i < transformed.fullSourcePositions.size(); ++i) {
        const auto position = transformed.fullSourcePositions[i].split(',');
        ASSERT_EQ(position.size(), 2);
        const auto properties = QJsonDocument::fromJson(transformed.fullSourceProperties[i].toUtf8()).object();
        visuals.append({sticker, QPointF(position[0].toDouble(), position[1].toDouble()),
                        properties.value(QStringLiteral("scale")).toDouble()});
    }
    const auto bounds = wpsrec::gui::sourceLayerRects(canvas.size(), visuals);
    ASSERT_EQ(bounds.size(), 2u);
    const QRectF group = bounds[0].united(bounds[1]).translated(canvas.topLeft());
    drag(QPointF(group.center().x(), group.top() - 19).toPoint(),
         QPointF(group.right() + 19, group.center().y()).toPoint());
    transformed = store.load();
    for (const auto& entry : transformed.fullSourceProperties) {
        EXPECT_NEAR(QJsonDocument::fromJson(entry.toUtf8()).object()
                        .value(QStringLiteral("rotation")).toDouble(), 90.0, 2.0);
    }
    EXPECT_EQ(list->selectedItems().size(), 2);

    QTimer::singleShot(0, harness.window.get(), [] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        ASSERT_NE(dialog, nullptr);
        auto* hidden = dialog->findChild<QCheckBox*>(QStringLiteral("batchSourceHidden"));
        auto* locked = dialog->findChild<QCheckBox*>(QStringLiteral("batchSourceLocked"));
        if (hidden && locked) {
            hidden->setChecked(true);
            locked->setChecked(true);
        } else {
            ADD_FAILURE() << "Batch source controls were not available";
        }
        dialog->accept();
    });
    edit->click();
    const auto properties = store.load().fullSourceProperties;
    ASSERT_EQ(properties.size(), 2);
    for (const auto& entry : properties) {
        const auto state = QJsonDocument::fromJson(entry.toUtf8()).object();
        EXPECT_TRUE(state.value(QStringLiteral("hidden")).toBool());
        EXPECT_TRUE(state.value(QStringLiteral("locked")).toBool());
    }
    EXPECT_EQ(list->selectedItems().size(), 2);
}

TEST(WpsRecGuiWindow, FreeDrawingCanRotateARectangleWithoutChangingItsShape)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    wpsrec::gui::WpsRecRecordingSettings settings;
    settings.directory = files.path();
    settings.fullDrawingEnabled = true;
    settings.previewSnapping = false;
    settings.fullDrawingStrokes = QStringList{QStringLiteral(
        R"({"tool":2,"color":"#ffff5252","width":0.004,"points":[[0.25,0.30],[0.55,0.60]]})")};
    wpsrec::gui::WpsRecSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    harness.window->show();
    auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
    auto* sources = harness.require<QListWidget>(QStringLiteral("sourcesList"));
    auto* drawing = harness.require<wpsrec::gui::WpsRecAnnotationOverlay>(
        QStringLiteral("previewDrawingCanvas"));
    ASSERT_TRUE(preview && sources && drawing);
    QPixmap frame(320, 180);
    frame.fill(Qt::black);
    preview->setPixmap(frame);
    QRect canvas(QPoint(), frame.size());
    canvas.moveCenter(preview->contentsRect().center());
    const auto matches = sources->findItems(QStringLiteral("自由绘图"), Qt::MatchExactly);
    ASSERT_EQ(matches.size(), 1);
    sources->setCurrentItem(matches.front());
    const auto initial = drawing->snapshot();
    ASSERT_EQ(initial.size(), 1u);
    ASSERT_EQ(initial.front().tool, wpsrec::gui::WpsRecAnnotationTool::Rectangle);
    const QPixmap selectedPreview = preview->grab();
    const QRectF bounds = wpsrec::gui::annotationDirtyRect(initial, frame.size(), false)
                              .translated(canvas.topLeft());
    const auto editorEdge = QPointF(bounds.center().x(), bounds.top()).toPoint();
    EXPECT_EQ(selectedPreview.toImage().pixelColor(editorEdge * selectedPreview.devicePixelRatio()),
              QColor(Qt::black));
    const QPointF handle(bounds.center().x(), bounds.top() - 19);
    const QPointF target = bounds.center() + QPointF(45, -45);
    const auto sendMouse = [&](QEvent::Type type, const QPointF& point, Qt::MouseButton button,
                               Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, preview->mapToGlobal(point.toPoint()), button, buttons,
                          Qt::NoModifier);
        QCoreApplication::sendEvent(preview, &event);
    };
    sendMouse(QEvent::MouseButtonPress, handle, Qt::LeftButton, Qt::LeftButton);
    sendMouse(QEvent::MouseMove, target, Qt::NoButton, Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, target, Qt::LeftButton, Qt::NoButton);
    const auto rotated = drawing->snapshot();
    ASSERT_EQ(rotated.size(), 1u);
    ASSERT_EQ(rotated.front().points.size(), 4);
    const auto pixels = [](const QPointF& p) { return QPointF(p.x() * 320, p.y() * 180); };
    const QPointF a = pixels(rotated[0].points[1] - rotated[0].points[0]);
    const QPointF b = pixels(rotated[0].points[2] - rotated[0].points[1]);
    EXPECT_NEAR(a.x(), a.y(), 0.01);
    EXPECT_NEAR(QLineF(QPointF(), a).length(), 96.0, 0.01);
    EXPECT_NEAR(QLineF(QPointF(), b).length(), 54.0, 0.01);
    EXPECT_NEAR(QPointF::dotProduct(a, b), 0.0, 0.01);

    (void)preview->grab();
    const QPointF edge = QPointF(canvas.topLeft()) + pixels(
        (rotated[0].points[0] + rotated[0].points[1]) / 2.0);
    const QPointF moved = edge + QPointF(16, 9);
    sendMouse(QEvent::MouseButtonPress, edge, Qt::LeftButton, Qt::LeftButton);
    sendMouse(QEvent::MouseMove, moved, Qt::NoButton, Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, moved, Qt::LeftButton, Qt::NoButton);
    const auto translated = drawing->snapshot();
    ASSERT_EQ(translated.size(), 1u);
    ASSERT_EQ(translated[0].points.size(), 4);
    for (qsizetype i = 0; i < 4; ++i) {
        const QPointF offset = pixels(translated[0].points[i] - rotated[0].points[i]);
        EXPECT_NEAR(offset.x(), 16.0, 0.01);
        EXPECT_NEAR(offset.y(), 9.0, 0.01);
    }
    (void)preview->grab();
    const QRectF translatedBounds = wpsrec::gui::annotationDirtyRect(translated, frame.size(), false)
                                        .translated(canvas.topLeft());
    const QPointF corner = translatedBounds.bottomRight();
    const QPointF scaledCorner = corner + (corner - translatedBounds.topLeft()) * 0.5;
    sendMouse(QEvent::MouseButtonPress, corner, Qt::LeftButton, Qt::LeftButton);
    sendMouse(QEvent::MouseMove, scaledCorner, Qt::NoButton, Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, scaledCorner, Qt::LeftButton, Qt::NoButton);
    const auto resized = drawing->snapshot();
    ASSERT_EQ(resized.size(), 1u);
    EXPECT_NEAR(resized[0].samplingScale, 1.5, 0.01);
    EXPECT_DOUBLE_EQ(resized[0].widthRatio, initial[0].widthRatio);
    const auto savedDrawing = QJsonDocument::fromJson(
        store.load().fullDrawingStrokes.value(0).toUtf8()).object();
    EXPECT_NEAR(savedDrawing.value(QStringLiteral("samplingScale")).toDouble(), 1.5, 0.01);
    EXPECT_NE(store.load().fullDrawingStrokes, settings.fullDrawingStrokes);
}

TEST(WpsRecGuiWindow, ScalingFreeDrawingWithItsHandlePreservesItsOriginalSamples)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    wpsrec::gui::WpsRecRecordingSettings settings;
    settings.directory = files.path();
    settings.fullDrawingEnabled = true;
    settings.previewSnapping = false;
    wpsrec::gui::WpsRecSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    harness.window->show();
    auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
    auto* sources = harness.require<QListWidget>(QStringLiteral("sourcesList"));
    auto* drawing = harness.require<wpsrec::gui::WpsRecAnnotationOverlay>(
        QStringLiteral("previewDrawingCanvas"));
    ASSERT_TRUE(preview && sources && drawing);

    QPixmap frame(320, 180);
    frame.fill(Qt::black);
    preview->setPixmap(frame);
    QRect canvas(QPoint(), frame.size());
    canvas.moveCenter(preview->contentsRect().center());
    wpsrec::gui::WpsRecAnnotationStroke stroke;
    stroke.samplingSize = frame.size();
    for (int x = 0; x <= 32; ++x) {
        const int jitter = x % 4 == 1 ? 1 : x % 4 == 2 ? -1 : 0;
        stroke.points.append(QPointF((80 + x) / 320.0, (50 + x * 5 / 8 + jitter) / 180.0));
    }
    drawing->replaceStrokes({stroke});
    const auto matches = sources->findItems(QStringLiteral("自由绘图"), Qt::MatchExactly);
    ASSERT_EQ(matches.size(), 1);
    sources->setCurrentItem(matches.front());
    (void)preview->grab();

    const QRectF bounds = wpsrec::gui::annotationDirtyRect({stroke}, frame.size(), false)
                              .translated(canvas.topLeft());
    const QPointF handle = bounds.bottomRight();
    const QPointF target = bounds.topLeft() + (handle - bounds.topLeft()) * 4;
    const auto sendMouse = [&](QEvent::Type type, const QPointF& point, Qt::MouseButton button,
                               Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, preview->mapToGlobal(point.toPoint()), button, buttons,
                          Qt::NoModifier);
        QCoreApplication::sendEvent(preview, &event);
    };
    sendMouse(QEvent::MouseButtonPress, handle, Qt::LeftButton, Qt::LeftButton);
    sendMouse(QEvent::MouseMove, target, Qt::NoButton, Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, target, Qt::LeftButton, Qt::NoButton);

    const auto resized = drawing->snapshot();
    ASSERT_EQ(resized.size(), 1u);
    EXPECT_EQ(resized[0].points, stroke.points);
    EXPECT_NEAR(resized[0].placement.m11(), 4.0, 0.01);
    EXPECT_NEAR(resized[0].placement.m22(), 4.0, 0.01);

    sources->clearSelection();
    const QPixmap rendered = preview->grab();
    const QImage image = rendered.toImage();
    const auto toDevice = [&](const QPointF& point) {
        const QPointF transformed = resized[0].placement.map(point);
        return (QPointF(canvas.topLeft())
            + QPointF(transformed.x() * canvas.width(), transformed.y() * canvas.height()))
            * rendered.devicePixelRatio();
    };
    const QPointF first = toDevice(stroke.points.front());
    const QPointF last = toDevice(stroke.points.back());
    qreal maxDeviation = 0.0;
    for (int x = qRound(first.x()) + 12; x < qRound(last.x()) - 12; ++x) {
        const qreal fraction = (x + 0.5 - first.x()) / (last.x() - first.x());
        const qreal expectedY = first.y() + (last.y() - first.y()) * fraction;
        const int center = qRound(expectedY);
        int coverage = 0;
        qreal weightedY = 0.0;
        for (int y = center - 10; y <= center + 10; ++y) {
            const int red = image.pixelColor(x, y).red();
            coverage += red;
            weightedY += red * (y + 0.5);
        }
        ASSERT_GT(coverage, 0);
        maxDeviation = std::max(maxDeviation, std::abs(weightedY / coverage - expectedY));
    }
    EXPECT_LT(maxDeviation, 0.9);

    WindowHarness reopened(WpsRecFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(reopened.ready());
    auto* loadedDrawing = reopened.require<wpsrec::gui::WpsRecAnnotationOverlay>(
        QStringLiteral("previewDrawingCanvas"));
    ASSERT_NE(loadedDrawing, nullptr);
    const auto loaded = loadedDrawing->snapshot();
    ASSERT_EQ(loaded.size(), 1u);
    EXPECT_EQ(loaded[0].points, stroke.points);
    EXPECT_EQ(loaded[0].placement, resized[0].placement);
}

TEST(WpsRecGuiWindow, FreeDrawingSourceReusesTheToolbarAndRestoresStrokes)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    wpsrec::gui::WpsRecRecordingSettings settings;
    settings.directory = files.path();
    wpsrec::gui::WpsRecSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    QSize samplingSize;
    {
        WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, store.path());
        ASSERT_TRUE(harness.ready());
        harness.setAdvancedMode(true);
        harness.window->show();
        auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
        auto* add = harness.require<QPushButton>(QStringLiteral("addSourceButton"));
        ASSERT_NE(preview, nullptr);
        ASSERT_NE(add, nullptr);
        ASSERT_NE(add->menu(), nullptr);
        QPixmap frame(320, 180);
        frame.fill(Qt::black);
        preview->setPixmap(frame);
        pumpEvents();
        const QRect originalViewport = preview->geometry();
        for (auto* action : add->menu()->actions()) {
            if (action->text() == QStringLiteral("自由绘图")) {
                action->trigger();
                break;
            }
        }
        auto* drawing = harness.require<wpsrec::gui::WpsRecAnnotationOverlay>(
            QStringLiteral("previewDrawingCanvas"));
        auto* tools = harness.require<wpsrec::gui::WpsRecAnnotationToolbar>(
            QStringLiteral("previewDrawingToolbar"));
        ASSERT_NE(drawing, nullptr);
        ASSERT_NE(tools, nullptr);
        EXPECT_TRUE(tools->isVisible());
        EXPECT_TRUE(tools->isWindow());
        EXPECT_EQ(tools->windowType(), Qt::Tool);
        EXPECT_EQ(tools->parentWidget(), harness.window.get());
        EXPECT_EQ(preview->geometry(), originalViewport);
        const auto pointer = [](QWidget* widget, QEvent::Type type, QPoint point,
                                Qt::MouseButton button, Qt::MouseButtons buttons) {
            QMouseEvent event(type, point, widget->mapToGlobal(point), button, buttons, Qt::NoModifier);
            QCoreApplication::sendEvent(widget, &event);
        };
        const QPoint grip(6, 6);
        const QPoint destination(harness.window->frameGeometry().right() + 24, tools->y());
        pointer(tools, QEvent::MouseButtonPress, grip, Qt::LeftButton, Qt::LeftButton);
        pointer(tools, QEvent::MouseMove, tools->mapFromGlobal(destination + grip),
                Qt::NoButton, Qt::LeftButton);
        pointer(tools, QEvent::MouseButtonRelease, grip, Qt::LeftButton, Qt::NoButton);
        EXPECT_EQ(tools->pos(), destination);
        EXPECT_FALSE(harness.window->frameGeometry().contains(tools->frameGeometry().topLeft()));
        EXPECT_EQ(preview->geometry(), originalViewport);
        const auto mouse = [drawing](QEvent::Type type, QPoint point, Qt::MouseButton button,
                                     Qt::MouseButtons buttons) {
            QMouseEvent event(type, point, drawing->mapToGlobal(point), button, buttons, Qt::NoModifier);
            QCoreApplication::sendEvent(drawing, &event);
        };
        mouse(QEvent::MouseButtonPress, QPoint(60, 60), Qt::LeftButton, Qt::LeftButton);
        mouse(QEvent::MouseMove, QPoint(110, 90), Qt::NoButton, Qt::LeftButton);
        mouse(QEvent::MouseButtonRelease, QPoint(110, 90), Qt::LeftButton, Qt::NoButton);
        ASSERT_EQ(drawing->strokeCount(), 1u);
        samplingSize = drawing->size() * drawing->devicePixelRatioF();
        QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QCoreApplication::sendEvent(drawing, &escape);
        EXPECT_FALSE(tools->isVisible());
        EXPECT_EQ(drawing->strokeCount(), 1u);
        EXPECT_EQ(store.load().fullDrawingStrokes.size(), 1);
        (void)preview->grab();
        const QPoint stroke = drawing->pos() + QPoint(60, 60);
        pointer(preview, QEvent::MouseButtonDblClick, stroke, Qt::LeftButton, Qt::LeftButton);
        EXPECT_TRUE(tools->isVisible());
        EXPECT_EQ(tools->pos(), destination);
        EXPECT_EQ(preview->geometry(), originalViewport);
        QCoreApplication::sendEvent(drawing, &escape);
        QTimer::singleShot(0, harness.window.get(), [] {
            auto* dialog = QApplication::activeModalWidget();
            EXPECT_NE(dialog, nullptr);
            if (dialog) {
                EXPECT_EQ(dialog->objectName(), QStringLiteral("screenSourceEditor"));
                dialog->close();
            }
        });
        const QPoint background = drawing->pos() + QPoint(220, 120);
        pointer(preview, QEvent::MouseButtonDblClick, background, Qt::LeftButton, Qt::LeftButton);
        QTimer::singleShot(0, harness.window.get(), [] {
            auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
            ASSERT_NE(menu, nullptr);
            bool hasCursor = false;
            for (const auto* action : menu->actions()) {
                hasCursor |= action->text() == QStringLiteral("鼠标指针设置…");
            }
            EXPECT_TRUE(hasCursor);
            menu->close();
        });
        QContextMenuEvent context(QContextMenuEvent::Mouse, background,
                                  preview->mapToGlobal(background));
        QCoreApplication::sendEvent(preview, &context);
    }
    WindowHarness restored(WpsRecFakeGuiSession::Mode::Succeed, store.path());
    auto* drawing = restored.require<wpsrec::gui::WpsRecAnnotationOverlay>(
        QStringLiteral("previewDrawingCanvas"));
    ASSERT_NE(drawing, nullptr);
    ASSERT_EQ(drawing->strokeCount(), 1u);
    EXPECT_EQ(drawing->snapshot().front().samplingSize, samplingSize);
}

TEST(WpsRecGuiWindow, SourceVisibilityAndLockApplyIndependentlyAndSurviveReload)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    const QString stickerPath = files.filePath(QStringLiteral("red.png"));
    QImage sticker(40, 40, QImage::Format_ARGB32);
    sticker.fill(Qt::red);
    ASSERT_TRUE(sticker.save(stickerPath));
    wpsrec::gui::WpsRecRecordingSettings settings;
    settings.directory = files.path();
    settings.fullSourceLayers = QStringList{QStringLiteral("image"), stickerPath};
    settings.fullSourcePositions = QStringList{QStringLiteral("0.25,0.25")};
    wpsrec::gui::WpsRecSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    {
        WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, store.path());
        ASSERT_TRUE(harness.ready());
        harness.setAdvancedMode(true);
        harness.window->show();
        auto* list = harness.require<QListWidget>(QStringLiteral("sourcesList"));
        auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
        auto* edit = harness.require<QPushButton>(QStringLiteral("editSourceButton"));
        ASSERT_TRUE(list && preview && edit);
        QPixmap background(320, 180);
        background.fill(Qt::blue);
        preview->setPixmap(background);
        pumpEvents();
        const int row = list->count() - 1;
        list->setCurrentRow(row);
        auto* imageRow = list->itemWidget(list->item(row));
        ASSERT_NE(imageRow, nullptr);
        auto* eye = imageRow->findChild<QToolButton*>(QStringLiteral("sourceVisibilityButton"));
        auto* lock = imageRow->findChild<QToolButton*>(QStringLiteral("sourceLockButton"));
        ASSERT_TRUE(eye && lock);
        EXPECT_FALSE(eye->icon().isNull());
        EXPECT_FALSE(lock->icon().isNull());
        QRect canvas(QPoint(), background.size());
        canvas.moveCenter(preview->contentsRect().center());
        const QPoint stickerPoint = canvas.topLeft() + QPoint(90, 55);
        const auto pixel = [&](QPoint point) {
            const QPixmap image = preview->grab();
            return image.toImage().pixelColor(point * image.devicePixelRatio());
        };
        EXPECT_EQ(pixel(stickerPoint), QColor(Qt::red));
        lock->click();
        EXPECT_FALSE(edit->isEnabled());
        EXPECT_EQ(pixel(stickerPoint), QColor(Qt::red));
        const auto move = [&](QEvent::Type type, QPoint point, Qt::MouseButton button,
                              Qt::MouseButtons buttons) {
            QMouseEvent event(type, point, preview->mapToGlobal(point), button, buttons,
                              Qt::NoModifier);
            QCoreApplication::sendEvent(preview, &event);
        };
        move(QEvent::MouseButtonPress, stickerPoint, Qt::LeftButton, Qt::LeftButton);
        move(QEvent::MouseMove, stickerPoint + QPoint(50, 25), Qt::NoButton, Qt::LeftButton);
        move(QEvent::MouseButtonRelease, stickerPoint + QPoint(50, 25), Qt::LeftButton, Qt::NoButton);
        EXPECT_EQ(pixel(stickerPoint), QColor(Qt::red));
        eye->click();
        EXPECT_EQ(pixel(stickerPoint), QColor(Qt::blue));
        auto* screenRow = list->itemWidget(list->item(0));
        ASSERT_NE(screenRow, nullptr);
        auto* screenEye = screenRow->findChild<QToolButton*>(QStringLiteral("sourceVisibilityButton"));
        ASSERT_NE(screenEye, nullptr);
        screenEye->click();
        EXPECT_EQ(pixel(stickerPoint), QColor(Qt::black));
    }
    WindowHarness restored(WpsRecFakeGuiSession::Mode::Succeed, store.path());
    auto* list = restored.require<QListWidget>(QStringLiteral("sourcesList"));
    ASSERT_NE(list, nullptr);
    auto* row = list->itemWidget(list->item(list->count() - 1));
    ASSERT_NE(row, nullptr);
    auto* eye = row->findChild<QToolButton*>(QStringLiteral("sourceVisibilityButton"));
    auto* lock = row->findChild<QToolButton*>(QStringLiteral("sourceLockButton"));
    ASSERT_TRUE(eye && lock);
    EXPECT_TRUE(eye->isChecked());
    EXPECT_TRUE(lock->isChecked());
    EXPECT_NE(store.load().fullHiddenSources, 0u);
}

TEST(WpsRecGuiWindow, FullSizeScreenSourceCanBeDraggedBeforeResizing)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    wpsrec::gui::WpsRecRecordingSettings settings;
    settings.directory = files.path();
    wpsrec::gui::WpsRecSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    harness.window->show();
    auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
    ASSERT_NE(preview, nullptr);

    QPixmap frame(320, 180);
    frame.fill(Qt::blue);
    preview->setPixmap(frame);
    pumpEvents();
    QRect canvas(QPoint(), frame.size());
    canvas.moveCenter(preview->contentsRect().center());
    const QPoint start = canvas.center();
    const QPoint end = start - QPoint(80, 0);
    const auto send = [&](QEvent::Type type, QPoint point, Qt::MouseButton button, Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, preview->mapToGlobal(point), button, buttons, Qt::NoModifier);
        QCoreApplication::sendEvent(preview, &event);
    };
    send(QEvent::MouseButtonPress, start, Qt::LeftButton, Qt::LeftButton);
    send(QEvent::MouseMove, end, Qt::NoButton, Qt::LeftButton);
    send(QEvent::MouseButtonRelease, end, Qt::LeftButton, Qt::NoButton);

    EXPECT_EQ(store.load().fullScreenPlacement, QRectF(-0.25, 0, 1, 1));
    const QPixmap output = preview->grab();
    const QImage pixels = output.toImage();
    EXPECT_EQ(pixels.pixelColor((canvas.topLeft() + QPoint(100, 100)) * output.devicePixelRatio()),
              QColor(Qt::blue));
    EXPECT_EQ(pixels.pixelColor((canvas.topLeft() + QPoint(280, 100)) * output.devicePixelRatio()),
              QColor(Qt::black));
}

TEST(WpsRecGuiWindow, ScreenSourceCanBeResizedAndMovedWithOptionalSnapping)
{
    for (const bool snap : {true, false}) {
        QTemporaryDir files;
        ASSERT_TRUE(files.isValid());
        wpsrec::gui::WpsRecRecordingSettings settings;
        settings.directory = files.path();
        settings.previewSnapping = snap;
        wpsrec::gui::WpsRecSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
        ASSERT_TRUE(store.save(settings));
        WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, store.path());
        ASSERT_TRUE(harness.ready());
        harness.setAdvancedMode(true);
        harness.window->show();
        auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
        auto* sources = harness.require<QListWidget>(QStringLiteral("sourcesList"));
        ASSERT_TRUE(preview && sources);
        sources->setCurrentRow(0);
        QPixmap frame(320, 180);
        frame.fill(Qt::blue);
        preview->setPixmap(frame);
        pumpEvents();
        QRect frameRect(QPoint(), frame.size());
        frameRect.moveCenter(preview->contentsRect().center());
        const QRectF canvas(frameRect);
        const auto pointer = [&](QEvent::Type type, QPointF point, Qt::MouseButton button,
                                 Qt::MouseButtons buttons) {
            QMouseEvent event(type, point, preview->mapToGlobal(point.toPoint()), button, buttons,
                              Qt::NoModifier);
            QCoreApplication::sendEvent(preview, &event);
        };
        const auto drag = [&](QPointF start, QPointF finish) {
            pointer(QEvent::MouseButtonPress, start, Qt::LeftButton, Qt::LeftButton);
            pointer(QEvent::MouseMove, finish, Qt::NoButton, Qt::LeftButton);
            pointer(QEvent::MouseButtonRelease, finish, Qt::LeftButton, Qt::NoButton);
        };
        drag(canvas.bottomRight(), canvas.center());
        auto saved = store.load();
        EXPECT_NEAR(saved.fullScreenPlacement.width(), 0.5, 0.01);
        EXPECT_NEAR(saved.fullScreenPlacement.height(), 0.5, 0.01);
        const QPointF start = canvas.topLeft() + QPointF(40, 30);
        drag(start, start + QPointF(canvas.width() / 4 + 5, 0));
        saved = store.load();
        EXPECT_EQ(saved.previewSnapping, snap);
        EXPECT_NEAR(saved.fullScreenPlacement.center().x(), snap ? 0.5 : 0.5 + 5.0 / canvas.width(),
                    0.002);
        const QPixmap output = preview->grab();
        EXPECT_EQ(output.toImage().pixelColor(
            (canvas.topLeft() + QPointF(12, 100)).toPoint() * output.devicePixelRatio()),
            QColor(Qt::black));
        EXPECT_EQ(output.toImage().pixelColor(
            (canvas.topLeft() + QPointF(150, 60)).toPoint() * output.devicePixelRatio()),
            QColor(Qt::blue));
        const QPointF from = canvas.topLeft() + QPointF(120, 30);
        drag(from, from - QPointF(105, 0));
        EXPECT_LT(store.load().fullScreenPlacement.left(), 0.0);
    }
}

TEST(WpsRecGuiWindow, SharedScreenCopiesAreSeparatePersistentSourceRows)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    wpsrec::gui::WpsRecRecordingSettings settings;
    settings.directory = files.path();
    wpsrec::gui::WpsRecSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    {
        WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, store.path());
        ASSERT_TRUE(harness.ready());
        harness.setAdvancedMode(true);
        auto* list = harness.require<QListWidget>(QStringLiteral("sourcesList"));
        auto* add = harness.require<QPushButton>(QStringLiteral("addSourceButton"));
        ASSERT_TRUE(list && add && add->menu());
        const int before = list->count();
        QAction* screen = nullptr;
        for (auto* action : add->menu()->actions()) {
            if (action->text() == QStringLiteral("屏幕采集")) {
                screen = action;
                break;
            }
        }
        ASSERT_NE(screen, nullptr);
        screen->trigger();
        screen->trigger();
        EXPECT_EQ(list->count(), before + 2);
        const auto saved = store.load().fullSourceLayers;
        ASSERT_EQ(saved.size(), 4);
        EXPECT_EQ(saved[0], QStringLiteral("screen"));
        EXPECT_EQ(saved[2], QStringLiteral("screen"));
    }
    WindowHarness restored(WpsRecFakeGuiSession::Mode::Succeed, store.path());
    auto* list = restored.require<QListWidget>(QStringLiteral("sourcesList"));
    ASSERT_NE(list, nullptr);
    ASSERT_GE(list->count(), 3);
    EXPECT_EQ(list->item(list->count() - 1)->text(), QStringLiteral("屏幕采集副本"));
    EXPECT_EQ(list->item(list->count() - 2)->text(), QStringLiteral("屏幕采集副本"));
}

TEST(WpsRecGuiWindow, TextLayerEditorSavesContentAndAppearance)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    wpsrec::gui::WpsRecRecordingSettings settings;
    settings.directory = files.path();
    settings.fullSourceLayers = QStringList{QStringLiteral("text"), QStringLiteral("原文")};
    settings.fullSourcePositions = QStringList{QStringLiteral("0.3,0.4")};
    wpsrec::gui::WpsRecSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    auto* sources = harness.require<QListWidget>(QStringLiteral("sourcesList"));
    auto* edit = harness.require<QPushButton>(QStringLiteral("editSourceButton"));
    ASSERT_NE(sources, nullptr);
    ASSERT_NE(edit, nullptr);
    sources->setCurrentRow(sources->count() - 1);
    QTimer::singleShot(0, harness.window.get(), [] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        ASSERT_NE(dialog, nullptr);
        auto* text = dialog->findChild<QPlainTextEdit*>(QStringLiteral("sourceTextEdit"));
        auto* bold = dialog->findChild<QCheckBox*>(QStringLiteral("sourceTextBold"));
        EXPECT_NE(text, nullptr);
        EXPECT_NE(bold, nullptr);
        if (text && bold) {
            EXPECT_EQ(text->toPlainText(), QStringLiteral("原文"));
            text->setPlainText(QStringLiteral("第一行\n第二行"));
            bold->setChecked(true);
        }
        dialog->accept();
    });
    edit->click();
    const auto edited = store.load();
    EXPECT_EQ(edited.fullSourceLayers.value(1), QStringLiteral("第一行\n第二行"));
    EXPECT_EQ(edited.fullSourcePositions.value(0), QStringLiteral("0.3,0.4"));
    const auto properties = QJsonDocument::fromJson(
        edited.fullSourceProperties.value(0).toUtf8()).object();
    EXPECT_TRUE(properties.value(QStringLiteral("bold")).toBool());
}

TEST(WpsRecGuiWindow, SimpleSourcesCanInheritAndReturnToTheirOwnProfile)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    auto* audio = harness.require<QComboBox>(QStringLiteral("audioModeCombo"));
    auto* settings = harness.require<QPushButton>(QStringLiteral("settingsButton"));
    auto* target = harness.require<QComboBox>(QStringLiteral("targetCombo"));
    const auto none = static_cast<int>(wpsrec::gui::WpsRecAudioMode::None);
    const auto mic = static_cast<int>(wpsrec::gui::WpsRecAudioMode::Microphone);
    ASSERT_EQ(audio->currentData().toInt(), none);
    harness.setAdvancedMode(true);
    audio->setCurrentIndex(audio->findData(mic));
    harness.setAdvancedMode(false);
    EXPECT_EQ(audio->currentData().toInt(), none);

    const auto setInheritance = [&](bool inherit) {
        QTimer::singleShot(0, harness.window.get(), [inherit] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            ASSERT_NE(dialog, nullptr);
            auto* toggle = dialog->findChild<QCheckBox*>(QStringLiteral("inheritFullSources"));
            auto* tabs = dialog->findChild<QTabWidget*>(QStringLiteral("settingsTabs"));
            EXPECT_NE(toggle, nullptr);
            EXPECT_NE(tabs, nullptr);
            if (toggle && tabs) {
                toggle->setChecked(inherit);
                EXPECT_EQ(tabs->isTabVisible(1), !inherit);
                EXPECT_EQ(tabs->isTabVisible(2), !inherit);
            }
            dialog->accept();
        });
        settings->click();
    };
    setInheritance(true);
    EXPECT_EQ(audio->currentData().toInt(), mic);
    EXPECT_TRUE(target->isHidden());
    setInheritance(false);
    EXPECT_EQ(audio->currentData().toInt(), none);
    EXPECT_FALSE(target->isHidden());
    harness.setAdvancedMode(true);
    EXPECT_EQ(audio->currentData().toInt(), mic);
}

TEST(WpsRecGuiWindow, FloatingBarScreenshotButtonAsksTheWindowToShoot)
{
    // 录制中主窗口通常已经藏起来了，悬浮条上的截图是唯一的入口。这里不起主窗口，
    // 只验证按钮存在、点了会发信号——真正的抓帧路径由 takeScreenshot() 自己的用例覆盖。
    wpsrec::gui::WpsRecFloatingBar bar;
    auto* button = bar.findChild<QPushButton*>(QStringLiteral("floatingScreenshotButton"));
    ASSERT_NE(button, nullptr);
    EXPECT_FALSE(button->isHidden());
    EXPECT_EQ(button->toolTip(), QStringLiteral("截图"));

    int requests = 0;
    QObject::connect(&bar, &wpsrec::gui::WpsRecFloatingBar::screenshotRequested, &bar,
                     [&requests] { ++requests; });
    button->click();
    EXPECT_EQ(requests, 1);
}

TEST(WpsRecGuiWindow, FloatingBarAnnotationButtonTogglesWithoutFeedback)
{
    wpsrec::gui::WpsRecFloatingBar bar;
    auto* button = bar.findChild<QPushButton*>(QStringLiteral("floatingAnnotationButton"));
    ASSERT_NE(button, nullptr);
    EXPECT_TRUE(button->isCheckable());
    // 悬浮条上只放画笔图标，不再用“标”这个字。
    EXPECT_TRUE(button->text().isEmpty());
    EXPECT_FALSE(button->icon().isNull());

    int toggles = 0;
    QObject::connect(&bar, &wpsrec::gui::WpsRecFloatingBar::annotationToggled, &bar,
                     [&toggles](bool) { ++toggles; });
    button->click();
    EXPECT_TRUE(button->isChecked());
    EXPECT_EQ(toggles, 1);

    // 主窗口在录制结束时同步按钮状态，不能再发一次 toggled，否则会递归地又开一轮标注。
    bar.setAnnotationActive(false);
    EXPECT_FALSE(button->isChecked());
    EXPECT_EQ(toggles, 1);
}

TEST(WpsRecGuiWindow, CountdownHidesMainWindowBeforeTicking)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* countdown = harness.require<QComboBox>(QStringLiteral("countdownCombo"));
    ASSERT_NE(countdown, nullptr);
    const int five = countdown->findData(5);
    ASSERT_GE(five, 0);
    countdown->setCurrentIndex(five);

    harness.window->show();
    pumpEvents();
    ASSERT_TRUE(harness.window->isVisible());
    harness.elapsed->setText(QStringLiteral("00:12:34"));

    harness.clickStart();
    pumpEvents();

    // 关键顺序：准备一成功就收窗口，而不是等倒计时归零。用户勾了"开始录制时隐藏窗口"，
    // 倒计时这几秒主窗口却还杵在桌面上，看起来就像设置没生效。
    EXPECT_FALSE(harness.window->isVisible()) << "倒计时开始前主窗口就该收起";
    auto* bar = findTopLevelWidget<wpsrec::gui::WpsRecFloatingBar>(
        QStringLiteral("floatingBar"));
    ASSERT_NE(bar, nullptr);
    EXPECT_TRUE(bar->isVisible()) << "主窗口收起后，悬浮条必须已经出来";
    auto* barElapsed = bar->findChild<QLabel*>(QStringLiteral("floatingElapsedLabel"));
    ASSERT_NE(barElapsed, nullptr);
    EXPECT_EQ(barElapsed->text(), QStringLiteral("00:00:00"))
        << "准备成功后就该归零，不能等倒计时结束";
    auto* shot = bar->findChild<QPushButton*>(QStringLiteral("floatingScreenshotButton"));
    ASSERT_NE(shot, nullptr);
    EXPECT_TRUE(shot->isVisible()) << "倒计时里也要能截图";
    EXPECT_TRUE(harness.stateText->text().contains(QStringLiteral("秒后开始")));

    // 取消倒计时：窗口要回来，悬浮条要收起，不能留下一个空桌面。
    auto* stop = bar->findChild<QPushButton*>(QStringLiteral("floatingStopButton"));
    ASSERT_NE(stop, nullptr);
    stop->click();
    pumpEvents();
    EXPECT_TRUE(harness.window->isVisible()) << "取消倒计时后主窗口要还原";
    EXPECT_FALSE(bar->isVisible());
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("就绪"));
}

TEST(WpsRecGuiWindow, FloatingAnnotationButtonShowsTheAnnotationWindows)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* countdown = harness.require<QComboBox>(QStringLiteral("countdownCombo"));
    ASSERT_NE(countdown, nullptr);
    const int zero = countdown->findData(0);
    ASSERT_GE(zero, 0);
    countdown->setCurrentIndex(zero);

    harness.window->show();
    pumpEvents();
    harness.clickStart();
    ASSERT_TRUE(spinUntil([&] {
        return harness.stateText->text().contains(QStringLiteral("录制"));
    }, 3000));
    pumpEvents();

    auto* bar = findTopLevelWidget<wpsrec::gui::WpsRecFloatingBar>(
        QStringLiteral("floatingBar"));
    ASSERT_NE(bar, nullptr);
    auto* annotation = bar->findChild<QPushButton*>(QStringLiteral("floatingAnnotationButton"));
    ASSERT_NE(annotation, nullptr);

    annotation->click();
    pumpEvents();
    auto* overlay = findTopLevelWidget<wpsrec::gui::WpsRecAnnotationOverlay>(
        QStringLiteral("annotationOverlay"));
    ASSERT_NE(overlay, nullptr);
    EXPECT_TRUE(overlay->isVisible()) << "点“标”应出现覆盖层";
    auto* toolbar = findTopLevelWidget<wpsrec::gui::WpsRecAnnotationToolbar>(
        QStringLiteral("annotationToolbar"));
    ASSERT_NE(toolbar, nullptr);
    EXPECT_TRUE(toolbar->isVisible()) << "工具条要和覆盖层一起出现";

    // 三个窗口各自独立，层次固定为“录制工具 > 绘制工具 > 画布”。先强制把画布激活，
    // 再确认事件过滤器把录制工具和绘制工具重新抬回画布之上。
    auto rootWindowAt = [](QWidget* widget, const QPoint& logicalPoint) -> HWND {
        // Qt 的全局坐标是设备无关像素；WindowFromPoint 要的是物理像素。
        const qreal ratio = widget->devicePixelRatioF();
        const POINT native{ qRound(logicalPoint.x() * ratio), qRound(logicalPoint.y() * ratio) };
        const HWND hit = WindowFromPoint(native);
        return hit != nullptr ? GetAncestor(hit, GA_ROOT) : nullptr;
    };
    QEvent activate(QEvent::WindowActivate);
    QCoreApplication::sendEvent(overlay, &activate);
    pumpEvents();

    EXPECT_EQ(rootWindowAt(bar, bar->frameGeometry().center()),
              reinterpret_cast<HWND>(bar->winId()))
        << "录制工具应位于绘制工具和画布之上";
    EXPECT_EQ(rootWindowAt(toolbar, toolbar->frameGeometry().center()),
              reinterpret_cast<HWND>(toolbar->winId()))
        << "绘制工具应位于画布之上";
    EXPECT_EQ(rootWindowAt(overlay, overlay->mapToGlobal(QPoint(40, overlay->height() - 40))),
              reinterpret_cast<HWND>(overlay->winId()))
        << "画布应位于最下层但仍能接收绘制";

    annotation->click();
    pumpEvents();
    EXPECT_FALSE(overlay->isVisible());
    EXPECT_FALSE(toolbar->isVisible());

    auto* stop = bar->findChild<QPushButton*>(QStringLiteral("floatingStopButton"));
    ASSERT_NE(stop, nullptr);
    stop->click();
    pumpEvents();
}

TEST(WpsRecGuiWindow, RecordingModeSelectionOnlyUpdatesState)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* target = harness.require<QComboBox>(QStringLiteral("targetCombo"));
    auto* select = harness.require<QPushButton>(QStringLiteral("selectTargetButton"));
    auto* hint = harness.require<QLabel>(QStringLiteral("hintLabel"));
    ASSERT_NE(target, nullptr);
    ASSERT_NE(select, nullptr);
    ASSERT_NE(hint, nullptr);

    // 默认第一项是整屏：不需要选择，按钮禁用。
    EXPECT_FALSE(select->isEnabled());
    EXPECT_TRUE(select->toolTip().contains(QStringLiteral("整屏")));

    // 切到区域：只更新按钮/提示，**不能**弹框选——弹了这条用例会卡在模态循环里。
    const int region = target->findData(QStringLiteral("region"));
    ASSERT_GE(region, 0);
    target->setCurrentIndex(region);
    pumpEvents();
    EXPECT_TRUE(select->isEnabled());
    EXPECT_TRUE(select->toolTip().contains(QStringLiteral("区域")));
    EXPECT_TRUE(hint->text().contains(QStringLiteral("选择"))) << hint->text().toStdString();
    EXPECT_TRUE(harness.resolution->text().contains(QStringLiteral("未框选")))
        << harness.resolution->text().toStdString();

    // 切到窗口：同理，只更新状态。
    const int window = target->findData(QStringLiteral("window"));
    ASSERT_GE(window, 0);
    target->setCurrentIndex(window);
    pumpEvents();
    EXPECT_TRUE(select->isEnabled());
    EXPECT_TRUE(select->toolTip().contains(QStringLiteral("窗口")));
    EXPECT_TRUE(hint->text().contains(QStringLiteral("选择"))) << hint->text().toStdString();
    EXPECT_TRUE(harness.resolution->text().contains(QStringLiteral("未选择")))
        << harness.resolution->text().toStdString();
}

TEST(WpsRecGuiWindow, WindowModeWaitsForAnExplicitPick)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* target = harness.require<QComboBox>(QStringLiteral("targetCombo"));
    auto* select = harness.require<QPushButton>(QStringLiteral("selectTargetButton"));
    ASSERT_NE(target, nullptr);
    ASSERT_NE(select, nullptr);

    const int window = target->findData(QStringLiteral("window"));
    ASSERT_GE(window, 0);
    target->setCurrentIndex(window);
    pumpEvents();

    // 点"选择"应打开窗口列表；用例里用定时器把它取消，验证"取消后没有自动选窗口"。
    bool pickerShown = false;
    QTimer::singleShot(50, [&pickerShown] {
        if (QWidget* modal = QApplication::activeModalWidget()) {
            pickerShown = true;
            modal->close();
        }
    });
    select->click();
    QCoreApplication::processEvents();

    EXPECT_TRUE(pickerShown) << "窗口模式点选择应弹出窗口列表";
    EXPECT_FALSE(harness.window->isMinimized()) << "点选择不应自动最小化主窗口";
    EXPECT_TRUE(harness.resolution->text().contains(QStringLiteral("未选择")))
        << "取消选择后不能替用户挑一个窗口：" << harness.resolution->text().toStdString();
    EXPECT_TRUE(select->isEnabled());
}

TEST(WpsRecGuiWindow, StartRefusesIncompleteRegionOrWindowMode)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* target = harness.require<QComboBox>(QStringLiteral("targetCombo"));
    auto* hint = harness.require<QLabel>(QStringLiteral("hintLabel"));
    ASSERT_NE(target, nullptr);
    ASSERT_NE(hint, nullptr);

    const int region = target->findData(QStringLiteral("region"));
    ASSERT_GE(region, 0);
    target->setCurrentIndex(region);
    pumpEvents();
    harness.clickStart();
    pumpEvents();
    EXPECT_EQ(harness.factory->last(), nullptr) << "区域模式没框选就不该创建会话";
    EXPECT_TRUE(hint->text().contains(QStringLiteral("区域"))) << hint->text().toStdString();
    EXPECT_TRUE(harness.start->isEnabled());

    const int window = target->findData(QStringLiteral("window"));
    ASSERT_GE(window, 0);
    target->setCurrentIndex(window);
    pumpEvents();
    harness.clickStart();
    pumpEvents();
    EXPECT_EQ(harness.factory->last(), nullptr) << "窗口模式没选窗口就不该创建会话";
    EXPECT_TRUE(hint->text().contains(QStringLiteral("窗口"))) << hint->text().toStdString();
    EXPECT_TRUE(harness.start->isEnabled());
}

TEST(WpsRecGuiWindow, CountdownLocksTheCaptureTarget)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* countdown = harness.require<QComboBox>(QStringLiteral("countdownCombo"));
    ASSERT_NE(countdown, nullptr);
    const int five = countdown->findData(5);
    ASSERT_GE(five, 0);
    countdown->setCurrentIndex(five);

    auto* target = harness.require<QComboBox>(QStringLiteral("targetCombo"));
    ASSERT_NE(target, nullptr);
    EXPECT_TRUE(target->isEnabled());

    harness.clickStart();
    pumpEvents();

    EXPECT_TRUE(harness.stateText->text().contains(QStringLiteral("秒后开始")))
        << harness.stateText->text().toStdString();
    // 倒计时里改目标会让浮层位置和最终录到的区域对不上；目标必须在这一刻锁死。
    EXPECT_FALSE(target->isEnabled()) << "倒计时期间不应允许改录制目标";
    EXPECT_TRUE(harness.start->isEnabled()) << "主按钮仍是唯一的取消入口";

    harness.clickStart();
    pumpEvents();
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("就绪"));
    EXPECT_TRUE(target->isEnabled()) << "取消倒计时后目标要重新可编辑";
}

TEST(WpsRecGuiWindow, CountdownOverlayShowsTheTargetAndCancelHidesIt)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* countdown = harness.require<QComboBox>(QStringLiteral("countdownCombo"));
    ASSERT_NE(countdown, nullptr);
    const int five = countdown->findData(5);
    ASSERT_GE(five, 0);
    countdown->setCurrentIndex(five);

    harness.clickStart();
    pumpEvents();

    auto* overlay = findTopLevelWidget<wpsrec::gui::WpsRecCountdownOverlay>(
        QStringLiteral("countdownOverlay"));
    ASSERT_NE(overlay, nullptr);
    EXPECT_EQ(overlay->parentWidget(), nullptr)
        << "有父窗口的 tool window 会跟着主窗口一起最小化";
    EXPECT_EQ(GetWindow(reinterpret_cast<HWND>(overlay->winId()), GW_OWNER), nullptr)
        << "Win32 owner 也会跟着 owner 最小化；倒计时必须是独立窗口";
    EXPECT_EQ(overlay->seconds(), 5);
    EXPECT_TRUE(overlay->isVisible()) << "倒计时一开始就应叠在目标区域上";

    // 最小化主窗口：倒计时也是独立的顶层窗口，必须仍然可见。
    harness.window->showMinimized();
    pumpEvents();
    EXPECT_TRUE(harness.window->isMinimized());
    EXPECT_TRUE(IsWindowVisible(reinterpret_cast<HWND>(overlay->winId())))
        << "主窗口最小化后倒计时被一起最小化了";

    // 倒计时阶段点"停止"是取消：浮层必须立刻收起，定时器也要停。
    harness.clickStart();
    pumpEvents();
    EXPECT_EQ(overlay->seconds(), 0);
    EXPECT_FALSE(overlay->isVisible());
    EXPECT_TRUE(harness.start->isEnabled()) << "取消后应能重新开始";
}

TEST(WpsRecGuiWindow, CountdownEndsWithZeroedToolbar)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* countdown = harness.require<QComboBox>(QStringLiteral("countdownCombo"));
    ASSERT_NE(countdown, nullptr);
    const int three = countdown->findData(3);
    ASSERT_GE(three, 0);
    countdown->setCurrentIndex(three);

    harness.clickStart();

    ASSERT_TRUE(spinUntil(
        [&] {
            auto* bar = findTopLevelWidget<wpsrec::gui::WpsRecFloatingBar>(
                QStringLiteral("floatingBar"));
            return bar != nullptr && bar->isVisible();
        },
        5000))
        << "倒计时结束后工具栏没有出现";

    auto* bar = findTopLevelWidget<wpsrec::gui::WpsRecFloatingBar>(
        QStringLiteral("floatingBar"));
    ASSERT_NE(bar, nullptr);
    auto* barElapsed = bar->findChild<QLabel*>(QStringLiteral("floatingElapsedLabel"));
    ASSERT_NE(barElapsed, nullptr);

    // 上一段录制的时长留在标签里时，工具栏一出现就会把它同步过去；归零必须发生在
    // enterRecordingWindowState() 显示工具栏之前/当时，而不是等第一次 poll。
    EXPECT_EQ(barElapsed->text(), QStringLiteral("00:00:00"));
    EXPECT_EQ(harness.elapsed->text(), QStringLiteral("00:00:00"));

    harness.clickStart();
    pumpEvents();
}

TEST(WpsRecGuiWindow, CountdownKeepsTheFirstSecondVisible)
{
    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* countdown = harness.require<QComboBox>(QStringLiteral("countdownCombo"));
    ASSERT_NE(countdown, nullptr);
    const int three = countdown->findData(3);
    ASSERT_GE(three, 0);
    countdown->setCurrentIndex(three);

    // clickStart 返回时倒计时刚开始、浮层已显示；从这一刻量"3"还能停留多久。
    harness.clickStart();
    auto* overlay = findTopLevelWidget<wpsrec::gui::WpsRecCountdownOverlay>(
        QStringLiteral("countdownOverlay"));
    ASSERT_NE(overlay, nullptr);
    ASSERT_EQ(overlay->seconds(), 3);

    QElapsedTimer clock;
    clock.start();
    ASSERT_TRUE(spinUntil([&] { return overlay->seconds() == 2; }, 2500))
        << "倒计时没有从 3 走到 2，当前：" << overlay->seconds();
    EXPECT_GE(clock.elapsed(), 600)
        << "3 几乎没显示就跳到 2 了：计时器在浮层显示之前就启动了";

    harness.clickStart();
    pumpEvents();
}

TEST(WpsRecGuiWindow, CountdownOverlayFollowsWindowMoveEvents)
{
    TestDir dir;
    ASSERT_TRUE(dir.isValid());

    // 同进程的普通顶层窗口当目标：SetWinEventHook 按进程过滤，测试里移动它同样会
    // 产生 EVENT_OBJECT_LOCATIONCHANGE，能验证"事件驱动"而不是只验证编译通过。
    QWidget target;
    target.setWindowTitle(QStringLiteral("wpsrec-countdown-target"));
    target.setGeometry(120, 120, 480, 300);
    target.show();
    pumpEvents();
    const HWND targetWindow = reinterpret_cast<HWND>(target.winId());
    ASSERT_NE(targetWindow, nullptr);

    const QString settingsPath = dir.filePath(QStringLiteral("settings.ini"));
    {
        QSettings settings(settingsPath, QSettings::IniFormat);
        settings.beginGroup(QStringLiteral("recording"));
        settings.setValue(
            QStringLiteral("windowId"),
            QString::number(static_cast<qulonglong>(reinterpret_cast<quintptr>(targetWindow))));
        settings.setValue(QStringLiteral("countdownSeconds"), 5);
        settings.setValue(QStringLiteral("directory"), dir.filePath(QStringLiteral("recordings")));
        settings.sync();
    }

    WindowHarness harness(WpsRecFakeGuiSession::Mode::Succeed, settingsPath);
    ASSERT_TRUE(harness.ready());

    auto* combo = harness.require<QComboBox>(QStringLiteral("targetCombo"));
    ASSERT_NE(combo, nullptr);
    ASSERT_EQ(combo->currentData().toString(), QStringLiteral("window"))
        << "配置里的窗口目标没有被恢复";

    harness.clickStart();
    pumpEvents();

    auto* overlay = findTopLevelWidget<wpsrec::gui::WpsRecCountdownOverlay>(
        QStringLiteral("countdownOverlay"));
    ASSERT_NE(overlay, nullptr);
    ASSERT_TRUE(overlay->isVisible());

    const QPoint before = overlay->geometry().center();

    // 移动目标窗口：有 WinEvent 钩子时叠层应立刻跟过去；只有 3 秒前的旧位置说明
    // 事件没送到（或者挂的还是轮询，而轮询已经被删掉）。
    target.setGeometry(520, 280, 480, 300);
    ASSERT_TRUE(spinUntil([&] { return overlay->geometry().center() != before; }, 2000))
        << "目标窗口移动后倒计时没有跟随；WinEvent 钩子可能没挂上";

    const QPoint expected = target.mapToGlobal(target.rect().center());
    const QPoint actual = overlay->geometry().center();
    EXPECT_LE(std::abs(actual.x() - expected.x()), 2);
    EXPECT_LE(std::abs(actual.y() - expected.y()), 2);

    // 取消倒计时，钩子必须摘掉，否则测试进程退出时还会回调到已销毁的窗口。
    harness.clickStart();
    pumpEvents();
    EXPECT_EQ(overlay->seconds(), 0);
    EXPECT_FALSE(overlay->isVisible());
}

} // namespace
