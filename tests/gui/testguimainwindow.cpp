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
 *   * **提示需要捕获**。确认框会阻塞，用例里先用
 *     `HydrocapMessageBoxCloser` 挂一个定时器，框一出现就点掉并记下正文；否则测试会一直
 *     卡在模态循环里。
 */

#include "guieventpump.h"
#include "guifakesession.h"
#include "../fake/fakesources.h"

#include "gui/hydrocapcountdownoverlay.h"
#include "gui/hydrocapannotation.h"
#include "gui/hydrocapeditorwindow.h"
#include "gui/hydrocaperrornotice.h"
#include "gui/hydrocapfloatingbar.h"
#include "gui/hydrocapmainwindow.h"
#include "gui/hydrocapplayerpage.h"
#include "gui/hydrocapregionframeoverlay.h"
#include "gui/hydrocapsettingsstore.h"
#include "gui/hydrocapscreenshoteditor.h"
#include "runtime/hydrocapruntime.h"

#include <QAction>
#include <QClipboard>
#include <QDropEvent>
#include <QMimeData>
#include <QDockWidget>
#include <QTabWidget>
#include <QListWidget>
#include <QMouseEvent>
#include <QPainter>
#include <QKeyEvent>
#include <QContextMenuEvent>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPlainTextEdit>
#include <QApplication>
#include <QCoreApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDialog>
#include <QDoubleSpinBox>
#include <QKeySequenceEdit>
#include <QFile>
#include <QGuiApplication>
#include <QLabel>
#include <QDialogButtonBox>
#include <QInputDialog>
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

namespace hydrocap::gui {

class HydrocapProcessorChainTestAccess {
public:
    static bool contains(const HydrocapVideoProcessorChain& chain, std::string_view name)
    {
        return std::any_of(chain.m_processors.cbegin(), chain.m_processors.cend(),
            [name](const auto& processor) { return processor->name() == name; });
    }
};

class HydrocapCameraPreviewTestAccess {
public:
    static std::shared_ptr<HydrocapCameraOverlay> useCapture(HydrocapMainWindow& window,
                                                           HydrocapCameraOverlay& upstream)
    {
        auto capture = std::make_shared<HydrocapCameraOverlay>();
        capture->shareCapture(upstream);
        window.m_cameraCaptures.insert(QStringLiteral("test-camera"), capture);
        window.refreshPreviewCamera();
        return capture;
    }

    static void refresh(HydrocapMainWindow& window)
    {
        window.refreshPreviewCamera();
    }

    static const HydrocapCameraOverlay& layer(HydrocapMainWindow& window)
    {
        return *window.m_extraCameras.front().overlay;
    }
};

} // namespace hydrocap::gui

namespace {

using hydrocap::gui::HydrocapMainWindow;
using hydrocap::test::pumpEvents;
using hydrocap::test::spinUntil;
using hydrocap::test::HydrocapFakeGuiSession;
using hydrocap::test::HydrocapFakeGuiSessionFactory;

/** @brief 播放器/剪辑窗口已不挂在主窗口的 QObject 树里，从顶层窗口里找。 */
template <typename T>
T* findTopLevelWindow()
{
    const QWidgetList windows = QApplication::topLevelWidgets();
    for (QWidget* window : windows) {
        if (auto* typed = qobject_cast<T*>(window)) {
            return typed;
        }
    }
    return nullptr;
}

/**
 * @brief 固定返回一块 1920×1080 显示器的设备枚举器。
 *
 * 窗口测试不接真实采集设备，但"录制模式"下拉至少要有"整屏"这一项，否则默认会落到
 * 区域/窗口项上，测试与真机行为就不一致了。
 */
class HydrocapFakeDeviceEnumerator final : public hydrocap::port::IHydrocapDeviceEnumerator {
public:
    hydrocap::HydrocapResult<std::vector<hydrocap::port::HydrocapDeviceInfo>> videoDevices() const override
    {
        hydrocap::port::HydrocapDeviceInfo monitor;
        monitor.id = "monitor:0";
        monitor.displayName = "\\\\.\\DISPLAY1";
        monitor.kind = hydrocap::media::HydrocapMediaKind::Video;
        monitor.isDefault = true;
        monitor.width = 1920;
        monitor.height = 1080;
        return std::vector<hydrocap::port::HydrocapDeviceInfo>{monitor};
    }

    hydrocap::HydrocapResult<std::vector<hydrocap::port::HydrocapDeviceInfo>> audioDevices() const override
    {
        return std::vector<hydrocap::port::HydrocapDeviceInfo>{};
    }

    hydrocap::HydrocapStatus subscribeChanges(void (*)(void*), void*) override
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
class HydrocapMessageBoxCloser {
public:
    /**
     * @brief 构造并启动监听。
     * @param[in] answer 要点哪个按钮；`NoButton` 表示直接 `close()`（等价于 Esc /
     *                   右上角关闭，`QMessageBox::question` 会返回它的默认按钮）。
     */
    explicit HydrocapMessageBoxCloser(QMessageBox::StandardButton answer = QMessageBox::NoButton)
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
            for (auto* window : QApplication::topLevelWidgets()) {
                auto* message = window->findChild<QPlainTextEdit*>(QStringLiteral("hydrocapErrorMessage"));
                if (message != nullptr && !message->parentWidget()->isHidden()) {
                    m_texts.push_back(message->toPlainText());
                    if (window == QApplication::activeModalWidget()) {
                        window->close();
                    } else {
                        message->parentWidget()->hide();
                    }
                    return;
                }
                auto* strip = window->objectName() == QStringLiteral("hydrocapErrorStrip")
                                  ? window
                                  : window->findChild<QWidget*>(QStringLiteral("hydrocapErrorStrip"));
                if (strip != nullptr && !strip->isHidden()) {
                    m_texts.push_back(strip->property("hydrocapErrorMessage").toString());
                    strip->hide();
                    return;
                }
            }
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
                     .filePath(QStringLiteral("hydrocap-test-dir-%1-%2")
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
    hydrocap::capture::HydrocapClickHotspot clickHotspot;

    explicit WindowHarness(HydrocapFakeGuiSession::Mode mode, const QString& settingsPath = QString())
        : factory(new HydrocapFakeGuiSessionFactory(mode))
    {
        runtime.sessions.reset(factory);
        runtime.devices = std::make_unique<HydrocapFakeDeviceEnumerator>();

        // 参数文件默认落在本对象的临时目录里：用例不该读写本机真正的 settings.ini，
        // 否则"上一个用例改过的参数"会变成下一个用例的初始状态。
        // 传同一个路径给两个 harness，就能模拟"关掉程序再打开"。
        settingsFilePath = settingsPath.isEmpty()
                               ? tempDir.filePath(QStringLiteral("settings.ini"))
                               : settingsPath;
        // 与入口一样：先读一次盘，再把结果交给窗口（窗口自己不再读）。
        hydrocap::gui::HydrocapSettingsStore store(settingsFilePath);
        hydrocap::gui::HydrocapLoadedSettings loaded;
        loaded.settings = store.load();
        loaded.error = store.lastError();
        // 测试进程未必能写 Movies（受限沙箱/文件夹保护）；默认用例的输出目录改到
        // TestDir 下，调用方显式给了 settingsPath 的持久化用例保持它们自己的路径。
        if (settingsPath.isEmpty()) {
            loaded.settings.directory = tempDir.filePath(QStringLiteral("recordings"));
            // 默认用例走的是“关窗真正退出”的老路径；关闭到托盘的行为由
            // CloseToTrayHidesMainWindowAndRangeFrame 用显式配置单独覆盖。
            loaded.settings.closeToTray = false;
        }
        window = std::make_unique<HydrocapMainWindow>(runtime, store, loaded, clickHotspot);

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
               && elapsed != nullptr && metrics != nullptr;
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

    hydrocap::runtime::HydrocapRuntime runtime;
    HydrocapFakeGuiSessionFactory* factory{nullptr}; /**< runtime 拥有，测试借用。 */
    TestDir tempDir;                              /**< 参数文件的家；传了外部路径时它空着。 */
    QString settingsFilePath;                      /**< 实际传给窗口的配置文件路径。 */
    std::unique_ptr<HydrocapMainWindow> window;

    QPushButton* start{nullptr};
    QPushButton* pause{nullptr};
    QPushButton* browse{nullptr};
    QPushButton* openFolder{nullptr};
    QLineEdit* directoryEdit{nullptr};
    QLabel* stateDot{nullptr};
    QLabel* stateText{nullptr};
    QLabel* elapsed{nullptr};
    QLabel* metrics{nullptr};
    QLabel* resolution{nullptr};
};

/**
 * @brief 造一组有辨识度的统计值。
 * @param[in] elapsedMs 已录制毫秒数。
 * @param[in] frames    已写帧数。
 * @return 统计值。
 */
hydrocap::port::HydrocapSessionStats statsOf(long long elapsedMs, std::uint64_t frames)
{
    hydrocap::port::HydrocapSessionStats stats;
    stats.elapsed = std::chrono::duration_cast<hydrocap::media::HydrocapMediaTime>(
        std::chrono::milliseconds(elapsedMs));
    stats.frameCount = frames;
    stats.droppedFrames = 3;
    stats.bytesWritten = 5ull * 1024ull * 1024ull;
    stats.fps = 29.8;
    return stats;
}

// ── 1. 初始：就绪，只有"开始"能点 ──────────────────────────────────────
TEST(HydrocapGuiWindow, FileMenuOpensSettingsAndSavesTheInputActivityShortcut)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    auto* action = harness.window->findChild<QAction*>(QStringLiteral("openSettingsAction"));
    ASSERT_NE(action, nullptr);
    QTimer::singleShot(0, harness.window.get(), [] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        ASSERT_NE(dialog, nullptr);
        auto* shortcut = dialog->findChild<QKeySequenceEdit*>(QStringLiteral("inputActivityShortcutEdit"));
        EXPECT_NE(shortcut, nullptr);
        if (shortcut) {
            EXPECT_EQ(shortcut->keySequence().toString(QKeySequence::PortableText),
                      QStringLiteral("Ctrl+Shift+F12"));
            shortcut->setKeySequence(QKeySequence::fromString(QStringLiteral("Ctrl+Alt+F8")));
        }
        dialog->accept();
    });
    action->trigger();
    const auto saved = hydrocap::gui::HydrocapSettingsStore(harness.settingsFilePath).load();
    EXPECT_EQ(saved.inputActivityShortcut, QStringLiteral("Ctrl+Alt+F8"));
}

TEST(HydrocapGuiWindow, FileMenuOpensTheEditor)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* action = harness.window->findChild<QAction*>(QStringLiteral("videoEditorAction"));
    ASSERT_NE(action, nullptr);
    EXPECT_EQ(action->text(), QStringLiteral("剪辑…"));
    EXPECT_TRUE(harness.window->menuBar()->isHidden()) << "简洁模式不显示菜单，剪辑入口在工具栏/托盘";
    action->trigger();
    pumpEvents();
    auto* editor = findTopLevelWindow<hydrocap::gui::HydrocapEditorWindow>();
    ASSERT_NE(editor, nullptr);
    auto* time = editor->findChild<QLabel*>(QStringLiteral("editorTime"));
    ASSERT_NE(time, nullptr);
    EXPECT_EQ(time->text(), QStringLiteral("00:00.000 / 00:00.000"));
    editor->close();
}

TEST(HydrocapGuiWindow, PlayerAndEditorWindowsAreIndependentTopLevelWindows)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* history = harness.window->findChild<QPushButton*>(QStringLiteral("recordingListButton"));
    ASSERT_NE(history, nullptr);
    history->click();
    pumpEvents();
    auto* player = findTopLevelWindow<hydrocap::gui::HydrocapPlayerPage>();
    ASSERT_NE(player, nullptr);
    EXPECT_EQ(player->parent(), nullptr)
        << "播放器不能有父窗口：有 owner 的窗口会被系统当成工具窗口，最小化后折叠到左下角";

    auto* edit = harness.window->findChild<QPushButton*>(QStringLiteral("editorButton"));
    ASSERT_NE(edit, nullptr);
    edit->click();
    pumpEvents();
    auto* editor = findTopLevelWindow<hydrocap::gui::HydrocapEditorWindow>();
    ASSERT_NE(editor, nullptr);
    EXPECT_EQ(editor->parent(), nullptr)
        << "剪辑窗口不能有父窗口：有 owner 的窗口最小化后折叠到左下角";

    if (QGuiApplication::platformName() == QStringLiteral("windows")) {
        EXPECT_EQ(GetWindow(reinterpret_cast<HWND>(player->winId()), GW_OWNER), nullptr);
        EXPECT_EQ(GetWindow(reinterpret_cast<HWND>(editor->winId()), GW_OWNER), nullptr);
    }
}

TEST(HydrocapGuiWindow, ClosingPlayerAndEditorWithHiddenMainWindowKeepsApplicationAlive)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    // 常驻托盘：最后一个可见窗口关闭时不能触发 Qt 的自动退出。
    EXPECT_FALSE(QApplication::quitOnLastWindowClosed());

    harness.window->show();
    pumpEvents();
    harness.window->hide();
    pumpEvents();
    ASSERT_TRUE(harness.window->isHidden());

    auto* edit = harness.window->findChild<QPushButton*>(QStringLiteral("editorButton"));
    ASSERT_NE(edit, nullptr);
    edit->click();
    pumpEvents();
    auto* editor = findTopLevelWindow<hydrocap::gui::HydrocapEditorWindow>();
    ASSERT_NE(editor, nullptr);
    editor->show();
    pumpEvents();

    auto* history = harness.window->findChild<QPushButton*>(QStringLiteral("recordingListButton"));
    ASSERT_NE(history, nullptr);
    history->click();
    pumpEvents();
    auto* player = findTopLevelWindow<hydrocap::gui::HydrocapPlayerPage>();
    ASSERT_NE(player, nullptr);
    player->show();
    pumpEvents();

    bool lastWindowClosed = false;
    QObject::connect(qApp, &QGuiApplication::lastWindowClosed, [&] { lastWindowClosed = true; });
    editor->close();
    player->close();
    pumpEvents();
    EXPECT_FALSE(lastWindowClosed) << "主窗口隐藏到托盘时关掉播放器/剪辑窗口不能退出程序";

    bool eventLoopAlive = false;
    QTimer::singleShot(0, [&] { eventLoopAlive = true; });
    pumpEvents();
    EXPECT_TRUE(eventLoopAlive);
    EXPECT_TRUE(harness.window->isHidden());
}

TEST(HydrocapGuiWindow, ErrorStripExpandsAndCopiesFullText)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    harness.window->show();
    pumpEvents();

    const QString longMessage = QStringLiteral("这是一条很长的错误消息，用来确认消息条在放不下时会提供展开按钮，并且可以把完整内容复制到剪贴板。").repeated(3);
    const QString fullText = QStringLiteral("剪辑提示：") + longMessage;
    hydrocap::gui::showErrorNotice(harness.window.get(), QStringLiteral("剪辑提示"), longMessage);
    pumpEvents();

    auto* strip = harness.window->findChild<QWidget*>(QStringLiteral("hydrocapErrorStrip"));
    ASSERT_NE(strip, nullptr);
    EXPECT_FALSE(strip->isHidden());
    auto* toggle = strip->findChild<QToolButton*>(QStringLiteral("hydrocapErrorToggle"));
    auto* copy = strip->findChild<QToolButton*>(QStringLiteral("hydrocapErrorCopy"));
    auto* text = strip->findChild<QLabel*>(QStringLiteral("hydrocapErrorText"));
    ASSERT_NE(toggle, nullptr);
    ASSERT_NE(copy, nullptr);
    ASSERT_NE(text, nullptr);
    EXPECT_TRUE(toggle->isVisible()) << "放不下的长消息要能展开";
    EXPECT_FALSE(text->wordWrap());
    const int collapsedHeight = strip->height();

    toggle->click();
    pumpEvents();
    EXPECT_FALSE(toggle->isHidden());
    EXPECT_EQ(toggle->accessibleName(), QStringLiteral("收起消息"));
    EXPECT_TRUE(text->wordWrap());
    EXPECT_EQ(text->text(), fullText);
    EXPECT_GT(strip->height(), collapsedHeight);
    EXPECT_TRUE(text->textInteractionFlags().testFlag(Qt::TextSelectableByMouse));

    copy->click();
    pumpEvents();
    EXPECT_EQ(QApplication::clipboard()->text(), fullText);

    toggle->click();
    pumpEvents();
    EXPECT_FALSE(text->wordWrap());
    EXPECT_EQ(strip->height(), collapsedHeight);
    EXPECT_EQ(toggle->accessibleName(), QStringLiteral("展开完整消息"));
}

TEST(HydrocapGuiWindow, ErrorStripElidedTextAlwaysShowsToggle)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    harness.window->show();
    const QString samples[] = {
        QStringLiteral("消息文本测试内容").repeated(20),
        QStringLiteral("无法创建保存目录：Z:/AVeryLongDirectoryNameWithMixedLatinCharactersAndNumbers_1234567890_abcdefghijklmnopqrstuvwxyz/ABC/def_XYZ/0123456789/FinalSegment"),
    };
    for (int hostWidth : {420, 480, 640, 800, 1080, 1400, 1920}) {
        harness.window->resize(hostWidth, 600);
        pumpEvents();
        for (const QString& source : samples) {
            for (int length = 1; length <= 160; ++length) {
                const QString message = source.left(length);
                hydrocap::gui::showErrorNotice(harness.window.get(), QStringLiteral("测试"), message);
                pumpEvents();
                auto* strip = harness.window->findChild<QWidget*>(QStringLiteral("hydrocapErrorStrip"));
                ASSERT_NE(strip, nullptr);
                auto* toggle = strip->findChild<QToolButton*>(QStringLiteral("hydrocapErrorToggle"));
                auto* text = strip->findChild<QLabel*>(QStringLiteral("hydrocapErrorText"));
                ASSERT_NE(toggle, nullptr);
                ASSERT_NE(text, nullptr);
                const bool elided = text->text().endsWith(QChar(0x2026));
                if (elided && !toggle->isVisible()) {
                    ADD_FAILURE() << "hostWidth=" << hostWidth << " length=" << length
                                  << " stripW=" << strip->width()
                                  << " labelW=" << text->width();
                }
                if (!elided && toggle->isVisible() && !text->wordWrap()) {
                    ADD_FAILURE() << "toggle shown but text fits: hostWidth=" << hostWidth
                                  << " length=" << length << " stripW=" << strip->width();
                }
            }
        }
    }
}

TEST(HydrocapGuiWindow, ExpandableNoticeKeepsToggleAndShowsFullDetails)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    harness.window->show();
    pumpEvents();

    // 摘要本身很短也必须提供展开按钮，因为完整统计在详情里。
    const QString summary = QStringLiteral("检测到非正常退出，部分修复失败");
    const QString details = QStringLiteral(
        "已修复 2 个\n与已有文件冲突、两份都保留 1 个\n修复失败 1 个\n\n"
        "冲突项可通过命令行处理，例如：\nhydrocap_cli --recover --keep --dir F:\\hydrocap");
    hydrocap::gui::showExpandableErrorNotice(harness.window.get(), summary, details);
    pumpEvents();

    auto* strip = harness.window->findChild<QWidget*>(QStringLiteral("hydrocapErrorStrip"));
    ASSERT_NE(strip, nullptr);
    EXPECT_FALSE(strip->isHidden());
    auto* toggle = strip->findChild<QToolButton*>(QStringLiteral("hydrocapErrorToggle"));
    auto* copy = strip->findChild<QToolButton*>(QStringLiteral("hydrocapErrorCopy"));
    auto* text = strip->findChild<QLabel*>(QStringLiteral("hydrocapErrorText"));
    auto* icon = strip->findChild<QLabel*>(QStringLiteral("hydrocapErrorIcon"));
    ASSERT_NE(toggle, nullptr);
    ASSERT_NE(copy, nullptr);
    ASSERT_NE(text, nullptr);
    ASSERT_NE(icon, nullptr);
    EXPECT_LT(toggle->geometry().left(), icon->geometry().left())
        << "展开/收起按钮应在警告图标左侧";
    EXPECT_EQ(text->text(), summary) << "收起时只显示一行摘要";
    EXPECT_TRUE(toggle->isVisible()) << "有完整统计时必须显示展开按钮";
    EXPECT_FALSE(text->wordWrap());
    const QImage collapsedArrow = toggle->icon().pixmap(14, 14).toImage();
    const int collapsedHeight = strip->height();

    toggle->click();
    pumpEvents();
    EXPECT_EQ(toggle->accessibleName(), QStringLiteral("收起消息"));
    EXPECT_NE(toggle->icon().pixmap(14, 14).toImage(), collapsedArrow)
        << "展开后图标应换成上箭头";
    EXPECT_TRUE(text->wordWrap());
    EXPECT_EQ(text->text(), summary + QStringLiteral("\n\n") + details);
    EXPECT_GT(strip->height(), collapsedHeight);
    EXPECT_TRUE(text->textInteractionFlags().testFlag(Qt::TextSelectableByMouse));

    copy->click();
    pumpEvents();
    EXPECT_EQ(QApplication::clipboard()->text(),
              summary + QStringLiteral("\n\n") + details)
        << "复制的是展开后的完整消息";

    toggle->click();
    pumpEvents();
    EXPECT_EQ(text->text(), summary);
    EXPECT_FALSE(text->wordWrap());
    EXPECT_EQ(strip->height(), collapsedHeight);

    // 普通短消息（无详情）继续沿用原行为：放得下就不出现展开按钮。
    hydrocap::gui::showErrorNotice(harness.window.get(), QString(), QStringLiteral("短消息"));
    pumpEvents();
    EXPECT_FALSE(toggle->isVisible());
    EXPECT_EQ(text->text(), QStringLiteral("短消息"));
}

TEST(HydrocapGuiWindow, StartsIdleWithOnlyStartEnabled)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    EXPECT_EQ(harness.stateText->text(), QStringLiteral("就绪"));
    EXPECT_TRUE(harness.start->isEnabled());
    EXPECT_EQ(harness.start->toolTip(), QStringLiteral("开始录制"));
    EXPECT_TRUE(harness.pause->isHidden()) << "不录制时暂停按钮不该出现";
    harness.window->show();
    pumpEvents();
    auto* screenshot = harness.require<QPushButton>(QStringLiteral("screenshotButton"));
    ASSERT_NE(screenshot, nullptr);
    auto* settings = harness.require<QPushButton>(QStringLiteral("settingsButton"));
    ASSERT_NE(settings, nullptr);
    EXPECT_EQ(settings->style(), screenshot->style());
    EXPECT_EQ(settings->styleSheet(), screenshot->styleSheet());
    for (const auto& name : {QStringLiteral("recordingListButton"), QStringLiteral("editorButton"),
                             QStringLiteral("openFolderButton")}) {
        auto* button = harness.require<QPushButton>(name);
        ASSERT_NE(button, nullptr);
        EXPECT_EQ(button->size(), screenshot->size());
    }
    EXPECT_EQ(harness.start->width(), screenshot->width() * 2);
    EXPECT_EQ(harness.start->height(), screenshot->height() * 2);
    EXPECT_LE(qAbs(harness.start->mapTo(harness.window->centralWidget(), harness.start->rect().center()).x()
                   - harness.window->centralWidget()->rect().center().x()), 1);
    EXPECT_EQ(screenshot->x() - harness.start->geometry().right() - 1, 8);
    EXPECT_TRUE(harness.directoryEdit->isEnabled());
    EXPECT_TRUE(harness.browse->isEnabled());
    EXPECT_FALSE(harness.openFolder->isHidden()) << "简洁模式也保留'打开文件夹'";
    EXPECT_EQ(harness.window->findChild<QLabel*>(QStringLiteral("resultLabel")), nullptr);
    for (QPushButton* button : harness.window->findChildren<QPushButton*>()) {
        EXPECT_NE(button->text(), QStringLiteral("播放录制"));
    }
    EXPECT_EQ(harness.window->windowTitle(), QStringLiteral("hydrocap — 屏幕录制"));
    EXPECT_TRUE(harness.stateDot->styleSheet().contains(QStringLiteral("#9e9e9e")))
        << "就绪状态灯应当是灰色";
}

TEST(HydrocapGuiWindow, FullModeSettings60FpsReachesRecordingSession)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    harness.setAdvancedMode(true);
    auto* settings = harness.require<QPushButton>(QStringLiteral("settingsButton"));
    ASSERT_NE(settings, nullptr);
    bool edited = false;
    QTimer::singleShot(0, harness.window.get(), [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) return;
        auto* fps = dialog->findChild<QComboBox*>(QStringLiteral("settingsFpsCombo"));
        if (!fps || fps->findData(60) < 0) {
            dialog->reject();
            return;
        }
        EXPECT_EQ(fps->currentData().toInt(), 30);
        fps->setCurrentIndex(fps->findData(60));
        edited = true;
        dialog->accept();
    });
    settings->click();
    ASSERT_TRUE(edited);
    EXPECT_EQ(hydrocap::gui::HydrocapSettingsStore(harness.settingsFilePath).load().frameRate, 60);

    harness.clickStart();
    ASSERT_TRUE(spinUntil([&] { return harness.stateText->text() == QStringLiteral("正在录制"); }));
    EXPECT_EQ(harness.factory->frameRate().num, 60);
    EXPECT_EQ(harness.factory->frameRate().den, 1);
    harness.start->click();
    ASSERT_TRUE(spinUntil([&] { return harness.stateText->text() == QStringLiteral("已完成")
                                      && harness.start->isEnabled(); }));

    if (QGuiApplication::platformName() == QStringLiteral("windows")) {
        SendMessageW(reinterpret_cast<HWND>(harness.window->winId()), WM_HOTKEY, 102, 0);
        QWidget* bar = nullptr;
        ASSERT_TRUE(spinUntil([&] {
            bar = findTopLevelWidget<QWidget>(QStringLiteral("quickRecordingBar"));
            return bar != nullptr && bar->isVisible();
        }));
        auto* current = bar->findChild<QPushButton*>(QStringLiteral("quickCurrentConfig"));
        auto* record = bar->findChild<QPushButton*>(QStringLiteral("quickCapture"));
        ASSERT_TRUE(current && record);
        current->click();
        record->click();
        ASSERT_TRUE(spinUntil([&] { return harness.stateText->text() == QStringLiteral("正在录制"); }));
        EXPECT_EQ(harness.factory->created(), 2);
        EXPECT_EQ(harness.factory->frameRate().num, 60);
        EXPECT_EQ(harness.factory->frameRate().den, 1);
    }
}

TEST(HydrocapGuiWindow, GlobalHotkeyMessagesOpenTheMatchingIconToolbar)
{
    if (QGuiApplication::platformName() != QStringLiteral("windows")) {
        GTEST_SKIP() << "Requires a native Windows window";
    }
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    harness.window->show();
    ASSERT_TRUE(spinUntil([&] { return harness.window->isVisible(); }));
    const auto findBar = [](const QString& name) -> QWidget* {
        for (auto* window : QApplication::topLevelWidgets()) {
            if (window->objectName() == name && window->isVisible()) {
                return window;
            }
        }
        return nullptr;
    };
    const auto window = reinterpret_cast<HWND>(harness.window->winId());
    SendMessageW(window, WM_HOTKEY, 101, 0);
    const auto screenshotName = QStringLiteral("independentScreenshotEditor");
    ASSERT_TRUE(spinUntil([&] { return findBar(screenshotName) != nullptr; }));
    auto* screenshot = findBar(screenshotName);
    const auto buttons = screenshot->findChildren<QPushButton*>();
    ASSERT_EQ(buttons.size(), 9);
    for (const auto* button : buttons) {
        EXPECT_TRUE(button->text().isEmpty());
        EXPECT_FALSE(button->icon().isNull());
        EXPECT_EQ(button->size(), QSize(hydrocap::gui::HydrocapFloatingSurface::kButtonSize,
                                       hydrocap::gui::HydrocapFloatingSurface::kButtonSize));
    }
    auto* modeBar = screenshot->findChild<QWidget*>(QStringLiteral("screenshotModeBar"));
    auto* editBar = screenshot->findChild<QWidget*>(QStringLiteral("screenshotEditBar"));
    ASSERT_NE(modeBar, nullptr);
    ASSERT_NE(editBar, nullptr);
    EXPECT_EQ(modeBar->height(), hydrocap::gui::HydrocapFloatingSurface::kHeight);
    EXPECT_EQ(editBar->height(), hydrocap::gui::HydrocapFloatingSurface::kHeight);
    EXPECT_NE(dynamic_cast<hydrocap::gui::HydrocapFloatingSurface*>(modeBar), nullptr);
    EXPECT_NE(dynamic_cast<hydrocap::gui::HydrocapFloatingSurface*>(editBar), nullptr);
    auto* screenshotRegion = screenshot->findChild<QPushButton*>(QStringLiteral("screenshotRegionMode"));
    auto* screenshotFull = screenshot->findChild<QPushButton*>(QStringLiteral("screenshotFullMode"));
    auto* screenshotCurrent =
        screenshot->findChild<QPushButton*>(QStringLiteral("screenshotCurrentConfigMode"));
    ASSERT_NE(screenshotRegion, nullptr);
    ASSERT_NE(screenshotFull, nullptr);
    ASSERT_NE(screenshotCurrent, nullptr);
    EXPECT_TRUE(screenshotCurrent->text().isEmpty());
    EXPECT_FALSE(screenshotCurrent->toolTip().isEmpty());
    EXPECT_TRUE(screenshotRegion->isChecked());
    auto* target = harness.require<QComboBox>(QStringLiteral("targetCombo"));
    const int originalTarget = target->currentIndex();
    screenshotFull->click();
    EXPECT_EQ(target->currentIndex(), originalTarget);
    target->setCurrentIndex(target->findData(QStringLiteral("region")));
    SendMessageW(window, WM_HOTKEY, 102, 0);
    const auto recordingName = QStringLiteral("quickRecordingBar");
    ASSERT_TRUE(spinUntil([&] { return findBar(recordingName) != nullptr; }));
    EXPECT_EQ(findBar(screenshotName), nullptr);
    EXPECT_EQ(harness.factory->created(), 0);
    auto* quickBar = findBar(recordingName);
    EXPECT_NE(dynamic_cast<hydrocap::gui::HydrocapFloatingSurface*>(quickBar), nullptr);
    EXPECT_EQ(quickBar->height(), hydrocap::gui::HydrocapFloatingSurface::kHeight);
    auto* full = quickBar->findChild<QPushButton*>(QStringLiteral("quickFullScreen"));
    ASSERT_NE(full, nullptr);
    EXPECT_EQ(full->size(), QSize(hydrocap::gui::HydrocapFloatingSurface::kButtonSize,
                                  hydrocap::gui::HydrocapFloatingSurface::kButtonSize));
    auto* currentConfig =
        quickBar->findChild<QPushButton*>(QStringLiteral("quickCurrentConfig"));
    ASSERT_NE(currentConfig, nullptr);
    EXPECT_TRUE(currentConfig->text().isEmpty());
    EXPECT_FALSE(currentConfig->toolTip().isEmpty());
    full->click();
    // 快捷键工具栏选择录制方式只对本次录制生效，不改主界面目标。
    EXPECT_EQ(target->currentData().toString(), QStringLiteral("region"));
    auto* action = quickBar->findChild<QPushButton*>(QStringLiteral("quickCapture"));
    ASSERT_NE(action, nullptr);
    action->click();
    EXPECT_TRUE(spinUntil([&] { return harness.stateText->text() == QStringLiteral("正在录制"); }));
    EXPECT_EQ(findBar(recordingName), nullptr);
    EXPECT_FALSE(harness.window->isVisible()) << "快捷键录制开始时主窗口按设置隐藏";
    auto* floating = findBar(QStringLiteral("floatingBar"));
    ASSERT_NE(floating, nullptr);
    auto* stop = floating->findChild<QPushButton*>(QStringLiteral("floatingStopButton"));
    ASSERT_NE(stop, nullptr);
    stop->click();
    ASSERT_TRUE(spinUntil([&] { return harness.stateText->text() == QStringLiteral("已完成"); }));
    EXPECT_FALSE(harness.window->isVisible())
        << "快捷键录屏结束后不应把隐藏的主窗口弹出来";
    auto* player = findTopLevelWindow<hydrocap::gui::HydrocapPlayerPage>();
    ASSERT_NE(player, nullptr);
    EXPECT_TRUE(spinUntil([&] { return player->isVisible(); }))
        << "快捷键录屏结束后应打开录制列表";
}

TEST(HydrocapGuiWindow, IndependentScreenshotCanEnlargeTheSelectionAndSaveAnnotations)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto* screen = QGuiApplication::primaryScreen();
    ASSERT_NE(screen, nullptr);
    QImage desktop(screen->size(), QImage::Format_RGB32);
    desktop.fill(Qt::white);
    hydrocap::gui::HydrocapScreenshotEditor editor(
        *screen, desktop, directory.path(), [] { return hydrocap::gui::HydrocapGrabbedFrame{}; });
    editor.show();
    auto* modeBar = editor.findChild<QWidget*>(QStringLiteral("screenshotModeBar"));
    auto* editBar = editor.findChild<QWidget*>(QStringLiteral("screenshotEditBar"));
    ASSERT_NE(modeBar, nullptr);
    ASSERT_NE(editBar, nullptr);
    EXPECT_EQ(modeBar->height(), hydrocap::gui::HydrocapFloatingSurface::kHeight);
    EXPECT_EQ(editBar->height(), hydrocap::gui::HydrocapFloatingSurface::kHeight);
    EXPECT_NE(dynamic_cast<hydrocap::gui::HydrocapFloatingSurface*>(modeBar), nullptr);
    EXPECT_NE(dynamic_cast<hydrocap::gui::HydrocapFloatingSurface*>(editBar), nullptr);
    const auto drag = [&editor](QPoint start, QPoint end) {
        QMouseEvent press(QEvent::MouseButtonPress, start, editor.mapToGlobal(start),
                          Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&editor, &press);
        QMouseEvent move(QEvent::MouseMove, end, editor.mapToGlobal(end),
                         Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&editor, &move);
        QMouseEvent release(QEvent::MouseButtonRelease, end, editor.mapToGlobal(end),
                            Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(&editor, &release);
    };
    drag({50, 80}, {149, 179});
    auto* pen = editor.findChild<QPushButton*>(QStringLiteral("screenshotPen"));
    auto* save = editor.findChild<QPushButton*>(QStringLiteral("screenshotSave"));
    ASSERT_NE(pen, nullptr);
    ASSERT_NE(save, nullptr);
    ASSERT_TRUE(save->isVisible());
    pen->click();
    auto* drawing = editor.findChild<hydrocap::gui::HydrocapAnnotationOverlay*>(QStringLiteral("screenshotDrawingCanvas"));
    auto* toolbar = editor.findChild<hydrocap::gui::HydrocapAnnotationToolbar*>(QStringLiteral("screenshotDrawingToolbar"));
    ASSERT_TRUE(drawing && toolbar && toolbar->isVisible());
    const auto drawingTool = [toolbar](const char* name) {
        return toolbar->findChild<QToolButton*>(QString::fromLatin1(name));
    };
    drag({80, 110}, {120, 110});
    auto* rectangle = drawingTool("annotationRectangleButton");
    auto* arrow = drawingTool("annotationArrowButton");
    auto* undo = drawingTool("annotationUndoButton");
    auto* closeDrawing = drawingTool("annotationCloseButton");
    auto* width = toolbar->findChild<QSpinBox*>(QStringLiteral("annotationWidthSpin"));
    ASSERT_TRUE(rectangle && arrow && undo && closeDrawing && width);
    width->setValue(9);
    rectangle->click();
    drag({65, 120}, {105, 142});
    auto strokes = drawing->snapshot();
    ASSERT_EQ(strokes.size(), 2u);
    EXPECT_EQ(strokes.back().tool, hydrocap::gui::HydrocapAnnotationTool::Rectangle);
    EXPECT_EQ(drawing->widthPixels(), 9);
    undo->click();
    EXPECT_EQ(drawing->strokeCount(), 1u);
    arrow->click();
    drag({75, 145}, {125, 145});

    auto* number = drawingTool("annotationNumberButton");
    auto* text = drawingTool("annotationTextButton");
    ASSERT_TRUE(number && text);
    ASSERT_FALSE(number->icon().isNull());
    ASSERT_FALSE(text->icon().isNull());
    width->setValue(qRound(16.0 / (0.005 * std::min(editor.width(), editor.height()))));
    number->click();
    drag({85, 162}, {85, 162});
    drag({115, 162}, {115, 162});
    ASSERT_EQ(drawing->strokeCount(), 4u);
    EXPECT_EQ(drawing->snapshot().back().number, 2);
    undo->click();
    drag({115, 162}, {115, 162});

    text->click();
    drag({112, 100}, {112, 100});
    auto* input = qobject_cast<QInputDialog*>(QApplication::activeModalWidget());
    ASSERT_NE(input, nullptr);
    input->reject();
    EXPECT_EQ(drawing->strokeCount(), 4u);
    drag({112, 100}, {112, 100});
    input = qobject_cast<QInputDialog*>(QApplication::activeModalWidget());
    ASSERT_NE(input, nullptr);
    const auto caption = QStringLiteral("测试");
    input->setTextValue(caption);
    auto* buttons = input->findChild<QDialogButtonBox*>();
    ASSERT_NE(buttons, nullptr);
    buttons->button(QDialogButtonBox::Ok)->click();
    const auto restored = hydrocap::gui::decodeDrawing(hydrocap::gui::encodeDrawing(drawing->snapshot()));
    ASSERT_EQ(restored.size(), 5u);
    EXPECT_EQ(restored[2].number, 1);
    EXPECT_EQ(restored[3].number, 2);
    EXPECT_EQ(restored[4].text, caption);

    closeDrawing->click();
    EXPECT_FALSE(toolbar->isVisible());
    EXPECT_TRUE(editor.isVisible());
    drag({149, 130}, {199, 130});
    save->click();
    const auto files = QDir(directory.path()).entryList({QStringLiteral("*.png")}, QDir::Files);
    ASSERT_EQ(files.size(), 1);
    const QImage saved(QDir(directory.path()).filePath(files.front()));
    ASSERT_EQ(saved.size(), QSize(150, 100));
    EXPECT_EQ(saved.pixelColor(50, 30), QColor(225, 45, 59));
    EXPECT_EQ(saved.pixelColor(50, 65), QColor(225, 45, 59));
    EXPECT_EQ(saved.pixelColor(28, 82), QColor(225, 45, 59));
    int captionPixels = 0;
    for (int y = 20; y < 42; ++y) {
        for (int x = 73; x < 99; ++x) {
            captionPixels += saved.pixelColor(x, y) != QColor(Qt::white);
        }
    }
    EXPECT_GT(captionPixels, 12);
    EXPECT_EQ(saved.pixelColor(140, 30), QColor(Qt::white));
}

TEST(HydrocapGuiWindow, ScreenshotEditorEnterCopiesAndClosesEvenWhenSaveHasFocus)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto* screen = QGuiApplication::primaryScreen();
    ASSERT_NE(screen, nullptr);
    for (const auto key : {Qt::Key_Return, Qt::Key_Enter}) {
        QImage desktop(screen->size(), QImage::Format_RGB32);
        desktop.fill(Qt::white);
        hydrocap::gui::HydrocapScreenshotEditor editor(
            *screen, desktop, directory.path(), [] { return hydrocap::gui::HydrocapGrabbedFrame{}; });
        editor.show();
        const auto pressEnter = [key](QWidget& widget) {
            QKeyEvent enter(QEvent::KeyPress, key, key == Qt::Key_Enter ? Qt::KeypadModifier : Qt::NoModifier);
            QApplication::sendEvent(&widget, &enter);
        };
        pressEnter(editor);
        EXPECT_TRUE(editor.isVisible());

        auto* full = editor.findChild<QPushButton*>(QStringLiteral("screenshotFullMode"));
        auto* pen = editor.findChild<QPushButton*>(QStringLiteral("screenshotPen"));
        auto* save = editor.findChild<QPushButton*>(QStringLiteral("screenshotSave"));
        ASSERT_TRUE(full && pen && save);
        full->click();
        pen->click();
        const QPoint from(60, 100), to(100, 100);
        QMouseEvent press(QEvent::MouseButtonPress, from, editor.mapToGlobal(from),
                          Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent move(QEvent::MouseMove, to, editor.mapToGlobal(to),
                         Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent release(QEvent::MouseButtonRelease, to, editor.mapToGlobal(to),
                            Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(&editor, &press);
        QApplication::sendEvent(&editor, &move);
        QApplication::sendEvent(&editor, &release);
        save->setFocus(Qt::TabFocusReason);
        pressEnter(*save);

        EXPECT_TRUE(editor.isHidden());
        EXPECT_EQ(editor.result(), QDialog::Accepted);
        const auto copied = QApplication::clipboard()->image();
        ASSERT_EQ(copied.size(), desktop.size());
        EXPECT_EQ(copied.pixelColor(80, 100), QColor(225, 45, 59));
        EXPECT_TRUE(QDir(directory.path()).entryList({QStringLiteral("*.png")}, QDir::Files).isEmpty());
    }
}

TEST(HydrocapGuiWindow, ScreenshotEditorCurrentConfigModeSelectsMainTarget)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto* screen = QGuiApplication::primaryScreen();
    ASSERT_NE(screen, nullptr);
    QImage desktop(screen->size(), QImage::Format_RGB32);
    desktop.fill(Qt::white);
    const QRect globalTarget(screen->geometry().topLeft() + QPoint(30, 40), QSize(120, 90));
    int targetCalls = 0;
    int frameCalls = 0;
    hydrocap::gui::HydrocapScreenshotEditor editor(
        *screen, desktop, directory.path(),
        [] {
            ADD_FAILURE() << "使用当前配置截图不应立即抓取窗口";
            return hydrocap::gui::HydrocapGrabbedFrame{};
        },
        [&] {
            ++targetCalls;
            return globalTarget;
        }, [&] {
            ++frameCalls;
            QImage composed(globalTarget.size(), QImage::Format_RGB32);
            composed.fill(QColor(12, 34, 56));
            return hydrocap::gui::HydrocapGrabbedFrame{composed, QString{}};
        });
    editor.show();
    pumpEvents();
#ifdef Q_OS_WIN
    // “使用当前配置”要重新抓屏，截图编辑器自己必须先被排除出捕获。
    if (QApplication::platformName() == QStringLiteral("windows")) {
        DWORD affinity = WDA_NONE;
        ASSERT_TRUE(GetWindowDisplayAffinity(reinterpret_cast<HWND>(editor.winId()), &affinity));
        EXPECT_EQ(affinity, WDA_EXCLUDEFROMCAPTURE);
    }
#endif
    auto* current = editor.findChild<QPushButton*>(QStringLiteral("screenshotCurrentConfigMode"));
    ASSERT_NE(current, nullptr);
    EXPECT_TRUE(current->text().isEmpty());
    EXPECT_FALSE(current->toolTip().isEmpty());
    EXPECT_EQ(targetCalls, 0) << "打开编辑器时不应读取或应用主界面目标";
    EXPECT_EQ(frameCalls, 0) << "打开编辑器时不应提前生成合成画面";
    current->click();
    pumpEvents();
    EXPECT_EQ(targetCalls, 1);
    EXPECT_EQ(frameCalls, 1);
    EXPECT_TRUE(current->isChecked());
    EXPECT_FALSE(editor.isHidden()) << "点击后只展示范围，不立即截图";
    auto* copy = editor.findChild<QPushButton*>(QStringLiteral("screenshotCopy"));
    ASSERT_NE(copy, nullptr);
    copy->click();
    const QImage captured = QApplication::clipboard()->image();
    ASSERT_EQ(captured.size(), globalTarget.size());
    EXPECT_EQ(captured.pixelColor(0, 0), QColor(12, 34, 56))
        << "使用当前配置截图应保存配置合成后的画面（含图层）";
}

TEST(HydrocapGuiWindow, ScreenshotEditorWindowModeKeepsTheChosenWindowRect)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto* screen = QGuiApplication::primaryScreen();
    ASSERT_NE(screen, nullptr);
    QImage desktop(screen->geometry().size(), QImage::Format_RGB32);
    desktop.fill(Qt::white);
    const QRect globalWindow(screen->geometry().topLeft() + QPoint(60, 70), QSize(220, 140));
    hydrocap::gui::HydrocapScreenshotEditor editor(
        *screen, desktop, directory.path(), [&] {
            hydrocap::gui::HydrocapGrabbedFrame frame;
            frame.image = QImage(globalWindow.size(), QImage::Format_RGB32);
            frame.image.fill(QColor(220, 40, 40));
            frame.screenRect = globalWindow;
            return frame;
        });
    editor.show();
    pumpEvents();
    auto* windowMode = editor.findChild<QPushButton*>(QStringLiteral("screenshotWindowMode"));
    ASSERT_NE(windowMode, nullptr);
    windowMode->click();
    pumpEvents();

    QImage rendered(editor.size(), QImage::Format_RGB32);
    rendered.fill(Qt::transparent);
    {
        QPainter painter(&rendered);
        editor.render(&painter);
    }
    const QRect local = globalWindow.translated(-screen->geometry().topLeft());
    EXPECT_EQ(rendered.pixelColor(local.center()), QColor(220, 40, 40))
        << "窗口截图的选择区域应落在被选窗口原来的屏幕位置上";
    EXPECT_NE(rendered.pixelColor(QPoint(4, editor.height() - 4)), QColor(220, 40, 40))
        << "选区之外的桌面应被遮罩压暗";

    auto* copy = editor.findChild<QPushButton*>(QStringLiteral("screenshotCopy"));
    ASSERT_NE(copy, nullptr);
    copy->click();
    const QImage captured = QApplication::clipboard()->image();
    ASSERT_EQ(captured.size(), globalWindow.size());
    EXPECT_EQ(captured.pixelColor(captured.rect().center()), QColor(220, 40, 40));
}

// ── 2. 点开始：输入被锁，状态与标题都转成录制中 ────────────────────────
TEST(HydrocapGuiWindow, StartLocksInputsAndShowsRecording)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const QString settingsPath = QDir(directory.path()).filePath(QStringLiteral("settings.ini"));
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = directory.path();
    settings.minimizeMode = hydrocap::gui::HydrocapMinimizeMode::None;
    ASSERT_TRUE(hydrocap::gui::HydrocapSettingsStore(settingsPath).save(settings));
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, settingsPath);
    ASSERT_TRUE(harness.ready());
    harness.window->show();
    pumpEvents();
    const QRect idleButtonBar = harness.start->parentWidget()->geometry();
    const QSize idleIcon = harness.start->iconSize();

    const auto clickAt = [&](const QPoint& position) {
        const QPoint global = harness.start->mapToGlobal(position);
        QMouseEvent press(QEvent::MouseButtonPress, position, global,
                          Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(harness.start, &press);
        QMouseEvent release(QEvent::MouseButtonRelease, position, global,
                            Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(harness.start, &release);
        pumpEvents();
    };
    clickAt(harness.start->rect().center());
    ASSERT_TRUE(spinUntil([&] { return harness.stateText->text() == QStringLiteral("正在录制"); }));
    pumpEvents();
    ASSERT_TRUE(harness.window->isVisible());
    EXPECT_EQ(harness.start->parentWidget()->geometry(), idleButtonBar);
    EXPECT_EQ(harness.start->iconSize(), idleIcon);

    EXPECT_TRUE(harness.start->isEnabled()) << "录制中主按钮要能点停止";
    EXPECT_EQ(harness.start->toolTip(), QStringLiteral("停止录制"));
    EXPECT_FALSE(harness.pause->isHidden()) << "录制中暂停按钮要出现";
    EXPECT_TRUE(harness.pause->isEnabled());
    auto* screenshot = harness.require<QPushButton>(QStringLiteral("screenshotButton"));
    ASSERT_NE(screenshot, nullptr);
    EXPECT_EQ(harness.pause->size(), screenshot->size());
    EXPECT_EQ(screenshot->width(), screenshot->height());
    EXPECT_FALSE(harness.directoryEdit->isEnabled()) << "录制中改目录只会误导用户";
    EXPECT_FALSE(harness.browse->isEnabled());
    EXPECT_EQ(harness.window->windowTitle(), QStringLiteral("hydrocap — 正在录制"));
    EXPECT_TRUE(harness.stateDot->styleSheet().contains(QStringLiteral("#e53935")));
}

// ── 3. 计时与指标跟着会话统计走 ────────────────────────────────────────
TEST(HydrocapGuiWindow, ElapsedAndMetricsFollowSessionStats)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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
TEST(HydrocapGuiWindow, ElapsedKeepsTickingWhenEncodeStatsStall)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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
TEST(HydrocapGuiWindow, ElapsedStopsWhilePaused)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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
TEST(HydrocapGuiWindow, StopShowsResultAndRestoresMetrics)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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

    ASSERT_TRUE(spinUntil([&] { return harness.stateText->text() == QStringLiteral("已完成"); }))
        << "保存没有走到 onFinished";

    EXPECT_FALSE(harness.openFolder->isHidden());
    EXPECT_EQ(harness.metrics->text(), beforeStop) << "保存结束后要换回最后一组统计";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("已完成"));
    EXPECT_TRUE(harness.start->isEnabled());
    EXPECT_EQ(harness.start->toolTip(), QStringLiteral("开始录制"));
    EXPECT_TRUE(harness.pause->isHidden()) << "保存后暂停按钮要收起";
    EXPECT_TRUE(harness.directoryEdit->isEnabled());
    EXPECT_EQ(harness.window->windowTitle(), QStringLiteral("hydrocap — 屏幕录制"));
}

// ── 4.1 点"停止"：悬浮条立刻收起、主窗口立刻回来，保存状态显示在主窗口 ──
//
// 这是用户能感知的顺序问题：以前悬浮条和窗口都要等 onFinished 才回来，保存要几百
// 毫秒到几秒，用户看着一个点不动的悬浮条，不知道程序是在干活还是卡死了。
TEST(HydrocapGuiWindow, StopShowsSavingInMainWindowBeforeFinish)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    // 简洁模式下成品路径是藏起来的；这条用例要看"保存完成后回到成品展示"，所以开高级模式。
    harness.setAdvancedMode(true);

    // 默认是"最小化到托盘"：窗口先摆在屏幕上，录制一开始才真正藏掉。
    harness.window->show();
    pumpEvents();
    ASSERT_TRUE(harness.window->isVisible());
    const bool nativeWindows = QApplication::platformName() == QStringLiteral("windows");
    const auto handle = reinterpret_cast<HWND>(harness.window->winId());
    DWORD affinity = WDA_EXCLUDEFROMCAPTURE;
    if (nativeWindows) {
        ASSERT_TRUE(GetWindowDisplayAffinity(handle, &affinity));
        EXPECT_EQ(affinity, WDA_NONE) << "完整模式空闲时应允许其他程序截图";
    }

    harness.clickStart();
    pumpEvents();
    HydrocapFakeGuiSession* session = harness.factory->last();
    ASSERT_NE(session, nullptr);
    EXPECT_FALSE(harness.window->isVisible()) << "录制开始时主窗口要按设置收起";

    auto* bar = findTopLevelWidget<hydrocap::gui::HydrocapFloatingBar>(
        QStringLiteral("floatingBar"));
    ASSERT_NE(bar, nullptr);
    EXPECT_TRUE(bar->isVisible()) << "录制期间悬浮条要能看见";

    // 按在 Finalizing：保存还没结束，正是要观察的瞬间。
    session->blockNextStop(HydrocapFakeGuiSession::StopHold::AtFinalizing);
    harness.clickStart(); // 录制中主按钮已变成"停止"
    ASSERT_TRUE(session->waitStopEntered()) << "控制器没有派出保存线程";
    pumpEvents();

    EXPECT_FALSE(bar->isVisible()) << "点停止后悬浮条要立刻收起，不能等保存结束";
    EXPECT_TRUE(harness.window->isVisible()) << "主窗口要立刻回到用户面前，而不是等保存完";
    EXPECT_FALSE(harness.window->isMinimized());
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("正在保存…"));
    EXPECT_EQ(harness.metrics->text(), QStringLiteral("正在保存录制，请稍候…"));

    session->releaseStop();
    ASSERT_TRUE(spinUntil([&] { return harness.stateText->text() == QStringLiteral("已完成"); }));

    EXPECT_FALSE(bar->isVisible());
    EXPECT_TRUE(harness.window->isVisible());
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("已完成"));
    EXPECT_TRUE(harness.openFolder->isVisible());
    if (nativeWindows) {
        ASSERT_TRUE(GetWindowDisplayAffinity(handle, &affinity));
        EXPECT_EQ(affinity, WDA_NONE) << "录制结束后应恢复主窗口的截图权限";
    }

    harness.window->close();
}

// ── 5. 开始失败：只弹一个框，界面回到就绪 ──────────────────────────────
TEST(HydrocapGuiWindow, StartFailureReturnsToIdleWithOneWarning)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::FailOnStart);
    ASSERT_TRUE(harness.ready());

    HydrocapMessageBoxCloser closer;
    harness.clickStart();
    pumpEvents(12);

    ASSERT_TRUE(spinUntil([&] { return !closer.texts().empty(); }));
    ASSERT_EQ(closer.texts().size(), 1u) << "开始失败只该显示一条提示";
    EXPECT_EQ(closer.texts().front(), QStringLiteral("fake: 输出目录不可写（start 阶段失败）"));
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("就绪")) << "失败的 start 不该把状态留在准备中";
    EXPECT_TRUE(harness.start->isEnabled());
    EXPECT_EQ(harness.start->toolTip(), QStringLiteral("开始录制"));
    EXPECT_TRUE(harness.pause->isHidden());
    EXPECT_TRUE(harness.directoryEdit->isEnabled());
}

// ── 6. 目录建不出来：提示，且根本不建会话 ──────────────────────────────
TEST(HydrocapGuiWindow, DirectoryFailureWarnsWithoutCreatingSession)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    // 拿一个普通文件当父路径：`mkpath` 在"父级是文件"时必然失败，比赌一个不存在的
    // 盘符可靠（盘符可能被 SUBST / 网络映射占着）。
    std::error_code ec;
    const std::filesystem::path blocker =
        std::filesystem::temp_directory_path(ec) / "hydrocap_gui_blocker_file";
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

    HydrocapMessageBoxCloser closer;
    harness.clickStart();
    pumpEvents(12);

    std::error_code removeError;
    std::filesystem::remove(blocker, removeError);

    ASSERT_TRUE(spinUntil([&] { return !closer.texts().empty(); }));
    ASSERT_EQ(closer.texts().size(), 1u);
    EXPECT_TRUE(closer.texts().front().contains(QStringLiteral("创建失败")))
        << "文案要看得出是目录问题，实际是：" << closer.texts().front().toStdString();
    EXPECT_EQ(harness.factory->created(), 0) << "目录都建不出来，不该去开设备";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("就绪"));
    EXPECT_TRUE(harness.start->isEnabled());
}

// ── 7. 录制中失败：一个框，指标行改成失败，按钮解锁 ────────────────────
TEST(HydrocapGuiWindow, MidRecordingFailureShowsFailedState)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.clickStart();
    pumpEvents();
    ASSERT_NE(harness.factory->last(), nullptr);

    HydrocapMessageBoxCloser closer;
    harness.factory->last()->failNow(
        hydrocap::HydrocapStatus{hydrocap::HydrocapErrorCode::IoError, "fake: 磁盘写满"});

    // 失败后的 teardown 在后台线程，失败提示要等它交回结果才弹。
    ASSERT_TRUE(spinUntil([&] { return !closer.texts().empty(); })) << "失败没有报到界面";

    ASSERT_EQ(closer.texts().size(), 1u) << "录制期失败只该报一次";
    EXPECT_EQ(closer.texts().front(), QStringLiteral("fake: 磁盘写满"));
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("失败"));
    EXPECT_EQ(harness.metrics->text(), QStringLiteral("已停止（失败）"));
    EXPECT_TRUE(harness.start->isEnabled()) << "失败是终态，用户要能直接重来";
    EXPECT_EQ(harness.start->toolTip(), QStringLiteral("开始录制"));
    EXPECT_TRUE(harness.pause->isHidden());
}

// ── 4.2 录制中失败：同样要立刻收起悬浮条、把主窗口叫回来 ────────────────
//
// 失败后控制器还要在后台 teardown（join 采集线程、关编码器、abort 封装器），
// 这段时间与"保存中"一样长。主动停止已经立刻回主窗口，失败却还挂着一条点不动的
// 悬浮条、窗口不见，用户会以为程序死了。
TEST(HydrocapGuiWindow, MidRecordingFailureBringsTheWindowBack)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.window->show();
    pumpEvents();
    harness.clickStart();
    pumpEvents();

    HydrocapFakeGuiSession* session = harness.factory->last();
    ASSERT_NE(session, nullptr);
    ASSERT_TRUE(spinUntil([&] { return harness.stateText->text() == QStringLiteral("正在录制"); }));
    EXPECT_FALSE(harness.window->isVisible()) << "录制开始时主窗口要按设置收起";

    auto* bar = findTopLevelWidget<hydrocap::gui::HydrocapFloatingBar>(
        QStringLiteral("floatingBar"));
    ASSERT_NE(bar, nullptr);
    ASSERT_TRUE(bar->isVisible());

    // 按在 Finalizing：teardown 卡在 session->stop() 里，Failed 状态已经送到窗口，
    // 正是要观察的瞬间。
    session->blockNextStop(HydrocapFakeGuiSession::StopHold::AtFinalizing);
    session->failNow(
        hydrocap::HydrocapStatus{hydrocap::HydrocapErrorCode::IoError, "fake: 磁盘写满"});
    // Failed 状态事件要先进主线程事件队列，控制器处理它时才会派出 teardown。
    ASSERT_TRUE(spinUntil([&] { return harness.stateText->text() == QStringLiteral("失败"); }));
    ASSERT_TRUE(session->waitStopEntered()) << "失败后控制器没有派出 teardown";

    EXPECT_FALSE(bar->isVisible()) << "失败后悬浮条要立刻收起，不能等 teardown 结束";
    EXPECT_TRUE(harness.window->isVisible()) << "失败后主窗口要立刻回来";
    EXPECT_FALSE(harness.window->isMinimized());
    EXPECT_FALSE(harness.start->isEnabled()) << "teardown 没结束前不许开始下一次";

    session->releaseStop();
    HydrocapMessageBoxCloser closer;
    ASSERT_TRUE(spinUntil([&] { return !closer.texts().empty(); }));
    EXPECT_EQ(closer.texts().front(), QStringLiteral("fake: 磁盘写满"));
    EXPECT_EQ(harness.metrics->text(), QStringLiteral("已停止（失败）"));
    EXPECT_TRUE(harness.start->isEnabled()) << "失败是终态，用户要能直接重来";

    harness.window->close();
}

// ── 8. 录制中关窗：先问；选"否"就什么都不做 ────────────────────────────
TEST(HydrocapGuiWindow, CloseWhileRecordingAsksAndCanBeCancelled)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.clickStart();
    pumpEvents();

    HydrocapMessageBoxCloser closer; // 默认按"关闭"，question 会返回它的默认按钮 No
    EXPECT_FALSE(harness.window->close()) << "用户选了'否'，窗口不能关";
    EXPECT_EQ(closer.texts().size(), 1u) << "正在录制时关窗必须先问一句";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("正在录制")) << "取消之后录制要继续";

    // 保存留给析构（controller 的 shutdown 是同步的），这里只确认录制还在。
    EXPECT_NE(harness.factory->last(), nullptr);
}

// ── 9. 界面先显示"已完成"、finished 还没到：开始按钮必须仍禁用 ─────────
TEST(HydrocapGuiWindow, StartStaysDisabledUntilFinishArrives)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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
TEST(HydrocapGuiWindow, RecoveryHintCarriesScannedDirectory)
{
    // 回归的是"提示能跑却扫错地方"：`--recover` 不给 `--dir` 时默认当前工作目录，
    // 用户照着不含目录的命令敲，扫的是终端所在目录，报告 recovered=0。
    const QString directory = QStringLiteral("D:/Videos/hydrocap");
    const QString hint = hydrocap::gui::recoveryCommandHint(directory);

    EXPECT_TRUE(hint.contains(QStringLiteral("--recover")));
    EXPECT_TRUE(hint.contains(QStringLiteral("--rename")));
    EXPECT_TRUE(hint.contains(QStringLiteral("--dir \"%1\"")
                                 .arg(QDir::toNativeSeparators(directory))))
        << "命令里没有目录就等于扫错地方，实际提示：" << hint.toStdString();
}

// ── 11. 失败后的 teardown 期间：开始禁用，重来要等 failed ──────────────
TEST(HydrocapGuiWindow, FailureTeardownKeepsStartDisabled)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.clickStart();
    pumpEvents();
    HydrocapFakeGuiSession* session = harness.factory->last();
    ASSERT_NE(session, nullptr);

    // 失败态的 stop() 就是内核的 teardown（join 采集线程、关编码器、abort 封装），
    // 让它停在那儿：此时录制锁还在控制器手里，界面显示"失败"但还不该让人重来。
    session->blockNextStop();
    HydrocapMessageBoxCloser closer;
    session->failNow(hydrocap::HydrocapStatus{hydrocap::HydrocapErrorCode::IoError, "fake: 磁盘写满"});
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
TEST(HydrocapGuiWindow, CloseAfterStopDoesNotAskAgain)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    harness.clickStart();
    pumpEvents();
    HydrocapFakeGuiSession* session = harness.factory->last();
    ASSERT_NE(session, nullptr);

    // 按在 Finalizing：内核此刻仍在保存，isBusy() 为真——这正是"关窗还问一遍"的现场。
    session->blockNextStop(HydrocapFakeGuiSession::StopHold::AtFinalizing);
    harness.clickStart();
    ASSERT_TRUE(session->waitStopEntered()) << "控制器没有派出保存线程";
    pumpEvents();
    ASSERT_EQ(harness.stateText->text(), QStringLiteral("正在保存…"));

    HydrocapMessageBoxCloser closer;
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
TEST(HydrocapGuiWindow, FloatingBarFollowsPauseAndResume)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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

TEST(HydrocapGuiWindow, FloatingBarIsIndependentAndSitsInsideCaptureArea)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    const bool nativeWindows = QApplication::platformName() == QStringLiteral("windows");

    harness.clickStart();
    pumpEvents();

    auto* bar = findTopLevelWidget<hydrocap::gui::HydrocapFloatingBar>(
        QStringLiteral("floatingBar"));
    ASSERT_NE(bar, nullptr);
    EXPECT_EQ(bar->parentWidget(), nullptr)
        << "有父窗口的 tool window 会跟着主窗口一起最小化";
    if (nativeWindows) {
        EXPECT_EQ(GetWindow(reinterpret_cast<HWND>(bar->winId()), GW_OWNER), nullptr)
            << "Win32 owner 也会跟着 owner 最小化";
    }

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
    if (nativeWindows) {
        EXPECT_TRUE(IsWindowVisible(reinterpret_cast<HWND>(bar->winId())))
            << "主窗口最小化后悬浮条被一起最小化了";
    } else {
        EXPECT_TRUE(bar->isVisible());
    }

    harness.clickStart();
    pumpEvents();
}

// ── 托盘的"开始录制"不能在录制中把界面复位成"就绪" ─────────────────
//
// 托盘 action 与按钮连的是同一个槽，但按钮有 applyState() 在忙时禁用，托盘没有。
// 没有守卫时，录制中从托盘点"开始"会撞上控制器"上一次录制还在保存，请稍候"，界面被复位成
// "就绪"：按钮全亮、参数可改，而录制、计时、悬浮条都还在跑。
TEST(HydrocapGuiWindow, TrayStartIsIgnoredWhileRecording)
{
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        GTEST_SKIP() << "本机没有系统托盘，这条用例没有触发路径";
    }

    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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

    HydrocapMessageBoxCloser closer;
    startAction->trigger();
    pumpEvents();

    EXPECT_TRUE(closer.texts().empty())
        << "不该弹出「上一次录制还在保存，请稍候」——那说明请求被送到了控制器";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("正在录制"))
        << "录制中被拒绝后界面不能被复位";
    EXPECT_TRUE(harness.start->isEnabled()) << "主按钮仍然是可点的'停止'";
    EXPECT_EQ(harness.start->toolTip(), QStringLiteral("停止录制"));
    EXPECT_FALSE(harness.pause->isHidden()) << "暂停按钮也要还在";
}

// ── 倒计时期间从托盘点"开始"不能把计数重置 ─────────────────────────
//
// 倒计时这一段控制器还没 start()，isBusy() 与 m_teardownPending 都是 false，
// 只看忙碌状态的守卫挡不住它：10 秒数到 2 秒时误点一次，会退回 10 秒。
TEST(HydrocapGuiWindow, TrayStartDoesNotRestartCountdown)
{
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        GTEST_SKIP() << "本机没有系统托盘，这条用例没有触发路径";
    }

    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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
    EXPECT_EQ(harness.start->toolTip(), QStringLiteral("停止录制"));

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

TEST(HydrocapGuiWindow, SettingsSurviveRestart)
{
    TestDir outputRoot;
    ASSERT_TRUE(outputRoot.isValid());
    // 配置文件必须放在两个 harness 都活不到的地方：`WindowHarness` 自己的临时目录
    // 会随对象析构删掉，把路径传过去等于让第二个窗口读一个已被删掉的文件。
    const QString settingsPath = QDir(outputRoot.path()).filePath(QStringLiteral("settings.ini"));
    const QString outputDirectory = QDir::toNativeSeparators(
        QDir(outputRoot.path()).filePath(QStringLiteral("recordings")));
    {
        hydrocap::gui::HydrocapRecordingSettings initial;
        initial.closeToTray = false;
        hydrocap::gui::HydrocapSettingsStore store(settingsPath);
        ASSERT_TRUE(store.save(initial)) << store.lastError().toStdString();
    }

    {
        WindowHarness first(HydrocapFakeGuiSession::Mode::Succeed, settingsPath);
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
            audioMode->findData(static_cast<int>(hydrocap::gui::HydrocapAudioMode::System));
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

    WindowHarness second(HydrocapFakeGuiSession::Mode::Succeed, settingsPath);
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
              static_cast<int>(hydrocap::gui::HydrocapAudioMode::System));
    EXPECT_EQ(countdown->currentData().toInt(), 5);
    EXPECT_EQ(container->currentData().toString(), QStringLiteral("mkv"));
    EXPECT_EQ(nameTemplate->text(), QStringLiteral("keep_{date}"));
    EXPECT_EQ(second.directoryEdit->text(), outputDirectory);
}

// 保存失败必须被看见。这条提示曾经写在 persistSettings() 里，紧接着被 startRecording()
// 的 `setHint(QString())` 抹掉，关窗那次更是随窗口一起消失——等于写了一句永远读不到的话。
// 提示行可能被后续状态覆盖，所以开始录制时还要弹一次框，确保用户当下就知道。
TEST(HydrocapGuiWindow, SaveFailureIsVisibleInHintAndWarning)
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

    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, settingsPath);
    ASSERT_TRUE(harness.ready());

    auto* hint = harness.require<QLabel>(QStringLiteral("hintLabel"));
    ASSERT_NE(hint, nullptr);
    EXPECT_TRUE(hint->text().isEmpty()) << "第一次启动没有配置文件，不是错误";

    harness.directoryEdit->setText(QDir::toNativeSeparators(
        QDir(root.path()).filePath(QStringLiteral("recordings"))));

    HydrocapMessageBoxCloser closer;
    harness.clickStart();
    pumpEvents(2);

    ASSERT_TRUE(spinUntil([&] { return !closer.texts().empty(); }));
    ASSERT_EQ(closer.texts().size(), 1u) << "保存失败必须显示浮动提示";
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

TEST(HydrocapGuiWindow, ImmediatePrepareFailureKeepsTheWindowVisible)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    // 立即开始（倒计时 0）也必须先 prepare 再收窗口：prepare 失败时窗口不能已经藏起来。
    harness.window->show();
    pumpEvents();
    ASSERT_TRUE(harness.window->isVisible());

    harness.factory->setMode(HydrocapFakeGuiSession::Mode::FailOnPrepare);

    HydrocapMessageBoxCloser closer;
    harness.clickStart();
    pumpEvents(2);

    EXPECT_TRUE(harness.window->isVisible())
        << "prepare 失败时应留在主窗口，而不是先隐藏再弹错";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("就绪"));
    EXPECT_TRUE(spinUntil([&] { return !closer.texts().empty(); })) << "prepare 失败必须提示";
}

TEST(HydrocapGuiWindow, PrepareKeepsTheUiResponsive)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::SlowPrepare);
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

TEST(HydrocapGuiWindow, CameraStartFailureStopsBeforePrepare)
{
    TestDir root;
    ASSERT_TRUE(root.isValid());
    const QString settingsPath = QDir(root.path()).filePath(QStringLiteral("settings.ini"));

    hydrocap::gui::HydrocapRecordingSettings saved;
    saved.directory = QDir(root.path()).filePath(QStringLiteral("out"));
    saved.cameraEnabled = true;
    saved.cameraDeviceId = QStringLiteral("hydrocap-test-camera-that-does-not-exist");
    hydrocap::gui::HydrocapSettingsStore store(settingsPath);
    ASSERT_TRUE(store.save(saved)) << store.lastError().toStdString();

    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, settingsPath);
    ASSERT_TRUE(harness.ready());
    harness.window->show();
    pumpEvents();

    // 摄像头打不开属于"准备失败"：不能 prepare、不能收窗口，必须停在主窗口并弹框。
    HydrocapMessageBoxCloser closer;
    harness.clickStart();
    pumpEvents(12);

    ASSERT_FALSE(closer.texts().empty()) << "摄像头失败必须弹框";
    EXPECT_TRUE(closer.texts().front().contains(QStringLiteral("摄像头画中画无法启动")))
        << "弹框内容：" << closer.texts().front().toStdString();
    EXPECT_TRUE(harness.window->isVisible()) << "摄像头失败时窗口不能已经隐藏";
    EXPECT_EQ(harness.stateText->text(), QStringLiteral("就绪"));
    EXPECT_EQ(harness.factory->created(), 0) << "摄像头失败时不该去 prepare 会话";
}

TEST(HydrocapGuiWindow, RegionTargetSurvivesRestart)
{
    TestDir root;
    ASSERT_TRUE(root.isValid());
    const QString settingsPath = QDir(root.path()).filePath(QStringLiteral("settings.ini"));

    hydrocap::gui::HydrocapRecordingSettings saved;
    saved.directory = QDir(root.path()).filePath(QStringLiteral("out"));
    saved.regionEnabled = true;
    saved.region = QRect(-800, 100, 800, 600);
    hydrocap::gui::HydrocapSettingsStore store(settingsPath);
    ASSERT_TRUE(store.save(saved)) << store.lastError().toStdString();

    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, settingsPath);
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

TEST(HydrocapGuiWindow, RegionFrameCheckboxControlsThePromptOverlay)
{
    TestDir root;
    ASSERT_TRUE(root.isValid());
    const QString settingsPath = QDir(root.path()).filePath(QStringLiteral("settings.ini"));

    hydrocap::gui::HydrocapRecordingSettings saved;
    saved.directory = QDir(root.path()).filePath(QStringLiteral("out"));
    saved.regionEnabled = true;
    saved.region = QRect(80, 90, 400, 300);
    hydrocap::gui::HydrocapSettingsStore store(settingsPath);
    ASSERT_TRUE(store.save(saved)) << store.lastError().toStdString();

    {
        WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, settingsPath);
        ASSERT_TRUE(harness.ready());
        harness.window->show();
        QCoreApplication::processEvents();

        auto* check = harness.require<QCheckBox>(QStringLiteral("regionFrameCheck"));
        ASSERT_NE(check, nullptr);
        EXPECT_TRUE(check->isChecked()) << "录制范围提示框选项默认开启";

        auto* frame = findTopLevelWidget<hydrocap::gui::HydrocapRegionFrameOverlay>(
            QStringLiteral("regionFrameOverlay"));
        ASSERT_NE(frame, nullptr);
        EXPECT_TRUE(frame->isVisible()) << "区域模式下应显示提示框";
        EXPECT_FALSE(frame->targetRect().isEmpty());
        EXPECT_EQ(frame->frameBounds(), frame->targetRect());

        auto* target = harness.require<QComboBox>(QStringLiteral("targetCombo"));
        ASSERT_NE(target, nullptr);
        int monitorIndex = -1;
        for (int i = 0; i < target->count(); ++i) {
            if (target->itemData(i).toString().startsWith(QStringLiteral("monitor:"))) {
                monitorIndex = i;
                break;
            }
        }
        if (monitorIndex >= 0) {
            target->setCurrentIndex(monitorIndex);
            QCoreApplication::processEvents();
            EXPECT_TRUE(frame->isVisible()) << "整屏录制也要显示提示框";
            EXPECT_FALSE(frame->targetRect().isEmpty());
        }
        const int windowIndex = target->findData(QStringLiteral("window"));
        if (windowIndex >= 0) {
            target->setCurrentIndex(windowIndex);
            QCoreApplication::processEvents();
            EXPECT_FALSE(frame->isVisible()) << "还没选窗口时不该画范围框";
        }
        const int regionIndex = target->findData(QStringLiteral("region"));
        ASSERT_GE(regionIndex, 0);
        target->setCurrentIndex(regionIndex);
        QCoreApplication::processEvents();
        EXPECT_TRUE(frame->isVisible()) << "切回区域模式后提示框应重新出现";

        check->setChecked(false);
        QCoreApplication::processEvents();
        EXPECT_FALSE(frame->isVisible()) << "关掉选项后提示框应立即收起";

        // 关闭窗口时保存配置；重启后选项与提示框都保持关闭。
        harness.window->close();
        QCoreApplication::processEvents();
        EXPECT_FALSE(hydrocap::gui::HydrocapSettingsStore(settingsPath).load().regionFrameVisible);
    }

    WindowHarness restored(HydrocapFakeGuiSession::Mode::Succeed, settingsPath);
    ASSERT_TRUE(restored.ready());
    restored.window->show();
    QCoreApplication::processEvents();
    auto* restoredCheck = restored.require<QCheckBox>(QStringLiteral("regionFrameCheck"));
    ASSERT_NE(restoredCheck, nullptr);
    EXPECT_FALSE(restoredCheck->isChecked());
    auto* restoredFrame = findTopLevelWidget<hydrocap::gui::HydrocapRegionFrameOverlay>(
        QStringLiteral("regionFrameOverlay"));
    ASSERT_NE(restoredFrame, nullptr);
    EXPECT_FALSE(restoredFrame->isVisible()) << "关掉选项后重启不应再显示提示框";

    restoredCheck->setChecked(true);
    QCoreApplication::processEvents();
    EXPECT_TRUE(restoredFrame->isVisible()) << "重新开启后提示框应重新出现";
}

TEST(HydrocapGuiWindow, CloseToTrayHidesMainWindowAndRangeFrame)
{
    TestDir root;
    ASSERT_TRUE(root.isValid());
    const QString settingsPath = QDir(root.path()).filePath(QStringLiteral("settings.ini"));
    hydrocap::gui::HydrocapRecordingSettings saved;
    saved.directory = QDir(root.path()).filePath(QStringLiteral("out"));
    saved.regionEnabled = true;
    saved.region = QRect(80, 90, 400, 300);
    hydrocap::gui::HydrocapSettingsStore store(settingsPath);
    ASSERT_TRUE(store.save(saved)) << store.lastError().toStdString();

    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, settingsPath);
    ASSERT_TRUE(harness.ready());
    harness.window->show();
    QCoreApplication::processEvents();
    auto* frame = findTopLevelWidget<hydrocap::gui::HydrocapRegionFrameOverlay>(
        QStringLiteral("regionFrameOverlay"));
    ASSERT_NE(frame, nullptr);
    EXPECT_TRUE(frame->isVisible());

    harness.window->close();
    QCoreApplication::processEvents();
    EXPECT_TRUE(harness.window->isHidden()) << "默认关闭窗口只是隐藏到托盘";
    EXPECT_FALSE(frame->isVisible()) << "主窗口收进托盘后不应再显示录制范围框";

    harness.window->show();
    QCoreApplication::processEvents();
    EXPECT_TRUE(frame->isVisible()) << "主窗口重新显示后范围框应回来";
}

TEST(HydrocapGuiWindow, SwitchingAwayFromWindowDropsTheSavedWindowId)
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

    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, settingsPath);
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

    hydrocap::gui::HydrocapSettingsStore store(settingsPath);
    const hydrocap::gui::HydrocapRecordingSettings saved = store.load();
    EXPECT_TRUE(saved.windowId.isEmpty())
        << "切到显示器之后配置里还留着 windowId：" << saved.windowId.toStdString();
    EXPECT_FALSE(saved.regionEnabled);
}

TEST(HydrocapGuiWindow, CountdownCancelReleasesTheClickHook)
{
    // 钩子在倒计时**之前**就挂上（否则倒计时那 10 秒的点击全丢），所以取消那条路
    // 必须把它摘掉——否则视频根本没开始，钩子却一直往热点表里写。
    // 这里只能验"取消之后能正常再开始"，钩子本身的状态在窗口外面看不到。
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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

TEST(HydrocapGuiWindow, ClickHighlightOffDoesNotInstallTheHook)
{
    // 没勾高亮就不该去碰鼠标钩子：装不上也不该拦住录制。
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* highlight = harness.require<QCheckBox>(QStringLiteral("clickHighlightCheck"));
    ASSERT_NE(highlight, nullptr);
    highlight->setChecked(false);

    harness.clickStart();
    pumpEvents();

    EXPECT_GE(harness.factory->created(), 1) << "高亮关着的时候录制照常开始";
}


TEST(HydrocapGuiWindow, BrokenSavedValuesDoNotLeaveBlankControls)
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

    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, settingsPath);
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
    EXPECT_EQ(quality->currentIndex(), hydrocap::gui::g_defaultQualityLevel)
        << "quality=99 应退回'标准'(23)";
    EXPECT_EQ(countdown->currentData().toInt(), 0);
    EXPECT_EQ(container->currentData().toString(), QStringLiteral("mp4"));
    EXPECT_EQ(audioMode->currentData().toInt(),
              static_cast<int>(hydrocap::gui::HydrocapAudioMode::None));
}

TEST(HydrocapGuiWindow, MixModeKeepsDeviceSelectionInSettings)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* audioMode = harness.require<QComboBox>(QStringLiteral("audioModeCombo"));
    auto* audioDevice = harness.require<QComboBox>(QStringLiteral("audioDeviceCombo"));
    auto* audioDevice2 = harness.require<QComboBox>(QStringLiteral("audioDevice2Combo"));
    ASSERT_NE(audioMode, nullptr);
    ASSERT_NE(audioDevice, nullptr);
    ASSERT_NE(audioDevice2, nullptr);

    const int mix = audioMode->findData(static_cast<int>(hydrocap::gui::HydrocapAudioMode::Mix));
    ASSERT_GE(mix, 0) << "音源下拉里应该有'麦克风 + 系统声音'";

    harness.setAdvancedMode(true);
    pumpEvents();

    // 单路时第二路设备毫无意义：留着这一行只会让人以为"选了却不生效"。
    audioMode->setCurrentIndex(audioMode->findData(
        static_cast<int>(hydrocap::gui::HydrocapAudioMode::Microphone)));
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
        static_cast<int>(hydrocap::gui::HydrocapAudioMode::None)));
    pumpEvents();
    EXPECT_TRUE(audioDevice2->isHidden()) << "不录声音时也不该显示第二路";
}

TEST(HydrocapGuiWindow, SimpleModeKeepsOnlyTheRequestedControls)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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
    ASSERT_NE(refreshTargets, nullptr);
    ASSERT_NE(resolutionLabel, nullptr);
    ASSERT_NE(listButton, nullptr);
    ASSERT_NE(settingsButton, nullptr);
    ASSERT_NE(selectTarget, nullptr);

    // 简洁模式只留用户点名的项：录制/暂停/停止、截图、格式、区域、分辨率、倒计时、
    // 录制历史按钮、设置、状态/计时。预览、上次成品不显示；简洁模式不占菜单栏高度。
    EXPECT_FALSE(resolution->parentWidget()->isHidden()) << "分辨率属于简洁模式";
    EXPECT_FALSE(countdown->isHidden()) << "倒计时属于简洁模式";
    EXPECT_FALSE(container->isHidden()) << "视频格式属于简洁模式";
    EXPECT_FALSE(listButton->isHidden()) << "录制历史按钮属于简洁模式";
    EXPECT_TRUE(listButton->text().isEmpty());
    EXPECT_FALSE(listButton->icon().isNull());
    EXPECT_EQ(listButton->toolTip(), QStringLiteral("查看并回放已录制的文件"));
    EXPECT_FALSE(settingsButton->isHidden()) << "设置按钮属于简洁模式";
    EXPECT_FALSE(selectTarget->isHidden()) << "选择按钮属于录制模式";
    EXPECT_TRUE(fps->isHidden()) << "简洁模式不显示帧率";
    EXPECT_TRUE(audio->isHidden()) << "简洁模式不显示音源";
    EXPECT_TRUE(preview->isHidden()) << "简洁模式不显示预览";
    EXPECT_FALSE(screenshot->isHidden()) << "截图在简洁模式也必须能点";
    EXPECT_TRUE(screenshot->isEnabled()) << "空闲时截图可用";
    EXPECT_FALSE(openFolder->isHidden()) << "简洁模式也保留打开文件夹";
    EXPECT_TRUE(openFolder->text().isEmpty());
    EXPECT_FALSE(openFolder->icon().isNull());
    EXPECT_EQ(openFolder->toolTip(), QStringLiteral("打开文件保存目录"));
    EXPECT_TRUE(refreshTargets->isHidden()) << "简洁模式不显示刷新目标";
    EXPECT_TRUE(resolutionLabel->isHidden()) << "简洁模式不显示原生尺寸提示";
    EXPECT_TRUE(harness.window->menuBar()->isHidden()) << "简洁模式隐藏菜单栏，剪辑入口在工具栏与托盘";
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
    EXPECT_EQ(openFolder->toolTip(), QStringLiteral("打开文件保存目录"));

    harness.setAdvancedMode(false);
    EXPECT_TRUE(fps->isHidden()) << "切回简洁应重新收起";
    EXPECT_TRUE(preview->isHidden());
    EXPECT_TRUE(harness.window->menuBar()->isHidden()) << "切回简洁应重新隐藏菜单栏";
}

TEST(HydrocapGuiWindow, PreviewUpdatesContinuouslyWithoutARefreshButton)
{
    if (QGuiApplication::platformName() != QStringLiteral("windows")) {
        GTEST_SKIP() << "Requires an interactive Windows desktop";
    }
    class PreviewSourceFactory final : public hydrocap::port::IHydrocapSourceFactory {
    public:
        PreviewSourceFactory()
        {
            m_timer.setTimerType(Qt::PreciseTimer);
            QObject::connect(&m_timer, &QTimer::timeout, [&] {
                m_pts += std::chrono::milliseconds(16);
                (void)m_source->emitFrame(m_pts);
            });
        }

        hydrocap::HydrocapResult<std::unique_ptr<hydrocap::port::IHydrocapVideoSource>> createVideoSource(
            const hydrocap::config::HydrocapVideoTrackConfig& track) override
        {
            auto format = track.format;
            format.width = 640;
            format.height = 360;
            format.pixelFormat = hydrocap::media::HydrocapPixelFormat::Bgra;
            auto source = std::make_unique<hydrocap::test::HydrocapFakeVideoSource>(format);
            m_source = source.get();
            source->setStartHook([this] { m_timer.start(16); });
            source->setStopHook([this] {
                m_timer.stop();
                m_source = nullptr;
            });
            return std::unique_ptr<hydrocap::port::IHydrocapVideoSource>{std::move(source)};
        }

        hydrocap::HydrocapResult<std::unique_ptr<hydrocap::port::IHydrocapAudioSource>> createAudioSource(
            const hydrocap::config::HydrocapAudioTrackConfig&) override
        {
            return hydrocap::HydrocapStatus{hydrocap::HydrocapErrorCode::NotSupported, "video preview only"};
        }

    private:
        QTimer m_timer;
        hydrocap::test::HydrocapFakeVideoSource* m_source{nullptr};
        hydrocap::media::HydrocapMediaTime m_pts{};
    };

    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    const QString stickerPath = files.filePath(QStringLiteral("sticker.png"));
    QImage sticker(48, 48, QImage::Format_ARGB32);
    sticker.fill(Qt::red);
    ASSERT_TRUE(sticker.save(stickerPath));
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    settings.fullSourceLayers = QStringList{QStringLiteral("image"), stickerPath};
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.runtime.sources = std::make_unique<PreviewSourceFactory>();
    auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
    ASSERT_NE(preview, nullptr);
    EXPECT_EQ(harness.window->findChild<QPushButton*>(QStringLiteral("previewButton")), nullptr);
    harness.setAdvancedMode(true);
    harness.window->setWindowFlag(Qt::WindowStaysOnTopHint);
    harness.window->show();
    harness.window->raise();
    ASSERT_TRUE(spinUntil([&] {
        return !preview->property("previewFrameImage").value<QImage>().isNull();
    }))
        << preview->text().toStdString() << ' ' << preview->toolTip().toStdString();

    const QImage capturedFrame = preview->property("previewFrameImage").value<QImage>();
    const auto paintSize = (QSizeF(capturedFrame.size()) / capturedFrame.devicePixelRatio()).toSize();
    QRect frame(QPoint(), paintSize);
    frame.moveCenter(preview->contentsRect().center());
    const auto boxes = hydrocap::gui::sourceLayerRects(paintSize, {{sticker, std::nullopt}});
    const QPoint start = frame.topLeft() + boxes.front().center();
    const QPoint finish = start + QPoint(frame.width() / 3, frame.height() / 3);
    const auto sendPointer = [&](QEvent::Type type, const QPoint& point,
                                 Qt::MouseButton button, Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, preview->mapToGlobal(point), button, buttons, Qt::NoModifier);
        QCoreApplication::sendEvent(preview, &event);
    };
    const auto beforeDrag = preview->property("previewFrameSerial").toULongLong();
    sendPointer(QEvent::MouseButtonPress, start, Qt::LeftButton, Qt::LeftButton);
    sendPointer(QEvent::MouseMove, finish, Qt::NoButton, Qt::LeftButton);
    sendPointer(QEvent::MouseButtonRelease, finish, Qt::LeftButton, Qt::NoButton);
    EXPECT_EQ(preview->property("previewFrameSerial").toULongLong(), beforeDrag);
    const auto positions = store.load().fullSourcePositions;
    ASSERT_GE(positions.size(), 1);
    const auto coordinates = positions.front().split(',');
    ASSERT_EQ(coordinates.size(), 2);
    EXPECT_GT(coordinates[0].toDouble(), 0.3);
    EXPECT_GT(coordinates[1].toDouble(), 0.3);
    const QPointF savedPosition(coordinates[0].toDouble(), coordinates[1].toDouble());
    const auto boundsFor = [&](qreal scale) {
        return QRectF(hydrocap::gui::sourceLayerRects(paintSize, {{sticker, savedPosition, scale}})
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

    quint64 lastKey = preview->property("previewFrameSerial").toULongLong();
    int newFrames = 0;
    QEventLoop measurement;
    QTimer sampler;
    sampler.setTimerType(Qt::PreciseTimer);
    QObject::connect(&sampler, &QTimer::timeout, &measurement, [&] {
        const quint64 key = preview->property("previewFrameSerial").toULongLong();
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

TEST(HydrocapGuiWindow, MainPreviewUsesGpuAndFallsBackThroughCpuToLegacy)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    harness.window->show();
    auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
    ASSERT_NE(preview, nullptr);

    QImage frame(160, 90, QImage::Format_RGB32);
    frame.fill(QColor(24, 80, 160));
    preview->setPixmap(QPixmap::fromImage(frame));
    const QPixmap gpuResult = preview->grab();
    const QString gpuFallback = preview->property("previewFallbackReason").toString();
    ASSERT_EQ(preview->property("previewBackend").toString(), QStringLiteral("d3d11"))
        << gpuFallback.toStdString();
    EXPECT_TRUE(gpuFallback.isEmpty());
    const qulonglong renderedFrames = preview->property("previewRenderCount").toULongLong();
    ASSERT_GE(renderedFrames, 1u);
    const QImage gpuImage = gpuResult.toImage();
    const QPoint center(gpuImage.width() / 2, gpuImage.height() / 2);
    const QColor gpuPixel = gpuImage.pixelColor(center);
    EXPECT_NEAR(gpuPixel.red(), 24, 1);
    EXPECT_NEAR(gpuPixel.green(), 80, 1);
    EXPECT_NEAR(gpuPixel.blue(), 160, 1);

    const auto expectBorder = [preview](const QImage& image, const QColor& frameColor) {
        const QColor border = preview->palette().color(QPalette::Mid);
        const auto matches = [](const QColor& a, const QColor& b) {
            return std::abs(a.red() - b.red()) <= 2 && std::abs(a.green() - b.green()) <= 2
                && std::abs(a.blue() - b.blue()) <= 2;
        };
        for (const QPoint step : {QPoint(-1, 0), QPoint(0, -1), QPoint(1, 0), QPoint(0, 1)}) {
            QPoint p = image.rect().center();
            while (image.rect().contains(p) && matches(image.pixelColor(p), frameColor)) {
                p += step;
            }
            const auto isBorder = [&](QPoint point) {
                return image.rect().contains(point) && matches(image.pixelColor(point), border);
            };
            EXPECT_TRUE(isBorder(p) || isBorder(p + step)) << step.x() << ", " << step.y();
        }
    };
    expectBorder(gpuImage, gpuPixel);

    // 默认偏好是 GPU；D3D11 失败必须在同一帧回退到 CPU，且画面不变。
    preview->setProperty("_hydrocapForceD3D11Failure", true);
    const QPixmap cpuResult = preview->grab();
    const QString cpuFallback = preview->property("previewFallbackReason").toString();
    ASSERT_EQ(preview->property("previewBackend").toString(), QStringLiteral("cpu"))
        << cpuFallback.toStdString();
    EXPECT_TRUE(cpuFallback.contains(QStringLiteral("D3D11"))) << cpuFallback.toStdString();
    EXPECT_EQ(preview->property("previewRenderCount").toULongLong(), renderedFrames + 1);
    EXPECT_EQ(cpuResult.toImage().pixelColor(center), gpuPixel);
    expectBorder(cpuResult.toImage(), gpuPixel);
    const qulonglong cpuRenders = preview->property("previewCpuRenderCount").toULongLong();
    ASSERT_EQ(cpuRenders, 1u);

    // 画面和编辑状态都没有变化时，第二次 CPU 绘制直接复用合成结果。
    const QImage cachedFrame = preview->grab().toImage();
    EXPECT_EQ(preview->property("previewCpuRenderCount").toULongLong(), cpuRenders);
    EXPECT_EQ(preview->property("previewRenderCount").toULongLong(), renderedFrames + 2);
    EXPECT_EQ(cachedFrame.pixelColor(center), gpuPixel);

    // 换一张图必须让缓存失效；不能因为 revision 没走 setFrame 就继续显示旧画面。
    QImage nextFrame(160, 90, QImage::Format_RGB32);
    nextFrame.fill(QColor(190, 120, 40));
    preview->setPixmap(QPixmap::fromImage(nextFrame));
    const QColor updatedPixel(190, 120, 40);
    const QPixmap refreshed = preview->grab();
    EXPECT_EQ(preview->property("previewCpuRenderCount").toULongLong(), cpuRenders + 1);
    EXPECT_EQ(preview->property("previewRenderCount").toULongLong(), renderedFrames + 3);
    EXPECT_EQ(refreshed.toImage().pixelColor(center), updatedPixel);

    // CPU 也失败时旧 QPainter 路径兜底：画面仍一致，后端帧计数不再增加。
    preview->setProperty("_hydrocapForceCpuFailure", true);
    const QPixmap legacyResult = preview->grab();
    ASSERT_EQ(preview->property("previewBackend").toString(), QStringLiteral("legacy"));
    const QString legacyFallback = preview->property("previewFallbackReason").toString();
    EXPECT_TRUE(legacyFallback.contains(QStringLiteral("D3D11"))) << legacyFallback.toStdString();
    EXPECT_TRUE(legacyFallback.contains(QStringLiteral("CPU"))) << legacyFallback.toStdString();
    EXPECT_EQ(preview->property("previewRenderCount").toULongLong(), renderedFrames + 3);
    const QImage legacyImage = legacyResult.toImage();
    EXPECT_EQ(legacyImage.pixelColor(center), updatedPixel);
    expectBorder(legacyImage, updatedPixel);

    preview->setProperty("_hydrocapForceD3D11Failure", false);
    preview->setProperty("_hydrocapForceCpuFailure", false);
    preview->grab();
    ASSERT_EQ(preview->property("previewBackend").toString(), QStringLiteral("d3d11"));
    EXPECT_TRUE(preview->property("previewFallbackReason").toString().isEmpty());
    EXPECT_EQ(preview->property("previewRenderCount").toULongLong(), renderedFrames + 4);

    // 调度式开关仍可单独强行走旧路径，撤销后恢复所选的 GPU 后端。
    preview->setProperty("_hydrocapForceLegacyPreview", true);
    preview->grab();
    ASSERT_EQ(preview->property("previewBackend").toString(), QStringLiteral("legacy"));
    EXPECT_FALSE(preview->property("previewFallbackReason").toString().isEmpty());
    preview->setProperty("_hydrocapForceLegacyPreview", false);
    preview->grab();
    ASSERT_EQ(preview->property("previewBackend").toString(), QStringLiteral("d3d11"));
}

TEST(HydrocapGuiWindow, NativeMainPreviewPresentsDirectSwapChain)
{
    if (QGuiApplication::platformName() != QStringLiteral("windows"))
        GTEST_SKIP() << "The direct D3D11 swap chain requires the native Windows platform";
    struct DirectPaintEnv {
        QByteArray previous{qgetenv("HYDROCAP_GUI_TEST_DISABLE_DIRECT_PRESENT")};
        DirectPaintEnv() { qunsetenv("HYDROCAP_GUI_TEST_DISABLE_DIRECT_PRESENT"); }
        ~DirectPaintEnv()
        {
            if (previous.isNull())
                qunsetenv("HYDROCAP_GUI_TEST_DISABLE_DIRECT_PRESENT");
            else
                qputenv("HYDROCAP_GUI_TEST_DISABLE_DIRECT_PRESENT", previous);
        }
    } directPaintEnv;

    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    harness.window->show();
    auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
    ASSERT_NE(preview, nullptr);

    QImage frame(160, 90, QImage::Format_RGB32);
    frame.fill(QColor(24, 80, 160));
    preview->setPixmap(QPixmap::fromImage(frame));
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 3000
           && (!preview->property("previewDirectPresent").toBool()
               || preview->property("previewBackend").toString() != QStringLiteral("d3d11"))) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QEventLoop tick;
        QTimer::singleShot(10, &tick, &QEventLoop::quit);
        tick.exec();
    }
    const QString fallback = preview->property("previewFallbackReason").toString();
    ASSERT_EQ(preview->property("previewBackend").toString(), QStringLiteral("d3d11"))
        << fallback.toStdString();
    EXPECT_TRUE(preview->property("previewDirectPresent").toBool());
    EXPECT_TRUE(fallback.isEmpty()) << fallback.toStdString();

    // grab() 会绕开直出；这里从合成后的桌面取一块，确认 swap-chain 画面确实
    // 留在 HWND 上，而不是随后被 Qt backing store 盖回旧内容。
    harness.window->raise();
    harness.window->activateWindow();
    QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
    QEventLoop settle;
    QTimer::singleShot(80, &settle, &QEventLoop::quit);
    settle.exec();
    const QRect area(preview->mapToGlobal(QPoint(0, 0)), preview->size());
    const QImage desktop = preview->screen()
        ->grabWindow(0, area.x(), area.y(), area.width(), area.height()).toImage();
    ASSERT_FALSE(desktop.isNull());
    const QColor presented = desktop.pixelColor(desktop.width() / 2, desktop.height() / 2);
    EXPECT_NEAR(presented.red(), 24, 2);
    EXPECT_NEAR(presented.green(), 80, 2);
    EXPECT_NEAR(presented.blue(), 160, 2);

    // 尺寸变化要走 ResizeBuffers；失败必须立刻落回可抓图的 CPU/QPainter 路径。
    preview->resize(preview->size() + QSize(32, 18));
    preview->repaint();
    EXPECT_TRUE(preview->property("previewDirectPresent").toBool());
    EXPECT_TRUE(preview->property("previewFallbackReason").toString().isEmpty());
    preview->setProperty("_hydrocapForceD3D11Failure", true);
    preview->repaint();
    EXPECT_FALSE(preview->property("previewDirectPresent").toBool());
    EXPECT_EQ(preview->property("previewBackend").toString(), QStringLiteral("cpu"));
    QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
    const QRect fallbackArea(preview->mapToGlobal(QPoint(0, 0)), preview->size());
    const QImage fallbackDesktop = preview->screen()
        ->grabWindow(0, fallbackArea.x(), fallbackArea.y(), fallbackArea.width(),
                     fallbackArea.height()).toImage();
    ASSERT_FALSE(fallbackDesktop.isNull());
    const QColor fallbackPixel = fallbackDesktop.pixelColor(fallbackDesktop.width() / 2,
                                                             fallbackDesktop.height() / 2);
    EXPECT_NEAR(fallbackPixel.red(), 24, 2);
    EXPECT_NEAR(fallbackPixel.green(), 80, 2);
    EXPECT_NEAR(fallbackPixel.blue(), 160, 2);
}

TEST(HydrocapGuiWindow, SoftwarePageSwitchesPreviewBackendAndPersistsIt)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    harness.window->show();
    auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
    auto* settingsButton = harness.require<QPushButton>(QStringLiteral("settingsButton"));
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(settingsButton, nullptr);
    QImage frame(160, 90, QImage::Format_RGB32);
    frame.fill(QColor(24, 80, 160));
    preview->setPixmap(QPixmap::fromImage(frame));
    preview->grab(); // 先确保首帧已经建立渲染状态。
    ASSERT_EQ(preview->property("previewBackend").toString(), QStringLiteral("d3d11"));

    const auto chooseBackend = [&](hydrocap::gui::HydrocapPreviewBackend value) {
        QTimer::singleShot(0, harness.window.get(), [value] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            ASSERT_NE(dialog, nullptr);
            auto* tabs = dialog->findChild<QTabWidget*>(QStringLiteral("settingsTabs"));
            auto* combo =
                dialog->findChild<QComboBox*>(QStringLiteral("settingsPreviewBackendCombo"));
            ASSERT_NE(tabs, nullptr);
            ASSERT_NE(combo, nullptr);
            int softwareTab = -1;
            for (int i = 0; i < tabs->count(); ++i) {
                if (tabs->tabText(i) == QStringLiteral("软件")) {
                    softwareTab = i;
                    break;
                }
            }
            ASSERT_GE(softwareTab, 0);
            tabs->setCurrentIndex(softwareTab);
            EXPECT_TRUE(combo->isVisible());
            const int index = combo->findData(static_cast<int>(value));
            ASSERT_GE(index, 0);
            combo->setCurrentIndex(index);
            EXPECT_EQ(combo->currentData().toInt(), static_cast<int>(value));
            dialog->accept();
        });
        settingsButton->click();
    };

    chooseBackend(hydrocap::gui::HydrocapPreviewBackend::QPainter);
    preview->grab();
    EXPECT_EQ(preview->property("previewBackend").toString(), QStringLiteral("legacy"));
    EXPECT_TRUE(preview->property("previewFallbackReason").toString().isEmpty());
    EXPECT_EQ(store.load().previewBackend, hydrocap::gui::HydrocapPreviewBackend::QPainter);

    chooseBackend(hydrocap::gui::HydrocapPreviewBackend::Cpu);
    preview->grab();
    EXPECT_EQ(preview->property("previewBackend").toString(), QStringLiteral("cpu"));
    EXPECT_TRUE(preview->property("previewFallbackReason").toString().isEmpty());
    EXPECT_EQ(store.load().previewBackend, hydrocap::gui::HydrocapPreviewBackend::Cpu);

    chooseBackend(hydrocap::gui::HydrocapPreviewBackend::Gpu);
    preview->grab();
    EXPECT_EQ(preview->property("previewBackend").toString(), QStringLiteral("d3d11"));
    EXPECT_TRUE(preview->property("previewFallbackReason").toString().isEmpty());
    EXPECT_EQ(store.load().previewBackend, hydrocap::gui::HydrocapPreviewBackend::Gpu);
}

TEST(HydrocapGuiWindow, SourcesPanelSupportsAddingRemovingAndDocking)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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
            EXPECT_EQ(editor->windowTitle(), QStringLiteral("编辑麦克风"));
            auto* device = editor->findChild<QComboBox*>(QStringLiteral("extraSourceDeviceCombo"));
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
            EXPECT_EQ(editor->objectName(), QStringLiteral("screenLayerTargetEditor"));
            EXPECT_NE(editor->findChild<QComboBox*>(QStringLiteral("screenLayerTargetType")), nullptr);
            EXPECT_FALSE(editor->isAncestorOf(params));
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

TEST(HydrocapGuiWindow, NonLayerSourcesCanBeAddedMoreThanOnceAndPersist)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    harness.window->show();
    auto* list = harness.require<QListWidget>(QStringLiteral("sourcesList"));
    auto* add = harness.require<QPushButton>(QStringLiteral("addSourceButton"));
    ASSERT_TRUE(list && add && add->menu());
    const auto trigger = [add](const QString& text) {
        for (auto* action : add->menu()->actions()) {
            if (action->text() == text) {
                action->trigger();
                return true;
            }
        }
        return false;
    };
    const int originalCount = list->count();
    const auto texts = [list] {
        QStringList names;
        for (int row = 0; row < list->count(); ++row) {
            names << list->item(row)->text();
        }
        return names;
    };
    ASSERT_TRUE(trigger(QStringLiteral("麦克风")));
    EXPECT_EQ(list->count(), originalCount + 1);
    ASSERT_TRUE(trigger(QStringLiteral("麦克风")));
    EXPECT_EQ(list->count(), originalCount + 2);
    EXPECT_TRUE(texts().contains(QStringLiteral("麦克风 2")));
    ASSERT_TRUE(trigger(QStringLiteral("点击光圈")));
    EXPECT_EQ(list->count(), originalCount + 3);
    ASSERT_TRUE(trigger(QStringLiteral("点击光圈")));
    EXPECT_EQ(list->count(), originalCount + 4);
    EXPECT_TRUE(texts().contains(QStringLiteral("点击光圈 2")));

    const auto saved = store.load();
    EXPECT_GE(saved.fullSourceLayers.count(QStringLiteral("microphone")), 1);
    EXPECT_GE(saved.fullSourceLayers.count(QStringLiteral("click")), 1);
    WindowHarness reopened(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(reopened.ready());
    auto* reopenedList = reopened.require<QListWidget>(QStringLiteral("sourcesList"));
    ASSERT_NE(reopenedList, nullptr);
    EXPECT_EQ(reopenedList->count(), originalCount + 4);
}

TEST(HydrocapGuiWindow, SourceSelectionCollapsesAndTogglesAndCanBeEditedAsAGroup)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    const QString stickerPath = files.filePath(QStringLiteral("sticker.png"));
    QImage sticker(36, 36, QImage::Format_ARGB32);
    sticker.fill(Qt::red);
    ASSERT_TRUE(sticker.save(stickerPath));
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    settings.previewSnapping = false;
    settings.fullSourceLayers = QStringList{QStringLiteral("image"), stickerPath,
                                            QStringLiteral("image"), stickerPath};
    settings.fullSourcePositions = QStringList{QStringLiteral("0.2,0.2"), QStringLiteral("0.55,0.45")};
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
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
    ASSERT_GE(positions.size(), 2);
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
    for (qsizetype i = 0; i < 2; ++i) {
        EXPECT_NEAR(QJsonDocument::fromJson(transformed.fullSourceProperties[i].toUtf8()).object()
                        .value(QStringLiteral("scale")).toDouble(), 1.5, 0.015);
    }
    QList<hydrocap::gui::HydrocapSourceLayerVisual> visuals;
    for (qsizetype i = 0; i < 2; ++i) {
        const auto position = transformed.fullSourcePositions[i].split(',');
        ASSERT_EQ(position.size(), 2);
        const auto properties = QJsonDocument::fromJson(transformed.fullSourceProperties[i].toUtf8()).object();
        visuals.append({sticker, QPointF(position[0].toDouble(), position[1].toDouble()),
                        properties.value(QStringLiteral("scale")).toDouble()});
    }
    const auto bounds = hydrocap::gui::sourceLayerRects(canvas.size(), visuals);
    ASSERT_EQ(bounds.size(), 2u);
    const QRectF group = bounds[0].united(bounds[1]).translated(canvas.topLeft());
    drag(QPointF(group.center().x(), group.top() - 19).toPoint(),
         QPointF(group.right() + 19, group.center().y()).toPoint());
    transformed = store.load();
    ASSERT_GE(transformed.fullSourceProperties.size(), 2);
    for (const auto& entry : transformed.fullSourceProperties.mid(0, 2)) {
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
    ASSERT_GE(properties.size(), 2);
    for (const auto& entry : properties.mid(0, 2)) {
        const auto state = QJsonDocument::fromJson(entry.toUtf8()).object();
        EXPECT_TRUE(state.value(QStringLiteral("hidden")).toBool());
        EXPECT_TRUE(state.value(QStringLiteral("locked")).toBool());
    }
    EXPECT_EQ(list->selectedItems().size(), 2);
}

TEST(HydrocapGuiWindow, FreeDrawingCanRotateARectangleWithoutChangingItsShape)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    settings.fullDrawingEnabled = true;
    settings.previewSnapping = false;
    settings.fullDrawingStrokes = QStringList{QStringLiteral(
        R"({"tool":2,"color":"#ffff5252","width":0.004,"points":[[0.25,0.30],[0.55,0.60]]})")};
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    harness.window->show();
    auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
    auto* sources = harness.require<QListWidget>(QStringLiteral("sourcesList"));
    auto* drawing = harness.require<hydrocap::gui::HydrocapAnnotationOverlay>(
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
    ASSERT_EQ(initial.front().tool, hydrocap::gui::HydrocapAnnotationTool::Rectangle);
    const QPixmap selectedPreview = preview->grab();
    const QRectF bounds = hydrocap::gui::annotationDirtyRect(initial, frame.size(), false)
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
    const QRectF translatedBounds = hydrocap::gui::annotationDirtyRect(translated, frame.size(), false)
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

TEST(HydrocapGuiWindow, RotationGuideAppearsOnlyWhileTheAngleIsSnapped)
{
    using namespace hydrocap::gui;
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    HydrocapRecordingSettings settings;
    settings.directory = files.path();
    settings.fullDrawingEnabled = true;
    settings.fullDrawingStrokes = {QStringLiteral(
        R"({"tool":2,"color":"#ffff5252","width":0.004,"points":[[0.25,0.30],[0.55,0.60]]})")};
    HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    harness.window->show();
    auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
    auto* sources = harness.require<QListWidget>(QStringLiteral("sourcesList"));
    auto* drawing = harness.require<HydrocapAnnotationOverlay>(QStringLiteral("previewDrawingCanvas"));
    ASSERT_TRUE(preview && sources && drawing);
    QPixmap frame(320, 180);
    frame.fill(Qt::black);
    preview->setPixmap(frame);
    QRect canvas(QPoint(), frame.size());
    canvas.moveCenter(preview->contentsRect().center());
    const auto items = sources->findItems(QStringLiteral("自由绘图"), Qt::MatchExactly);
    ASSERT_EQ(items.size(), 1);
    sources->setCurrentItem(items.front());
    (void)preview->grab();
    const QRectF bounds = annotationDirtyRect(drawing->snapshot(), frame.size(), false).translated(canvas.topLeft());
    const QPointF handle(bounds.center().x(), bounds.top() - 19);
    const QPointF snapped = bounds.center() + QPointF(45, -45);
    const QColor accent(178, 69, 217);
    auto theme = preview->palette();
    theme.setColor(QPalette::Highlight, accent);
    preview->setPalette(theme);
    const auto send = [&](QEvent::Type type, const QPointF& point, Qt::MouseButton button, Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, preview->mapToGlobal(point.toPoint()), button, buttons, Qt::NoModifier);
        QCoreApplication::sendEvent(preview, &event);
    };
    const auto hasGuide = [&] {
        const auto rendered = preview->grab();
        const auto image = rendered.toImage();
        const qreal ratio = rendered.devicePixelRatio();
        const QPoint center = bounds.center().toPoint();
        // 采样旋转中心与手柄之间的内部区域，避开共用主题色的选框和手柄。
        for (int dy = -15; dy <= -7; ++dy) {
            for (int dx = 7; dx <= 15; ++dx) {
                if (image.pixelColor((center + QPoint(dx, dy)) * ratio) == accent) return true;
            }
        }
        return false;
    };
    send(QEvent::MouseButtonPress, handle, Qt::LeftButton, Qt::LeftButton);
    send(QEvent::MouseMove, bounds.center() + QPointF(45, -60), Qt::NoButton, Qt::LeftButton);
    EXPECT_FALSE(hasGuide());
    send(QEvent::MouseMove, snapped, Qt::NoButton, Qt::LeftButton);
    EXPECT_TRUE(hasGuide());
    send(QEvent::MouseButtonRelease, snapped, Qt::LeftButton, Qt::NoButton);
    EXPECT_FALSE(hasGuide());
}

TEST(HydrocapGuiWindow, ScalingFreeDrawingWithItsHandlePreservesItsOriginalSamples)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    settings.fullDrawingEnabled = true;
    settings.previewSnapping = false;
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    harness.window->show();
    auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
    auto* sources = harness.require<QListWidget>(QStringLiteral("sourcesList"));
    auto* drawing = harness.require<hydrocap::gui::HydrocapAnnotationOverlay>(
        QStringLiteral("previewDrawingCanvas"));
    ASSERT_TRUE(preview && sources && drawing);

    QPixmap frame(320, 180);
    frame.fill(Qt::black);
    preview->setPixmap(frame);
    QRect canvas(QPoint(), frame.size());
    canvas.moveCenter(preview->contentsRect().center());
    hydrocap::gui::HydrocapAnnotationStroke stroke;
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

    const QRectF bounds = hydrocap::gui::annotationDirtyRect({stroke}, frame.size(), false)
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

    WindowHarness reopened(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(reopened.ready());
    auto* loadedDrawing = reopened.require<hydrocap::gui::HydrocapAnnotationOverlay>(
        QStringLiteral("previewDrawingCanvas"));
    ASSERT_NE(loadedDrawing, nullptr);
    const auto loaded = loadedDrawing->snapshot();
    ASSERT_EQ(loaded.size(), 1u);
    EXPECT_EQ(loaded[0].points, stroke.points);
    EXPECT_EQ(loaded[0].placement, resized[0].placement);
}

TEST(HydrocapGuiWindow, FreeDrawingSourceReusesTheToolbarAndRestoresStrokes)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    QSize samplingSize;
    {
        WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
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
        auto* drawing = harness.require<hydrocap::gui::HydrocapAnnotationOverlay>(
            QStringLiteral("previewDrawingCanvas"));
        auto* tools = harness.require<hydrocap::gui::HydrocapAnnotationToolbar>(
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
        const auto persisted = store.load().fullSourceLayers;
        const auto drawingIndex = persisted.indexOf(QStringLiteral("drawing"));
        ASSERT_GE(drawingIndex, 0);
        EXPECT_EQ(QJsonDocument::fromJson(persisted[drawingIndex + 1].toUtf8()).object()
                      .value(QStringLiteral("strokes")).toArray().size(), 1);
        (void)preview->grab();
        const QPoint stroke = drawing->pos() + QPoint(85, 75);
        pointer(preview, QEvent::MouseButtonDblClick, stroke, Qt::LeftButton, Qt::LeftButton);
        EXPECT_TRUE(tools->isVisible());
        EXPECT_EQ(tools->pos(), destination);
        EXPECT_EQ(preview->geometry(), originalViewport);
        QCoreApplication::sendEvent(drawing, &escape);
        QTimer::singleShot(0, harness.window.get(), [] {
            auto* dialog = QApplication::activeModalWidget();
            EXPECT_NE(dialog, nullptr);
            if (dialog) {
                EXPECT_EQ(dialog->objectName(), QStringLiteral("screenLayerTargetEditor"));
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
                hasCursor |= action->text() == QStringLiteral("屏幕采集设置…");
            }
            EXPECT_TRUE(hasCursor);
            menu->close();
        });
        QContextMenuEvent context(QContextMenuEvent::Mouse, background,
                                  preview->mapToGlobal(background));
        QCoreApplication::sendEvent(preview, &context);
    }
    WindowHarness restored(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    restored.setAdvancedMode(true);
    auto* list = restored.require<QListWidget>(QStringLiteral("sourcesList"));
    auto* edit = restored.require<QPushButton>(QStringLiteral("editSourceButton"));
    ASSERT_TRUE(list && edit);
    const auto savedDrawings = list->findItems(QStringLiteral("自由绘图"), Qt::MatchExactly);
    ASSERT_EQ(savedDrawings.size(), 1);
    list->setCurrentItem(savedDrawings.front());
    edit->click();
    auto* drawing = restored.require<hydrocap::gui::HydrocapAnnotationOverlay>(
        QStringLiteral("previewDrawingCanvas"));
    ASSERT_NE(drawing, nullptr);
    ASSERT_EQ(drawing->strokeCount(), 1u);
    EXPECT_EQ(drawing->snapshot().front().samplingSize, samplingSize);
}

TEST(HydrocapGuiWindow, SourceVisibilityAndLockApplyIndependentlyAndSurviveReload)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    const QString stickerPath = files.filePath(QStringLiteral("red.png"));
    QImage sticker(40, 40, QImage::Format_ARGB32);
    sticker.fill(Qt::red);
    ASSERT_TRUE(sticker.save(stickerPath));
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    settings.fullSourceLayers = QStringList{QStringLiteral("image"), stickerPath};
    settings.fullSourcePositions = QStringList{QStringLiteral("0.25,0.25")};
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    {
        WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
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
    WindowHarness restored(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    auto* list = restored.require<QListWidget>(QStringLiteral("sourcesList"));
    ASSERT_NE(list, nullptr);
    auto* row = list->itemWidget(list->item(list->count() - 1));
    ASSERT_NE(row, nullptr);
    auto* eye = row->findChild<QToolButton*>(QStringLiteral("sourceVisibilityButton"));
    auto* lock = row->findChild<QToolButton*>(QStringLiteral("sourceLockButton"));
    ASSERT_TRUE(eye && lock);
    EXPECT_TRUE(eye->isChecked());
    EXPECT_TRUE(lock->isChecked());
    const auto saved = store.load();
    const auto index = saved.fullSourceLayers.indexOf(QStringLiteral("screen"));
    ASSERT_GE(index, 0);
    EXPECT_TRUE(QJsonDocument::fromJson(saved.fullSourceProperties.value(index / 2).toUtf8())
                    .object().value(QStringLiteral("hidden")).toBool());
}

static QRectF savedScreenPlacement(const hydrocap::gui::HydrocapRecordingSettings& settings)
{
    const auto i = settings.fullSourceLayers.indexOf(QStringLiteral("screen"));
    if (i < 0) {
        return {};
    }
    const auto config = QJsonDocument::fromJson(settings.fullSourceLayers.value(i + 1).toUtf8()).object();
    const auto layout = config.value(QStringLiteral("canvas")).toArray();
    if (layout.size() != 4) {
        return {};
    }
    const auto placement = settings.fullSourcePositions.value(i / 2).split(',');
    const auto properties = QJsonDocument::fromJson(
        settings.fullSourceProperties.value(i / 2).toUtf8()).object();
    const auto scale = properties.value(QStringLiteral("scale")).toDouble(1.0);
    return {placement.size() == 2 ? placement[0].toDouble() : layout[0].toDouble(),
            placement.size() == 2 ? placement[1].toDouble() : layout[1].toDouble(),
            layout[2].toDouble() * scale, layout[3].toDouble() * scale};
}

TEST(HydrocapGuiWindow, FullSizeScreenSourceCanBeDraggedBeforeResizing)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    settings.previewSnapping = false;
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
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

    EXPECT_EQ(savedScreenPlacement(store.load()), QRectF(-0.25, 0, 1, 1));
    const QPoint outside = canvas.topLeft() + QPoint(-9, 100);
    const QPoint inside = canvas.topLeft() + QPoint(100, 100);
    const QPoint uncovered = canvas.topLeft() + QPoint(280, 100);
    ASSERT_TRUE(preview->rect().contains(outside));
    const auto checkPixels = [&](const QColor& insideColor) {
        for (const auto backend : {QStringLiteral("d3d11"), QStringLiteral("cpu"), QStringLiteral("legacy")}) {
            SCOPED_TRACE(backend.toStdString());
            preview->setProperty("_hydrocapForceD3D11Failure", backend == QStringLiteral("cpu"));
            preview->setProperty("_hydrocapForceLegacyPreview", backend == QStringLiteral("legacy"));
            const QPixmap output = preview->grab();
            const QImage pixels = output.toImage();
            const qreal ratio = output.devicePixelRatio();
            EXPECT_EQ(preview->property("previewBackend").toString(), backend);
            EXPECT_EQ(pixels.pixelColor(outside * ratio), QColor(Qt::blue));
            EXPECT_EQ(pixels.pixelColor(inside * ratio), insideColor);
            EXPECT_EQ(pixels.pixelColor(uncovered * ratio), QColor(Qt::black));
        }
    };
    checkPixels(Qt::blue);

    // Even a source with no intersection with the recording canvas remains editable in the preview.
    const QPoint from = canvas.topLeft() + QPoint(220, 100);
    const QPoint to = from - QPoint(245, 0);
    send(QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
    send(QEvent::MouseMove, to, Qt::NoButton, Qt::LeftButton);
    send(QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton);
    ASSERT_LT(savedScreenPlacement(store.load()).right(), 0);
    checkPixels(Qt::black);

    send(QEvent::MouseButtonPress, outside, Qt::LeftButton, Qt::LeftButton);
    send(QEvent::MouseMove, outside + QPoint(25, 0), Qt::NoButton, Qt::LeftButton);
    send(QEvent::MouseButtonRelease, outside + QPoint(25, 0), Qt::LeftButton, Qt::NoButton);
    EXPECT_GT(savedScreenPlacement(store.load()).right(), 0);
}

TEST(HydrocapGuiWindow, ScreenSourceCanBeResizedAndMovedWithOptionalSnapping)
{
    for (const bool snap : {true, false}) {
        QTemporaryDir files;
        ASSERT_TRUE(files.isValid());
        hydrocap::gui::HydrocapRecordingSettings settings;
        settings.directory = files.path();
        settings.previewSnapping = snap;
        hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
        ASSERT_TRUE(store.save(settings));
        WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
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
        EXPECT_NEAR(savedScreenPlacement(saved).width(), 0.5, 0.01);
        EXPECT_NEAR(savedScreenPlacement(saved).height(), 0.5, 0.01);
        if (snap) {
            drag(canvas.center(), canvas.bottomRight() - QPointF(4, 3));
            EXPECT_EQ(savedScreenPlacement(store.load()), QRectF(0, 0, 1, 1));
            drag(canvas.bottomRight(), canvas.center());
        }
        const QPointF start = canvas.topLeft() + QPointF(40, 30);
        drag(start, start + QPointF(canvas.width() / 4 + 5, 0));
        saved = store.load();
        EXPECT_EQ(saved.previewSnapping, snap);
        EXPECT_NEAR(savedScreenPlacement(saved).center().x(), snap ? 0.5 : 0.5 + 5.0 / canvas.width(),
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
        EXPECT_LT(savedScreenPlacement(store.load()).left(), 0.0);
    }
}

TEST(HydrocapGuiWindow, SourcesSnapToEachOtherWithOptionalOverlap)
{
    using namespace hydrocap::gui;
    for (const bool allowOverlap : {false, true}) {
        for (const bool overlapTarget : {false, true}) {
            SCOPED_TRACE(allowOverlap);
            SCOPED_TRACE(overlapTarget);
            QTemporaryDir files;
            ASSERT_TRUE(files.isValid());
            HydrocapRecordingSettings settings;
            settings.directory = files.path();
            settings.advancedMode = true;
            settings.previewOverlapSnapping = allowOverlap;
            settings.fullSourceLayers = {QStringLiteral("screen"),
                QStringLiteral(R"({"mode":"monitor","monitor":"monitor:0","canvas":[0.1,0.1,0.25,0.25]})"),
                QStringLiteral("screen"),
                QStringLiteral(R"({"mode":"monitor","monitor":"monitor:0","canvas":[0.7,0.1,0.25,0.25]})")};
            settings.fullSourceOrder = {QStringLiteral("layer:screen:0"), QStringLiteral("layer:screen:1")};
            HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
            ASSERT_TRUE(store.save(settings));
            WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
            ASSERT_TRUE(harness.ready());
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
            const QPointF start = frameRect.topLeft() + QPointF(65, 40);
            const auto move = overlapTarget ? 187 : 107;
            const QPointF finish = start + QPointF(move, 0);
            auto theme = preview->palette();
            const QColor accent(178, 69, 217);
            const QColor labelText(40, 220, 90);
            theme.setColor(QPalette::Highlight, accent);
            theme.setColor(QPalette::HighlightedText, labelText);
            preview->setPalette(theme);
            const auto pointer = [&](QEvent::Type type, QPointF point, Qt::MouseButton button, Qt::MouseButtons buttons) {
                QMouseEvent event(type, point, preview->mapToGlobal(point.toPoint()), button, buttons, Qt::NoModifier);
                QCoreApplication::sendEvent(preview, &event);
            };
            pointer(QEvent::MouseButtonPress, start, Qt::LeftButton, Qt::LeftButton);
            pointer(QEvent::MouseMove, finish, Qt::NoButton, Qt::LeftButton);
            const auto guidePixels = [&] {
                const QPixmap rendered = preview->grab();
                const QImage pixels = rendered.toImage();
                const qreal ratio = rendered.devicePixelRatio();
                int hits = 0;
                for (int y = 100; y < 165; ++y) {
                    bool dash = false;
                    for (int x = 222; x <= 226; ++x) {
                        const QColor color = pixels.pixelColor((frameRect.topLeft() + QPoint(x, y)) * ratio);
                        EXPECT_NE(color, labelText);
                        dash |= color == accent;
                    }
                    hits += int(dash);
                }
                return hits;
            };
            const int dashed = guidePixels();
            if (!overlapTarget || allowOverlap) {
                EXPECT_GT(dashed, 10);
                EXPECT_LT(dashed, 60);
            } else {
                EXPECT_EQ(dashed, 0);
            }
            pointer(QEvent::MouseButtonRelease, finish, Qt::LeftButton, Qt::NoButton);
            EXPECT_EQ(guidePixels(), 0);
            const auto saved = store.load();
            EXPECT_EQ(saved.previewOverlapSnapping, allowOverlap);
            EXPECT_NEAR(savedScreenPlacement(saved).x(),
                        overlapTarget ? (allowOverlap ? 0.7 : 219.0 / 320) : 0.45, 0.002);
        }
    }
}

TEST(HydrocapGuiWindow, ScreenSourcesSaveTheirOwnTargets)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    {
        WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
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
        auto* edit = harness.require<QPushButton>(QStringLiteral("editSourceButton"));
        ASSERT_NE(edit, nullptr);
        QTimer::singleShot(0, harness.window.get(), [] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            ASSERT_NE(dialog, nullptr);
            auto* monitors = dialog->findChild<QComboBox*>(QStringLiteral("screenLayerMonitor"));
            ASSERT_NE(monitors, nullptr);
            monitors->setCurrentIndex(0);
            auto* buttons = dialog->findChild<QDialogButtonBox*>();
            ASSERT_NE(buttons, nullptr);
            buttons->button(QDialogButtonBox::Ok)->click();
        });
        edit->click();

        const auto saved = store.load().fullSourceLayers;
        ASSERT_EQ(saved.count(QStringLiteral("screen")), 3);
        const auto last = saved.lastIndexOf(QStringLiteral("screen"));
        const auto previous = saved.lastIndexOf(QStringLiteral("screen"), last - 1);
        const auto target = [&](qsizetype index) {
            return QJsonDocument::fromJson(saved.value(index + 1).toUtf8()).object();
        };
        EXPECT_NE(target(previous).value(QStringLiteral("monitor")),
                  target(last).value(QStringLiteral("monitor")));
    }
    WindowHarness restored(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    auto* list = restored.require<QListWidget>(QStringLiteral("sourcesList"));
    ASSERT_NE(list, nullptr);
    ASSERT_GE(list->count(), 3);
    for (const auto& name : {QStringLiteral("屏幕采集"), QStringLiteral("屏幕采集 2"),
                             QStringLiteral("屏幕采集 3")}) {
        EXPECT_EQ(list->findItems(name, Qt::MatchExactly).size(), 1);
    }
}

TEST(HydrocapGuiWindow, InputEffectBindingUsesTheSavedScreenNameAndStableId)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    settings.advancedMode = true;
    settings.fullScreenEnabled = false;
    settings.drawCursor = false;
    settings.fullSourceLayers = {
        QStringLiteral("screen"), QStringLiteral(R"({"mode":"monitor","monitor":"monitor:0"})"),
        QStringLiteral("screen"), QStringLiteral(R"({"mode":"region","x":0,"y":0,"width":320,"height":240})"),
        QStringLiteral("cursor"), QStringLiteral(R"({"screenSource":""})")};
    settings.fullSourceProperties = {
        QStringLiteral(R"({"id":"desktop","name":"工作桌面"})"),
        QStringLiteral(R"({"id":"region","name":"演示区域"})"),
        QStringLiteral(R"({"name":"鼠标指针"})")};
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    {
        WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
        auto* list = harness.require<QListWidget>(QStringLiteral("sourcesList"));
        auto* edit = harness.require<QPushButton>(QStringLiteral("editSourceButton"));
        ASSERT_TRUE(list && edit);
        const auto desktop = list->findItems(QStringLiteral("工作桌面"), Qt::MatchExactly);
        ASSERT_EQ(desktop.size(), 1);
        list->setCurrentItem(desktop.front());
        QTimer::singleShot(0, harness.window.get(), [] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            ASSERT_NE(dialog, nullptr);
            auto* name = dialog->findChild<QLineEdit*>(QStringLiteral("screenLayerName"));
            EXPECT_NE(name, nullptr);
            if (name) name->setText(QStringLiteral("设计主屏"));
            dialog->accept();
        });
        edit->click();
        const auto cursor = list->findItems(QStringLiteral("鼠标指针"), Qt::MatchExactly);
        ASSERT_EQ(cursor.size(), 1);
        list->setCurrentItem(cursor.front());
        QTimer::singleShot(0, harness.window.get(), [] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            ASSERT_NE(dialog, nullptr);
            auto* binding = dialog->findChild<QComboBox*>(QStringLiteral("effectScreenSourceCombo"));
            EXPECT_NE(binding, nullptr);
            if (binding) {
                EXPECT_EQ(binding->currentText(), QStringLiteral("设计主屏"));
                EXPECT_EQ(binding->currentData().toString(), QStringLiteral("desktop"));
                EXPECT_EQ(binding->findText(QStringLiteral("跟随当前屏幕采集")), -1);
                EXPECT_NE(binding->findText(QStringLiteral("演示区域")), -1);
            }
            dialog->accept();
        });
        edit->click();
        const auto saved = store.load().fullSourceLayers;
        const auto cursorSettings = QJsonDocument::fromJson(
            saved.value(saved.indexOf(QStringLiteral("cursor")) + 1).toUtf8()).object();
        EXPECT_EQ(cursorSettings.value(QStringLiteral("screenSource")).toString(), QStringLiteral("desktop"));
    }
    WindowHarness restored(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    auto* list = restored.require<QListWidget>(QStringLiteral("sourcesList"));
    ASSERT_NE(list, nullptr);
    EXPECT_EQ(list->findItems(QStringLiteral("设计主屏"), Qt::MatchExactly).size(), 1);
}

TEST(HydrocapGuiWindow, CameraSourceCanBeDraggedAndKeepsItsFrameWhenSourcesChange)
{
    using namespace hydrocap::gui;
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    HydrocapRecordingSettings settings;
    settings.directory = files.path();
    settings.advancedMode = true;
    settings.previewSnapping = false;
    settings.fullSourceLayers = {QStringLiteral("camera"), QStringLiteral(
        R"({"deviceId":"test-camera","corner":3,"scale":0.22,"mirror":false})")};
    HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    HydrocapCameraOverlay upstream;
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
    auto* add = harness.require<QPushButton>(QStringLiteral("addSourceButton"));
    auto* edit = harness.require<QPushButton>(QStringLiteral("editSourceButton"));
    ASSERT_TRUE(preview && add && add->menu() && edit);
    harness.window->show();
    pumpEvents();
    QPixmap desktop(320, 180);
    desktop.fill(Qt::black);
    preview->setPixmap(desktop);
    QRect canvas(QPoint(), desktop.size());
    canvas.moveCenter(preview->contentsRect().center());

    auto capture = HydrocapCameraPreviewTestAccess::useCapture(*harness.window, upstream);
    QImage cameraFrame(64, 36, QImage::Format_RGBA8888);
    cameraFrame.fill(Qt::red);
    emit capture->cameraFrameReady(cameraFrame);
    HydrocapCameraPreviewTestAccess::refresh(*harness.window);
    const auto& camera = HydrocapCameraPreviewTestAccess::layer(*harness.window);
    ASSERT_EQ(camera.latestImage().cacheKey(), cameraFrame.cacheKey());
    HydrocapCameraOptions options;
    options.corner = HydrocapCameraCorner::TopLeft;
    const auto box = computeCameraRect(canvas.width(), canvas.height(), cameraFrame.width(),
                                       cameraFrame.height(), options);
    const QPoint start = canvas.topLeft() + QPoint(box.x + box.width / 2, box.y + box.height / 2);
    const QPoint finish = start + QPoint(45, 35);
    const auto mouse = [&](QEvent::Type type, QPoint point, Qt::MouseButton button,
                           Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, preview->mapToGlobal(point), button, buttons, Qt::NoModifier);
        QCoreApplication::sendEvent(preview, &event);
    };
    mouse(QEvent::MouseButtonPress, start, Qt::LeftButton, Qt::LeftButton);
    mouse(QEvent::MouseMove, finish, Qt::NoButton, Qt::LeftButton);
    mouse(QEvent::MouseButtonRelease, finish, Qt::LeftButton, Qt::NoButton);
    const auto layers = store.load().fullSourceLayers;
    const auto index = layers.indexOf(QStringLiteral("camera"));
    ASSERT_GE(index, 0);
    const auto placement = QJsonDocument::fromJson(layers.value(index + 1).toUtf8()).object();
    ASSERT_TRUE(placement.value(QStringLiteral("custom")).toBool());
    EXPECT_NEAR(placement.value(QStringLiteral("x")).toDouble(), (box.x + 45) / 320.0, 0.01);
    EXPECT_NEAR(placement.value(QStringLiteral("y")).toDouble(), (box.y + 35) / 180.0, 0.01);

    QTimer::singleShot(0, harness.window.get(), [] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        ASSERT_NE(dialog, nullptr);
        auto* name = dialog->findChild<QLineEdit*>();
        if (name) {
            name->setText(QStringLiteral("摄像头 A"));
        }
        auto* x = dialog->findChild<QDoubleSpinBox*>(QStringLiteral("cameraLayerX"));
        EXPECT_NE(x, nullptr);
        if (x) {
            x->setValue(25.0);
        }
        dialog->accept();
    });
    edit->click();
    HydrocapCameraPreviewTestAccess::refresh(*harness.window);
    const auto afterEdit = store.load().fullSourceLayers;
    const auto cameraConfig = QJsonDocument::fromJson(
        afterEdit.value(afterEdit.indexOf(QStringLiteral("camera")) + 1).toUtf8()).object();
    EXPECT_DOUBLE_EQ(cameraConfig.value(QStringLiteral("x")).toDouble(), 0.25);
    EXPECT_EQ(HydrocapCameraPreviewTestAccess::layer(*harness.window).latestImage().cacheKey(),
              cameraFrame.cacheKey());

    const auto actions = add->menu()->actions();
    const auto cursor = std::find_if(actions.cbegin(), actions.cend(), [](const QAction* action) {
        return action->text() == QStringLiteral("鼠标指针");
    });
    ASSERT_NE(cursor, actions.cend());
    (*cursor)->trigger();
    HydrocapCameraPreviewTestAccess::refresh(*harness.window);
    const auto& unchanged = HydrocapCameraPreviewTestAccess::layer(*harness.window);
    EXPECT_EQ(unchanged.captureSource(), capture.get());
    EXPECT_EQ(unchanged.latestImage().cacheKey(), cameraFrame.cacheKey());
}

TEST(HydrocapGuiWindow, FullCanvasScreenWithExplicitOriginSkipsTheRecordingBackgroundPass)
{
    using namespace hydrocap::gui;
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    HydrocapRecordingSettings settings;
    settings.directory = files.path();
    settings.advancedMode = true;
    settings.fullScreenEnabled = false;
    settings.fullSourceOrder = {QStringLiteral("layer:screen:0")};
    settings.fullSourceLayers = {QStringLiteral("screen"),
        QStringLiteral(R"({"mode":"monitor","monitor":"monitor:0","canvas":[0,0,1,1]})")};

    for (const auto& origin : {QStringLiteral("0,0"), QStringLiteral("0.1,0")}) {
        SCOPED_TRACE(origin.toStdString());
        settings.fullSourcePositions = {origin};
        ASSERT_TRUE(store.save(settings));
        WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
        ASSERT_TRUE(harness.ready());
        harness.clickStart();
        ASSERT_EQ(harness.factory->created(), 1);
        const auto chain = std::dynamic_pointer_cast<HydrocapVideoProcessorChain>(harness.factory->videoOverlay());
        ASSERT_NE(chain, nullptr);
        EXPECT_EQ(HydrocapProcessorChainTestAccess::contains(*chain, "source-layers"),
                  origin != QStringLiteral("0,0"));
        EXPECT_EQ(harness.factory->video().captureCanvasPlacement.has_value(), origin != QStringLiteral("0,0"));
    }

    settings.fullSourcePositions = {QStringLiteral("-0.03,0.04")};
    settings.fullSourceProperties = {QStringLiteral(R"({"scale":0.9})")};
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.clickStart();
    ASSERT_EQ(harness.factory->created(), 1);
    const auto placement = harness.factory->video().captureCanvasPlacement;
    ASSERT_TRUE(placement.has_value());
    EXPECT_DOUBLE_EQ(placement->x, -0.03);
    EXPECT_DOUBLE_EQ(placement->y, 0.04);
    EXPECT_DOUBLE_EQ(placement->width, 0.9);
    EXPECT_DOUBLE_EQ(placement->height, 0.9);
}

TEST(HydrocapGuiWindow, ScreenSourcesOpenAndCompositeDifferentTargetsDuringRecording)
{
    using namespace hydrocap;
    class ScreenFactory final : public port::IHydrocapSourceFactory {
    public:
        HydrocapResult<std::unique_ptr<port::IHydrocapVideoSource>> createVideoSource(
            const config::HydrocapVideoTrackConfig& track) override
        {
            auto format = track.format;
            format.width = 64;
            format.height = 36;
            format.pixelFormat = media::HydrocapPixelFormat::Bgra;
            auto source = std::make_unique<test::HydrocapFakeVideoSource>(format);
            inputs.push_back(track);
            sources.push_back(source.get());
            return std::unique_ptr<port::IHydrocapVideoSource>{std::move(source)};
        }

        HydrocapResult<std::unique_ptr<port::IHydrocapAudioSource>> createAudioSource(
            const config::HydrocapAudioTrackConfig&) override
        {
            return HydrocapStatus{HydrocapErrorCode::NotSupported, "video only"};
        }

        std::vector<config::HydrocapVideoTrackConfig> inputs;
        std::vector<test::HydrocapFakeVideoSource*> sources;
    };
    class FrameSink final : public port::IHydrocapVideoFrameSink {
    public:
        HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
        {
            output = frame;
            return {};
        }
        std::optional<media::HydrocapVideoFrame> output;
    };

    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    settings.advancedMode = true;
    settings.fullScreenEnabled = false;
    settings.fullSourceLayers = {
        QStringLiteral("screen"), QStringLiteral(R"({"mode":"monitor","monitor":"monitor:0","canvas":[0,0,1,1]})"),
        QStringLiteral("screen"), QStringLiteral(R"({"mode":"window","window":"123","canvas":[0.5,0,0.5,0.5]})"),
        QStringLiteral("screen"), QStringLiteral(R"({"mode":"region","x":-400,"y":20,"width":200,"height":100,"canvas":[0,0.5,0.5,0.5]})"),
        QStringLiteral("click"), QStringLiteral(R"({"screenSource":"window-source","buttonMask":2,"rightColor":"#123456","offsetX":18})"),
        QStringLiteral("cursor"), QStringLiteral(R"({"screenSource":"region-source","style":2,"scale":1.5,"offsetY":10})")
    };
    settings.fullSourceProperties = {QStringLiteral(R"({"id":"monitor-source"})"),
        QStringLiteral(R"({"id":"window-source"})"), QStringLiteral(R"({"id":"region-source"})")};
    gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    auto factory = std::make_unique<ScreenFactory>();
    auto* screens = factory.get();
    harness.runtime.sources = std::move(factory);
    harness.clickStart();

    ASSERT_EQ(harness.factory->created(), 1);
    EXPECT_EQ(harness.factory->video().deviceId, "monitor:0");
    EXPECT_TRUE(harness.factory->video().extraClickHighlights.empty());
    EXPECT_TRUE(harness.factory->video().cursorEffects.empty());
    ASSERT_EQ(screens->inputs.size(), 2u);
    EXPECT_EQ(screens->inputs[0].windowId, "123");
    ASSERT_EQ(screens->inputs[0].extraClickHighlights.size(), 1u);
    EXPECT_EQ(screens->inputs[0].extraClickHighlights.front().buttonMask, 2);
    EXPECT_EQ(screens->inputs[0].extraClickHighlights.front().rightColor, 0x123456u);
    EXPECT_EQ(screens->inputs[0].extraClickHighlights.front().offsetX, 18);
    EXPECT_TRUE(screens->inputs[1].regionEnabled);
    EXPECT_EQ(screens->inputs[1].regionX, -400);
    EXPECT_EQ(screens->inputs[1].regionWidth, 200);
    ASSERT_EQ(screens->inputs[1].cursorEffects.size(), 1u);
    EXPECT_DOUBLE_EQ(screens->inputs[1].cursorEffects.front().scale, 1.5);
    EXPECT_EQ(screens->inputs[1].cursorEffects.front().offsetY, 10);
    for (auto* source : screens->sources) {
        ASSERT_TRUE(source->emitFrame({}).ok());
    }

    const auto& overlay = harness.factory->videoOverlay();
    ASSERT_NE(overlay, nullptr);
    const auto format = screens->sources.front()->format();
    const int stride = format.width * 4;
    auto pixels = media::HydrocapFrameBuffer::allocate(stride * format.height);
    std::fill_n(pixels->data(), pixels->size(), 0xff);
    std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = {pixels->data(), stride};
    FrameSink sink;
    ASSERT_TRUE(overlay->process(media::HydrocapVideoFrame(format, {}, pixels, planes, 1), sink).ok());
    ASSERT_TRUE(sink.output.has_value());
    const auto& plane = sink.output->planes()[0];
    const auto blueAt = [&](int x, int y) { return plane.data[y * plane.stride + x * 4]; };
    EXPECT_EQ(blueAt(10, 8), 0xff);
    EXPECT_LT(blueAt(50, 8), 0xff);
    EXPECT_LT(blueAt(10, 28), 0xff);
    EXPECT_EQ(blueAt(50, 28), 0xff);
}

TEST(HydrocapGuiWindow, RecordingDisablesCapturePlacementUnderAnOpaqueImage)
{
    using namespace hydrocap::gui;
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    QImage opaque(320, 180, QImage::Format_RGB32);
    opaque.fill(Qt::red);
    const auto path = files.filePath(QStringLiteral("opaque.png"));
    ASSERT_TRUE(opaque.save(path));
    HydrocapRecordingSettings settings;
    settings.directory = files.path();
    settings.advancedMode = true;
    settings.fullSourceOrder = {QStringLiteral("layer:screen:0"), QStringLiteral("layer:image:0")};
    settings.fullSourceLayers = {QStringLiteral("screen"),
        QStringLiteral(R"({"mode":"monitor","monitor":"monitor:0","canvas":[0,0,1,1]})"),
        QStringLiteral("image"), path};
    settings.fullSourcePositions = {QStringLiteral("0.1,0.1"), QStringLiteral("0,0")};
    settings.fullSourceProperties = {QStringLiteral(R"({"scale":0.7})"), QStringLiteral(R"({"scale":5})")};
    HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.clickStart();
    ASSERT_EQ(harness.factory->created(), 1);
    const auto track = harness.factory->video();
    ASSERT_TRUE(track.captureCanvasPlacement);
    ASSERT_TRUE(track.captureCanvasVisible);
    EXPECT_FALSE(track.captureCanvasVisible(320, 180));
}

TEST(HydrocapGuiWindow, TextLayerEditorSavesContentAndAppearance)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    settings.fullSourceLayers = QStringList{QStringLiteral("text"), QStringLiteral("原文")};
    settings.fullSourcePositions = QStringList{QStringLiteral("0.3,0.4")};
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    auto* sources = harness.require<QListWidget>(QStringLiteral("sourcesList"));
    auto* edit = harness.require<QPushButton>(QStringLiteral("editSourceButton"));
    auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
    ASSERT_NE(sources, nullptr);
    ASSERT_NE(edit, nullptr);
    ASSERT_NE(preview, nullptr);
    harness.window->show();
    const auto renderFrame = [&](const QSize& size, const QColor& color) {
        QPixmap frame(size);
        frame.fill(color);
        preview->setPixmap(frame);
        (void)preview->grab();
        return preview->property("previewTextRasterCount").toULongLong();
    };
    const QSize initialSize(320, 180);
    const auto initialRasters = renderFrame(initialSize, Qt::black);
    ASSERT_GT(initialRasters, 0u);
    EXPECT_EQ(renderFrame(initialSize, Qt::blue), initialRasters);
    EXPECT_GT(renderFrame(QSize(480, 270), Qt::black), initialRasters);
    const auto beforeEdit = renderFrame(initialSize, Qt::black);
    sources->setCurrentRow(sources->count() - 1);
    EXPECT_EQ(renderFrame(initialSize, Qt::blue), beforeEdit);
    QTimer::singleShot(0, harness.window.get(), [] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        ASSERT_NE(dialog, nullptr);
        auto* text = dialog->findChild<QPlainTextEdit*>(QStringLiteral("sourceTextEdit"));
        auto* bold = dialog->findChild<QCheckBox*>(QStringLiteral("sourceTextBold"));
        auto* fontSize = dialog->findChild<QSpinBox*>(QStringLiteral("sourceTextFontSize"));
        EXPECT_NE(text, nullptr);
        EXPECT_NE(bold, nullptr);
        EXPECT_NE(fontSize, nullptr);
        if (text && bold) {
            EXPECT_EQ(text->toPlainText(), QStringLiteral("原文"));
            text->setPlainText(QStringLiteral("第一行\n第二行"));
            bold->setChecked(true);
        }
        if (fontSize) {
            fontSize->setValue(64);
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
    EXPECT_EQ(properties.value(QStringLiteral("appearance")).toObject()
                  .value(QStringLiteral("fontPixels")).toInt(), 64);
    const auto afterEdit = renderFrame(initialSize, Qt::black);
    EXPECT_GT(afterEdit, beforeEdit);
    EXPECT_EQ(renderFrame(initialSize, Qt::blue), afterEdit);
    preview->setProperty("_hydrocapForceLegacyPreview", true);
    EXPECT_EQ(renderFrame(initialSize, Qt::black), afterEdit);
}

TEST(HydrocapGuiWindow, SimpleSourcesCanInheritAndReturnToTheirOwnProfile)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    hydrocap::gui::HydrocapSettingsStore store(harness.settingsFilePath);
    auto* audio = harness.require<QComboBox>(QStringLiteral("audioModeCombo"));
    auto* settings = harness.require<QPushButton>(QStringLiteral("settingsButton"));
    auto* target = harness.require<QComboBox>(QStringLiteral("targetCombo"));
    const auto none = static_cast<int>(hydrocap::gui::HydrocapAudioMode::None);
    const auto mic = static_cast<int>(hydrocap::gui::HydrocapAudioMode::Microphone);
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
    EXPECT_EQ(store.load().fullSourceLayers.count(QStringLiteral("microphone")), 1);
    EXPECT_TRUE(target->isHidden());
    setInheritance(false);
    EXPECT_EQ(audio->currentData().toInt(), none);
    EXPECT_FALSE(target->isHidden());
    harness.setAdvancedMode(true);
    EXPECT_EQ(store.load().fullSourceLayers.count(QStringLiteral("microphone")), 1);
}

TEST(HydrocapGuiWindow, FloatingBarScreenshotButtonAsksTheWindowToShoot)
{
    // 录制中主窗口通常已经藏起来了，悬浮条上的截图是唯一的入口。这里不起主窗口，
    // 只验证按钮存在、点了会发信号——真正的抓帧路径由 takeScreenshot() 自己的用例覆盖。
    hydrocap::gui::HydrocapFloatingBar bar;
    auto* button = bar.findChild<QPushButton*>(QStringLiteral("floatingScreenshotButton"));
    ASSERT_NE(button, nullptr);
    EXPECT_FALSE(button->isHidden());
    EXPECT_EQ(button->toolTip(), QStringLiteral("截图"));

    int requests = 0;
    QObject::connect(&bar, &hydrocap::gui::HydrocapFloatingBar::screenshotRequested, &bar,
                     [&requests] { ++requests; });
    button->click();
    EXPECT_EQ(requests, 1);
}

TEST(HydrocapGuiWindow, FloatingBarAnnotationButtonTogglesWithoutFeedback)
{
    hydrocap::gui::HydrocapFloatingBar bar;
    auto* button = bar.findChild<QPushButton*>(QStringLiteral("floatingAnnotationButton"));
    ASSERT_NE(button, nullptr);
    EXPECT_TRUE(button->isCheckable());
    // 悬浮条上只放画笔图标，不再用“标”这个字。
    EXPECT_TRUE(button->text().isEmpty());
    EXPECT_FALSE(button->icon().isNull());

    int toggles = 0;
    QObject::connect(&bar, &hydrocap::gui::HydrocapFloatingBar::annotationToggled, &bar,
                     [&toggles](bool) { ++toggles; });
    button->click();
    EXPECT_TRUE(button->isChecked());
    EXPECT_EQ(toggles, 1);

    // 主窗口在录制结束时同步按钮状态，不能再发一次 toggled，否则会递归地又开一轮标注。
    bar.setAnnotationActive(false);
    EXPECT_FALSE(button->isChecked());
    EXPECT_EQ(toggles, 1);
}

TEST(HydrocapGuiWindow, CountdownHidesMainWindowBeforeTicking)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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
    auto* bar = findTopLevelWidget<hydrocap::gui::HydrocapFloatingBar>(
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

TEST(HydrocapGuiWindow, FloatingAnnotationButtonShowsTheAnnotationWindows)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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

    auto* bar = findTopLevelWidget<hydrocap::gui::HydrocapFloatingBar>(
        QStringLiteral("floatingBar"));
    ASSERT_NE(bar, nullptr);
    auto* annotation = bar->findChild<QPushButton*>(QStringLiteral("floatingAnnotationButton"));
    ASSERT_NE(annotation, nullptr);

    annotation->click();
    pumpEvents();
    auto* overlay = findTopLevelWidget<hydrocap::gui::HydrocapAnnotationOverlay>(
        QStringLiteral("annotationOverlay"));
    ASSERT_NE(overlay, nullptr);
    EXPECT_TRUE(overlay->isVisible()) << "点“标”应出现覆盖层";
    auto* toolbar = findTopLevelWidget<hydrocap::gui::HydrocapAnnotationToolbar>(
        QStringLiteral("annotationToolbar"));
    ASSERT_NE(toolbar, nullptr);
    EXPECT_TRUE(toolbar->isVisible()) << "工具条要和覆盖层一起出现";
    const bool nativeWindows = QApplication::platformName() == QStringLiteral("windows");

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

    if (nativeWindows) {
        EXPECT_EQ(rootWindowAt(bar, bar->frameGeometry().center()),
                  reinterpret_cast<HWND>(bar->winId()))
            << "录制工具应位于绘制工具和画布之上";
        EXPECT_EQ(rootWindowAt(toolbar, toolbar->frameGeometry().center()),
                  reinterpret_cast<HWND>(toolbar->winId()))
            << "绘制工具应位于画布之上";
        EXPECT_EQ(rootWindowAt(overlay, overlay->mapToGlobal(QPoint(40, overlay->height() - 40))),
                  reinterpret_cast<HWND>(overlay->winId()))
            << "画布应位于最下层但仍能接收绘制";
    }

    annotation->click();
    pumpEvents();
    EXPECT_FALSE(overlay->isVisible());
    EXPECT_FALSE(toolbar->isVisible());

    auto* stop = bar->findChild<QPushButton*>(QStringLiteral("floatingStopButton"));
    ASSERT_NE(stop, nullptr);
    stop->click();
    pumpEvents();
}

TEST(HydrocapGuiWindow, RecordingModeSelectionOnlyUpdatesState)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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

TEST(HydrocapGuiWindow, WindowModeWaitsForAnExplicitPick)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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

TEST(HydrocapGuiWindow, StartRefusesIncompleteRegionOrWindowMode)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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

TEST(HydrocapGuiWindow, CountdownLocksTheCaptureTarget)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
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

TEST(HydrocapGuiWindow, CountdownOverlayShowsTheTargetAndCancelHidesIt)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    const bool nativeWindows = QApplication::platformName() == QStringLiteral("windows");

    auto* countdown = harness.require<QComboBox>(QStringLiteral("countdownCombo"));
    ASSERT_NE(countdown, nullptr);
    const int five = countdown->findData(5);
    ASSERT_GE(five, 0);
    countdown->setCurrentIndex(five);

    harness.clickStart();
    pumpEvents();

    auto* overlay = findTopLevelWidget<hydrocap::gui::HydrocapCountdownOverlay>(
        QStringLiteral("countdownOverlay"));
    ASSERT_NE(overlay, nullptr);
    EXPECT_EQ(overlay->parentWidget(), nullptr)
        << "有父窗口的 tool window 会跟着主窗口一起最小化";
    if (nativeWindows) {
        EXPECT_EQ(GetWindow(reinterpret_cast<HWND>(overlay->winId()), GW_OWNER), nullptr)
            << "Win32 owner 也会跟着 owner 最小化；倒计时必须是独立窗口";
    }
    EXPECT_EQ(overlay->seconds(), 5);
    EXPECT_TRUE(overlay->isVisible()) << "倒计时一开始就应叠在目标区域上";

    // 最小化主窗口：倒计时也是独立的顶层窗口，必须仍然可见。
    harness.window->showMinimized();
    pumpEvents();
    EXPECT_TRUE(harness.window->isMinimized());
    if (nativeWindows) {
        EXPECT_TRUE(IsWindowVisible(reinterpret_cast<HWND>(overlay->winId())))
            << "主窗口最小化后倒计时被一起最小化了";
    } else {
        EXPECT_TRUE(overlay->isVisible());
    }

    // 倒计时阶段点"停止"是取消：浮层必须立刻收起，定时器也要停。
    harness.clickStart();
    pumpEvents();
    EXPECT_EQ(overlay->seconds(), 0);
    EXPECT_FALSE(overlay->isVisible());
    EXPECT_TRUE(harness.start->isEnabled()) << "取消后应能重新开始";
}

TEST(HydrocapGuiWindow, CountdownEndsWithZeroedToolbar)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* countdown = harness.require<QComboBox>(QStringLiteral("countdownCombo"));
    ASSERT_NE(countdown, nullptr);
    const int three = countdown->findData(3);
    ASSERT_GE(three, 0);
    countdown->setCurrentIndex(three);

    harness.clickStart();

    ASSERT_TRUE(spinUntil(
        [&] {
            auto* bar = findTopLevelWidget<hydrocap::gui::HydrocapFloatingBar>(
                QStringLiteral("floatingBar"));
            return bar != nullptr && bar->isVisible();
        },
        5000))
        << "倒计时结束后工具栏没有出现";

    auto* bar = findTopLevelWidget<hydrocap::gui::HydrocapFloatingBar>(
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

TEST(HydrocapGuiWindow, CountdownKeepsTheFirstSecondVisible)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());

    auto* countdown = harness.require<QComboBox>(QStringLiteral("countdownCombo"));
    ASSERT_NE(countdown, nullptr);
    const int three = countdown->findData(3);
    ASSERT_GE(three, 0);
    countdown->setCurrentIndex(three);

    // clickStart 返回时倒计时刚开始、浮层已显示；从这一刻量"3"还能停留多久。
    harness.clickStart();
    auto* overlay = findTopLevelWidget<hydrocap::gui::HydrocapCountdownOverlay>(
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

TEST(HydrocapGuiWindow, CountdownOverlayFollowsWindowMoveEvents)
{
    if (QApplication::platformName() != QStringLiteral("windows")) {
        GTEST_SKIP() << "依赖 WinEvent 钩子和 Win32 窗口句柄，只在 Windows 上验证";
    }
    TestDir dir;
    ASSERT_TRUE(dir.isValid());

    // 同进程的普通顶层窗口当目标：SetWinEventHook 按进程过滤，测试里移动它同样会
    // 产生 EVENT_OBJECT_LOCATIONCHANGE，能验证"事件驱动"而不是只验证编译通过。
    QWidget target;
    target.setWindowTitle(QStringLiteral("hydrocap-countdown-target"));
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

    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, settingsPath);
    ASSERT_TRUE(harness.ready());

    auto* combo = harness.require<QComboBox>(QStringLiteral("targetCombo"));
    ASSERT_NE(combo, nullptr);
    ASSERT_EQ(combo->currentData().toString(), QStringLiteral("window"))
        << "配置里的窗口目标没有被恢复";

    harness.clickStart();
    pumpEvents();

    auto* overlay = findTopLevelWidget<hydrocap::gui::HydrocapCountdownOverlay>(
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

TEST(HydrocapGuiWindow, RecordingRangeFrameAndFloatingBarFollowWindowMoveEvents)
{
    if (QApplication::platformName() != QStringLiteral("windows")) {
        GTEST_SKIP() << "依赖 WinEvent 钩子和 Win32 窗口句柄，只在 Windows 上验证";
    }
    TestDir dir;
    ASSERT_TRUE(dir.isValid());

    QWidget target;
    target.setWindowTitle(QStringLiteral("hydrocap-recording-target"));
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
        settings.setValue(QStringLiteral("countdownSeconds"), 0);
        settings.setValue(QStringLiteral("directory"), dir.filePath(QStringLiteral("recordings")));
        settings.sync();
    }

    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, settingsPath);
    ASSERT_TRUE(harness.ready());
    harness.window->show();
    pumpEvents();

    harness.clickStart();
    ASSERT_TRUE(spinUntil(
        [&] { return harness.stateText->text() == QStringLiteral("正在录制"); }, 3000));

    auto* frame = findTopLevelWidget<hydrocap::gui::HydrocapRegionFrameOverlay>(
        QStringLiteral("regionFrameOverlay"));
    auto* bar = findTopLevelWidget<hydrocap::gui::HydrocapFloatingBar>(
        QStringLiteral("floatingBar"));
    ASSERT_NE(frame, nullptr);
    ASSERT_NE(bar, nullptr);
    ASSERT_TRUE(frame->isVisible());
    ASSERT_TRUE(bar->isVisible());

    const auto targetRect = [&] {
        return QRect(target.mapToGlobal(QPoint(0, 0)), target.size());
    };
    const auto frameFollows = [&] {
        const QRect expected = targetRect();
        const QRect actual = frame->frameBounds();
        return std::abs(actual.x() - expected.x()) <= 2
            && std::abs(actual.y() - expected.y()) <= 2
            && std::abs(actual.width() - expected.width()) <= 2
            && std::abs(actual.height() - expected.height()) <= 2;
    };
    const auto barFollows = [&] {
        const QRect expected = targetRect();
        const QPoint center = bar->geometry().center();
        return std::abs(center.x() - expected.center().x()) <= 2
            && bar->y() >= expected.top() && bar->y() < expected.center().y();
    };

    ASSERT_TRUE(frameFollows()) << "录制开始时范围框应贴近窗口目标";
    ASSERT_TRUE(barFollows()) << "录制开始时录制工具栏应在目标窗口上方居中";

    // 录制期间移动目标窗口（倒计时已经结束、钩子仍应保持）。
    target.setGeometry(520, 280, 480, 300);
    ASSERT_TRUE(spinUntil([&] { return frameFollows() && barFollows(); }, 2000))
        << "录制期间移动窗口后范围框/工具栏没有跟随";

    // 双击标题栏最大化（或恢复）走的是另一条窗口流程，也必须跟随。
    target.showMaximized();
    ASSERT_TRUE(spinUntil([&] { return frameFollows() && barFollows(); }, 2000))
        << "最大化目标窗口后范围框/工具栏没有跟随";
    target.showNormal();
    ASSERT_TRUE(spinUntil([&] { return frameFollows() && barFollows(); }, 2000))
        << "恢复目标窗口后范围框/工具栏没有跟随";
    target.showFullScreen();
    ASSERT_TRUE(spinUntil([&] { return frameFollows() && barFollows(); }, 2000))
        << "全屏目标窗口后范围框/工具栏没有跟随";
    target.showNormal();
    ASSERT_TRUE(spinUntil([&] { return frameFollows() && barFollows(); }, 2000))
        << "退出全屏后范围框/工具栏没有跟随";
    {
        RECT client{};
        ASSERT_NE(GetClientRect(targetWindow, &client), FALSE);
        POINT origin{client.right / 2, 10};
        ASSERT_NE(ClientToScreen(targetWindow, &origin), FALSE);
        const LPARAM titleBarPoint = MAKELPARAM(origin.x, origin.y);
        (void)SendMessage(targetWindow, WM_NCLBUTTONDBLCLK, HTCAPTION, titleBarPoint);
        ASSERT_TRUE(spinUntil([&] { return IsZoomed(targetWindow) != FALSE; }, 2000))
            << "双击标题栏应当最大化目标窗口";
        ASSERT_TRUE(spinUntil([&] { return frameFollows() && barFollows(); }, 2000))
            << "双击标题栏最大化目标窗口后范围框/工具栏没有跟随";
    }

    // 用户手动拖动工具栏后，工具栏不再自动跟随，但范围框继续跟。
    const QPoint manualPosition = bar->pos() + QPoint(30, 15);
    bar->move(manualPosition);
    pumpEvents();
    ASSERT_TRUE(QMetaObject::invokeMethod(bar, "dragged", Qt::DirectConnection));
    target.setGeometry(760, 340, 480, 300);
    ASSERT_TRUE(spinUntil(frameFollows, 2000)) << "手动拖动工具栏后范围框仍应跟随窗口";
    // 给跟随刷新留出时间：若工具栏还处于自动跟随状态，这几百毫秒内会被搬回目标上方。
    QEventLoop settle;
    QTimer::singleShot(350, &settle, &QEventLoop::quit);
    settle.exec();
    EXPECT_EQ(bar->pos(), manualPosition);

    harness.clickStart();
    pumpEvents();
    ASSERT_TRUE(spinUntil(
        [&] { return harness.stateText->text() != QStringLiteral("正在录制"); }, 3000));
}

// 真实 exe 的全局样式表里有 QPushButton { min-height: 28px; }。Qt 在 polish 时会用
// 样式表的 min-height 覆盖 setFixedSize 设定的最小高度（最大高度仍是定尺寸）；
// 布局带对齐方式时按 sizeHint() 取尺寸，而 QPushButton::sizeHint 的高度只有图标加
// 内边距，于是录制按钮从 76x76 被压成 76x52 的长方形、其他图标按钮从 38x38 变成
// 38x36。测试进程平时没有这层样式表，所以必须显式设置才能覆盖真实 exe 的情况。
TEST(HydrocapGuiWindow, IconButtonsStaySquareWithApplicationStyleSheet)
{
    auto* app = qobject_cast<QApplication*>(QCoreApplication::instance());
    ASSERT_NE(app, nullptr);
    struct StyleSheetRestorer {
        QApplication* app;
        QString previous;
        ~StyleSheetRestorer() { app->setStyleSheet(previous); }
    };
    const StyleSheetRestorer restore{app, app->styleSheet()};
    app->setStyleSheet(QStringLiteral("QPushButton { min-height: 28px; }"));

    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    harness.window->resize(480, 360);
    harness.window->show();
    pumpEvents();

    auto* screenshot = harness.require<QPushButton>(QStringLiteral("screenshotButton"));
    ASSERT_NE(screenshot, nullptr);
    ASSERT_NE(harness.start, nullptr);
    EXPECT_LT(harness.start->minimumHeight(), 76) << "先确认全局样式表确实改写了最小高度";
    EXPECT_EQ(harness.start->size(), QSize(76, 76)) << "录制按钮被样式表压成了长方形";
    EXPECT_EQ(screenshot->size(), QSize(38, 38));
    for (const auto& name : {QStringLiteral("recordingListButton"), QStringLiteral("editorButton"),
                             QStringLiteral("openFolderButton")}) {
        auto* button = harness.require<QPushButton>(name);
        ASSERT_NE(button, nullptr);
        EXPECT_EQ(button->size(), QSize(38, 38)) << name.toStdString();
        EXPECT_TRUE(button->property("hydrocapFlat").toBool()) << name.toStdString();
        EXPECT_TRUE(button->styleSheet().isEmpty()) << name.toStdString();
    }
    // 扁平外观只在应用级样式表里定义一次；按钮自身不应带内联样式表。
    EXPECT_TRUE(harness.start->property("hydrocapFlat").toBool());
    EXPECT_TRUE(harness.start->styleSheet().isEmpty());
    EXPECT_TRUE(screenshot->property("hydrocapFlat").toBool());
    EXPECT_TRUE(screenshot->styleSheet().isEmpty());
    for (const auto& name : {QStringLiteral("addSourceButton"), QStringLiteral("editSourceButton"),
                             QStringLiteral("removeSourceButton"), QStringLiteral("browseButton")}) {
        auto* button = harness.require<QPushButton>(name);
        ASSERT_NE(button, nullptr);
        EXPECT_TRUE(button->property("hydrocapFlat").toBool()) << name.toStdString();
        EXPECT_TRUE(button->styleSheet().isEmpty()) << name.toStdString();
    }

    harness.setAdvancedMode(true);
    harness.window->resize(1080, 640);
    pumpEvents();
    EXPECT_EQ(harness.start->size(), QSize(76, 76)) << "高级模式下录制按钮也必须是正方形";
}

TEST(HydrocapGuiWindow, ScreenSourceCanBeRemovedAndRestored)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    harness.window->show();
    pumpEvents();

    auto* list = harness.require<QListWidget>(QStringLiteral("sourcesList"));
    auto* remove = harness.require<QPushButton>(QStringLiteral("removeSourceButton"));
    auto* add = harness.require<QPushButton>(QStringLiteral("addSourceButton"));
    ASSERT_NE(list, nullptr);
    ASSERT_NE(remove, nullptr);
    ASSERT_NE(add, nullptr);
    ASSERT_NE(add->menu(), nullptr);
    ASSERT_GT(list->count(), 0);
    ASSERT_EQ(list->item(0)->text(), QStringLiteral("屏幕采集"));

    list->setCurrentRow(0);
    pumpEvents();
    ASSERT_TRUE(remove->isEnabled());
    remove->click();
    pumpEvents();
    EXPECT_TRUE(list->findItems(QStringLiteral("屏幕采集"), Qt::MatchExactly).isEmpty());
    {
        hydrocap::gui::HydrocapSettingsStore store(harness.settingsFilePath);
        EXPECT_FALSE(store.load().fullScreenEnabled);
    }

    for (auto* action : add->menu()->actions()) {
        if (action->text() == QStringLiteral("屏幕采集")) {
            action->trigger();
            break;
        }
    }
    pumpEvents();
    ASSERT_GT(list->count(), 0);
    EXPECT_EQ(list->findItems(QStringLiteral("屏幕采集"), Qt::MatchExactly).size(), 1)
        << "重新启用后屏幕采集应回到列表中（位置由来源顺序决定，不再被固定在最前）";
    {
        hydrocap::gui::HydrocapSettingsStore store(harness.settingsFilePath);
        EXPECT_EQ(store.load().fullSourceLayers.count(QStringLiteral("screen")), 1);
    }
}

TEST(HydrocapGuiWindow, DragReorderingSourcesChangesLayerOrderAndPersists)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    const QString redPath = files.filePath(QStringLiteral("red.png"));
    const QString bluePath = files.filePath(QStringLiteral("blue.png"));
    QImage red(320, 180, QImage::Format_ARGB32);
    red.fill(Qt::red);
    QImage blue(320, 180, QImage::Format_ARGB32);
    blue.fill(Qt::blue);
    ASSERT_TRUE(red.save(redPath));
    ASSERT_TRUE(blue.save(bluePath));
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    settings.previewSnapping = false;
    settings.fullSourceLayers = QStringList{QStringLiteral("image"), redPath,
                                            QStringLiteral("image"), bluePath};
    settings.fullSourcePositions = QStringList{QStringLiteral("0,0"), QStringLiteral("0,0")};
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));

    const auto rowForLayer = [](QListWidget* list, qsizetype layer) {
        for (int row = 0; row < list->count(); ++row) {
            auto* item = list->item(row);
            // SourceKind::Image 在枚举中排第 8 个（从 0 起为 7）。
            if (item->data(Qt::UserRole).toInt() == 7
                && item->data(Qt::UserRole + 1).toLongLong() == layer) {
                return row;
            }
        }
        return -1;
    };
    const auto canvasOf = [](QLabel* preview) {
        QRect canvas(QPoint(), preview->pixmap().size());
        canvas.moveCenter(preview->contentsRect().center());
        return canvas;
    };

    {
        WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
        ASSERT_TRUE(harness.ready());
        harness.setAdvancedMode(true);
        harness.window->show();
        pumpEvents();
        auto* list = harness.require<QListWidget>(QStringLiteral("sourcesList"));
        auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
        ASSERT_NE(list, nullptr);
        ASSERT_NE(preview, nullptr);
        preview->setFixedSize(320, 180);
        QPixmap frame(320, 180);
        frame.fill(Qt::black);
        preview->setPixmap(frame);
        pumpEvents();

        const int bottomRow = rowForLayer(list, 0);
        const int topRow = rowForLayer(list, 1);
        ASSERT_GE(bottomRow, 0);
        ASSERT_GE(topRow, 0);
        ASSERT_LT(bottomRow, topRow);
        EXPECT_EQ(preview->grab().toImage().pixelColor(
                      canvasOf(preview).topLeft() + QPoint(40, 20)).name(),
                  QStringLiteral("#0000ff"))
            << "列表靠后的来源应叠在靠前的来源上面";

        QMimeData mime;
        mime.setData(QStringLiteral("application/x-hydrocap-source-row"),
                     QByteArray::number(bottomRow));
        const QPoint dropPoint =
            list->visualItemRect(list->item(list->count() - 1)).bottomLeft() + QPoint(20, 0);
        QDragEnterEvent enter(dropPoint, Qt::MoveAction, &mime, Qt::LeftButton,
                              Qt::NoModifier);
        QDragMoveEvent move(dropPoint, Qt::MoveAction, &mime, Qt::LeftButton,
                            Qt::NoModifier);
        QDropEvent drop(QPointF(dropPoint), Qt::MoveAction, &mime, Qt::LeftButton,
                        Qt::NoModifier);
        QCoreApplication::sendEvent(list->viewport(), &enter);
        ASSERT_TRUE(enter.isAccepted());
        QCoreApplication::sendEvent(list->viewport(), &move);
        ASSERT_TRUE(move.isAccepted());
        QCoreApplication::sendEvent(list->viewport(), &drop);
        pumpEvents();

        EXPECT_GT(rowForLayer(list, 0), rowForLayer(list, 1)) << "拖到底部后应排到后面";
        EXPECT_EQ(preview->grab().toImage().pixelColor(
                      canvasOf(preview).topLeft() + QPoint(40, 20)).name(),
                  QStringLiteral("#ff0000"))
            << "重排后红色图层应叠在蓝色图层上面";

        const QStringList tokens = store.load().fullSourceOrder;
        const qsizetype first = tokens.indexOf(QStringLiteral("layer:image:0"));
        const qsizetype second = tokens.indexOf(QStringLiteral("layer:image:1"));
        ASSERT_GE(first, 0);
        ASSERT_GE(second, 0);
        EXPECT_LT(second, first) << "图层顺序应写入 fullSourceOrder: "
                                 << tokens.join(QStringLiteral(",")).toStdString();
    }

    WindowHarness reopened(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(reopened.ready());
    auto* restored = reopened.require<QListWidget>(QStringLiteral("sourcesList"));
    ASSERT_NE(restored, nullptr);
    EXPECT_GT(rowForLayer(restored, 0), rowForLayer(restored, 1))
        << "重开窗口后列表顺序应保持";
}

TEST(HydrocapGuiWindow, ScreenSourceCanBeDraggedLikeAnyOtherSource)
{
    QTemporaryDir files;
    ASSERT_TRUE(files.isValid());
    const QString redPath = files.filePath(QStringLiteral("red.png"));
    QImage red(320, 180, QImage::Format_ARGB32);
    red.fill(Qt::red);
    ASSERT_TRUE(red.save(redPath));
    hydrocap::gui::HydrocapRecordingSettings settings;
    settings.directory = files.path();
    settings.previewSnapping = false;
    settings.fullSourceLayers = QStringList{QStringLiteral("image"), redPath};
    settings.fullSourcePositions = QStringList{QStringLiteral("0,0")};
    hydrocap::gui::HydrocapSettingsStore store(files.filePath(QStringLiteral("settings.ini")));
    ASSERT_TRUE(store.save(settings));

    const auto screenRow = [](QListWidget* list) {
        for (int row = 0; row < list->count(); ++row) {
            auto* item = list->item(row);
            // SourceKind::Screen 为枚举第 0 项。
            if (item->data(Qt::UserRole).toInt() == 0) {
                return row;
            }
        }
        return -1;
    };
    const auto imageRow = [](QListWidget* list) {
        for (int row = 0; row < list->count(); ++row) {
            auto* item = list->item(row);
            // SourceKind::Image 为枚举第 7 项（从 0 起）。
            if (item->data(Qt::UserRole).toInt() == 7
                && item->data(Qt::UserRole + 1).toLongLong() == 0) {
                return row;
            }
        }
        return -1;
    };
    const auto canvasOf = [](QLabel* preview) {
        QRect canvas(QPoint(), preview->pixmap().size());
        canvas.moveCenter(preview->contentsRect().center());
        return canvas;
    };
    const auto dragRow = [](QListWidget* list, int from, const QPoint& dropPoint) {
        QMimeData mime;
        mime.setData(QStringLiteral("application/x-hydrocap-source-row"), QByteArray::number(from));
        QDragEnterEvent enter(dropPoint, Qt::MoveAction, &mime, Qt::LeftButton,
                              Qt::NoModifier);
        QDragMoveEvent move(dropPoint, Qt::MoveAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QDropEvent drop(QPointF(dropPoint), Qt::MoveAction, &mime, Qt::LeftButton,
                        Qt::NoModifier);
        QCoreApplication::sendEvent(list->viewport(), &enter);
        ASSERT_TRUE(enter.isAccepted());
        QCoreApplication::sendEvent(list->viewport(), &move);
        ASSERT_TRUE(move.isAccepted());
        QCoreApplication::sendEvent(list->viewport(), &drop);
    };

    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed, store.path());
    ASSERT_TRUE(harness.ready());
    harness.setAdvancedMode(true);
    harness.window->show();
    pumpEvents();
    auto* list = harness.require<QListWidget>(QStringLiteral("sourcesList"));
    auto* preview = harness.require<QLabel>(QStringLiteral("previewLabel"));
    ASSERT_NE(list, nullptr);
    ASSERT_NE(preview, nullptr);
    preview->setFixedSize(320, 180);
    QPixmap screen(320, 180);
    screen.fill(Qt::blue);
    preview->setPixmap(screen);
    pumpEvents();

    int screenAt = screenRow(list);
    const int imageAt = imageRow(list);
    ASSERT_GE(screenAt, 0);
    ASSERT_GE(imageAt, 0);
    ASSERT_LT(screenAt, imageAt) << "未拖动前屏幕采集作为普通来源垫在底层";
    EXPECT_EQ(preview->grab().toImage().pixelColor(
                  canvasOf(preview).topLeft() + QPoint(40, 20)).name(),
              QStringLiteral("#ff0000"));

    // 把屏幕采集拖到列表末尾：它应叠到图片层上面（盖住图片）。
    dragRow(list, screenAt,
            list->visualItemRect(list->item(list->count() - 1)).bottomLeft() + QPoint(20, 0));
    pumpEvents();
    screenAt = screenRow(list);
    ASSERT_EQ(screenAt, list->count() - 1) << "屏幕采集应可以被拖到任意位置";
    EXPECT_EQ(preview->grab().toImage().pixelColor(
                  canvasOf(preview).topLeft() + QPoint(40, 20)).name(),
              QStringLiteral("#0000ff"))
        << "拖到列表末尾后屏幕基项应盖住图片层";

    // 再拖回最前：屏幕回到最底层，图片重新露出来。
    dragRow(list, screenAt, list->visualItemRect(list->item(0)).topLeft() + QPoint(20, 0));
    pumpEvents();
    EXPECT_EQ(screenRow(list), 0) << "屏幕采集应可以被拖回最前";
    EXPECT_EQ(preview->grab().toImage().pixelColor(
                  canvasOf(preview).topLeft() + QPoint(40, 20)).name(),
              QStringLiteral("#ff0000"));
}

// ── 隐藏的主窗口（录制时最小化到托盘）点退出必须真的结束事件循环 ────
//
// QWidget::close() 对隐藏窗口只发 QCloseEvent，不触发 lastWindowClosed；
// 旧实现把菜单/托盘的"退出"直接连到 close()，进程就留在托盘里退不掉。
// 这条用例必须放在文件末尾：quit() 会让本线程的后续事件循环立即返回，
// 按 ctest 逐用例进程运行时不受影响，直接跑整个 exe 时也不影响前面的用例。
TEST(HydrocapGuiWindow, ClosingMainWindowWithoutCloseToTrayQuitsTheApplication)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    harness.window->show();
    pumpEvents();

    bool timedOut = false;
    QTimer::singleShot(0, harness.window.get(), [&] { harness.window->close(); });
    QTimer::singleShot(2000, qApp, [&] {
        timedOut = true;
        QCoreApplication::exit(2);
    });
    const int exitCode = QCoreApplication::exec();
    EXPECT_FALSE(timedOut) << "关闭到托盘被禁用时，关掉主窗口应当结束事件循环";
    EXPECT_EQ(exitCode, 0);
}

TEST(HydrocapGuiWindow, QuitActionEndsHiddenWindowSession)
{
    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    harness.window->show();
    pumpEvents();
    harness.window->hide();
    pumpEvents();
    ASSERT_TRUE(harness.window->isHidden());

    QAction* quitAction = nullptr;
    for (QAction* action : harness.window->findChildren<QAction*>()) {
        if (action->text() == QStringLiteral("退出")) {
            quitAction = action;
            break;
        }
    }
    ASSERT_NE(quitAction, nullptr) << "文件菜单/托盘里找不到退出动作";

    bool timedOut = false;
    QTimer::singleShot(0, quitAction, &QAction::trigger);
    QTimer::singleShot(2000, qApp, [&] {
        timedOut = true;
        QCoreApplication::exit(2);
    });
    // 必须走 QCoreApplication::exec()：QCoreApplication::quit() 只有在它自己的
    // 主事件循环里（in_exec）才生效；测试若用局部 QEventLoop，quit() 会直接返回，
    // 无法验证真实应用里的退出路径。
    const int exitCode = QCoreApplication::exec();
    EXPECT_FALSE(timedOut) << "隐藏的主窗口点退出后事件循环没有结束，进程会留在托盘";
    EXPECT_EQ(exitCode, 0);
    EXPECT_TRUE(harness.window->isHidden());
}

// ── 托盘菜单的"退出"也要真正结束隐藏的主窗口会话 ──────────────────
//
// 与上一条同理，必须放在文件末尾。
TEST(HydrocapGuiWindow, TrayQuitActionEndsHiddenWindowSession)
{
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        GTEST_SKIP() << "本机没有系统托盘，这条用例没有触发路径";
    }

    WindowHarness harness(HydrocapFakeGuiSession::Mode::Succeed);
    ASSERT_TRUE(harness.ready());
    harness.window->show();
    pumpEvents();
    harness.window->hide();
    pumpEvents();
    ASSERT_TRUE(harness.window->isHidden());

    auto* tray = harness.window->findChild<QSystemTrayIcon*>();
    ASSERT_NE(tray, nullptr) << "托盘没建出来";
    ASSERT_NE(tray->contextMenu(), nullptr);

    QAction* quitAction = nullptr;
    for (QAction* action : tray->contextMenu()->actions()) {
        if (action->text() == QStringLiteral("退出")) {
            quitAction = action;
            break;
        }
    }
    ASSERT_NE(quitAction, nullptr) << "托盘菜单里没有'退出'";

    bool timedOut = false;
    QTimer::singleShot(0, quitAction, &QAction::trigger);
    QTimer::singleShot(2000, qApp, [&] {
        timedOut = true;
        QCoreApplication::exit(2);
    });
    const int exitCode = QCoreApplication::exec();
    EXPECT_FALSE(timedOut) << "从托盘点退出后事件循环没有结束，进程会留在托盘";
    EXPECT_EQ(exitCode, 0);
    EXPECT_TRUE(harness.window->isHidden());
}

} // namespace
