/**
 * @file testguiplayerpage.cpp
 * @brief 播放器页的接线：倍速档位、音量曲线、静音、全屏收起控件条、Esc 关窗后放掉媒体，
 *        以及剪辑面板递下去的刀口、分段/合并的输出路径、取消时的半成品清理与扩展名映射。
 *
 * 这一页大部分能力在 Qt Multimedia 手里（解码、拖动定位），那部分只有真开文件才能看。
 * 这里钉的是**我们自己的那层接线**：下拉里挂了哪几个倍速、音量滑块到 `QAudioOutput`
 * 的换算、静音按钮与音量是不是同一份状态、全屏时哪些控件该收起来、关窗时有没有把
 * 媒体放掉。写错的话症状是"点了静音没反应""倍速选了 2× 还是 1× 在放""全屏之后画面
 * 中间还压着一条控件""窗口关掉了声音还在放"，界面上不容易一眼看出来。
 *
 * 全屏那两条 `show()` / `showMaximized()` 了窗口——`isFullScreen()`、`isMaximized()`
 * 是窗口管理器给的属性，不显示就没有意义。Esc 关窗那条也要 `show()`（`isVisible()`
 * 不显示就恒为 false，断言等于没写），但**一个 `processEvents()` 都不调**：挂上媒体源
 * 之后 Qt Multimedia 会去加载，失败时 `errorOccurred` 是排队投递的，要转一次事件循环
 * 才会送到那个弹模态框的槽里；`sendEvent()` 是直接调用，不经过事件循环。
 *
 * 剪辑那几条走的是假后端：真转码器要读盘、编解码，测试里既慢又要依赖 ffmpeg。假工厂
 * 只把"界面递下去的那份请求"记下来，于是刀口、流拷贝开关、输出文件名这些**界面自己
 * 算出来的东西**都能钉住——写错的话症状是"切出来的片段头尾不对""剪辑莫名其妙重编码
 * 了一遍，慢得离谱""同名文件被覆盖了"。导出跑在工作线程上，所以这几条必须转事件循环
 * 等它，不能睡死等。
 */

#include "gui/hydrocapffmpeg.h"
#include "hydrocaptestffmpeg.h"
#include "gui/hydrocapplayerpage.h"
#include "gui/hydrocapeditorwindow.h"
#include "gui/hydrocapeditoranimation.h"
#include "gui/hydrocapeditorcamera.h"
#include "media/hydrocapmediaengine.h"
#include "mux/hydrocaplibavmuxerfactory.h"

#include "guieventpump.h"
#include "hydrocap/port/ihydrocapfactories.h"

#include <QAbstractButton>
#include <QApplication>
#include <QAudioOutput>
#include <QColor>
#include <QCheckBox>
#include <QComboBox>
#include <QDockWidget>
#include <cstring>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QListWidget>
#include <QMainWindow>
#include <QMediaPlayer>
#include <QPair>
#include <QPalette>
#include <QPointer>
#include <QFileDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QDropEvent>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDragLeaveEvent>
#include <QMimeData>
#include <QScrollArea>
#include <QScrollBar>
#include <QWheelEvent>
#include <QMenu>
#include <QContextMenuEvent>
#include <QMouseEvent>
#include <QTimer>
#include <QVideoFrame>
#include <QVideoSink>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QTemporaryDir>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QWidget>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hydrocap::gui {

/**
 * @brief 测试接缝：直接驱动页面的私有方法。
 *
 * `hydrocapplayerpage.h` 里已经 `friend struct HydrocapPlayerPageTestAccess;`，但一直没有
 * 定义，等于白留。这里补上定义，只暴露确实需要绕过界面的那一个入口：`applyTrimRange()`
 * 是"媒体时长到达"的回调，测试里的假文件解析不出时长，只能自己把时长喂进去。
 */
struct HydrocapPlayerPageTestAccess {
    static void applyTrimRange(HydrocapPlayerPage& page, qint64 duration)
    {
        page.applyTrimRange(duration);
    }

    /**
     * @brief 工作线程是否已经跑完、但主线程还没轮到 `onEditPoll()`。
     *
     * 100 ms 轮询定时器只在转事件循环时才会触发，于是"线程完了、还没轮询"这个瞬间在
     * 测试里是可以精确构造出来的（见 `SwitchAfterTheExportFinishedKeepsItsResult`）。
     * 这个状态没有对应的公开查询接口，只能从接缝里读。
     */
    static bool editFinished(HydrocapPlayerPage& page) { return page.m_editFinished.load(); }

    /** @brief 独立剪辑窗口不再挂在播放器的 QObject 树里，测试从这里取。 */
    static hydrocap::gui::HydrocapEditorWindow* editorWindow(HydrocapPlayerPage& page)
    {
        return page.m_editorWindow;
    }
};

} // namespace hydrocap::gui

namespace {

using hydrocap::gui::HydrocapPlayerPage;

TEST(HydrocapGuiPlayer, SpeedComboOffersTheFourRates)
{
    HydrocapPlayerPage page;
    auto* speed = page.findChild<QComboBox*>(QStringLiteral("playerSpeedCombo"));
    ASSERT_NE(speed, nullptr);

    ASSERT_EQ(speed->count(), 4) << "需求 FR-B5-1 只要求 0.5 / 1 / 1.5 / 2 这四档";
    EXPECT_DOUBLE_EQ(speed->itemData(0).toDouble(), 0.5);
    EXPECT_DOUBLE_EQ(speed->itemData(1).toDouble(), 1.0);
    EXPECT_DOUBLE_EQ(speed->itemData(2).toDouble(), 1.5);
    EXPECT_DOUBLE_EQ(speed->itemData(3).toDouble(), 2.0);
    EXPECT_DOUBLE_EQ(speed->currentData().toDouble(), 1.0) << "默认应当是原速";
}

TEST(HydrocapGuiPlayer, VolumeSliderDrivesTheAudioOutput)
{
    HydrocapPlayerPage page;
    auto* volume = page.findChild<QSlider*>(QStringLiteral("playerVolumeSlider"));
    auto* audio = page.findChild<QAudioOutput*>();
    ASSERT_NE(volume, nullptr);
    ASSERT_NE(audio, nullptr) << "音频出口必须是本页的子对象，否则音量没接到播放器上";

    EXPECT_EQ(volume->minimum(), 0);
    EXPECT_EQ(volume->maximum(), 100);
    EXPECT_EQ(volume->value(), 100) << "打开就是满音量，与 QAudioOutput 的默认值一致";
    EXPECT_DOUBLE_EQ(audio->volume(), 1.0);

    // 只钉两端：中间那些点走的是感知曲线，见 VolumeSliderFollowsAPerceptualCurve。
    // 容差取 1e-6：`QAudioOutput::volume()` 内部按 float 存（0.4f = 0.4000000059604644…），
    // 按 double 精度比会红，而这跟我们的换算没关系。
    volume->setValue(0);
    EXPECT_NEAR(audio->volume(), 0.0, 1e-6);
    volume->setValue(100);
    EXPECT_NEAR(audio->volume(), 1.0, 1e-6);
}

TEST(HydrocapGuiPlayer, VolumeSliderFollowsAPerceptualCurve)
{
    HydrocapPlayerPage page;
    auto* volume = page.findChild<QSlider*>(QStringLiteral("playerVolumeSlider"));
    auto* audio = page.findChild<QAudioOutput*>();
    ASSERT_NE(volume, nullptr);
    ASSERT_NE(audio, nullptr);

    // 滑块是"听着多大"的刻度，QAudioOutput 吃的是线性振幅。直接 percent/100 的话
    // 50% 就是 −6 dB，听感接近满音量，整条滑块上半段等于白给。
    volume->setValue(50);
    const double half = audio->volume();
    EXPECT_GT(half, 0.0);
    EXPECT_LT(half, 0.5) << "50% 落在半振幅上说明没做感知换算";

    volume->setValue(25);
    const double quarter = audio->volume();
    EXPECT_GT(quarter, 0.0);
    EXPECT_LT(quarter, half) << "滑块往上推，振幅必须单调增";

    volume->setValue(75);
    EXPECT_GT(audio->volume(), half) << "滑块往上推，振幅必须单调增";
}

TEST(HydrocapGuiPlayer, NoControlStealsTheSpaceKey)
{
    HydrocapPlayerPage page;
    auto* speed = page.findChild<QComboBox*>(QStringLiteral("playerSpeedCombo"));
    ASSERT_NE(speed, nullptr);

    // QComboBox 把空格当"展开列表"：Windows 的 ButtonPressKeys 含 Space，命中就
    // showPopup() 并 return，空格到不了页面。NoFocus 之后鼠标也点不出焦点
    // （`setFocus()` 是程序强制的，不受焦点策略约束，所以这里查策略而不是 hasFocus）。
    EXPECT_EQ(speed->focusPolicy(), Qt::NoFocus) << "改完倍速再按空格，弹出来的会是下拉列表";

    for (const char* name : {"playerPlayButton", "playerMuteButton", "playerFullscreenButton"}) {
        auto* button = page.findChild<QPushButton*>(QString::fromLatin1(name));
        ASSERT_NE(button, nullptr) << name;
        EXPECT_EQ(button->focusPolicy(), Qt::NoFocus)
            << name << " 拿到焦点的话，空格会去点它而不是播放/暂停";
        EXPECT_TRUE(button->text().isEmpty()) << name << " 应该是纯图标按钮";
        EXPECT_FALSE(button->icon().isNull()) << name << " 图标不能是空的";
    }

    // 进度条与音量条要保住焦点：方向键有意义，而空格对滑块是 ignore()，会冒泡到本页。
    for (const char* name : {"playerPositionSlider", "playerVolumeSlider"}) {
        auto* slider = page.findChild<QSlider*>(QString::fromLatin1(name));
        ASSERT_NE(slider, nullptr) << name;
        EXPECT_NE(slider->focusPolicy(), Qt::NoFocus) << name << " 还要能用方向键";
    }
}

TEST(HydrocapGuiPlayer, MuteButtonAndSliderAreOneState)
{
    HydrocapPlayerPage page;
    auto* volume = page.findChild<QSlider*>(QStringLiteral("playerVolumeSlider"));
    auto* mute = page.findChild<QPushButton*>(QStringLiteral("playerMuteButton"));
    auto* audio = page.findChild<QAudioOutput*>();
    ASSERT_NE(volume, nullptr);
    ASSERT_NE(mute, nullptr);
    ASSERT_NE(audio, nullptr);

    volume->setValue(60);
    EXPECT_EQ(mute->toolTip(), QStringLiteral("静音"));

    mute->click();
    EXPECT_EQ(volume->value(), 0) << "静音就是把音量拖到 0，没有第二个开关";
    EXPECT_NEAR(audio->volume(), 0.0, 1e-6);
    EXPECT_EQ(mute->toolTip(), QStringLiteral("取消静音"));

    mute->click();
    EXPECT_EQ(volume->value(), 60) << "取消静音要回到静音前的音量，不是固定 100";
    EXPECT_GT(audio->volume(), 0.0) << "取消静音之后声音要真的回来";
    EXPECT_EQ(mute->toolTip(), QStringLiteral("静音"));

    // 反过来：手动拖到 0 也得算静音，否则按钮画着喇叭而声音已经没了。
    volume->setValue(0);
    EXPECT_EQ(mute->toolTip(), QStringLiteral("取消静音"));
    mute->click();
    EXPECT_EQ(volume->value(), 60) << "拖到 0 之后再点取消静音，回到上一次的非零音量";
}

TEST(HydrocapGuiPlayer, RecordingsListIsInsideThePlayerAndStaysOpen)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    for (const char* name : {"demo.mp4", "second.mkv"}) {
        QFile file(dir.filePath(QString::fromLatin1(name)));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        file.write("not a real video");
        file.close();
    }

    HydrocapPlayerPage page;
    page.setRecordingsDirectory(dir.path());

    auto* list = page.findChild<QListWidget*>(QStringLiteral("playerPlaylist"));
    ASSERT_NE(list, nullptr) << "录制历史应该在播放器里，而不是另开一个会关掉的弹窗";
    auto* title = page.findChild<QLabel*>(QStringLiteral("playerPlaylistTitle"));
    ASSERT_NE(title, nullptr);
    EXPECT_EQ(title->text(), QStringLiteral("录制历史"));
    ASSERT_EQ(list->count(), 2) << "应扫描到目录里的两个文件";
    bool foundDemo = false;
    for (int row = 0; row < list->count(); ++row) {
        foundDemo = foundDemo || list->item(row)->text().contains(QStringLiteral("demo.mp4"));
    }
    EXPECT_TRUE(foundDemo);

    // 只打开列表、不播放：播放器和列表都保持打开，选中项不会把窗口关掉。
    page.showRecordingList();
    EXPECT_TRUE(page.isVisible());
    EXPECT_TRUE(list->isVisible());
    list->setCurrentRow(0);
    EXPECT_TRUE(page.isVisible());
    EXPECT_TRUE(list->isVisible());
    page.close();
}

TEST(HydrocapGuiPlayer, FullscreenHidesTheChromeAndComesBack)
{
    HydrocapPlayerPage page;
    auto* fullscreen = page.findChild<QPushButton*>(QStringLiteral("playerFullscreenButton"));
    auto* path = page.findChild<QLabel*>(QStringLiteral("playerPathLabel"));
    auto* play = page.findChild<QPushButton*>(QStringLiteral("playerPlayButton"));
    auto* volume = page.findChild<QSlider*>(QStringLiteral("playerVolumeSlider"));
    auto* playlistPanel = page.findChild<QWidget*>(QStringLiteral("playerPlaylistPanel"));
    auto* videoArea = page.findChild<QWidget*>(QStringLiteral("playerVideoArea"));
    ASSERT_NE(fullscreen, nullptr);
    ASSERT_NE(path, nullptr);
    ASSERT_NE(play, nullptr);
    ASSERT_NE(volume, nullptr);
    ASSERT_NE(playlistPanel, nullptr);
    ASSERT_NE(videoArea, nullptr);

    page.show();
    QCoreApplication::processEvents();
    ASSERT_TRUE(page.isVisible());
    ASSERT_FALSE(page.isFullScreen());
    EXPECT_TRUE(play->isVisible()) << "全屏前控件条要在";
    EXPECT_TRUE(volume->isVisible());
    EXPECT_TRUE(playlistPanel->isVisible()) << "全屏前左侧录制历史要在";

    const QMargins normalMargins = page.layout()->contentsMargins();
    fullscreen->click();
    QCoreApplication::processEvents();
    EXPECT_TRUE(page.isFullScreen());
    EXPECT_FALSE(play->isVisible()) << "全屏时控件条要整条收起，否则压住画面";
    EXPECT_FALSE(volume->isVisible());
    EXPECT_FALSE(path->isVisible()) << "路径行在全屏时也没有意义";
    EXPECT_FALSE(playlistPanel->isVisible()) << "全屏时左侧历史列表也要收起";
    EXPECT_EQ(page.layout()->contentsMargins(), QMargins()) << "全屏时页面不能留白边";
    EXPECT_TRUE(videoArea->isVisible()) << "画面容器要铺满";

    // 按钮本身也被收起来了，`click()` 不要求可见，正好可以在这里模拟 Esc 之外的第二条出路。
    fullscreen->click();
    QCoreApplication::processEvents();
    EXPECT_FALSE(page.isFullScreen());
    EXPECT_TRUE(play->isVisible()) << "退出全屏要把控件条放回来";
    EXPECT_TRUE(volume->isVisible());
    EXPECT_TRUE(path->isVisible());
    EXPECT_TRUE(playlistPanel->isVisible());
    EXPECT_EQ(page.layout()->contentsMargins(), normalMargins) << "退出全屏要恢复原来的边距";

    page.close();
}

TEST(HydrocapGuiPlayer, LeavingFullscreenKeepsTheMaximizedState)
{
    HydrocapPlayerPage page;
    auto* fullscreen = page.findChild<QPushButton*>(QStringLiteral("playerFullscreenButton"));
    ASSERT_NE(fullscreen, nullptr);

    page.showMaximized();
    QCoreApplication::processEvents();
    ASSERT_TRUE(page.isMaximized()) << "前提：窗口能进最大化，否则这条用例没有意义";

    fullscreen->click();
    QCoreApplication::processEvents();
    ASSERT_TRUE(page.isFullScreen());

    fullscreen->click();
    QCoreApplication::processEvents();
    EXPECT_FALSE(page.isFullScreen());
    EXPECT_TRUE(page.isMaximized()) << "从最大化进的全屏，退出时要回最大化；"
                                       "直接 showNormal() 会掉成普通尺寸";

    page.close();
}

TEST(HydrocapGuiPlayer, EscapeClosesAndReleasesTheMedia)
{
    HydrocapPlayerPage page;
    auto* player = page.findChild<QMediaPlayer*>();
    ASSERT_NE(player, nullptr) << "播放器必须是本页的子对象";

    // 不给真文件：这里钉的是"关掉之后播放器还攥着这份媒体"这条路径。真解码是
    // Qt Multimedia 的事；而且挂上源之后只要转一次事件循环，加载失败就会弹模态提示。
    const QUrl url =
        QUrl::fromLocalFile(QDir::temp().filePath(QStringLiteral("hydrocap-escape-probe.mp4")));
    player->setSource(url);
    ASSERT_EQ(player->source(), url) << "前提：源已经挂上，否则下面的断言恒真";

    // 先 show() 一次，`isVisible()` 才不是恒 false 的空断言。后面全程不转事件循环，
    // 加载失败投递的 `errorOccurred` 到不来，模态提示也就不会弹。
    page.show();
    ASSERT_TRUE(page.isVisible());

    QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QCoreApplication::sendEvent(&page, &escape);

    EXPECT_FALSE(page.isVisible()) << "不在全屏时 Esc 就是关窗";
    // 没有真文件就没播过，`playbackState()` 恒为 StoppedState，拿它当"停没停"的
    // 证据同样是空断言；这一条只能钉"媒体被放掉"——真解码归 Qt Multimedia。
    EXPECT_TRUE(player->source().isEmpty())
        << "Esc 走的是 QDialog::keyPressEvent → reject() → done()，closeEvent 根本不经过；"
           "停播放与放掉源必须挂在 done() 上，否则窗口没了声音还在放";

    // 点 X：窗口是可见的时候被关掉，走 `QDialog::closeEvent` → reject() → done()。
    // 这里必须再 show() 一次——实测（探针跑过四种组合）：已经被 Esc 关掉、又没再显示
    // 的窗口，`close()` 直接返回 true 且**什么回调都不发**，那样断言测不到任何东西。
    player->setSource(url);
    ASSERT_EQ(player->source(), url);
    page.show();
    ASSERT_TRUE(page.isVisible());
    page.close();
    EXPECT_TRUE(player->source().isEmpty()) << "关窗这条路同样不能留着媒体";
}

/**
 * @brief 全屏里的 Esc 只退出全屏，不关窗。
 *
 * `EscapeClosesAndReleasesTheMedia` 覆盖的是"非全屏时 Esc = 关窗"；全屏时若也走
 * reject()，用户想退出全屏就会把播放器一起关掉、声音也断了。这里用 F11 进全屏
 * （和按钮是同一条 toggleFullscreen 路径），再发 Esc，断言窗口还在。
 */
TEST(HydrocapGuiPlayer, EscapeLeavesFullscreenWithoutClosingTheWindow)
{
    HydrocapPlayerPage page;
    page.show();
    QCoreApplication::processEvents();
    ASSERT_TRUE(page.isVisible());
    ASSERT_FALSE(page.isFullScreen());

    QKeyEvent f11(QEvent::KeyPress, Qt::Key_F11, Qt::NoModifier);
    QCoreApplication::sendEvent(&page, &f11);
    QCoreApplication::processEvents();
    ASSERT_TRUE(page.isFullScreen()) << "前提：F11 要能把窗口切到全屏";

    QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QCoreApplication::sendEvent(&page, &escape);
    QCoreApplication::processEvents();

    EXPECT_FALSE(page.isFullScreen()) << "全屏里的 Esc 应当退出全屏";
    EXPECT_TRUE(page.isVisible()) << "退出全屏不是关窗：窗口必须还在";
    page.close();
}

// ---------------------------------------------------------------------------
// 剪辑面板
// ---------------------------------------------------------------------------

/**
 * @brief 假转码器记下来的那一次请求。
 * @note 线程里填、主线程读。工厂用互斥量保护捕获列表；断言只在"已经看到调用标志"
 *       之后才碰它。
 */
struct HydrocapTranscodeCapture {
    std::filesystem::path input;
    std::filesystem::path output;
    std::chrono::nanoseconds trimBegin{0};
    std::chrono::nanoseconds trimEnd{0};
    std::string container;
    bool copyStreams{false};
};

/**
 * @brief 假转码器：收到请求就记账、报满进度、返回 Ok。
 *
 * 真转码器要读文件、写文件，测试里既慢又依赖解码器；这里只关心"界面把什么参数递下去了"。
 */
class HydrocapFakePostProcessFactory;

class HydrocapFakeTranscoder final : public hydrocap::port::IHydrocapTranscoder {
public:
    explicit HydrocapFakeTranscoder(HydrocapFakePostProcessFactory& factory);

    hydrocap::HydrocapStatus run(const hydrocap::port::HydrocapTranscodeRequest& request,
                             hydrocap::port::IHydrocapProgressObserver& observer) override;

private:
    HydrocapFakePostProcessFactory& m_factory;
};

/** @brief 假拼接器：只记账，不做真正的拼接；用它可以钉住"清单顺序原样传下去"。 */
class HydrocapFakeJoiner final : public hydrocap::port::IHydrocapSegmentJoiner {
public:
    explicit HydrocapFakeJoiner(HydrocapFakePostProcessFactory& factory)
        : m_factory(factory)
    {
    }

    hydrocap::HydrocapResult<std::filesystem::path> join(
        const std::vector<std::filesystem::path>& segments,
        const std::filesystem::path& output,
        hydrocap::port::IHydrocapProgressObserver& observer) override;

private:
    HydrocapFakePostProcessFactory& m_factory;
};

/** @brief 假工厂：给出上面的转码器/拼接器，并数一数它们被要过几次。 */
class HydrocapFakePostProcessFactory final : public hydrocap::port::IHydrocapPostProcessFactory {
public:
    HydrocapFakePostProcessFactory() = default;

    hydrocap::HydrocapResult<std::unique_ptr<hydrocap::port::IHydrocapTranscoder>> createTranscoder() override
    {
        ++m_createCount;
        return std::unique_ptr<hydrocap::port::IHydrocapTranscoder>(new HydrocapFakeTranscoder(*this));
    }

    hydrocap::HydrocapResult<std::unique_ptr<hydrocap::port::IHydrocapSegmentJoiner>> createJoiner() override
    {
        ++m_joinerCount;
        return std::unique_ptr<hydrocap::port::IHydrocapSegmentJoiner>(new HydrocapFakeJoiner(*this));
    }

    /**
     * @brief 让转码器一直阻塞到观察者被取消。
     * @note 默认关闭，不改变其余用例"立刻跑完"的行为。关窗用例要的是一个"已经派下去、
     *       还在跑"的任务，否则 cancel+join 发生在任务结束之后，测不到中途关窗那条路径。
     */
    void setBlockUntilCancelled(bool block) noexcept { m_blockUntilCancelled.store(block); }

    /** @brief 当前是否处于"阻塞到被取消"模式。 */
    [[nodiscard]] bool blockUntilCancelled() const noexcept { return m_blockUntilCancelled.load(); }

    /**
     * @brief 让假拼接器把产物真的写到磁盘上。
     * @note 默认关闭，保持其余用例"只记账、不落盘"的行为。历史列表只列真实存在的文件，
     *       要验证"合并产物出现在列表里"就得让磁盘上真有这个文件。
     */
    void setMaterializeJoinOutput(bool materialize) noexcept
    {
        m_materializeJoinOutput.store(materialize);
    }

    /** @brief 假拼接器要不要写出产物文件。 */
    [[nodiscard]] bool materializeJoinOutput() const noexcept
    {
        return m_materializeJoinOutput.load();
    }

    /**
     * @brief 让假转码器把产物真的写到磁盘上。
     * @note 默认关闭。历史列表只列真实存在的文件，"导出成功后必须重扫列表"这条只能用
     *       一个真的落在录制目录里的产物来钉：产物不存在时，重扫和不重扫看起来一样。
     */
    void setMaterializeTranscodeOutput(bool materialize) noexcept
    {
        m_materializeTranscodeOutput.store(materialize);
    }

    /** @brief 假转码器要不要写出产物文件。 */
    [[nodiscard]] bool materializeTranscodeOutput() const noexcept
    {
        return m_materializeTranscodeOutput.load();
    }

    /**
     * @brief 在第 N 次转码调用上注入失败（1 为基础；0 表示不注入）。
     * @note 拆分失败用例要的是"第一段成功、第二段失败"：只有真的在第二次调用上失败，
     *       才能钉住"失败即停止、不继续切后面几段"。
     */
    void setFailTranscodeCall(int call) noexcept { m_failTranscodeCall.store(call); }

    /** @brief 第几次转码调用要失败；0 表示不注入。 */
    [[nodiscard]] int failTranscodeCall() const noexcept { return m_failTranscodeCall.load(); }

    /** @brief 记一次转码调用并返回它是第几次（1 为基础）。 */
    int noteTranscodeCall() noexcept { return ++m_transcodeCalls; }

    /** @brief 转码器被真正执行过几次。 */
    [[nodiscard]] int transcodeCalls() const noexcept { return m_transcodeCalls.load(); }

    /**
     * @brief 让假拼接器阻塞到测试放行，模拟"用户点了取消、拼接器还在跑"。
     * @note 拼接器接口没有观察者，取不到页面的取消位，所以由测试在点过取消之后调用
     *       `releaseBlockedJoin()` 放行；此时页面的取消位已经是 true，正好走删除分支。
     */
    void setBlockJoinUntilCancelled(bool block) noexcept
    {
        m_joinReleased.store(false);
        m_blockJoinUntilCancelled.store(block);
    }

    /** @brief 假拼接器当前是否阻塞在放行位上。 */
    [[nodiscard]] bool blockJoinUntilCancelled() const noexcept
    {
        return m_blockJoinUntilCancelled.load();
    }

    /** @brief 放行阻塞中的假拼接器；幂等，重复调用无副作用。 */
    void releaseBlockedJoin() noexcept { m_joinReleased.store(true); }

    /** @brief 假拼接器是否已经被放行。 */
    [[nodiscard]] bool joinReleased() const noexcept { return m_joinReleased.load(); }

    /**
     * @brief 让假拼接器以指定的错误码失败。
     * @note 默认 Ok（成功）。用它钉住"编码参数不一致时界面怎么说"这条分支：
     *       拼接器返回的 message 是给日志看的英文（"segment frame rate differs at
     *       stream 0: …"），整句甩到状态栏上等于什么都没说，页面必须换成一句能指导
     *       下一步操作的中文。只有注入 InvalidArgument 才能走到那条替换逻辑。
     */
    void setJoinError(hydrocap::HydrocapErrorCode code) noexcept { m_joinError.store(code); }

    /** @brief 假拼接器要返回的错误码；Ok 表示成功。 */
    [[nodiscard]] hydrocap::HydrocapErrorCode joinError() const noexcept { return m_joinError.load(); }

    void recordTranscode(const hydrocap::port::HydrocapTranscodeRequest& request)
    {
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            HydrocapTranscodeCapture capture;
            capture.input = request.input;
            capture.output = request.output;
            capture.trimBegin = request.trimBegin;
            capture.trimEnd = request.trimEnd;
            capture.container = request.container;
            capture.copyStreams = request.copyStreams;
            m_captures.push_back(std::move(capture));
        }
        // 先入列表再置标志：读方看到 called 为真时，列表里那一条一定已经写完。
        m_called.store(true);
    }

    void recordJoin(const std::vector<std::filesystem::path>& segments,
                    const std::filesystem::path& output)
    {
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_joinSegments = segments;
            m_joinOutput = output;
        }
        m_joinCalled.store(true);
    }

    /** @brief 最近一次转码请求（没有时返回默认值）。 */
    [[nodiscard]] HydrocapTranscodeCapture capture() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_captures.empty() ? HydrocapTranscodeCapture{} : m_captures.back();
    }
    /** @brief 所有转码请求，按调用顺序。 */
    [[nodiscard]] std::vector<HydrocapTranscodeCapture> captures() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_captures;
    }
    /** @brief 拼接请求的输入顺序。 */
    [[nodiscard]] std::vector<std::filesystem::path> joinSegments() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_joinSegments;
    }
    /** @brief 拼接请求的输出路径。 */
    [[nodiscard]] std::filesystem::path joinOutput() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_joinOutput;
    }
    /** @brief 转码器有没有真的被调起来。 */
    [[nodiscard]] bool transcodeCalled() const noexcept { return m_called.load(); }
    /** @brief 拼接器有没有真的被调起来。 */
    [[nodiscard]] bool joinCalled() const noexcept { return m_joinCalled.load(); }
    /** @brief 工厂被要过几次转码器。 */
    [[nodiscard]] int createCount() const noexcept { return m_createCount.load(); }
    /** @brief 工厂被要过几次拼接器。 */
    [[nodiscard]] int joinerCount() const noexcept { return m_joinerCount.load(); }

private:
    mutable std::mutex m_mutex;
    std::vector<HydrocapTranscodeCapture> m_captures;
    std::vector<std::filesystem::path> m_joinSegments;
    std::filesystem::path m_joinOutput;
    std::atomic<bool> m_called{false};
    std::atomic<bool> m_joinCalled{false};
    std::atomic<bool> m_blockUntilCancelled{false};
    std::atomic<bool> m_materializeJoinOutput{false};
    std::atomic<bool> m_materializeTranscodeOutput{false};
    std::atomic<bool> m_blockJoinUntilCancelled{false};
    std::atomic<bool> m_joinReleased{false};
    std::atomic<hydrocap::HydrocapErrorCode> m_joinError{hydrocap::HydrocapErrorCode::Ok};
    std::atomic<int> m_failTranscodeCall{0};
    std::atomic<int> m_transcodeCalls{0};
    std::atomic<int> m_createCount{0};
    std::atomic<int> m_joinerCount{0};
};

HydrocapFakeTranscoder::HydrocapFakeTranscoder(HydrocapFakePostProcessFactory& factory)
    : m_factory(factory)
{
}

hydrocap::HydrocapStatus HydrocapFakeTranscoder::run(
    const hydrocap::port::HydrocapTranscodeRequest& request,
    hydrocap::port::IHydrocapProgressObserver& observer)
{
    m_factory.recordTranscode(request);
    if (m_factory.failTranscodeCall() == m_factory.noteTranscodeCall()) {
        // 注入点放在"已经记账"之后：断言仍能拿到失败那一次请求。
        return hydrocap::HydrocapStatus{hydrocap::HydrocapErrorCode::IoError, "simulated io error"};
    }
    if (m_factory.blockUntilCancelled()) {
        // 关窗用例要的任务是"还在跑"：一直等到界面点亮取消位再返回，这样 releasePlayback()
        // 的 cancel+join 才真的发生在任务中途，而不是等它自己跑完。
        while (!observer.cancelled()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return hydrocap::HydrocapStatus{hydrocap::HydrocapErrorCode::Cancelled, "cancelled"};
    }
    observer.onProgress(1.0);
    if (m_factory.materializeTranscodeOutput()) {
        // 写一行占位内容就够：列表只按文件名和大小列出来，不读内容。
        std::ofstream stream(request.output, std::ios::binary | std::ios::trunc);
        stream << "trimmed";
    }
    return hydrocap::HydrocapStatus();
}

hydrocap::HydrocapResult<std::filesystem::path> HydrocapFakeJoiner::join(
    const std::vector<std::filesystem::path>& segments,
    const std::filesystem::path& output,
    hydrocap::port::IHydrocapProgressObserver& observer)
{
    m_factory.recordJoin(segments, output);
    // 错误注入放在记账之后：断言仍能拿到那一次请求。
    // 这条必须在阻塞分支之前判断，否则"注入失败"会被阻塞分支吞掉。
    if (m_factory.joinError() != hydrocap::HydrocapErrorCode::Ok) {
        return hydrocap::HydrocapStatus{m_factory.joinError(), "segment frame rate differs at stream 0"};
    }
    if (m_factory.blockJoinUntilCancelled()) {
        // 先落盘再阻塞，模拟"拼接器已经把产物写完、用户这时候点了取消"。
        {
            std::ofstream stream(output, std::ios::binary | std::ios::trunc);
            stream << "joined but cancelled";
        }
        // 等测试放行；加一个上限，免得用例提前断言失败时把页面析构卡在 join 上。
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (!m_factory.joinReleased() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // 这里必须返回成功：页面的删除分支在 `!joined.ok()` 早退之后才检查取消位，
        // 直接返回 Cancelled 就绕过了"取消不留半成品"那条路径，什么都测不到。
        return output;
    }
    if (m_factory.materializeJoinOutput()) {
        // 写一行占位内容就够：列表只按文件名和大小列出来，不读内容。
        std::ofstream stream(output, std::ios::binary | std::ios::trunc);
        stream << "joined";
    }
    return output;
}

/**
 * @brief 自动关掉接下来弹出的模态提示框。
 *
 * `openFile()` 会把真媒体源挂给 Qt Multimedia，测试里那个"文件"不是真视频，加载失败时
 * `errorOccurred` 会排队投递到本页那个弹 `QMessageBox::warning` 的槽里；一旦转事件循环
 * （等导出线程必须转），模态框就会把用例卡死。这里只是**无差别 close() 掉任何模态框**，
 * 不像主窗口测试的辅助类那样记录正文、再点指定按钮：本页的模态框只有"无法播放"一种，
 * 没有需要选按钮的分支。顺带把关掉的标题/正文记下来，用例可以据此断言"没有弹意外模态框"。
 */
class HydrocapAutoDismissModal final {
public:
    HydrocapAutoDismissModal()
    {
        m_timer.setInterval(10);
        QObject::connect(&m_timer, &QTimer::timeout, [this] {
            QWidget* modal = QApplication::activeModalWidget();
            if (modal == nullptr) {
                return;
            }
            // 同一个框在 close() 生效前可能被定时器看到好几次，按指针去重。
            if (modal != m_lastModal) {
                m_lastModal = modal;
                QString text = modal->windowTitle();
                if (auto* box = qobject_cast<QMessageBox*>(modal); box != nullptr) {
                    text += QLatin1Char('|');
                    text += box->text();
                }
                m_closedTexts.push_back(text);
            }
            modal->close();
        });
        m_timer.start();
    }

    /** @brief 已经关掉的模态框标题与正文（按关闭顺序）。 */
    [[nodiscard]] QStringList closedTexts() const { return m_closedTexts; }

private:
    QTimer m_timer;
    QWidget* m_lastModal{nullptr};
    QStringList m_closedTexts;
};

/**
 * @brief 在临时目录里放一个"录像"，打开它并把加载失败那条事件跑完。
 * @param[in] page 播放器页。
 * @param[in] dir  临时目录（调用方保证活着）。
 * @param[in] name 文件名。
 * @return 文件的绝对路径；写不出来时为空。
 */
QString openFakeRecording(HydrocapPlayerPage& page, const QTemporaryDir& dir, const QString& name)
{
    const QString path = dir.filePath(name);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return {};
    }
    file.write("not a real video");
    file.close();

    page.openFile(path);
    // 把加载失败那条投递过来的事件跑完：否则它会在后面某个 spinUntil 里才冒出来，
    // 顺带把 durationChanged(0) 一起送进来。
    hydrocap::test::pumpEvents();
    return path;
}

/** @brief 放开刀口范围——测试里的"文件"解析不出时长，真实文件的时长由播放器给。 */
void allowTrimRange(QSpinBox* begin, QSpinBox* end)
{
    begin->setMaximum(600000);
    end->setMaximum(600000);
}

/**
 * @brief 不转事件循环地等一个条件成立。
 *
 * `spinUntil()` 每 5 ms 就 `processEvents()` 一次，而剪辑任务的收尾**只**发生在那条
 * 100 ms 轮询定时器上（`onEditPoll()`）。要构造"工作线程已经跑完、主线程还没轮询"这个
 * 瞬间，就只能忙等：一转事件循环，窗口就没了。
 * @return 条件在超时前成立为 true。
 */
template <typename Predicate>
bool waitWithoutPumping(Predicate done, int timeoutMs = 2000)
{
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
}

TEST(HydrocapGuiPlayer, EditEntryOpensASeparateWindow)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;
    HydrocapFakePostProcessFactory factory;
    HydrocapPlayerPage page;
    auto* entry = page.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    auto* panel = page.findChild<QWidget*>(QStringLiteral("playerEditPanel"));
    ASSERT_NE(entry, nullptr);
    ASSERT_NE(panel, nullptr);
    EXPECT_FALSE(entry->isCheckable());
    EXPECT_TRUE(entry->isEnabled());
    page.setPostProcessFactory(&factory);
    EXPECT_TRUE(entry->isEnabled());
    const auto input = openFakeRecording(page, dir, QStringLiteral("demo.mp4"));
    ASSERT_FALSE(input.isEmpty());

    entry->click();
    auto* editor = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(page);
    ASSERT_NE(editor, nullptr);
    EXPECT_TRUE(editor->isWindow());
    for (const auto* window : {static_cast<QDialog*>(&page), static_cast<QDialog*>(editor)}) {
        EXPECT_TRUE(window->windowFlags().testFlag(Qt::WindowMinimizeButtonHint));
        EXPECT_TRUE(window->windowFlags().testFlag(Qt::WindowMaximizeButtonHint));
    }
    EXPECT_TRUE(editor->isVisible());
    EXPECT_TRUE(panel->isHidden());
    EXPECT_EQ(editor->findChild<QWidget*>(QStringLiteral("playerEditPanel")), nullptr);
    auto* assets = editor->findChild<QListWidget*>(QStringLiteral("editorMediaLibrary"));
    auto* effects = editor->findChild<QListWidget*>(QStringLiteral("editorEffectLibrary"));
    ASSERT_NE(assets, nullptr);
    ASSERT_NE(effects, nullptr);
    ASSERT_EQ(assets->count(), 1);
    EXPECT_EQ(assets->item(0)->data(Qt::UserRole).toString(), input);
    EXPECT_EQ(effects->count(), 7);
    EXPECT_NE(editor->findChild<QWidget*>(QStringLiteral("editorTimeline")), nullptr);
    auto* exportButton = editor->findChild<QPushButton*>(QStringLiteral("editorExport"));
    auto* status = editor->findChild<QLabel*>(QStringLiteral("editorStatus"));
    auto* timelineScroll = editor->findChild<QWidget*>(QStringLiteral("editorTimelineScroll"));
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);
    ASSERT_NE(timelineScroll, nullptr);
    EXPECT_GT(exportButton->y(), timelineScroll->mapTo(editor, timelineScroll->rect().bottomLeft()).y());
    EXPECT_EQ(exportButton->geometry().center().y(), status->geometry().center().y());
    EXPECT_GT(exportButton->x(), status->x());
    auto* tools = editor->findChild<QWidget*>(QStringLiteral("editorToolGroup"));
    auto* transport = editor->findChild<QWidget*>(QStringLiteral("editorPlaybackControls"));
    ASSERT_NE(tools, nullptr);
    ASSERT_NE(transport, nullptr);
    auto* select = tools->findChild<QPushButton*>(QStringLiteral("editorSelectTool"));
    auto* scissors = tools->findChild<QPushButton*>(QStringLiteral("editorScissorsTool"));
    ASSERT_NE(select, nullptr);
    ASSERT_NE(scissors, nullptr);
    EXPECT_TRUE(select->isChecked());
    scissors->click();
    EXPECT_TRUE(scissors->isChecked());
    EXPECT_FALSE(select->isChecked());
    scissors->click();
    EXPECT_TRUE(scissors->isChecked());
    for (const auto* button : transport->findChildren<QPushButton*>()) {
        EXPECT_FALSE(button->isCheckable());
    }
    EXPECT_EQ(transport->findChildren<QPushButton*>().size(), 3);
}

TEST(HydrocapGuiPlayer, EditWithoutSelectionOpensAnEmptyProject)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString unselected = dir.filePath(QStringLiteral("unselected.mp4"));
    QFile file(unselected);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.write("not a real video");
    file.close();

    HydrocapFakePostProcessFactory factory;
    HydrocapPlayerPage page;
    page.setPostProcessFactory(&factory);
    page.setRecordingsDirectory(dir.path());
    auto* list = page.findChild<QListWidget*>(QStringLiteral("playerPlaylist"));
    ASSERT_NE(list, nullptr);
    ASSERT_EQ(list->count(), 1);
    EXPECT_TRUE(list->selectedItems().isEmpty()) << "还没选录制时，列表不能默认选中第一项";
    // QListWidget 会把第一项设成 current（界面上像被选中）；这里模拟这份默认 current，
    // 但把真正的选中清掉：进入剪辑页仍然必须是空项目。
    list->setCurrentItem(list->item(0));
    list->clearSelection();
    ASSERT_NE(list->currentItem(), nullptr);
    ASSERT_TRUE(list->selectedItems().isEmpty());
    auto* entry = page.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editor = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(page);
    ASSERT_NE(editor, nullptr);
    auto* time = editor->findChild<QLabel*>(QStringLiteral("editorTime"));
    auto* assets = editor->findChild<QListWidget*>(QStringLiteral("editorMediaLibrary"));
    auto* preview = editor->findChild<QLabel*>(QStringLiteral("editorPreview"));
    ASSERT_NE(time, nullptr);
    ASSERT_NE(assets, nullptr);
    ASSERT_NE(preview, nullptr);
    EXPECT_EQ(assets->count(), 1);
    EXPECT_EQ(time->text(), QStringLiteral("00:00.000 / 00:00.000"));
    EXPECT_EQ(preview->text(), QStringLiteral("将素材拖到轨道开始剪辑"));
}

TEST(HydrocapGuiPlayer, TrimExportPassesTheCutPointsDown)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    // 真播放的文件加载失败会弹模态提示；下面要转事件循环等导出线程，先挂好自动点掉。
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    const QString input = openFakeRecording(page, dir, QStringLiteral("demo.mp4"));
    ASSERT_FALSE(input.isEmpty());

    auto* begin = page.findChild<QSpinBox*>(QStringLiteral("playerTrimBeginSpin"));
    auto* end = page.findChild<QSpinBox*>(QStringLiteral("playerTrimEndSpin"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerTrimExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerTrimStatusLabel"));
    ASSERT_NE(begin, nullptr);
    ASSERT_NE(end, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);
    EXPECT_EQ(exportButton->text(), QStringLiteral("导出片段"));

    allowTrimRange(begin, end);
    begin->setValue(1000);
    end->setValue(3000);

    exportButton->click();

    // 导出在 std::thread 上跑，界面靠 100 ms 定时器收尾：这里转事件循环等它，不睡死等。
    ASSERT_TRUE(hydrocap::test::spinUntil([&factory] { return factory.transcodeCalled(); }, 2000))
        << "点了导出，转码器应该被调起来";
    // 导出按钮在任务期间变成「取消导出」且保持可点（那是取消入口），所以不能用
    // "按钮恢复可用"当结束信号；结束信号是状态栏写出结论。
    ASSERT_TRUE(hydrocap::test::spinUntil(
        [&status] { return status->text().contains(QStringLiteral("已导出")); }, 3000))
        << "导出结束要把结论写进状态栏：" << status->text().toStdString();

    const HydrocapTranscodeCapture& capture = factory.capture();
    // 流拷贝：录制剪辑绝大多数只是掐头尾，重编码既慢又掉画质。
    EXPECT_TRUE(capture.copyStreams) << "剪辑应当走流拷贝";
    // 按纳秒比：两边的类型都是 HydrocapMediaTime（std::chrono::nanoseconds），拿 count()
    // 直接对 1000 比会因为单位不同而恒不相等。
    const auto millisecondsToNanos = [](int milliseconds) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::milliseconds(milliseconds))
            .count();
    };
    EXPECT_EQ(capture.trimBegin.count(), millisecondsToNanos(1000));
    EXPECT_EQ(capture.trimEnd.count(), millisecondsToNanos(3000));
    EXPECT_EQ(capture.container, std::string("mp4"));

    // 输出落在同目录，名字是 `<原文件名>_trim.<原扩展名>`。
    EXPECT_EQ(QString::fromStdWString(capture.output.filename().wstring()),
              QStringLiteral("demo_trim.mp4"));
    // 两侧的分隔符各是各的（path 保留反斜杠，QDir 用正斜杠），归一化之后再比。
    const QString outputDir =
        QDir::cleanPath(QString::fromStdWString(capture.output.parent_path().wstring()));
    EXPECT_EQ(outputDir, QDir::cleanPath(dir.path()));
    EXPECT_TRUE(status->text().contains(QStringLiteral("已导出")))
        << status->text().toStdString();

    page.close();
}

TEST(HydrocapGuiPlayer, TrimExportRejectsAnEmptyRange)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("range.mp4")).isEmpty());

    auto* begin = page.findChild<QSpinBox*>(QStringLiteral("playerTrimBeginSpin"));
    auto* end = page.findChild<QSpinBox*>(QStringLiteral("playerTrimEndSpin"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerTrimExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerTrimStatusLabel"));
    ASSERT_NE(begin, nullptr);
    ASSERT_NE(end, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);

    allowTrimRange(begin, end);
    begin->setValue(3000);
    end->setValue(3000);

    exportButton->click();
    hydrocap::test::pumpEvents();

    EXPECT_EQ(factory.createCount(), 0) << "刀口不成立时不该去要转码器";
    EXPECT_FALSE(factory.transcodeCalled());
    EXPECT_TRUE(status->text().contains(QStringLiteral("起点必须早于终点")))
        << status->text().toStdString();
    EXPECT_TRUE(exportButton->isEnabled()) << "打回来之后还要能改刀口重来";

    page.close();
}

TEST(HydrocapGuiPlayer, TrimExportRefusesToOverwrite)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("taken.mp4")).isEmpty());

    // 转码器遇到已存在的目标会报 AlreadyExists、不覆盖；界面要先一步拦下并说清原因。
    QFile blocker(dir.filePath(QStringLiteral("taken_trim.mp4")));
    ASSERT_TRUE(blocker.open(QIODevice::WriteOnly));
    blocker.write("already here");
    blocker.close();

    auto* begin = page.findChild<QSpinBox*>(QStringLiteral("playerTrimBeginSpin"));
    auto* end = page.findChild<QSpinBox*>(QStringLiteral("playerTrimEndSpin"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerTrimExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerTrimStatusLabel"));
    ASSERT_NE(begin, nullptr);
    ASSERT_NE(end, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);

    allowTrimRange(begin, end);
    begin->setValue(0);
    end->setValue(2000);

    exportButton->click();
    hydrocap::test::pumpEvents();

    EXPECT_FALSE(factory.transcodeCalled()) << "目标已存在时不该把活派下去";
    EXPECT_TRUE(status->text().contains(QStringLiteral("已存在"))) << status->text().toStdString();

    page.close();
}

/**
 * @brief 导出进行中关窗：线程被 join 掉之后，job 状态与控件必须一并复位。
 *
 * 主窗口只在指针为空时 new 这一页，下次打开复用的还是同一个对象。以前关窗只调
 * `stopEditThread()`：线程停了，`m_editJob` 却还停在 Trim 上，而 `setEditControlsEnabled()`
 * 只在 `finishEditJob()` 里被调回 true、轮询定时器又已经停了——「剪辑」与三个导出按钮
 * 从此永远是灰的，状态栏也停在「导出中 x%」，只能重启程序。
 */
TEST(HydrocapGuiPlayer, ClosingDuringTrimExportRestoresTheEditControls)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    // 让转码器停在任务中途：否则 cancel+join 发生在它跑完之后，测不到"中途关窗"。
    factory.setBlockUntilCancelled(true);
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("interrupted.mp4")).isEmpty());

    auto* begin = page.findChild<QSpinBox*>(QStringLiteral("playerTrimBeginSpin"));
    auto* end = page.findChild<QSpinBox*>(QStringLiteral("playerTrimEndSpin"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerTrimExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerTrimStatusLabel"));
    auto* toggle = page.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(begin, nullptr);
    ASSERT_NE(end, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);
    ASSERT_NE(toggle, nullptr);

    allowTrimRange(begin, end);
    begin->setValue(1000);
    end->setValue(3000);
    exportButton->click();

    ASSERT_TRUE(hydrocap::test::spinUntil([&factory] { return factory.transcodeCalled(); }, 2000))
        << "点了导出，转码器应该被调起来";
    EXPECT_EQ(exportButton->text(), QStringLiteral("取消导出"))
        << "前提：关窗必须发生在任务进行中";
    EXPECT_FALSE(toggle->isEnabled()) << "前提：任务期间「剪辑」开关是禁用的";

    // 用户点 X：closeEvent 与随后的 done() 都会走 releasePlayback()。
    page.close();

    EXPECT_EQ(exportButton->text(), QStringLiteral("导出片段"))
        << "job 收掉之后文案要回到初始态，否则下次打开会看到一个「取消导出」的死按钮";
    EXPECT_TRUE(exportButton->isEnabled()) << "导出按钮必须恢复可用";
    EXPECT_TRUE(toggle->isEnabled()) << "「剪辑」开关也必须恢复，否则整块面板都进不去";
    EXPECT_FALSE(status->text().contains(QStringLiteral("导出中")))
        << "状态栏不能停在上一次的「导出中」：" << status->text().toStdString();

    // 不只是表面恢复：重新打开同一份文件、再导出一次，必须真的能跑完。
    factory.setBlockUntilCancelled(false);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("interrupted.mp4")).isEmpty());
    allowTrimRange(begin, end);
    begin->setValue(0);
    end->setValue(2000);
    exportButton->click();
    ASSERT_TRUE(hydrocap::test::spinUntil(
        [&status] { return status->text().contains(QStringLiteral("已导出")); }, 3000))
        << "关窗之后复用的页面必须还能再导出一次：" << status->text().toStdString();
    EXPECT_EQ(factory.createCount(), 2) << "第二次导出应该重新要一个转码器";

    page.close();
}

/**
 * @brief 裁剪沿用源扩展名时，交给转码器的容器名必须与扩展名说同一件事。
 *
 * 输出名是 `<主名>_trim.<源扩展名>`，而转码器只按 `request.container` 选复用器、不看
 * 目标文件名。以前除了 `.mkv` 一律写 "mp4"，于是 foo.avi 会变成"avi 外壳里装 mp4"。
 */
TEST(HydrocapGuiPlayer, TrimExportMapsTheSourceExtensionToItsContainer)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);

    auto* begin = page.findChild<QSpinBox*>(QStringLiteral("playerTrimBeginSpin"));
    auto* end = page.findChild<QSpinBox*>(QStringLiteral("playerTrimEndSpin"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerTrimExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerTrimStatusLabel"));
    ASSERT_NE(begin, nullptr);
    ASSERT_NE(end, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);

    struct Case {
        const char* extension;
        const char* container;
    };
    // .mov 与 .mp4 同属 ISO BMFF，共用 "mp4" 复用器；其余各自按扩展名走。
    const Case cases[] = {{"avi", "avi"}, {"flv", "flv"}, {"wav", "wav"}, {"mov", "mp4"}};
    for (const Case& testCase : cases) {
        SCOPED_TRACE(testCase.extension);
        const QString name = QStringLiteral("demo.") + QLatin1String(testCase.extension);
        ASSERT_FALSE(openFakeRecording(page, dir, name).isEmpty());
        allowTrimRange(begin, end);
        begin->setValue(0);
        end->setValue(2000);
        const std::size_t before = factory.captures().size();
        exportButton->click();
        ASSERT_TRUE(hydrocap::test::spinUntil(
            [&factory, before] { return factory.captures().size() > before; }, 3000))
            << "点了导出，转码器应该被调起来";
        ASSERT_TRUE(hydrocap::test::spinUntil(
            [&status] { return status->text().contains(QStringLiteral("已导出")); }, 3000))
            << "导出结束要把结论写进状态栏：" << status->text().toStdString();

        const HydrocapTranscodeCapture capture = factory.capture();
        EXPECT_EQ(capture.container, std::string(testCase.container))
            << "容器名必须跟着源扩展名走，不能写死 mp4";
        EXPECT_EQ(QString::fromStdWString(capture.output.filename().wstring()),
                  QStringLiteral("demo_trim.") + QLatin1String(testCase.extension));
    }

    page.close();
}

/** @brief 后缀不支持时要在派活之前拒绝，不能做出扩展名与内容不符的文件。 */
TEST(HydrocapGuiPlayer, TrimExportRejectsAnUnsupportedSourceExtension)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("notes.txt")).isEmpty());

    auto* begin = page.findChild<QSpinBox*>(QStringLiteral("playerTrimBeginSpin"));
    auto* end = page.findChild<QSpinBox*>(QStringLiteral("playerTrimEndSpin"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerTrimExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerTrimStatusLabel"));
    ASSERT_NE(begin, nullptr);
    ASSERT_NE(end, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);

    allowTrimRange(begin, end);
    begin->setValue(0);
    end->setValue(2000);
    exportButton->click();
    hydrocap::test::pumpEvents();

    EXPECT_EQ(factory.createCount(), 0) << "后缀不支持时不该去要转码器";
    EXPECT_FALSE(factory.transcodeCalled()) << "更不能先派活、再让它在工作线程里失败";
    EXPECT_TRUE(status->text().contains(QStringLiteral("只支持")))
        << status->text().toStdString();
    EXPECT_TRUE(exportButton->isEnabled()) << "打回来之后还要能换文件重来";

    page.close();
}

/**
 * @brief 编辑面板的按钮不抢焦点、时间框能用鼠标键入。
 *
 * 名字里的 "focus away" 就是本条的全部承诺：它**不**验证 `eventFilter` 里"空格转
 * 播放/暂停"那个分支。测试里的播放器没有真实媒体源，`togglePlay()` 之后
 * `playbackState()` 不会进入 PlayingState，硬造一个播放状态只会把与页面接线无关的
 * 噪声带进来；那条分支不在本文件里做自动化。
 */
TEST(HydrocapGuiPlayer, EditControlsKeepFocusAwayFromSpace)
{
    HydrocapPlayerPage page(nullptr, true);

    // 这几个按钮都带文字，没法并进 NoControlStealsTheSpaceKey 那条"纯图标按钮"的循环，
    // 但空格同样不能落到它们身上：拿到焦点之后空格会去点最后一个用鼠标按过的按钮。
    for (const char* name : {"playerEditToggleButton", "playerTrimUseBeginButton",
                             "playerTrimUseEndButton", "playerTrimExportButton",
                             "playerSplitAddButton", "playerSplitUsePositionButton",
                             "playerSplitRemoveButton", "playerSplitClearButton",
                             "playerSplitExportButton", "playerJoinAddCurrentButton",
                             "playerJoinAddSelectedButton", "playerJoinRemoveButton",
                             "playerJoinUpButton", "playerJoinDownButton",
                             "playerJoinExportButton"}) {
        auto* button = page.findChild<QPushButton*>(QString::fromLatin1(name));
        ASSERT_NE(button, nullptr) << name;
        EXPECT_EQ(button->focusPolicy(), Qt::NoFocus)
            << name << " 拿到焦点的话，空格会去点它而不是播放/暂停";
    }

    // 时间框要能点进去改数字，所以不能用 NoFocus（那样鼠标点进去也打不了字）；
    // 空格由 HydrocapPlayerPage::eventFilter 转给播放/暂停。
    for (const char* name : {"playerTrimBeginSpin", "playerTrimEndSpin", "playerSplitPointSpin"}) {
        auto* spin = page.findChild<QSpinBox*>(QString::fromLatin1(name));
        ASSERT_NE(spin, nullptr) << name;
        EXPECT_TRUE(spin->focusPolicy() & Qt::ClickFocus) << name << " 必须能用鼠标获得焦点";
        QLineEdit* editor = spin->findChild<QLineEdit*>();
        ASSERT_NE(editor, nullptr);
        EXPECT_FALSE(editor->isReadOnly()) << name << " 必须能直接键入";
        EXPECT_EQ(spin->singleStep(), 100) << name << " 毫秒步进不应是 1";
    }
}

// 原来这里还有一条 `TrimSpinBoxesAcceptTypedMilliseconds`：它先 setRange(0, 60000) 把页面
// 在 applyTrimRange() 里设成 0..0 的量程绕开，再验证键入后 interpretText() 能取到值——
// 整条只是 QSpinBox 自己的行为，删掉不损失任何页面覆盖。"键入 → 取值"这条链路由
// EditControlsKeepFocusAwayFromSpace（可编辑、可点入、步进 100）与
// OutOfRangeSplitPointIsDroppedWhenDurationArrives（applyTrimRange 收紧量程）覆盖。

/** @brief 在拆分页填一个切点并点「添加切点」。 */
void addSplitPointAt(HydrocapPlayerPage& page, int milliseconds)
{
    auto* spin = page.findChild<QSpinBox*>(QStringLiteral("playerSplitPointSpin"));
    auto* add = page.findChild<QPushButton*>(QStringLiteral("playerSplitAddButton"));
    ASSERT_NE(spin, nullptr);
    ASSERT_NE(add, nullptr);
    // 测试里的假文件解析不出时长，量程得手动放开（真文件由 durationChanged 给）。
    spin->setMaximum(600000);
    spin->setValue(milliseconds);
    add->click();
}

TEST(HydrocapGuiPlayer, SplitExportSendsEveryBoundaryToTheTranscoder)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("clip.mp4")).isEmpty());

    addSplitPointAt(page, 4000);
    addSplitPointAt(page, 2000);

    auto* list = page.findChild<QListWidget*>(QStringLiteral("playerSplitList"));
    auto* preview = page.findChild<QLabel*>(QStringLiteral("playerSplitPreviewLabel"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerSplitExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerSplitStatusLabel"));
    ASSERT_NE(list, nullptr);
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);

    // 先加 4 s 再加 2 s：列表仍要按时间升序，导出的段序才能与看到的一样。
    ASSERT_EQ(list->count(), 2);
    EXPECT_EQ(list->item(0)->data(Qt::UserRole).toLongLong(), 2000);
    EXPECT_EQ(list->item(1)->data(Qt::UserRole).toLongLong(), 4000);
    EXPECT_TRUE(preview->text().contains(QStringLiteral("3 段"))) << preview->text().toStdString();

    exportButton->click();

    // 拆分复用同一个转码器，所以不能按 createCount() 等；等三段落账 + 状态栏结论。
    ASSERT_TRUE(hydrocap::test::spinUntil(
        [&factory, &status] {
            return factory.captures().size() == 3
                && status->text().contains(QStringLiteral("已导出 3 段"));
        },
        4000))
        << "三个刀口应该切出三段；结束后状态栏写出结论：" << status->text().toStdString();

    const std::vector<HydrocapTranscodeCapture> captures = factory.captures();
    ASSERT_EQ(captures.size(), 3U);
    const auto millis = [](int value) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::milliseconds(value))
            .count();
    };
    // 边界是 [0, 2000, 4000, 0]：最后那个 0 表示"到结尾"，这是 CLI 与转码器约定的哨兵。
    EXPECT_EQ(captures[0].trimBegin.count(), millis(0));
    EXPECT_EQ(captures[0].trimEnd.count(), millis(2000));
    EXPECT_EQ(captures[1].trimBegin.count(), millis(2000));
    EXPECT_EQ(captures[1].trimEnd.count(), millis(4000));
    EXPECT_EQ(captures[2].trimBegin.count(), millis(4000));
    EXPECT_EQ(captures[2].trimEnd.count(), millis(0));
    for (const HydrocapTranscodeCapture& capture : captures) {
        EXPECT_TRUE(capture.copyStreams) << "拆分只是换刀口，不该重编码";
        EXPECT_EQ(capture.container, std::string("mp4"));
    }

    // 输出落在 `<源主名>_parts/` 下，按段号命名。
    const QString outputDir =
        QDir::cleanPath(QString::fromStdWString(captures.front().output.parent_path().wstring()));
    EXPECT_EQ(outputDir, QDir::cleanPath(dir.filePath(QStringLiteral("clip_parts"))));
    EXPECT_EQ(QString::fromStdWString(captures[0].output.filename().wstring()),
              QStringLiteral("clip_part1.mp4"));
    EXPECT_EQ(QString::fromStdWString(captures[1].output.filename().wstring()),
              QStringLiteral("clip_part2.mp4"));
    EXPECT_EQ(QString::fromStdWString(captures[2].output.filename().wstring()),
              QStringLiteral("clip_part3.mp4"));
    EXPECT_TRUE(status->text().contains(QStringLiteral("已导出 3 段")))
        << status->text().toStdString();

    page.close();
}

/**
 * @brief 第 2 段转码失败后必须停下，不能继续切第 3 段。
 *
 * 拆分是逐段串行跑的；失败后若继续循环，用户会得到"一半分段 + 一句失败"，后面那些段
 * 还是与结论无关的多余产物。断言状态栏以"拆分失败"开头且不含"已导出"，同时按调用
 * 次数钉住"就停在第 2 段"。
 */
TEST(HydrocapGuiPlayer, SplitStopsAtTheFailingSegment)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    // 第 2 次 run() 返回 I/O 错误：第 1 段成功、第 2 段失败。
    factory.setFailTranscodeCall(2);
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("failing.mp4")).isEmpty());

    auto* list = page.findChild<QListWidget*>(QStringLiteral("playerSplitList"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerSplitExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerSplitStatusLabel"));
    auto* toggle = page.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(list, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);
    ASSERT_NE(toggle, nullptr);

    addSplitPointAt(page, 2000);
    addSplitPointAt(page, 4000);
    ASSERT_EQ(list->count(), 2);

    exportButton->click();
    ASSERT_TRUE(hydrocap::test::spinUntil(
        [&status] { return status->text().startsWith(QStringLiteral("拆分失败")); }, 4000))
        << "第 2 段失败后状态栏要报拆分失败：" << status->text().toStdString();

    EXPECT_FALSE(status->text().contains(QStringLiteral("已导出")))
        << "失败不能报成成功：" << status->text().toStdString();
    EXPECT_EQ(factory.transcodeCalls(), 2) << "第 2 段失败后不该继续切第 3 段";
    EXPECT_EQ(exportButton->text(), QStringLiteral("导出分段"))
        << "失败任务收掉后文案要回到初始态";
    EXPECT_TRUE(exportButton->isEnabled()) << "失败后还要能改切点重来";
    EXPECT_TRUE(toggle->isEnabled()) << "「剪辑」开关也要恢复";

    page.close();
}

/**
 * @brief `_parts` 目录建不出来时要在派活前拒绝，并报出目录名。
 *
 * `QDir::mkpath()` 的常见失败不是权限，而是同名路径上已经是一个普通文件。这里就造
 * 这个局面：状态栏必须说"无法创建输出目录"，而不是让转码器在工作线程里写失败。
 */
TEST(HydrocapGuiPlayer, SplitReportsAnUncreatableOutputDirectory)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("blocked.mp4")).isEmpty());
    addSplitPointAt(page, 2000);

    // 关键：`<源主名>_parts` 已经是一个普通文件，mkpath() 必然失败。
    QFile blocker(dir.filePath(QStringLiteral("blocked_parts")));
    ASSERT_TRUE(blocker.open(QIODevice::WriteOnly));
    blocker.write("not a directory");
    blocker.close();

    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerSplitExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerSplitStatusLabel"));
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);

    exportButton->click();
    hydrocap::test::pumpEvents();

    EXPECT_EQ(factory.createCount(), 0) << "目录都建不出来，不该去要转码器";
    EXPECT_TRUE(status->text().contains(QStringLiteral("无法创建输出目录")))
        << status->text().toStdString();
    EXPECT_TRUE(exportButton->isEnabled()) << "打回来之后还要能换个文件重来";

    page.close();
}

/**
 * @brief 时长解析出来之后，越界的切点要从列表里剔掉。
 *
 * 用户可能在媒体还没解析完（时长 0，量程靠测试放开）时就填了 9 s 的切点；真实时长只有
 * 6 s 的话，留着它导出时必被"切点必须落在文件时长内"打回。`applyTrimRange()` 是"时长
 * 到达"的统一入口，这里直接调它——测试里的假文件不会自己发 durationChanged。
 */
TEST(HydrocapGuiPlayer, OutOfRangeSplitPointIsDroppedWhenDurationArrives)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("six.mp4")).isEmpty());

    auto* pointSpin = page.findChild<QSpinBox*>(QStringLiteral("playerSplitPointSpin"));
    auto* list = page.findChild<QListWidget*>(QStringLiteral("playerSplitList"));
    auto* preview = page.findChild<QLabel*>(QStringLiteral("playerSplitPreviewLabel"));
    ASSERT_NE(pointSpin, nullptr);
    ASSERT_NE(list, nullptr);
    ASSERT_NE(preview, nullptr);

    // 时长未知时量程是 0..0，先放开才能加 9 s 这个越界值。
    pointSpin->setMaximum(600000);
    addSplitPointAt(page, 2000);
    addSplitPointAt(page, 9000);
    ASSERT_EQ(list->count(), 2);
    ASSERT_TRUE(preview->text().contains(QStringLiteral("3 段")))
        << "前提：两个切点应预示 3 段：" << preview->text().toStdString();

    // 真实时长 6 s 到达：9 s 的切点已经没有意义，2000 必须原样留着。
    hydrocap::gui::HydrocapPlayerPageTestAccess::applyTrimRange(page, 6000);

    ASSERT_EQ(list->count(), 1) << "越界切点应当被剔除";
    EXPECT_EQ(list->item(0)->data(Qt::UserRole).toLongLong(), 2000)
        << "界内的切点不能被误删";
    EXPECT_EQ(pointSpin->maximum(), 6000) << "切点框上限要跟着时长收紧";
    EXPECT_TRUE(preview->text().contains(QStringLiteral("将拆成 2 段")))
        << preview->text().toStdString();

    page.close();
}

TEST(HydrocapGuiPlayer, SplitExportRejectsAnEmptyPointList)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("nopoints.mp4")).isEmpty());

    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerSplitExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerSplitStatusLabel"));
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);

    exportButton->click();
    hydrocap::test::pumpEvents();

    EXPECT_EQ(factory.createCount(), 0) << "没有切点时不该去要转码器";
    EXPECT_TRUE(status->text().contains(QStringLiteral("请至少添加一个切点")))
        << status->text().toStdString();

    page.close();
}

TEST(HydrocapGuiPlayer, SplitExportRefusesToOverwriteAnExistingPart)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("taken.mp4")).isEmpty());
    addSplitPointAt(page, 2000);

    // 转码器不覆盖已存在的文件；界面要在派活之前就拦下，并说清是哪一段。
    ASSERT_TRUE(QDir(dir.path()).mkpath(QStringLiteral("taken_parts")));
    QFile blocker(dir.filePath(QStringLiteral("taken_parts/taken_part1.mp4")));
    ASSERT_TRUE(blocker.open(QIODevice::WriteOnly));
    blocker.write("already here");
    blocker.close();

    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerSplitExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerSplitStatusLabel"));
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);

    exportButton->click();
    hydrocap::test::pumpEvents();

    EXPECT_EQ(factory.createCount(), 0);
    EXPECT_TRUE(status->text().contains(QStringLiteral("已存在"))) << status->text().toStdString();

    page.close();
}

TEST(HydrocapGuiPlayer, JoinExportSendsSegmentsInListOrder)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("first.mp4")).isEmpty());
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("second.mp4")).isEmpty());

    auto* addCurrent = page.findChild<QPushButton*>(QStringLiteral("playerJoinAddCurrentButton"));
    auto* joinList = page.findChild<QListWidget*>(QStringLiteral("playerJoinList"));
    auto* output = page.findChild<QLineEdit*>(QStringLiteral("playerJoinOutputEdit"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerJoinExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerJoinStatusLabel"));
    ASSERT_NE(addCurrent, nullptr);
    ASSERT_NE(joinList, nullptr);
    ASSERT_NE(output, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);

    // 当前播放的是 second.mp4；先加它、再把 first.mp4 加进来，顺序就该是 [second, first]。
    addCurrent->click();
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("first.mp4")).isEmpty());
    addCurrent->click();
    ASSERT_EQ(joinList->count(), 2);

    // 默认输出名跟着第一段走，落在同一目录。
    EXPECT_EQ(QFileInfo(output->text()).fileName(), QStringLiteral("second_joined.mp4"));

    exportButton->click();

    // 合并按钮在任务期间也保持着可点（取消入口），所以等状态栏结论，不等按钮。
    ASSERT_TRUE(hydrocap::test::spinUntil(
        [&status] { return status->text().contains(QStringLiteral("已合并 2 段")); }, 4000))
        << "合并要真正落到拼接器上，结束后状态栏写出结论：" << status->text().toStdString();

    const std::vector<std::filesystem::path> segments = factory.joinSegments();
    ASSERT_EQ(segments.size(), 2U);
    EXPECT_EQ(QString::fromStdWString(segments[0].filename().wstring()),
              QStringLiteral("second.mp4"));
    EXPECT_EQ(QString::fromStdWString(segments[1].filename().wstring()),
              QStringLiteral("first.mp4"));
    EXPECT_EQ(QString::fromStdWString(factory.joinOutput().filename().wstring()),
              QStringLiteral("second_joined.mp4"));
    EXPECT_TRUE(status->text().contains(QStringLiteral("已合并 2 段")))
        << status->text().toStdString();

    page.close();
}

/**
 * @brief 合并任务中取消：已经写出的产物必须被删掉。
 *
 * 这是整个界面里唯一会删除用户文件的地方（见 startJoinExport 的 join lambda）；拼接器
 * 没有取消回调，所以页面在 join 成功返回之后才检查取消位、再 remove 产物。假拼接器
 * 先落盘、再阻塞到测试放行，正好复现"用户点取消时文件已经写完"。
 */
TEST(HydrocapGuiPlayer, CancelJoinRemovesTheOutputFile)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    factory.setBlockJoinUntilCancelled(true);
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("first.mp4")).isEmpty());
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("second.mp4")).isEmpty());

    auto* addCurrent = page.findChild<QPushButton*>(QStringLiteral("playerJoinAddCurrentButton"));
    auto* joinList = page.findChild<QListWidget*>(QStringLiteral("playerJoinList"));
    auto* output = page.findChild<QLineEdit*>(QStringLiteral("playerJoinOutputEdit"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerJoinExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerJoinStatusLabel"));
    auto* toggle = page.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(addCurrent, nullptr);
    ASSERT_NE(joinList, nullptr);
    ASSERT_NE(output, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);
    ASSERT_NE(toggle, nullptr);

    // 当前是 second.mp4：先加它、再打开 first.mp4 加进来，清单 [second, first]。
    addCurrent->click();
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("first.mp4")).isEmpty());
    addCurrent->click();
    ASSERT_EQ(joinList->count(), 2);

    const QString outputPath = output->text();
    ASSERT_FALSE(outputPath.isEmpty());
    exportButton->click();

    ASSERT_TRUE(hydrocap::test::spinUntil([&factory] { return factory.joinCalled(); }, 2000))
        << "点了合并，拼接器应该被调起来";
    // 假拼接器先写产物、再阻塞：等文件真的出现，才算复现"写完才被取消"。
    ASSERT_TRUE(hydrocap::test::spinUntil(
        [&outputPath] { return QFileInfo::exists(outputPath); }, 2000))
        << "前提：拼接器已经把半成品写到磁盘";
    ASSERT_EQ(exportButton->text(), QStringLiteral("取消导出"));

    // 再点一次同一个按钮 = 取消；页面把取消位置 true，但不 join 线程。
    exportButton->click();
    factory.releaseBlockedJoin();

    ASSERT_TRUE(hydrocap::test::spinUntil(
        [&status] { return status->text().contains(QStringLiteral("已取消")); }, 4000))
        << "取消结束要把结论写进状态栏：" << status->text().toStdString();

    EXPECT_FALSE(QFileInfo::exists(outputPath))
        << "取消不能留下半成品：这条路径是全项目唯一删除用户文件的地方";
    EXPECT_FALSE(status->text().contains(QStringLiteral("已合并")))
        << "取消不能报成合并成功";
    EXPECT_EQ(exportButton->text(), QStringLiteral("合并"));
    EXPECT_TRUE(exportButton->isEnabled()) << "取消后控件要恢复可用";
    EXPECT_TRUE(toggle->isEnabled()) << "「剪辑」开关也要恢复";
    for (const QString& text : dismisser.closedTexts()) {
        EXPECT_FALSE(text.contains(QStringLiteral("合并失败")))
            << "取消不该弹错误框：" << text.toStdString();
    }

    page.close();
}

/**
 * @brief 点了取消之后，状态栏必须一直停在"正在取消…"，不能被轮询改写回"合并中…"。
 *
 * 取消只在后端的检查点上生效（包、段），用户点完到真正停下之间有一段真空档。这段时间
 * 里 100 ms 的 `onEditPoll()` 若照旧按 job 刷"导出中 N%"/"合并中…"，用户看到的就是
 * "点了取消没反应"，于是反复点、最后以为按钮坏了。这条用例用假拼接器把任务钉在
 * "已经点了取消、还没返回"的窗口里，断言这段真空档里的文案。
 */
TEST(HydrocapGuiPlayer, CancellingKeepsTheCancellingStatusUntilTheWorkerStops)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    factory.setBlockJoinUntilCancelled(true);
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("first.mp4")).isEmpty());
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("second.mp4")).isEmpty());

    auto* addCurrent = page.findChild<QPushButton*>(QStringLiteral("playerJoinAddCurrentButton"));
    auto* joinList = page.findChild<QListWidget*>(QStringLiteral("playerJoinList"));
    auto* output = page.findChild<QLineEdit*>(QStringLiteral("playerJoinOutputEdit"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerJoinExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerJoinStatusLabel"));
    ASSERT_NE(addCurrent, nullptr);
    ASSERT_NE(joinList, nullptr);
    ASSERT_NE(output, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);

    addCurrent->click();
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("first.mp4")).isEmpty());
    addCurrent->click();
    ASSERT_EQ(joinList->count(), 2);
    ASSERT_FALSE(output->text().isEmpty());
    exportButton->click();

    ASSERT_TRUE(hydrocap::test::spinUntil([&factory] { return factory.joinCalled(); }, 2000))
        << "点了合并，拼接器应该被调起来";
    ASSERT_EQ(exportButton->text(), QStringLiteral("取消导出"))
        << "前提：任务还在跑，按钮是取消入口";

    // 点取消：任务此刻仍阻塞在拼接器里，正是"取消已登记、尚未停下"的真空档。
    exportButton->click();
    ASSERT_EQ(status->text(), QStringLiteral("正在取消…"))
        << "点下取消的当场就要给出登记反馈：" << status->text().toStdString();

    // 刻意转足事件循环，让 100 ms 的轮询至少跑过几轮：它不该把这行文案改写掉。
    for (int round = 0; round < 4; ++round) {
        hydrocap::test::pumpEvents(2);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    EXPECT_EQ(status->text(), QStringLiteral("正在取消…"))
        << "轮询不能覆盖取消反馈，否则用户会以为取消没生效：" << status->text().toStdString();
    EXPECT_FALSE(status->text().contains(QStringLiteral("合并中")))
        << "取消登记之后不能再报进行中：" << status->text().toStdString();

    // 放行之后仍然按取消收尾，不留半成品。
    const QString outputPath = output->text();
    factory.releaseBlockedJoin();
    ASSERT_TRUE(hydrocap::test::spinUntil(
        [&status] { return status->text().contains(QStringLiteral("已取消")); }, 4000))
        << "取消结束要把结论写进状态栏：" << status->text().toStdString();
    EXPECT_FALSE(QFileInfo::exists(outputPath))
        << "取消不能留下半成品：这条路径是全项目唯一删除用户文件的地方";

    page.close();
}

/**
 * @brief 换文件时旧任务必须收掉：否则旧 request 的结论会写回新文件的这一页。
 *
 * docs/02 §7.3 要求"换文件先 cancel + join 再动控件"，而 openFile() 以前不处理正在跑的
 * 编辑任务：旧产物跑完后状态栏会变成"已导出：old_trim.mp4"，历史列表还会选中旧产物，
 * 用户看到的是新文件"刚导出成功"。
 */
TEST(HydrocapGuiPlayer, SwitchingFilesCancelsTheRunningTrimExport)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    factory.setBlockUntilCancelled(true);
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("old.mp4")).isEmpty());

    auto* begin = page.findChild<QSpinBox*>(QStringLiteral("playerTrimBeginSpin"));
    auto* end = page.findChild<QSpinBox*>(QStringLiteral("playerTrimEndSpin"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerTrimExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerTrimStatusLabel"));
    auto* toggle = page.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(begin, nullptr);
    ASSERT_NE(end, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);
    ASSERT_NE(toggle, nullptr);

    allowTrimRange(begin, end);
    begin->setValue(0);
    end->setValue(1500);
    exportButton->click();
    ASSERT_TRUE(hydrocap::test::spinUntil([&factory] { return factory.transcodeCalled(); }, 2000))
        << "点了导出，转码器应该被调起来";

    // 换文件：旧任务还阻塞在取消位上，openFile() 必须先 cancel + join 再复位控件。
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("new.mp4")).isEmpty());

    EXPECT_EQ(exportButton->text(), QStringLiteral("导出片段"));
    EXPECT_TRUE(exportButton->isEnabled()) << "旧任务收掉后导出按钮要恢复可用";
    EXPECT_TRUE(toggle->isEnabled()) << "「剪辑」开关也要恢复";
    EXPECT_EQ(status->text(), QStringLiteral("已切换文件，导出已取消"))
        << "取消提示写在复位之后，且旧任务的「已导出」不能串到新文件头上："
        << status->text().toStdString();
    EXPECT_EQ(factory.createCount(), 1) << "取消不是重新开始，不该再要一个转码器";

    page.close();
}

/**
 * @brief 再打开"正在播的这一份"不是换文件，不能拿它取消正在跑的导出。
 *
 * `openFile()` 以前对每条路径都当作"换文件"处理：双击历史里正在播的那条，会把正在跑的
 * 导出就地 abort 掉，状态栏写成"已切换文件，导出已取消"——用户既没换文件，也没点取消。
 */
TEST(HydrocapGuiPlayer, ReopeningTheSameFileDoesNotCancelTheExport)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    // 让任务停在取消位上：只有"还在跑"，才能看出同文件的二次打开有没有把它收掉。
    factory.setBlockUntilCancelled(true);
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    const QString path = openFakeRecording(page, dir, QStringLiteral("same.mp4"));
    ASSERT_FALSE(path.isEmpty());

    auto* begin = page.findChild<QSpinBox*>(QStringLiteral("playerTrimBeginSpin"));
    auto* end = page.findChild<QSpinBox*>(QStringLiteral("playerTrimEndSpin"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerTrimExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerTrimStatusLabel"));
    ASSERT_NE(begin, nullptr);
    ASSERT_NE(end, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);

    allowTrimRange(begin, end);
    begin->setValue(0);
    end->setValue(1500);
    exportButton->click();
    ASSERT_TRUE(hydrocap::test::spinUntil([&factory] { return factory.transcodeCalled(); }, 2000))
        << "点了导出，转码器应该被调起来";
    ASSERT_TRUE(status->text().contains(QStringLiteral("导出中")))
        << "先确认任务真的在跑：" << status->text().toStdString();

    // 同一个路径再打开一次：走的是"同文件短路"，任务与状态栏都不该被动到。
    page.openFile(path);
    hydrocap::test::pumpEvents();

    EXPECT_FALSE(status->text().contains(QStringLiteral("已取消")))
        << "同文件重开不是取消，状态栏不能写取消提示：" << status->text().toStdString();
    EXPECT_TRUE(status->text().contains(QStringLiteral("导出中")))
        << "任务还在跑，状态栏就该继续报进度：" << status->text().toStdString();
    EXPECT_EQ(exportButton->text(), QStringLiteral("取消导出"))
        << "导出仍在进行，按钮应当还是取消入口";
    EXPECT_EQ(factory.createCount(), 1) << "同文件重开不该重起任务";
    // 顺带钉住"短路不等于提前返回半个状态"：页面依旧挂在这次导出上。
    EXPECT_FALSE(hydrocap::gui::HydrocapPlayerPageTestAccess::editFinished(page))
        << "阻塞中的任务不该被判成已完成";

    page.close();
}

/**
 * @brief 任务已经跑完、只差一次轮询时换文件，结论必须保留而不是写成"已取消"。
 *
 * 轮询间隔 100 ms，线程跑完到这个窗口之间有一个真空档。以前 `openFile()` 只看
 * `m_editJob != None` 就调 `abortEditJob()`：产物早就落了盘，状态栏却写"已切换文件，
 * 导出已取消"（事实错误），而且跳过了 `finishTrimResult()` 里的重扫——同目录换文件只
 * 调 `selectCurrentInPlaylist()`，用户在新文件下找不到刚导出的那个文件。
 *
 * 这里刻意不转事件循环：一转，`onEditPoll()` 就先把任务收掉了，那个窗口也就没了。
 */
TEST(HydrocapGuiPlayer, SwitchingFilesAfterTheExportFinishedKeepsItsResult)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    // 不阻塞（默认）+ 让产物真的落盘：历史列表只列真实存在的文件，"重扫过"才看得出来。
    factory.setMaterializeTranscodeOutput(true);
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    page.setRecordingsDirectory(dir.path());
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("old.mp4")).isEmpty());

    auto* begin = page.findChild<QSpinBox*>(QStringLiteral("playerTrimBeginSpin"));
    auto* end = page.findChild<QSpinBox*>(QStringLiteral("playerTrimEndSpin"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerTrimExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerTrimStatusLabel"));
    auto* playlist = page.findChild<QListWidget*>(QStringLiteral("playerPlaylist"));
    ASSERT_NE(begin, nullptr);
    ASSERT_NE(end, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);
    ASSERT_NE(playlist, nullptr);

    allowTrimRange(begin, end);
    begin->setValue(0);
    end->setValue(1500);
    exportButton->click();

    // 忙等线程跑完，绝不 processEvents：轮询一定还没跑过，这正是要测的窗口。
    ASSERT_TRUE(waitWithoutPumping([&page] {
        return hydrocap::gui::HydrocapPlayerPageTestAccess::editFinished(page);
    })) << "假转码器不阻塞，任务应当很快结束";

    const QString newPath = dir.filePath(QStringLiteral("new.mp4"));
    {
        QFile file(newPath);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        file.write("not a real video");
    }
    // 同样不 pump：openFakeRecording() 里的 pumpEvents() 会先把轮询跑掉。
    page.openFile(newPath);

    EXPECT_FALSE(status->text().contains(QStringLiteral("已取消")))
        << "任务已经成功，换文件不能把它报成取消：" << status->text().toStdString();
    EXPECT_TRUE(status->text().isEmpty())
        << "上一份的结论由 openFile() 清掉，不该留到新文件上："
        << status->text().toStdString();
    EXPECT_EQ(exportButton->text(), QStringLiteral("导出片段")) << "任务收掉后按钮要复位";
    EXPECT_TRUE(exportButton->isEnabled());

    // 关键一步：产物必须已经出现在历史里。同目录换文件只改选中、不重扫，
    // 能不能列出来完全取决于换文件之前有没有跑过 finishTrimResult()。
    const QString produced = dir.filePath(QStringLiteral("old_trim.mp4"));
    ASSERT_TRUE(QFileInfo::exists(produced)) << "假转码器应该把产物写到磁盘上";
    bool listed = false;
    for (int row = 0; row < playlist->count(); ++row) {
        if (playlist->item(row)->text().contains(QStringLiteral("old_trim.mp4"))) {
            listed = true;
            break;
        }
    }
    EXPECT_TRUE(listed) << "已完成的导出必须先收尾（含重扫历史），再切文件";

    hydrocap::test::pumpEvents();
    EXPECT_FALSE(status->text().contains(QStringLiteral("已取消")))
        << "补跑一次事件循环也不该冒出取消提示：" << status->text().toStdString();

    page.close();
}

/**
 * @brief 合并产物落在录制目录里时，历史列表必须能列出它——`.mov` 也是合并页允许的格式。
 *
 * 列表过滤器原本只有 mp4/mkv/avi/flv/wav。合并页允许把产物写成 `.mov`，而
 * `finishSplitOrJoinResult()` 在"输出目录 == 录制目录"时会重扫并选中产物；过滤器漏掉
 * `.mov`，用户看到的就是"合并成功、历史里却找不到"。
 */
TEST(HydrocapGuiPlayer, JoinedMovInTheRecordingsDirectoryShowsUpInHistory)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    // 让假拼接器把产物真的写到磁盘上：历史列表只列真实存在的文件。
    factory.setMaterializeJoinOutput(true);
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    page.setRecordingsDirectory(dir.path());
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("first.mp4")).isEmpty());
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("second.mp4")).isEmpty());

    auto* addCurrent = page.findChild<QPushButton*>(QStringLiteral("playerJoinAddCurrentButton"));
    auto* joinList = page.findChild<QListWidget*>(QStringLiteral("playerJoinList"));
    auto* output = page.findChild<QLineEdit*>(QStringLiteral("playerJoinOutputEdit"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerJoinExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerJoinStatusLabel"));
    auto* playlist = page.findChild<QListWidget*>(QStringLiteral("playerPlaylist"));
    ASSERT_NE(addCurrent, nullptr);
    ASSERT_NE(joinList, nullptr);
    ASSERT_NE(output, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);
    ASSERT_NE(playlist, nullptr);

    // 当前播放的是 second.mp4；加它、再加 first.mp4，产物落在录制目录里。
    addCurrent->click();
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("first.mp4")).isEmpty());
    addCurrent->click();
    ASSERT_EQ(joinList->count(), 2);

    const QString outputPath = dir.filePath(QStringLiteral("second_joined.mov"));
    output->setText(outputPath);
    exportButton->click();
    ASSERT_TRUE(hydrocap::test::spinUntil(
        [&status] { return status->text().contains(QStringLiteral("已合并 2 段")); }, 4000))
        << "合并要真的跑完：" << status->text().toStdString();
    ASSERT_TRUE(QFileInfo::exists(outputPath)) << "假拼接器应该把产物写到磁盘上";

    bool listed = false;
    for (int row = 0; row < playlist->count(); ++row) {
        if (playlist->item(row)->text().contains(QStringLiteral("second_joined.mov"))) {
            listed = true;
            break;
        }
    }
    EXPECT_TRUE(listed) << "合并产物落在录制目录里，历史列表就该列出它（包括 .mov）";
    ASSERT_NE(playlist->currentItem(), nullptr);
    EXPECT_TRUE(playlist->currentItem()->text().contains(QStringLiteral("second_joined.mov")))
        << "重扫之后还要把它选中：" << playlist->currentItem()->text().toStdString();

    page.close();
}

TEST(HydrocapGuiPlayer, JoinExportNeedsAtLeastTwoSegments)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("solo.mp4")).isEmpty());

    auto* addCurrent = page.findChild<QPushButton*>(QStringLiteral("playerJoinAddCurrentButton"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerJoinExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerJoinStatusLabel"));
    ASSERT_NE(addCurrent, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);

    addCurrent->click();
    exportButton->click();
    hydrocap::test::pumpEvents();

    EXPECT_EQ(factory.joinerCount(), 0) << "一段拼不起来，不该去要拼接器";
    EXPECT_TRUE(status->text().contains(QStringLiteral("至少需要两段")))
        << status->text().toStdString();

    page.close();
}

TEST(HydrocapGuiPlayer, JoinFailureForMismatchedCodecsIsExplainedInChinese)
{
    // 两段编码参数不一致时，拼接器返回 InvalidArgument，message 是英文内部串
    // （"segment frame rate differs at stream 0"）。这句是给日志看的，绝不能原样
    // 甩到状态栏上——用户看到一句英文技术串，既不知道发生了什么，也不知道下一步做什么。
    //
    // 这条用例钉两件事：
    //   1. 状态栏里出现一句中文的、能指导操作的话；
    //   2. 那句英文内部串**不**出现在用户可见的位置。
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    factory.setJoinError(hydrocap::HydrocapErrorCode::InvalidArgument);
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("a.mp4")).isEmpty());
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("b.mp4")).isEmpty());

    auto* addCurrent = page.findChild<QPushButton*>(QStringLiteral("playerJoinAddCurrentButton"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerJoinExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerJoinStatusLabel"));
    ASSERT_NE(addCurrent, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);

    addCurrent->click();
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("a.mp4")).isEmpty());
    addCurrent->click();
    ASSERT_EQ(factory.joinerCount(), 0) << "前提：导出前还没要过拼接器";

    exportButton->click();

    ASSERT_TRUE(hydrocap::test::spinUntil(
        [&status] { return status->text().contains(QStringLiteral("合并失败")); }, 4000))
        << "状态栏必须写出失败结论：" << status->text().toStdString();

    const QString text = status->text();
    EXPECT_TRUE(text.contains(QStringLiteral("编码参数不一致"))) << text.toStdString();
    EXPECT_FALSE(text.contains(QStringLiteral("segment frame rate differs")))
        << "英文内部串不该出现在界面上：" << text.toStdString();

    // 失败时不能有任何产物残留：页面在失败分支里清掉 m_editOutputs，
    // 否则下一次合并会拿上一次的旧列表去重扫历史。
    EXPECT_FALSE(std::filesystem::exists(factory.joinOutput()))
        << "失败分支不得留下半成品：" << factory.joinOutput().string();

    page.close();
}

TEST(HydrocapGuiPlayer, JoinExportRejectsANonVideoOutputExtension)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    HydrocapFakePostProcessFactory factory;
    [[maybe_unused]] HydrocapAutoDismissModal dismisser;

    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("one.mp4")).isEmpty());
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("two.mp4")).isEmpty());

    auto* addCurrent = page.findChild<QPushButton*>(QStringLiteral("playerJoinAddCurrentButton"));
    auto* output = page.findChild<QLineEdit*>(QStringLiteral("playerJoinOutputEdit"));
    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerJoinExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerJoinStatusLabel"));
    ASSERT_NE(addCurrent, nullptr);
    ASSERT_NE(output, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);

    addCurrent->click();
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("one.mp4")).isEmpty());
    addCurrent->click();
    output->setText(dir.filePath(QStringLiteral("out.txt")));

    exportButton->click();
    hydrocap::test::pumpEvents();

    EXPECT_EQ(factory.joinerCount(), 0);
    EXPECT_TRUE(status->text().contains(QStringLiteral("必须是 .mp4")))
        << status->text().toStdString();

    page.close();
}

/**
 * @brief 用真 ffmpeg 造一段 6 秒带声音的样片。
 * @return 成功时文件可播放；ffmpeg 不在或命令失败返回 false。
 */
bool makeRealClip(const QString& ffmpeg, const QString& path, QString* error)
{
    QProcess process;
    process.start(ffmpeg, {QStringLiteral("-v"), QStringLiteral("error"),
                           QStringLiteral("-y"),
                           QStringLiteral("-f"), QStringLiteral("lavfi"),
                           QStringLiteral("-i"), QStringLiteral("testsrc2=size=320x240:rate=30"),
                           QStringLiteral("-f"), QStringLiteral("lavfi"),
                           QStringLiteral("-i"), QStringLiteral("sine=frequency=440:sample_rate=48000"),
                           QStringLiteral("-t"), QStringLiteral("6"),
                           QStringLiteral("-c:v"), QStringLiteral("mpeg4"),
                           QStringLiteral("-q:v"), QStringLiteral("5"),
                           QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"),
                           QStringLiteral("-c:a"), QStringLiteral("aac"),
                           path});
    if (!process.waitForFinished(120000)) {
        if (error != nullptr) *error = QStringLiteral("ffmpeg 造样片超时");
        return false;
    }
    if (process.exitCode() != 0) {
        if (error != nullptr) {
            *error = QString::fromLocal8Bit(process.readAllStandardError());
        }
        return false;
    }
    return QFileInfo::exists(path);
}

/** @brief ffprobe 取容器时长（秒，字符串）；失败返回空。 */
QString probeDuration(const QString& ffprobe, const QString& path)
{
    QProcess process;
    process.start(ffprobe, {QStringLiteral("-v"), QStringLiteral("error"),
                            QStringLiteral("-show_entries"), QStringLiteral("format=duration"),
                            QStringLiteral("-of"), QStringLiteral("default=nw=1:nk=1"), path});
    if (!process.waitForFinished(15000) || process.exitCode() != 0) {
        return {};
    }
    return QString::fromLocal8Bit(process.readAllStandardOutput()).trimmed();
}

/** @brief ffprobe 看有没有音频流——拆分/合并都不能把声音弄丢。 */
bool hasAudioStream(const QString& ffprobe, const QString& path)
{
    QProcess process;
    process.start(ffprobe, {QStringLiteral("-v"), QStringLiteral("error"),
                            QStringLiteral("-select_streams"), QStringLiteral("a"),
                            QStringLiteral("-show_entries"), QStringLiteral("stream=index"),
                            QStringLiteral("-of"), QStringLiteral("csv=p=0"), path});
    if (!process.waitForFinished(15000) || process.exitCode() != 0) {
        return false;
    }
    return !QString::fromLocal8Bit(process.readAllStandardOutput()).trimmed().isEmpty();
}

TEST(HydrocapGuiPlayer, EditorWorkspacePreviewsAndExportsAnEffect)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    const QString diagnosticSource = qEnvironmentVariable("HYDROCAP_EDITOR_DIAGNOSTIC_SOURCE");
    if (ffmpeg.isEmpty() && diagnosticSource.isEmpty()) {
        GTEST_SKIP() << "ffmpeg.exe is required for the editor integration test";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString source = diagnosticSource.isEmpty()
        ? dir.filePath(QStringLiteral("中文录制 % # source.mp4"))
        : QFileInfo(diagnosticSource).absoluteFilePath();
    if (diagnosticSource.isEmpty()) {
        QString error;
        ASSERT_TRUE(makeRealClip(ffmpeg, source, &error)) << error.toStdString();
    }

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(QFileInfo(source).absolutePath());
    recordings.openFile(source);
    auto* listPlayer = recordings.findChild<QMediaPlayer*>();
    ASSERT_NE(listPlayer, nullptr);
    const auto hasFrame = [](QMediaPlayer* decoder) {
        return decoder->videoSink() && decoder->videoSink()->videoFrame().isValid();
    };
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return hasFrame(listPlayer); }, 8000))
        << listPlayer->errorString().toStdString();
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto& editor = *editorWindow;
    auto* preview = editor.findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* effects = editor.findChild<QListWidget*>(QStringLiteral("editorEffectLibrary"));
    auto* exportButton = editor.findChild<QPushButton*>(QStringLiteral("editorExport"));
    auto* media = editor.findChild<QMediaPlayer*>();
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(effects, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(media, nullptr);
    ASSERT_EQ(media->source().toLocalFile(), source);
    ASSERT_EQ(media->error(), QMediaPlayer::NoError);
    ASSERT_TRUE(hydrocap::test::spinUntil([media] { return media->isSeekable(); }, 8000));
    // Opening the editor must show the first frame without pressing play.
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 8000))
        << "preview did not render the initial frame";
    // Auto-fit runs once after opening; restore the fixed zoom used by the coordinates below.
    if (auto* timelineZoom = editor.findChild<QSlider*>(QStringLiteral("editorTimelineZoom"))) {
        timelineZoom->setValue(86);
        hydrocap::test::pumpEvents();
    }
    auto* play = editor.findChild<QPushButton*>(QStringLiteral("editorPlay"));
    ASSERT_NE(play, nullptr);
    auto* backward = editor.findChild<QPushButton*>(QStringLiteral("editorSeekBackward"));
    auto* forward = editor.findChild<QPushButton*>(QStringLiteral("editorSeekForward"));
    auto* time = editor.findChild<QLabel*>(QStringLiteral("editorTime"));
    ASSERT_NE(backward, nullptr);
    ASSERT_NE(forward, nullptr);
    ASSERT_NE(time, nullptr);
    EXPECT_TRUE(play->text().isEmpty());
    EXPECT_FALSE(play->icon().isNull());
    const QString initialTime = time->text();
    forward->click();
    EXPECT_NE(time->text(), initialTime);
    backward->click();
    EXPECT_EQ(time->text(), initialTime);
    play->click();
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 8000))
        << media->errorString().toStdString();
    ASSERT_EQ(media->source().toLocalFile(), source);
    ASSERT_EQ(media->error(), QMediaPlayer::NoError);
    if (!diagnosticSource.isEmpty()) {
        // Exercise the entire original-media playback path. An automatic proxy switch fails this check.
        bool leftOriginal = false;
        QString errorText;
        const auto sourceConnection = QObject::connect(media, &QMediaPlayer::sourceChanged, &editor,
            [&](const QUrl& url) { leftOriginal |= url.toLocalFile() != source; });
        const auto errorConnection = QObject::connect(media, &QMediaPlayer::errorOccurred, &editor,
            [&](QMediaPlayer::Error error, const QString& message) {
                if (error != QMediaPlayer::NoError) {
                    errorText = message;
                }
            });
        const bool completed = hydrocap::test::spinUntil([&] {
            return leftOriginal || !errorText.isEmpty()
                || (media->duration() > 0 && media->position() >= media->duration() - 100);
        }, std::clamp<int>(int(media->duration() + 10000), 10000, 120000));
        QObject::disconnect(sourceConnection);
        QObject::disconnect(errorConnection);
        EXPECT_TRUE(completed) << "preview did not reach the end";
        EXPECT_FALSE(leftOriginal) << "preview switched to a substitute file";
        EXPECT_TRUE(errorText.isEmpty()) << errorText.toStdString();
        EXPECT_EQ(media->source().toLocalFile(), source);
        EXPECT_EQ(media->error(), QMediaPlayer::NoError);
        return;
    }
    const auto originalUrl = media->source();
    media->errorOccurred(QMediaPlayer::FormatError,
                         QStringLiteral("Invalid data found when processing input"));
    ASSERT_TRUE(hydrocap::test::spinUntil([media, originalUrl] {
        return media->source() != originalUrl && media->isSeekable()
            && media->error() == QMediaPlayer::NoError;
    }, 15000));
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 8000))
        << "position=" << media->position() << " duration=" << media->duration()
        << " state=" << int(media->playbackState()) << " status=" << int(media->mediaStatus())
        << " valid sink frame=" << media->videoSink()->videoFrame().isValid()
        << " error=" << media->errorString().toStdString();
    play->click();
    auto* track = editor.findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* split = editor.findChild<QPushButton*>(QStringLiteral("editorSplit"));
    auto* merge = editor.findChild<QPushButton*>(QStringLiteral("editorMerge"));
    ASSERT_NE(track, nullptr);
    ASSERT_NE(split, nullptr);
    ASSERT_NE(merge, nullptr);
    const auto seekOnRuler = [track](QPoint point) {
        QMouseEvent down(QEvent::MouseButtonPress, point, track->mapToGlobal(point),
                         Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(track, &down);
        QMouseEvent up(QEvent::MouseButtonRelease, point, track->mapToGlobal(point),
                       Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(track, &up);
    };
    seekOnRuler(QPoint(151, 12));
    split->click();
    merge->click();
    seekOnRuler(QPoint(108, 12));
    auto* addTrack = editor.findChild<QPushButton*>(QStringLiteral("editorAddTrack"));
    auto* scroll = editor.findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* zoom = editor.findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    ASSERT_NE(addTrack, nullptr);
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(zoom, nullptr);
    const int originalHeight = track->minimumHeight();
    addTrack->click();
    EXPECT_GT(track->minimumHeight(), originalHeight);

    const auto dropEffect = [track](int kind, QPoint point) {
        QMimeData payload;
        payload.setData(QStringLiteral("application/x-hydrocap-effect"), QByteArray::number(kind));
        QDragEnterEvent enter(point, Qt::CopyAction, &payload, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &enter);
        QDropEvent drop(point, Qt::CopyAction, &payload, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &drop);
        return drop.isAccepted();
    };
    EXPECT_TRUE(dropEffect(1, QPoint(108, 95)));
    // 同轨道已占用时，新效果应自动落到下一条可用轨道，而不是被拒绝。
    EXPECT_TRUE(dropEffect(2, QPoint(108, 95)));

    const QPoint edge(110, 95);
    QMouseEvent hover(QEvent::MouseMove, edge, track->mapToGlobal(edge),
                      Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(track, &hover);
    EXPECT_EQ(track->cursor().shape(), Qt::SizeHorCursor);
    bool editMenuFound = false;
    QTimer::singleShot(0, track, [&] {
        if (auto* menu = track->findChild<QMenu*>()) {
            for (auto* action : menu->actions()) {
                editMenuFound |= action->text() == QStringLiteral("编辑效果…");
            }
            menu->close();
        }
    });
    QContextMenuEvent menuEvent(QContextMenuEvent::Mouse, edge, track->mapToGlobal(edge));
    QApplication::sendEvent(track, &menuEvent);
    EXPECT_TRUE(editMenuFound);

    bool clipSplitMenuFound = false;
    QTimer::singleShot(0, track, [&] {
        if (auto* menu = track->findChild<QMenu*>()) {
            for (auto* action : menu->actions()) {
                clipSplitMenuFound |= action->text() == QStringLiteral("在此剪开");
            }
            menu->close();
        }
    });
    const QPoint clipMenuPoint(150, 50);
    QContextMenuEvent clipMenuEvent(QContextMenuEvent::Mouse, clipMenuPoint,
                                    track->mapToGlobal(clipMenuPoint));
    QApplication::sendEvent(track, &clipMenuEvent);
    EXPECT_TRUE(clipSplitMenuFound);

    const auto wheel = [track](int amount, Qt::KeyboardModifiers modifiers) {
        const QPoint at(240, 35);
        QWheelEvent event(at, track->mapToGlobal(at), {}, QPoint(0, amount),
                          Qt::NoButton, modifiers, Qt::NoScrollPhase, false);
        QApplication::sendEvent(track, &event);
    };
    const int initialZoom = zoom->value();
    wheel(1200, Qt::ControlModifier);
    EXPECT_GT(zoom->value(), initialZoom);
    hydrocap::test::pumpEvents();
    EXPECT_GT(scroll->horizontalScrollBar()->maximum(), 0);
    const qint64 anchorMs = qRound64((240.0 - 108.0) * 1000.0 / initialZoom);
    const int expectedOffset = 108 + int(qRound64(anchorMs * zoom->value() / 1000.0)) - 240;
    EXPECT_EQ(scroll->horizontalScrollBar()->value(), expectedOffset);
    scroll->horizontalScrollBar()->setValue(0);
    wheel(-120, Qt::ShiftModifier);
    EXPECT_GT(scroll->horizontalScrollBar()->value(), 0);
    zoom->setValue(initialZoom);
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();

    // Hovering a block must paint a highlight, not only change the cursor.
    const QPoint clearPoint(700, 400);
    QMouseEvent clearHover(QEvent::MouseMove, clearPoint, track->mapToGlobal(clearPoint),
                           Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(track, &clearHover);
    const QImage plainTrack = track->grab().toImage();
    const QPoint bodyPoint(150, 95);
    QMouseEvent bodyHover(QEvent::MouseMove, bodyPoint, track->mapToGlobal(bodyPoint),
                          Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(track, &bodyHover);
    EXPECT_EQ(track->cursor().shape(), Qt::ArrowCursor);
    EXPECT_NE(track->grab().toImage(), plainTrack);

    // With both effects removed, inserting the focus effect changes the actual monitor image.
    auto* remove = editor.findChild<QPushButton*>(QStringLiteral("editorDeleteSelection"));
    ASSERT_NE(remove, nullptr);
    seekOnRuler(QPoint(118, 95));
    remove->click();
    seekOnRuler(QPoint(118, 140));
    remove->click();
    const QPoint insideFocus(108 + qRound(0.3 * zoom->value()), 12);
    seekOnRuler(insideFocus);
    ASSERT_TRUE(hydrocap::test::spinUntil([media] { return media->position() >= 250; }, 4000));
    hydrocap::test::pumpEvents();
    const QImage before = preview->pixmap().toImage();
    seekOnRuler(QPoint(108, 12));
    effects->itemDoubleClicked(effects->item(1));
    seekOnRuler(insideFocus);
    ASSERT_TRUE(hydrocap::test::spinUntil([&] {
        return !preview->pixmap().isNull() && preview->pixmap().toImage() != before;
    }, 4000));
    const QImage after = preview->pixmap().toImage();
    ASSERT_EQ(after.size(), before.size());
    EXPECT_NE(after, before);

    const auto exportAndCheck = [&](int format, int scope, const QString& suffix, double duration) {
        const QString output = dir.filePath(QStringLiteral("edited.") + suffix);
        QTimer acceptDialogs;
        int stage = 0;
        QObject::connect(&acceptDialogs, &QTimer::timeout, &editor, [&] {
            auto* modal = QApplication::activeModalWidget();
            if (stage == 0 && modal && modal->windowTitle() == QStringLiteral("导出选项")) {
                auto* formatList = modal->findChild<QComboBox*>(QStringLiteral("editorExportFormat"));
                auto* scopeList = modal->findChild<QComboBox*>(QStringLiteral("editorExportScope"));
                if (formatList && scopeList) {
                    formatList->setCurrentIndex(format);
                    scopeList->setCurrentIndex(scope);
                    if (scope == 1) {
                        const auto fields = modal->findChildren<QDoubleSpinBox*>();
                        if (fields.size() == 2) {
                            fields[0]->setValue(0.25);
                            fields[1]->setValue(1.75);
                        }
                    }
                    ++stage;
                    modal->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
                }
            } else if (stage == 1) {
                if (auto* file = qobject_cast<QFileDialog*>(modal)) {
                    file->setDirectory(QFileInfo(output).absolutePath());
                    file->selectFile(output);
                    if (auto* nameEdit = file->findChild<QLineEdit*>(
                            QStringLiteral("fileNameEdit"))) {
                        nameEdit->setText(QFileInfo(output).fileName());
                    }
                    ++stage;
                    QMetaObject::invokeMethod(file, "accept", Qt::QueuedConnection);
                }
            }
        });
        acceptDialogs.start(20);
        QTimer modalDeadline;
        modalDeadline.setSingleShot(true);
        QObject::connect(&modalDeadline, &QTimer::timeout, &editor, [] {
            if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
                dialog->reject();
            }
        });
        modalDeadline.start(5000);
        exportButton->click();
        acceptDialogs.stop();
        modalDeadline.stop();
        ASSERT_EQ(stage, 2);
        ASSERT_TRUE(hydrocap::test::spinUntil([exportButton] {
            return exportButton->toolTip() == QStringLiteral("导出…");
        }, 45000));
        QStringList feedback;
        for (auto* label : editor.findChildren<QLabel*>()) {
            feedback.append(label->text());
        }
        ASSERT_TRUE(QFileInfo::exists(output)) << feedback.join(QLatin1Char(' ')).toStdString();
        const QString ffprobe = QFileInfo(ffmpeg).absoluteDir().filePath(QStringLiteral("ffprobe.exe"));
        if (QFileInfo::exists(ffprobe)) {
            EXPECT_NEAR(probeDuration(ffprobe, output).toDouble(), duration, 0.20);
            EXPECT_TRUE(hasAudioStream(ffprobe, output));
        }
    };
    ASSERT_NO_FATAL_FAILURE(exportAndCheck(0, 2, QStringLiteral("mp4"), 1.0));
    ASSERT_NO_FATAL_FAILURE(exportAndCheck(1, 0, QStringLiteral("mkv"), 6.0));
    ASSERT_NO_FATAL_FAILURE(exportAndCheck(2, 1, QStringLiteral("webm"), 1.5));

    // Dragging on the ruler must keep the playhead visible by scrolling automatically.
    zoom->setValue(600);
    hydrocap::test::pumpEvents();
    ASSERT_GT(scroll->horizontalScrollBar()->maximum(), 0);
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();
    {
        const QPoint from(200, 12);
        const QPoint to(1270, 12);
        QMouseEvent down(QEvent::MouseButtonPress, from, track->mapToGlobal(from),
                         Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &down);
        QMouseEvent move(QEvent::MouseMove, to, track->mapToGlobal(to),
                         Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &move);
        hydrocap::test::pumpEvents();
        EXPECT_GT(scroll->horizontalScrollBar()->value(), 0);
        QMouseEvent up(QEvent::MouseButtonRelease, to, track->mapToGlobal(to),
                       Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(track, &up);
    }
    zoom->setValue(initialZoom);
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();

    // Trimming the left edge must move the clip start while keeping its right edge fixed.
    seekOnRuler(QPoint(108, 12));
    {
        const QPoint from(108, 50);
        const QPoint to(194, 50);
        QMouseEvent down(QEvent::MouseButtonPress, from, track->mapToGlobal(from),
                         Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &down);
        QMouseEvent move(QEvent::MouseMove, to, track->mapToGlobal(to),
                         Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &move);
        QMouseEvent up(QEvent::MouseButtonRelease, to, track->mapToGlobal(to),
                       Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(track, &up);
    }
    hydrocap::test::pumpEvents();
    ASSERT_NO_FATAL_FAILURE(exportAndCheck(0, 0, QStringLiteral("trim.mp4"), 6.0));

    // Scissors mode cuts at the position where the drag is released.
    auto* selectTool = editor.findChild<QPushButton*>(QStringLiteral("editorSelectTool"));
    auto* scissorsTool = editor.findChild<QPushButton*>(QStringLiteral("editorScissorsTool"));
    ASSERT_NE(selectTool, nullptr);
    ASSERT_NE(scissorsTool, nullptr);
    scissorsTool->click();
    {
        const QPoint from(237, 50);
        const QPoint to(280, 50);
        QMouseEvent down(QEvent::MouseButtonPress, from, track->mapToGlobal(from),
                         Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &down);
        QMouseEvent move(QEvent::MouseMove, to, track->mapToGlobal(to),
                         Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &move);
        QMouseEvent up(QEvent::MouseButtonRelease, to, track->mapToGlobal(to),
                       Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(track, &up);
    }
    selectTool->click();
    seekOnRuler(QPoint(366, 50));
    remove->click();
    hydrocap::test::pumpEvents();
    ASSERT_NO_FATAL_FAILURE(exportAndCheck(0, 0, QStringLiteral("scissors.mp4"), 2.0));
}

TEST(HydrocapGuiPlayer, EditorTimelineInteractionRegressions)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg.exe is required for the editor interaction test";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString source = dir.filePath(QStringLiteral("interaction-source.mp4"));
    QString error;
    ASSERT_TRUE(makeRealClip(ffmpeg, source, &error)) << error.toStdString();

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(QFileInfo(source).absolutePath());
    recordings.openFile(source);
    auto* listPlayer = recordings.findChild<QMediaPlayer*>();
    ASSERT_NE(listPlayer, nullptr);
    const auto hasFrame = [](QMediaPlayer* decoder) {
        return decoder->videoSink() && decoder->videoSink()->videoFrame().isValid();
    };
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return hasFrame(listPlayer); }, 8000));
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto& editor = *editorWindow;

    auto* preview = editor.findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* track = editor.findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* scroll = editor.findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* zoom = editor.findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* effects = editor.findChild<QListWidget*>(QStringLiteral("editorEffectLibrary"));
    auto* addTrack = editor.findChild<QPushButton*>(QStringLiteral("editorAddTrack"));
    auto* remove = editor.findChild<QPushButton*>(QStringLiteral("editorDeleteSelection"));
    auto* selectTool = editor.findChild<QPushButton*>(QStringLiteral("editorSelectTool"));
    auto* scissorsTool = editor.findChild<QPushButton*>(QStringLiteral("editorScissorsTool"));
    auto* timeLabel = editor.findChild<QLabel*>(QStringLiteral("editorTime"));
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(track, nullptr);
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_NE(effects, nullptr);
    ASSERT_NE(addTrack, nullptr);
    ASSERT_NE(remove, nullptr);
    ASSERT_NE(selectTool, nullptr);
    ASSERT_NE(scissorsTool, nullptr);
    ASSERT_NE(timeLabel, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 8000));
    zoom->setValue(86);
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();

    const auto send = [track](QEvent::Type type, const QPoint& point,
                              Qt::MouseButton button, Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, track->mapToGlobal(point), button, buttons, Qt::NoModifier);
        QApplication::sendEvent(track, &event);
    };
    const auto pressRelease = [&](const QPoint& point) {
        send(QEvent::MouseButtonPress, point, Qt::LeftButton, Qt::LeftButton);
        send(QEvent::MouseButtonRelease, point, Qt::LeftButton, Qt::NoButton);
    };
    const auto drag = [&](const QPoint& from, const QPoint& to) {
        send(QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
        send(QEvent::MouseMove, to, Qt::NoButton, Qt::LeftButton);
        send(QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton);
    };
    const auto seekOnRuler = [&](const QPoint& point) { pressRelease(point); };
    const auto triggerMenu = [&](const QPoint& point, const QString& actionText) {
        bool found = false;
        QTimer::singleShot(0, track, [&] {
            if (auto* menu = track->findChild<QMenu*>()) {
                for (auto* action : menu->actions()) {
                    if (action->text() == actionText) {
                        found = true;
                        action->trigger();
                        break;
                    }
                }
                menu->close();
            }
        });
        QContextMenuEvent event(QContextMenuEvent::Mouse, point, track->mapToGlobal(point));
        QApplication::sendEvent(track, &event);
        return found;
    };

    const auto isEffectPurple = [](const QColor& color) {
        return color.red() >= 80 && color.red() <= 130
            && color.green() >= 60 && color.green() <= 110
            && color.blue() >= 140 && color.blue() <= 200;
    };
    const auto purpleAtRow = [track, &isEffectPurple](int y) {
        const QImage image = track->grab().toImage();
        const qreal dpr = image.devicePixelRatio();
        const int startX = qRound(108 * dpr);
        const int yPx = qRound(y * dpr);
        for (int x = startX; x < image.width(); ++x) {
            if (isEffectPurple(image.pixelColor(x, yPx))) {
                return true;
            }
        }
        return false;
    };

    // Removing a track must keep the active track pointing at the same remaining track.
    addTrack->click();
    addTrack->click();
    hydrocap::test::pumpEvents();
    pressRelease(QPoint(50, 140));
    hydrocap::test::pumpEvents();
    const int fullHeight = track->height();
    ASSERT_TRUE(triggerMenu(QPoint(50, 95), QStringLiteral("删除轨道")));
    hydrocap::test::pumpEvents();
    EXPECT_LT(track->height(), fullHeight);
    seekOnRuler(QPoint(108, 12));
    hydrocap::test::pumpEvents();
    effects->itemDoubleClicked(effects->item(0));
    hydrocap::test::pumpEvents();
    EXPECT_TRUE(purpleAtRow(95));
    EXPECT_FALSE(purpleAtRow(140));
    remove->click();
    hydrocap::test::pumpEvents();

    // Resizing the window must recompute how much height the timeline gets.
    for (int i = 0; i < 5; ++i) {
        addTrack->click();
    }
    hydrocap::test::pumpEvents();
    editor.resize(1320, 640);
    hydrocap::test::pumpEvents();
    const int compactHeight = scroll->height();
    editor.resize(1320, 940);
    hydrocap::test::pumpEvents();
    EXPECT_GT(scroll->height(), compactHeight);
    editor.resize(1320, 850);
    hydrocap::test::pumpEvents();
    pressRelease(QPoint(50, 95));
    hydrocap::test::pumpEvents();

    const auto purpleRange = [track, &isEffectPurple]() {
        const QImage image = track->grab().toImage();
        const qreal dpr = image.devicePixelRatio();
        const int startX = qRound(108 * dpr);
        const int yPx = qRound(95 * dpr);
        int first = -1;
        int last = -1;
        for (int x = startX; x < image.width(); ++x) {
            if (isEffectPurple(image.pixelColor(x, yPx))) {
                const int logicalX = qRound(x / dpr);
                if (first < 0) {
                    first = logicalX;
                }
                last = logicalX;
            }
        }
        return QPair<int, int>(first, last);
    };

    // Switching to scissors and dragging must not move a previously selected effect.
    seekOnRuler(QPoint(108, 12));
    hydrocap::test::pumpEvents();
    effects->itemDoubleClicked(effects->item(0));
    hydrocap::test::pumpEvents();
    pressRelease(QPoint(650, 50));
    hydrocap::test::pumpEvents();
    const auto initialPurple = purpleRange();
    ASSERT_GE(initialPurple.first, 108);
    ASSERT_LT(initialPurple.second, 220);
    pressRelease(QPoint(130, 95));
    hydrocap::test::pumpEvents();
    scissorsTool->click();
    hydrocap::test::pumpEvents();
    drag(QPoint(150, 50), QPoint(190, 50));
    hydrocap::test::pumpEvents();
    selectTool->click();
    hydrocap::test::pumpEvents();
    const auto afterScissors = purpleRange();
    EXPECT_EQ(afterScissors.first, initialPurple.first);
    EXPECT_EQ(afterScissors.second, initialPurple.second);
    pressRelease(QPoint(130, 95));
    hydrocap::test::pumpEvents();
    remove->click();
    hydrocap::test::pumpEvents();
    EXPECT_EQ(purpleRange().first, -1);
    EXPECT_TRUE(timeLabel->text().endsWith(QStringLiteral("/ 00:06.000")))
        << timeLabel->text().toStdString();

    // A narrow effect must be hit at its drawn minimum width, and its middle must not resize it.
    seekOnRuler(QPoint(108, 12));
    hydrocap::test::pumpEvents();
    effects->itemDoubleClicked(effects->item(0));
    hydrocap::test::pumpEvents();
    pressRelease(QPoint(130, 95));
    hydrocap::test::pumpEvents();
    drag(QPoint(192, 95), QPoint(117, 95));
    hydrocap::test::pumpEvents();
    zoom->setValue(12);
    hydrocap::test::pumpEvents();
    pressRelease(QPoint(110, 95));
    hydrocap::test::pumpEvents();
    remove->click();
    hydrocap::test::pumpEvents();
    EXPECT_EQ(purpleRange().first, -1);
    zoom->setValue(86);
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();

    // Pressing in an empty part of the material row must start scrubbing, not seek once.
    seekOnRuler(QPoint(108, 12));
    hydrocap::test::pumpEvents();
    drag(QPoint(650, 50), QPoint(500, 50));
    hydrocap::test::pumpEvents();
    EXPECT_TRUE(timeLabel->text().startsWith(QStringLiteral("00:04")))
        << timeLabel->text().toStdString();
}

TEST(HydrocapGuiPlayer, EditorEffectTrimClampsAtNeighborsAndKeepsResizingOutside)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString imagePath = dir.filePath(QStringLiteral("trim-edge.png"));
    QImage still(320, 180, QImage::Format_RGB32);
    still.fill(QColor("#2c7da0"));
    ASSERT_TRUE(still.save(imagePath));

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(dir.path());
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto* assets = editorWindow->findChild<QListWidget*>(QStringLiteral("editorMediaLibrary"));
    auto* effects = editorWindow->findChild<QListWidget*>(QStringLiteral("editorEffectLibrary"));
    auto* track = editorWindow->findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* zoom = editorWindow->findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* scroll = editorWindow->findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* timeLabel = editorWindow->findChild<QLabel*>(QStringLiteral("editorTime"));
    ASSERT_NE(assets, nullptr);
    ASSERT_NE(effects, nullptr);
    ASSERT_NE(track, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(timeLabel, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([assets] {
        return assets->count() == 1
            && !assets->item(0)->data(Qt::UserRole + 2).value<QImage>().isNull();
    }, 12000)) << "图片素材缩略图没有生成";
    assets->itemDoubleClicked(assets->item(0));
    ASSERT_TRUE(hydrocap::test::spinUntil([timeLabel] {
        return timeLabel->text().contains(QStringLiteral("/ 00:04.000"));
    }, 4000)) << "图片素材加入时间线后应得到 4 秒时长";

    QListWidgetItem* camera = nullptr;
    for (int i = 0; i < effects->count(); ++i) {
        if (effects->item(i)->data(Qt::UserRole).toInt() == 6) {
            camera = effects->item(i);
            break;
        }
    }
    ASSERT_NE(camera, nullptr);
    zoom->setValue(200);
    hydrocap::test::pumpEvents();
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();
    const QImage baseline = track->grab().toImage();
    const qreal dpr = baseline.devicePixelRatio();

    const auto send = [track](QEvent::Type type, const QPoint& point,
                              Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, track->mapToGlobal(point), Qt::LeftButton, buttons,
                          Qt::NoModifier);
        QApplication::sendEvent(track, &event);
    };
    const auto seekTo = [&](qint64 ms) {
        const int x = 108 + int(qRound64(ms * 200.0 / 1000.0));
        send(QEvent::MouseButtonPress, QPoint(x, 12), Qt::LeftButton);
        send(QEvent::MouseButtonRelease, QPoint(x, 12), Qt::NoButton);
        hydrocap::test::pumpEvents();
    };
    const auto changedAt = [&](int logicalX) {
        const QImage shot = track->grab().toImage();
        const int x = qRound(logicalX * shot.devicePixelRatio());
        const int y = qRound(95 * shot.devicePixelRatio());
        const QColor current = shot.pixelColor(x, y);
        const QColor before = baseline.pixelColor(x, y);
        return qAbs(current.red() - before.red()) + qAbs(current.green() - before.green())
            + qAbs(current.blue() - before.blue()) > 24;
    };
    const auto expectSingleEffect = [&](int x) {
        EXPECT_TRUE(changedAt(x)) << "x=" << x << " 应有完整的背景效果块";
    };
    const auto expectGap = [&](int x) {
        EXPECT_FALSE(changedAt(x)) << "x=" << x << " 应仍是两段效果之间的空白";
    };
    EXPECT_GT(dpr, 0.0);

    seekTo(0);
    effects->itemDoubleClicked(camera);
    hydrocap::test::pumpEvents();
    seekTo(1500);
    effects->itemDoubleClicked(camera);
    hydrocap::test::pumpEvents();

    // 200 px/s 下：第一段 [0,1000] 的右边界在 x=308，第二段左边界 [1500] 在 x=408。
    expectSingleEffect(250);
    expectGap(350);
    expectSingleEffect(500);

    // 抓住第一段右边界，一下拖进第二段内部：边界应停在 1500 ms，而不是拒绝并留下空隙。
    send(QEvent::MouseButtonPress, QPoint(306, 95), Qt::LeftButton);
    send(QEvent::MouseMove, QPoint(420, 95), Qt::LeftButton);
    hydrocap::test::pumpEvents();
    EXPECT_EQ(track->cursor().shape(), Qt::SizeHorCursor)
        << "拖到相邻效果上仍应处于长度调整状态，不能变成禁止图标";
    expectSingleEffect(350);
    send(QEvent::MouseButtonRelease, QPoint(420, 95), Qt::NoButton);
    hydrocap::test::pumpEvents();
    for (int x = 320; x < 400; x += 10) {
        expectSingleEffect(x);
    }

    // 把第一段右边缩短到 1210 ms，留下 290 ms 空隙；再用第二段左边界跨过空隙贴上去。
    send(QEvent::MouseButtonPress, QPoint(407, 95), Qt::LeftButton);
    send(QEvent::MouseMove, QPoint(349, 95), Qt::LeftButton);
    hydrocap::test::pumpEvents();
    EXPECT_EQ(track->cursor().shape(), Qt::SizeHorCursor);
    send(QEvent::MouseButtonRelease, QPoint(349, 95), Qt::NoButton);
    hydrocap::test::pumpEvents();
    expectGap(380);

    send(QEvent::MouseButtonPress, QPoint(408, 95), Qt::LeftButton);
    send(QEvent::MouseMove, QPoint(300, 95), Qt::LeftButton);
    hydrocap::test::pumpEvents();
    EXPECT_EQ(track->cursor().shape(), Qt::SizeHorCursor)
        << "向左拖入相邻块应夹在邻居边界上，而不是拒绝调整";
    expectSingleEffect(380);
    expectSingleEffect(360);
    send(QEvent::MouseButtonRelease, QPoint(300, 95), Qt::NoButton);
    hydrocap::test::pumpEvents();

    // 再缩短第一段产生空隙，把右边界快速拖到时间线控件外，仍应延长并贴紧第二段。
    send(QEvent::MouseButtonPress, QPoint(349, 95), Qt::LeftButton);
    send(QEvent::MouseMove, QPoint(300, 95), Qt::LeftButton);
    hydrocap::test::pumpEvents();
    send(QEvent::MouseButtonRelease, QPoint(300, 95), Qt::NoButton);
    hydrocap::test::pumpEvents();
    expectGap(330);

    const QPoint outside(track->width() + 200, 95);
    ASSERT_FALSE(track->rect().contains(outside));
    send(QEvent::MouseButtonPress, QPoint(300, 95), Qt::LeftButton);
    send(QEvent::MouseMove, outside, Qt::LeftButton);
    hydrocap::test::pumpEvents();
    EXPECT_EQ(track->cursor().shape(), Qt::SizeHorCursor)
        << "鼠标离开时间线范围后应继续边界调整，不能变成禁止图标";
    expectSingleEffect(330);
    EXPECT_FALSE(track->rect().contains(outside));
    send(QEvent::MouseButtonRelease, outside, Qt::NoButton);
    hydrocap::test::pumpEvents();
    expectSingleEffect(330);
}

TEST(HydrocapGuiPlayer, EditorGapAndExportRegressions)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg.exe is required for the editor gap test";
    }
    const QString ffprobe = QFileInfo(ffmpeg).absoluteDir().filePath(QStringLiteral("ffprobe.exe"));
    if (!QFileInfo::exists(ffprobe)) {
        GTEST_SKIP() << "ffprobe.exe is required for the editor gap test";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString source = dir.filePath(QStringLiteral("gap-source.mp4"));
    QString error;
    ASSERT_TRUE(makeRealClip(ffmpeg, source, &error)) << error.toStdString();

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(QFileInfo(source).absolutePath());
    recordings.openFile(source);
    auto* listPlayer = recordings.findChild<QMediaPlayer*>();
    ASSERT_NE(listPlayer, nullptr);
    const auto hasFrame = [](QMediaPlayer* decoder) {
        return decoder->videoSink() && decoder->videoSink()->videoFrame().isValid();
    };
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return hasFrame(listPlayer); }, 8000));
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto& editor = *editorWindow;

    auto* preview = editor.findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* track = editor.findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* scroll = editor.findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* zoom = editor.findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* effects = editor.findChild<QListWidget*>(QStringLiteral("editorEffectLibrary"));
    auto* exportButton = editor.findChild<QPushButton*>(QStringLiteral("editorExport"));
    auto* media = editor.findChild<QMediaPlayer*>();
    auto* play = editor.findChild<QPushButton*>(QStringLiteral("editorPlay"));
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(track, nullptr);
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_NE(effects, nullptr);
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(media, nullptr);
    ASSERT_NE(play, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 8000));
    zoom->setValue(86);
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();

    const auto send = [track](QEvent::Type type, const QPoint& point,
                              Qt::MouseButton button, Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, track->mapToGlobal(point), button, buttons, Qt::NoModifier);
        QApplication::sendEvent(track, &event);
    };
    const auto pressRelease = [&](const QPoint& point) {
        send(QEvent::MouseButtonPress, point, Qt::LeftButton, Qt::LeftButton);
        send(QEvent::MouseButtonRelease, point, Qt::LeftButton, Qt::NoButton);
    };
    const auto drag = [&](const QPoint& from, const QPoint& to) {
        send(QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
        send(QEvent::MouseMove, to, Qt::NoButton, Qt::LeftButton);
        send(QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton);
    };
    const auto seekOnRuler = [&](const QPoint& point) { pressRelease(point); };

    seekOnRuler(QPoint(108, 12));
    hydrocap::test::pumpEvents();
    effects->itemDoubleClicked(effects->item(1));
    hydrocap::test::pumpEvents();
    drag(QPoint(400, 50), QPoint(572, 50));
    hydrocap::test::pumpEvents();
    seekOnRuler(QPoint(151, 12));
    hydrocap::test::pumpEvents();
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 5000));
    play->click();
    ASSERT_TRUE(hydrocap::test::spinUntil(
        [preview] { return preview->text().contains(QStringLiteral("空白区间")); }, 6000))
        << preview->text().toStdString();
    play->click();
    hydrocap::test::pumpEvents();

    // Exporting a range that is not a whole number of frames must keep audio and video aligned.
    const QString output = dir.filePath(QStringLiteral("range-aligned.mp4"));
    QTimer acceptDialogs;
    int stage = 0;
    QObject::connect(&acceptDialogs, &QTimer::timeout, &editor, [&] {
        auto* modal = QApplication::activeModalWidget();
        if (stage == 0 && modal && modal->windowTitle() == QStringLiteral("导出选项")) {
            auto* formatList = modal->findChild<QComboBox*>(QStringLiteral("editorExportFormat"));
            auto* scopeList = modal->findChild<QComboBox*>(QStringLiteral("editorExportScope"));
            if (formatList && scopeList) {
                formatList->setCurrentIndex(0);
                scopeList->setCurrentIndex(1);
                const auto fields = modal->findChildren<QDoubleSpinBox*>();
                if (fields.size() == 2) {
                    fields[0]->setValue(2.0);
                    fields[1]->setValue(3.05);
                }
                ++stage;
                modal->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
            }
        } else if (stage == 1) {
            if (auto* file = qobject_cast<QFileDialog*>(modal)) {
                file->setDirectory(QFileInfo(output).absolutePath());
                file->selectFile(output);
                if (auto* nameEdit = file->findChild<QLineEdit*>(
                        QStringLiteral("fileNameEdit"))) {
                    nameEdit->setText(QFileInfo(output).fileName());
                }
                ++stage;
                QMetaObject::invokeMethod(file, "accept", Qt::QueuedConnection);
            }
        }
    });
    acceptDialogs.start(20);
    exportButton->click();
    acceptDialogs.stop();
    ASSERT_EQ(stage, 2);
    ASSERT_TRUE(hydrocap::test::spinUntil([exportButton] {
        return exportButton->toolTip() == QStringLiteral("导出…");
    }, 45000));
    ASSERT_TRUE(QFileInfo::exists(output));
    const auto streamDuration = [&](const QString& stream) {
        QProcess process;
        process.start(ffprobe, {QStringLiteral("-v"), QStringLiteral("error"),
                                QStringLiteral("-select_streams"), stream,
                                QStringLiteral("-show_entries"), QStringLiteral("stream=duration"),
                                QStringLiteral("-of"), QStringLiteral("default=nw=1:nk=1"), output});
        if (!process.waitForFinished(15000) || process.exitCode() != 0) {
            return -1.0;
        }
        return QString::fromLocal8Bit(process.readAllStandardOutput()).trimmed().toDouble();
    };
    const double videoSeconds = streamDuration(QStringLiteral("v:0"));
    const double audioSeconds = streamDuration(QStringLiteral("a:0"));
    ASSERT_GT(videoSeconds, 0.0);
    ASSERT_GT(audioSeconds, 0.0);
    EXPECT_NEAR(videoSeconds, 1.05, 0.10);
    EXPECT_NEAR(audioSeconds, 1.05, 0.10);
    EXPECT_LT(std::abs(videoSeconds - audioSeconds), 0.05);

    // Dragging a clip across the playhead must not reload the media while the mouse is down.
    seekOnRuler(QPoint(323, 12));
    hydrocap::test::pumpEvents();
    ASSERT_TRUE(hydrocap::test::spinUntil([&] {
        return media->source().toLocalFile() == source
            && (media->mediaStatus() == QMediaPlayer::LoadedMedia
                || media->mediaStatus() == QMediaPlayer::BufferedMedia);
    }, 10000));
    int reloads = 0;
    const auto reloadConnection = QObject::connect(
        media, &QMediaPlayer::sourceChanged, &editor, [&](const QUrl&) { ++reloads; });
    send(QEvent::MouseButtonPress, QPoint(400, 50), Qt::LeftButton, Qt::LeftButton);
    hydrocap::test::pumpEvents();
    send(QEvent::MouseMove, QPoint(600, 50), Qt::NoButton, Qt::LeftButton);
    hydrocap::test::pumpEvents();
    EXPECT_EQ(reloads, 0);
    send(QEvent::MouseButtonRelease, QPoint(600, 50), Qt::LeftButton, Qt::NoButton);
    hydrocap::test::pumpEvents();
    QObject::disconnect(reloadConnection);
}

TEST(HydrocapGuiPlayer, EditorMultiVideoTracksAndDropPreview)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg.exe is required for the editor multi-track test";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString source = dir.filePath(QStringLiteral("preview-source.mp4"));
    QString error;
    ASSERT_TRUE(makeRealClip(ffmpeg, source, &error)) << error.toStdString();

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(QFileInfo(source).absolutePath());
    recordings.openFile(source);
    auto* listPlayer = recordings.findChild<QMediaPlayer*>();
    ASSERT_NE(listPlayer, nullptr);
    const auto hasFrame = [](QMediaPlayer* decoder) {
        return decoder->videoSink() && decoder->videoSink()->videoFrame().isValid();
    };
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return hasFrame(listPlayer); }, 8000));
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto& editor = *editorWindow;

    auto* preview = editor.findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* track = editor.findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* scroll = editor.findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* zoom = editor.findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* addVideoTrack = editor.findChild<QPushButton*>(QStringLiteral("editorAddVideoTrack"));
    auto* play = editor.findChild<QPushButton*>(QStringLiteral("editorPlay"));
    auto* timeLabel = editor.findChild<QLabel*>(QStringLiteral("editorTime"));
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(track, nullptr);
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_NE(addVideoTrack, nullptr);
    ASSERT_NE(play, nullptr);
    ASSERT_NE(timeLabel, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 8000));
    zoom->setValue(300);
    hydrocap::test::pumpEvents();
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();
    const int scrollLeft = scroll->horizontalScrollBar()->value();

    const int heightBefore = track->height();
    addVideoTrack->click();
    hydrocap::test::pumpEvents();
    EXPECT_EQ(track->height(), heightBefore + 45);

    const auto scanRow = [track](int y, bool purple) {
        const QImage image = track->grab().toImage();
        const qreal dpr = image.devicePixelRatio();
        const int yPx = qRound(y * dpr);
        const QColor highlight = track->palette().color(QPalette::Highlight);
        int first = -1;
        int last = -1;
        for (int x = qRound(108 * dpr); x < image.width(); ++x) {
            const QColor color = image.pixelColor(x, yPx);
            if (color == highlight) {
                continue;
            }
            const bool hit = purple ? (color.blue() - color.red() > 30
                                       && color.blue() - color.green() > 20
                                       && color.blue() > 100 && color.red() < 220)
                : (color.blue() - color.red() > 30 && color.blue() - color.green() > 15
                   && color.blue() > 85 && color.red() < 225);
            if (hit) {
                if (first < 0) {
                    first = qRound(x / dpr);
                }
                last = qRound(x / dpr);
            }
        }
        return QPair<int, int>(first, last);
    };

    const auto clickPoint = [track](const QPoint& point) {
        QMouseEvent down(QEvent::MouseButtonPress, point, track->mapToGlobal(point),
                         Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(track, &down);
        QMouseEvent up(QEvent::MouseButtonRelease, point, track->mapToGlobal(point),
                       Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(track, &up);
    };
    const int widthBefore = track->width();
    QMimeData asset;
    asset.setData(QStringLiteral("application/x-hydrocap-asset"), source.toUtf8());
    const QPoint videoPoint(scrollLeft + 400, 95);
    QDragEnterEvent assetEnter(videoPoint, Qt::CopyAction, &asset, Qt::LeftButton,
                               Qt::NoModifier);
    QApplication::sendEvent(track, &assetEnter);
    EXPECT_TRUE(assetEnter.isAccepted());
    QDragMoveEvent assetMove(videoPoint, Qt::CopyAction, &asset, Qt::LeftButton,
                             Qt::NoModifier);
    QApplication::sendEvent(track, &assetMove);
    EXPECT_TRUE(assetMove.isAccepted());
    hydrocap::test::pumpEvents();
    EXPECT_GT(track->width(), widthBefore);
    const auto ghost = scanRow(81, false);
    EXPECT_NEAR(ghost.first, scrollLeft + 400, 4);
    EXPECT_NEAR(ghost.second, scrollLeft + 400 + 1800, 4);

    const QPoint wrongPoint(scrollLeft + 400, 140);
    QDragMoveEvent wrongRow(wrongPoint, Qt::CopyAction, &asset, Qt::LeftButton,
                            Qt::NoModifier);
    QApplication::sendEvent(track, &wrongRow);
    EXPECT_FALSE(wrongRow.isAccepted());
    hydrocap::test::pumpEvents();
    EXPECT_EQ(track->width(), widthBefore);

    QDragMoveEvent backOnVideo(videoPoint, Qt::CopyAction, &asset, Qt::LeftButton,
                               Qt::NoModifier);
    QApplication::sendEvent(track, &backOnVideo);
    EXPECT_TRUE(backOnVideo.isAccepted());
    QDropEvent drop(videoPoint, Qt::CopyAction, &asset, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &drop);
    EXPECT_TRUE(drop.isAccepted());
    hydrocap::test::pumpEvents();
    clickPoint(QPoint(scrollLeft + 800, 140));
    hydrocap::test::pumpEvents();
    const auto placed = scanRow(81, false);
    EXPECT_NEAR(placed.first, ghost.first, 4);
    EXPECT_NEAR(placed.second, ghost.second, 4);
    EXPECT_NEAR(placed.second - placed.first, ghost.second - ghost.first, 8);

    QMimeData effect;
    effect.setData(QStringLiteral("application/x-hydrocap-effect"), QByteArray::number(0));
    const QPoint effectPoint(scrollLeft + 250, 140);
    QDragEnterEvent effectEnter(effectPoint, Qt::CopyAction, &effect, Qt::LeftButton,
                                Qt::NoModifier);
    QApplication::sendEvent(track, &effectEnter);
    EXPECT_TRUE(effectEnter.isAccepted());
    QDragMoveEvent effectMove(effectPoint, Qt::CopyAction, &effect, Qt::LeftButton,
                              Qt::NoModifier);
    QApplication::sendEvent(track, &effectMove);
    EXPECT_TRUE(effectMove.isAccepted());
    hydrocap::test::pumpEvents();
    const auto effectGhost = scanRow(126, true);
    EXPECT_NEAR(effectGhost.first, scrollLeft + 250, 4);
    EXPECT_NEAR(effectGhost.second, scrollLeft + 550, 4);
    QDropEvent effectDrop(effectPoint, Qt::CopyAction, &effect, Qt::LeftButton,
                          Qt::NoModifier);
    QApplication::sendEvent(track, &effectDrop);
    EXPECT_TRUE(effectDrop.isAccepted());
    hydrocap::test::pumpEvents();
    clickPoint(QPoint(scrollLeft + 800, 140));
    hydrocap::test::pumpEvents();
    const auto effectPlaced = scanRow(126, true);
    EXPECT_NEAR(effectPlaced.first, effectGhost.first, 4);
    EXPECT_NEAR(effectPlaced.second, effectGhost.second, 4);
    EXPECT_NEAR(effectPlaced.second - effectPlaced.first,
                effectGhost.second - effectGhost.first, 8);

    // Playing near the right edge of a zoomed timeline must scroll and advance the clock.
    zoom->setValue(600);
    hydrocap::test::pumpEvents();
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();
    const auto sendRuler = [track](QPoint point) {
        QMouseEvent down(QEvent::MouseButtonPress, point, track->mapToGlobal(point),
                         Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(track, &down);
        QMouseEvent up(QEvent::MouseButtonRelease, point, track->mapToGlobal(point),
                       Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(track, &up);
    };
    sendRuler(QPoint(scroll->horizontalScrollBar()->value() + 1188, 12));
    hydrocap::test::pumpEvents();
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 5000));
    const auto timeMs = [](const QString& text) {
        const QString first = text.section(QLatin1Char('/'), 0, 0).trimmed();
        const int colon = first.indexOf(QLatin1Char(':'));
        if (colon < 0) {
            return qint64(-1);
        }
        return first.left(colon).toLongLong() * 60000
            + qint64(qRound(first.mid(colon + 1).toDouble() * 1000.0));
    };
    const QString beforePlay = timeLabel->text();
    play->click();
    qint64 lastTime = timeMs(timeLabel->text());
    qint64 maxJumpBack = 0;
    bool advanced = false;
    const auto sampleDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
    while (std::chrono::steady_clock::now() < sampleDeadline) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        const qint64 nowTime = timeMs(timeLabel->text());
        if (lastTime >= 0 && nowTime >= 0) {
            if (lastTime - nowTime > maxJumpBack) {
                maxJumpBack = lastTime - nowTime;
            }
            advanced |= nowTime > lastTime;
            lastTime = nowTime;
        } else if (nowTime >= 0) {
            lastTime = nowTime;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    EXPECT_LE(maxJumpBack, 5) << maxJumpBack;
    EXPECT_TRUE(advanced);
    ASSERT_TRUE(hydrocap::test::spinUntil([&] {
        return scroll->horizontalScrollBar()->value() > 0 && timeLabel->text() != beforePlay;
    }, 6000)) << timeLabel->text().toStdString();
    play->click();
    hydrocap::test::pumpEvents();
}

TEST(HydrocapGuiPlayer, EditorFirstAssetCanBeDroppedAtAnyTime)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg.exe is required for the editor first-drop test";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString source = dir.filePath(QStringLiteral("first-drop.mp4"));
    QString error;
    ASSERT_TRUE(makeRealClip(ffmpeg, source, &error)) << error.toStdString();

    HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(dir.path());
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editor = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editor, nullptr);
    auto* track = editor->findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* scroll = editor->findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* zoom = editor->findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* time = editor->findChild<QLabel*>(QStringLiteral("editorTime"));
    ASSERT_NE(track, nullptr);
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_NE(time, nullptr);
    zoom->setValue(86);
    hydrocap::test::pumpEvents();
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();
    EXPECT_EQ(time->text(), QStringLiteral("00:00.000 / 00:00.000"));

    // 空项目里第一个素材没有已有内容限制，拖到 3 秒处就应该落在 3 秒处。
    QMimeData asset;
    asset.setData(QStringLiteral("application/x-hydrocap-asset"), source.toUtf8());
    const QPoint point(scroll->horizontalScrollBar()->value() + 108 + 3 * 86, 50);
    QDragEnterEvent enter(point, Qt::CopyAction, &asset, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &enter);
    EXPECT_TRUE(enter.isAccepted());
    QDragMoveEvent move(point, Qt::CopyAction, &asset, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &move);
    EXPECT_TRUE(move.isAccepted());
    QDropEvent drop(point, Qt::CopyAction, &asset, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &drop);
    EXPECT_TRUE(drop.isAccepted());
    hydrocap::test::pumpEvents();

    EXPECT_EQ(time->text(), QStringLiteral("00:00.000 / 00:09.000"));
}

TEST(HydrocapGuiPlayer, EditorRightDropConfiguresMediaAndEffectsBeforeCommitting)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath(QStringLiteral("configured-drop.png"));
    QImage image(96, 64, QImage::Format_RGB32);
    image.fill(QColor("#507090"));
    ASSERT_TRUE(image.save(path));

    hydrocap::gui::HydrocapEditorWindow editor;
    editor.openRecording({}, dir.path());
    auto* timeline = editor.findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* zoom = editor.findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* scroll = editor.findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* time = editor.findChild<QLabel*>(QStringLiteral("editorTime"));
    auto* inspector = editor.findChild<QWidget*>(QStringLiteral("editorEffectInspector"));
    ASSERT_TRUE(timeline && zoom && scroll && time && inspector);
    zoom->setValue(200);
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();
    const auto empty = QStringLiteral("00:00.000 / 00:00.000");
    ASSERT_EQ(time->text(), empty);

    const auto sendDrop = [&](QString format, QByteArray data, const QPoint& point,
                              Qt::MouseButton button, bool canPlace) {
        QMimeData mime;
        mime.setData(format, data);
        if (button == Qt::RightButton) {
            mime.setData(QStringLiteral("application/x-hydrocap-configure-drop"), QByteArrayLiteral("1"));
        }
        QDragEnterEvent enter(point, Qt::CopyAction, &mime, button, Qt::NoModifier);
        QApplication::sendEvent(timeline, &enter);
        EXPECT_TRUE(enter.isAccepted());
        QDragMoveEvent move(point, Qt::CopyAction, &mime, button, Qt::NoModifier);
        QApplication::sendEvent(timeline, &move);
        EXPECT_EQ(move.isAccepted(), canPlace);
        QDropEvent drop(point, Qt::CopyAction, &mime, button, Qt::NoModifier);
        QApplication::sendEvent(timeline, &drop);
        return drop.isAccepted();
    };
    const auto configure = [&](auto edit, QDialogButtonBox::StandardButton choice) {
        bool handled = false;
        QTimer inspectModal;
        QObject::connect(&inspectModal, &QTimer::timeout, &editor, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!dialog || dialog->parentWidget() != &editor) {
                return;
            }
            if (dialog->objectName() != QStringLiteral("editorConfigureDrop")) {
                ADD_FAILURE() << "An unexpected modal dialog opened for the configured drop";
                dialog->reject();
                return;
            }
            auto* buttons = dialog->findChild<QDialogButtonBox*>();
            auto* action = buttons ? buttons->button(choice) : nullptr;
            edit(*dialog);
            EXPECT_TRUE(action && action->isEnabled());
            // Even if a check fails, finish the nested event loop.
            if (action && action->isEnabled()) {
                action->click();
            } else {
                dialog->reject();
            }
            handled = true;
        });
        inspectModal.start(10);
        EXPECT_TRUE(hydrocap::test::spinUntil([&] { return handled; }, 2000));
    };

    const auto assetMime = QStringLiteral("application/x-hydrocap-asset");
    const QPoint placement(108 + 200, 50); // 1.000 s, first video track.
    auto* library = editor.findChild<QListWidget*>(QStringLiteral("editorMediaLibrary"));
    ASSERT_TRUE(library && library->isVisible() && library->count() == 1);
    auto* viewport = library->viewport();
    const QPoint origin = viewport->mapToGlobal(library->visualItemRect(library->item(0)).center());
    const QPoint destination = timeline->mapToGlobal(placement);
    ASSERT_EQ(QApplication::widgetAt(destination), timeline);
    const auto sendRightMouse = [&](QEvent::Type type, QPoint global, Qt::MouseButton button, Qt::MouseButtons buttons) {
        QMouseEvent event(type, viewport->mapFromGlobal(global), global, button, buttons, Qt::NoModifier);
        QApplication::sendEvent(viewport, &event);
    };
    const auto trim = [&](QDialog& dialog) {
        auto* start = dialog.findChild<QDoubleSpinBox*>(QStringLiteral("editorDropSourceStart"));
        auto* end = dialog.findChild<QDoubleSpinBox*>(QStringLiteral("editorDropSourceEnd"));
        auto* track = dialog.findChild<QComboBox*>(QStringLiteral("editorDropTrack"));
        auto* summary = dialog.findChild<QLabel*>(QStringLiteral("editorDropPreview"));
        auto* buttons = dialog.findChild<QDialogButtonBox*>();
        ASSERT_TRUE(start && end && track && summary && buttons);
        EXPECT_DOUBLE_EQ(start->value(), 0.0);
        EXPECT_DOUBLE_EQ(end->value(), 4.0); // Default still-image duration.
        EXPECT_EQ(track->currentData().toInt(), 0);
        const auto initial = summary->text();
        EXPECT_FALSE(initial.isEmpty());
        start->setValue(2.0);
        end->setValue(2.0);
        EXPECT_FALSE(buttons->button(QDialogButtonBox::Ok)->isEnabled());
        start->setValue(0.5);
        EXPECT_TRUE(buttons->button(QDialogButtonBox::Ok)->isEnabled());
        EXPECT_NE(summary->text(), initial);
        EXPECT_TRUE(summary->text().contains(QStringLiteral("2.500")));
        EXPECT_EQ(time->text(), empty) << "Preview must not change the committed project";
    };
    sendRightMouse(QEvent::MouseButtonPress, origin, Qt::RightButton, Qt::RightButton);
    sendRightMouse(QEvent::MouseMove, destination, Qt::NoButton, Qt::RightButton);
    sendRightMouse(QEvent::MouseButtonRelease, destination, Qt::RightButton, Qt::NoButton);
    configure(trim, QDialogButtonBox::Cancel);
    EXPECT_EQ(time->text(), empty);

    ASSERT_TRUE(sendDrop(assetMime, path.toUtf8(), placement, Qt::RightButton, true));
    configure(trim, QDialogButtonBox::Ok);
    const auto trimmed = QStringLiteral("00:00.000 / 00:02.500");
    ASSERT_EQ(time->text(), trimmed);

    const QPoint occupied(108 + 350, 50); // 1.750 s, well inside the committed clip.
    ASSERT_FALSE(sendDrop(assetMime, path.toUtf8(), occupied, Qt::LeftButton, false));
    ASSERT_FALSE(sendDrop(assetMime, path.toUtf8(), occupied, Qt::RightButton, false));
    EXPECT_EQ(time->text(), trimmed);

    const auto effectMime = QStringLiteral("application/x-hydrocap-effect");
    ASSERT_TRUE(sendDrop(effectMime, QByteArrayLiteral("0"), occupied, Qt::RightButton, true));
    configure([&](QDialog& dialog) {
        auto* generation = dialog.findChild<QComboBox*>(QStringLiteral("editorDropGeneration"));
        auto* duration = dialog.findChild<QDoubleSpinBox*>(QStringLiteral("editorDropEffectDuration"));
        auto* scale = dialog.findChild<QDoubleSpinBox*>(QStringLiteral("editorDropZoomScale"));
        auto* lead = dialog.findChild<QSpinBox*>(QStringLiteral("editorDropZoomLead"));
        auto* hold = dialog.findChild<QSpinBox*>(QStringLiteral("editorDropZoomHold"));
        auto* interval = dialog.findChild<QSpinBox*>(QStringLiteral("editorDropZoomMergeInterval"));
        auto* distance = dialog.findChild<QDoubleSpinBox*>(QStringLiteral("editorDropZoomMergeDistance"));
        auto* summary = dialog.findChild<QLabel*>(QStringLiteral("editorDropPreview"));
        ASSERT_TRUE(generation && duration && scale && lead && hold && interval && distance && summary);
        EXPECT_EQ(generation->currentIndex(), 0);
        EXPECT_TRUE(hold->isEnabled() && interval->isEnabled() && distance->isEnabled());
        generation->setCurrentIndex(1);
        EXPECT_TRUE(duration->isEnabled());
        EXPECT_FALSE(hold->isEnabled() || interval->isEnabled() || distance->isEnabled());
        duration->setValue(0.4);
        scale->setValue(2.75);
        lead->setValue(100);
        EXPECT_TRUE(summary->text().contains(QStringLiteral("2.150")));
        EXPECT_EQ(inspector->findChild<QDoubleSpinBox*>(QStringLiteral("editorCameraZoom")), nullptr);
    }, QDialogButtonBox::Ok);
    auto* appliedZoom = inspector->findChild<QDoubleSpinBox*>(QStringLiteral("editorCameraZoom"));
    ASSERT_NE(appliedZoom, nullptr);
    EXPECT_DOUBLE_EQ(appliedZoom->value(), 2.75);
    EXPECT_EQ(time->text(), trimmed);
}

TEST(HydrocapGuiPlayer, EditorInteractionsPreservePlayhead)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg.exe is required for the editor interaction test";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString source = dir.filePath(QStringLiteral("interaction-source.mp4"));
    QString error;
    ASSERT_TRUE(makeRealClip(ffmpeg, source, &error)) << error.toStdString();

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(QFileInfo(source).absolutePath());
    recordings.openFile(source);
    auto* listPlayer = recordings.findChild<QMediaPlayer*>();
    ASSERT_NE(listPlayer, nullptr);
    const auto hasFrame = [](QMediaPlayer* decoder) {
        return decoder->videoSink() && decoder->videoSink()->videoFrame().isValid();
    };
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return hasFrame(listPlayer); }, 8000));
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto& editor = *editorWindow;

    auto* preview = editor.findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* track = editor.findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* scroll = editor.findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* zoom = editor.findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* time = editor.findChild<QLabel*>(QStringLiteral("editorTime"));
    auto* effects = editor.findChild<QListWidget*>(QStringLiteral("editorEffectLibrary"));
    auto* addVideo = editor.findChild<QPushButton*>(QStringLiteral("editorAddVideoTrack"));
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(track, nullptr);
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_NE(time, nullptr);
    ASSERT_NE(effects, nullptr);
    ASSERT_NE(addVideo, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 8000));
    zoom->setValue(86);
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();

    const auto send = [track](QEvent::Type type, const QPoint& point,
                              Qt::MouseButton button, Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, track->mapToGlobal(point), button, buttons, Qt::NoModifier);
        QApplication::sendEvent(track, &event);
    };
    const auto pressRelease = [&](const QPoint& point) {
        send(QEvent::MouseButtonPress, point, Qt::LeftButton, Qt::LeftButton);
        send(QEvent::MouseButtonRelease, point, Qt::LeftButton, Qt::NoButton);
        hydrocap::test::pumpEvents();
    };
    const auto dropMime = [&](const QString& format, const QByteArray& data, const QPoint& point) {
        QMimeData mime;
        mime.setData(format, data);
        QDragEnterEvent enter(point, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &enter);
        QDragMoveEvent move(point, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &move);
        QDropEvent drop(point, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &drop);
        hydrocap::test::pumpEvents();
        return drop.isAccepted();
    };
    const int left = scroll->horizontalScrollBar()->value() + 108;

    // 点击轨道上已有的素材不应移动播放头。
    pressRelease(QPoint(left + 86, 12));
    ASSERT_TRUE(time->text().startsWith(QStringLiteral("00:01.000"))) << time->text().toStdString();
    pressRelease(QPoint(left + 300, 50));
    EXPECT_TRUE(time->text().startsWith(QStringLiteral("00:01.000"))) << time->text().toStdString();

    // 添加视频轨道后把素材拖到新轨道的 2 秒处：应显示轨道放置预览，且不移动播放头。
    addVideo->click();
    hydrocap::test::pumpEvents();
    EXPECT_TRUE(dropMime(QStringLiteral("application/x-hydrocap-asset"), source.toUtf8(),
                        QPoint(left + 2 * 86, 95)));
    EXPECT_TRUE(time->text().startsWith(QStringLiteral("00:01.000"))) << time->text().toStdString();
    EXPECT_TRUE(time->text().endsWith(QStringLiteral("/ 00:08.000"))) << time->text().toStdString();

    // 效果拖到效果轨道也不应移动播放头；点击已有素材/效果同样保持时间头。
    const QPoint effectPoint(left + 4 * 86, 140);
    EXPECT_TRUE(dropMime(QStringLiteral("application/x-hydrocap-effect"), QByteArray::number(0),
                        effectPoint));
    EXPECT_TRUE(time->text().startsWith(QStringLiteral("00:01.000"))) << time->text().toStdString();
    effects->itemDoubleClicked(effects->item(0));
    hydrocap::test::pumpEvents();
    pressRelease(QPoint(left + 129, 12));
    ASSERT_TRUE(time->text().startsWith(QStringLiteral("00:01.500"))) << time->text().toStdString();
    pressRelease(QPoint(left + 129, 140));
    EXPECT_TRUE(time->text().startsWith(QStringLiteral("00:01.500"))) << time->text().toStdString();
}

TEST(HydrocapGuiPlayer, EditorClickSnapDistanceScalesWithZoom)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg.exe is required for the editor snap test";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString source = dir.filePath(QStringLiteral("snap-source.mp4"));
    QString error;
    ASSERT_TRUE(makeRealClip(ffmpeg, source, &error)) << error.toStdString();
    QFile sidecar(source + QStringLiteral(".input.json"));
    ASSERT_TRUE(sidecar.open(QIODevice::WriteOnly));
    sidecar.write(R"({"version":1,"events":[{"kind":"click","ms":1000,"x":0.5,"y":0.5}]})");
    sidecar.close();

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(QFileInfo(source).absolutePath());
    recordings.openFile(source);
    auto* listPlayer = recordings.findChild<QMediaPlayer*>();
    ASSERT_NE(listPlayer, nullptr);
    const auto hasFrame = [](QMediaPlayer* decoder) {
        return decoder->videoSink() && decoder->videoSink()->videoFrame().isValid();
    };
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return hasFrame(listPlayer); }, 8000));
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto* preview = editorWindow->findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* track = editorWindow->findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* scroll = editorWindow->findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* zoom = editorWindow->findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(track, nullptr);
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 8000));

    const auto purpleRange = [track](int y) {
        const QImage image = track->grab().toImage();
        const qreal dpr = image.devicePixelRatio();
        const int yPx = qRound(y * dpr);
        const QColor highlight = track->palette().color(QPalette::Highlight);
        int first = -1;
        int last = -1;
        for (int x = qRound(108 * dpr); x < image.width(); ++x) {
            const QColor color = image.pixelColor(x, yPx);
            if (color == highlight) {
                continue;
            }
            if (color.blue() - color.red() > 30 && color.blue() - color.green() > 20
                && color.blue() > 100 && color.red() < 220) {
                if (first < 0) {
                    first = qRound(x / dpr);
                }
                last = qRound(x / dpr);
            }
        }
        return QPair<int, int>(first, last);
    };
    const auto dragEffectTo = [&](const QPoint& point) {
        QMimeData effect;
        effect.setData(QStringLiteral("application/x-hydrocap-effect"), QByteArray::number(0));
        QDragEnterEvent enter(point, Qt::CopyAction, &effect, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &enter);
        EXPECT_TRUE(enter.isAccepted());
        QDragMoveEvent move(point, Qt::CopyAction, &effect, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &move);
        EXPECT_TRUE(move.isAccepted());
        hydrocap::test::pumpEvents();
    };
    const auto leaveDrag = [&] {
        QDragLeaveEvent leave;
        QApplication::sendEvent(track, &leave);
        hydrocap::test::pumpEvents();
    };

    zoom->setValue(100);
    hydrocap::test::pumpEvents();
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();
    // 100px/s 时 8px 约等于 80ms：指针在 1050ms 仍会吸附到 1000ms 的点击点。
    dragEffectTo(QPoint(108 + 105, 95));
    auto ghost = purpleRange(95);
    EXPECT_NEAR(ghost.first, 108 + 100, 4);
    leaveDrag();

    zoom->setValue(500);
    hydrocap::test::pumpEvents();
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();
    // 500px/s 时 8px 只有 16ms：同样 50ms 的偏差不应再吸附。
    dragEffectTo(QPoint(108 + 525, 95));
    ghost = purpleRange(95);
    EXPECT_NEAR(ghost.first, 108 + 525, 4);
    leaveDrag();
}

TEST(HydrocapGuiPlayer, EditorMaterialEdgeSnapScalesWithZoom)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg.exe is required for the editor material snap test";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString source = dir.filePath(QStringLiteral("material-snap-source.mp4"));
    QString error;
    ASSERT_TRUE(makeRealClip(ffmpeg, source, &error)) << error.toStdString();

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(QFileInfo(source).absolutePath());
    recordings.openFile(source);
    auto* listPlayer = recordings.findChild<QMediaPlayer*>();
    ASSERT_NE(listPlayer, nullptr);
    const auto hasFrame = [](QMediaPlayer* decoder) {
        return decoder->videoSink() && decoder->videoSink()->videoFrame().isValid();
    };
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return hasFrame(listPlayer); }, 8000));
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto* preview = editorWindow->findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* track = editorWindow->findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* scroll = editorWindow->findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* zoom = editorWindow->findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* addVideoTrack = editorWindow->findChild<QPushButton*>(QStringLiteral("editorAddVideoTrack"));
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(track, nullptr);
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_NE(addVideoTrack, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 8000));

    const auto scanClipRow = [track]() {
        const QImage image = track->grab().toImage();
        const qreal dpr = image.devicePixelRatio();
        const int yPx = qRound(81 * dpr);
        const QColor highlight = track->palette().color(QPalette::Highlight);
        int first = -1;
        int last = -1;
        for (int x = qRound(108 * dpr); x < image.width(); ++x) {
            const QColor color = image.pixelColor(x, yPx);
            if (color == highlight) {
                continue;
            }
            if (color.blue() - color.red() > 30 && color.blue() - color.green() > 15
                && color.blue() > 85 && color.red() < 225) {
                if (first < 0) {
                    first = qRound(x / dpr);
                }
                last = qRound(x / dpr);
            }
        }
        return QPair<int, int>(first, last);
    };
    const auto sendMouse = [track](QEvent::Type type, const QPoint& point,
                                   Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, track->mapToGlobal(point), Qt::LeftButton, buttons,
                          Qt::NoModifier);
        QCoreApplication::sendEvent(track, &event);
    };
    QMimeData asset;
    asset.setData(QStringLiteral("application/x-hydrocap-asset"), source.toUtf8());
    const auto dragTo = [&](const QPoint& point) {
        QDragEnterEvent enter(point, Qt::CopyAction, &asset, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &enter);
        QDragMoveEvent move(point, Qt::CopyAction, &asset, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &move);
        EXPECT_TRUE(move.isAccepted());
        hydrocap::test::pumpEvents();
    };
    const auto leaveDrag = [&] {
        QDragLeaveEvent leave;
        QApplication::sendEvent(track, &leave);
        hydrocap::test::pumpEvents();
    };

    zoom->setValue(100);
    hydrocap::test::pumpEvents();
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();
    addVideoTrack->click();
    hydrocap::test::pumpEvents();

    // 把素材放到第二条视频轨道，再把它的右边缘从 6 s 裁到 3 s（100 px/s → x=408）。
    const QPoint dropPoint(108, 95);
    QDragEnterEvent enter(dropPoint, Qt::CopyAction, &asset, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &enter);
    QDragMoveEvent move(dropPoint, Qt::CopyAction, &asset, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &move);
    hydrocap::test::pumpEvents();
    QDropEvent drop(dropPoint, Qt::CopyAction, &asset, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &drop);
    EXPECT_TRUE(drop.isAccepted());
    hydrocap::test::pumpEvents();

    sendMouse(QEvent::MouseButtonPress, QPoint(706, 95), Qt::LeftButton);
    sendMouse(QEvent::MouseMove, QPoint(406, 95), Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, QPoint(406, 95), Qt::NoButton);
    hydrocap::test::pumpEvents();
    // 点一下空的效果轨道，清掉选中/悬浮样式（悬浮会提亮颜色并遮住左右把手）。
    sendMouse(QEvent::MouseButtonPress, QPoint(800, 140), Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, QPoint(800, 140), Qt::NoButton);
    hydrocap::test::pumpEvents();
    EXPECT_NEAR(scanClipRow().second, 408, 4);

    // 100 px/s：8px ≈ 80ms。指针在新片段终点后 60ms（6px）→ 应吸附到 3000ms，
    // 预览终点 = 3000 + 6000ms = 9000ms → x=1008。
    dragTo(QPoint(108 + 306, 95));
    auto ghost = scanClipRow();
    EXPECT_NEAR(ghost.second, 108 + 900, 4);
    leaveDrag();

    zoom->setValue(500);
    hydrocap::test::pumpEvents();
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();
    // 500 px/s：8px 只有 16ms。同样偏差 60ms（30px）→ 不应再吸附，留在 3060ms，
    // 预览终点 = 3060 + 6000 = 9060ms → x=4638。
    dragTo(QPoint(108 + 1530, 95));
    ghost = scanClipRow();
    EXPECT_NEAR(ghost.second, 108 + 4530, 4);
    leaveDrag();
}

TEST(HydrocapGuiPlayer, EditorEffectLibraryOffersSevenEffectsAndPreviewsThem)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg.exe is required for the editor effect library test";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString source = dir.filePath(QStringLiteral("effects-source.mp4"));
    QString error;
    ASSERT_TRUE(makeRealClip(ffmpeg, source, &error)) << error.toStdString();
    QFile sidecar(source + QStringLiteral(".input.json"));
    ASSERT_TRUE(sidecar.open(QIODevice::WriteOnly));
    sidecar.write(R"({"version":1,"events":[{"kind":"click","ms":1200,"x":0.5,"y":0.5},)"
                  R"({"kind":"key","ms":1360,"key":"A"}]})");
    sidecar.close();

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(QFileInfo(source).absolutePath());
    recordings.openFile(source);
    auto* listPlayer = recordings.findChild<QMediaPlayer*>();
    ASSERT_NE(listPlayer, nullptr);
    const auto hasFrame = [](QMediaPlayer* decoder) {
        return decoder->videoSink() && decoder->videoSink()->videoFrame().isValid();
    };
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return hasFrame(listPlayer); }, 8000));
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto* effects = editorWindow->findChild<QListWidget*>(QStringLiteral("editorEffectLibrary"));
    auto* preview = editorWindow->findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* track = editorWindow->findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* zoom = editorWindow->findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* remove = editorWindow->findChild<QPushButton*>(QStringLiteral("editorDeleteSelection"));
    ASSERT_NE(effects, nullptr);
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(track, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_NE(remove, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 8000));

    const QStringList names{
        QStringLiteral("放大"), QStringLiteral("圆圈聚焦"), QStringLiteral("按键显示"),
        QStringLiteral("区域马赛克"), QStringLiteral("点击闪光"), QStringLiteral("文字标注"),
        QStringLiteral("摄像机")};
    ASSERT_EQ(effects->count(), names.size());
    for (int i = 0; i < names.size(); ++i) {
        EXPECT_EQ(effects->item(i)->text(), names.at(i));
        EXPECT_FALSE(effects->item(i)->data(Qt::UserRole + 1).toString().isEmpty())
            << "效果描述不能为空: " << names.at(i).toStdString();
    }

    // 在 1200 ms 附近添加，等淡入、按键和闪光都出现后，再统一比较同一帧。
    zoom->setValue(86);
    hydrocap::test::pumpEvents();
    const auto sendMouse = [track](QEvent::Type type, const QPoint& point, Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, track->mapToGlobal(point), Qt::LeftButton, buttons,
                          Qt::NoModifier);
        QCoreApplication::sendEvent(track, &event);
    };
    const auto seekPreviewPoint = [&](int ms) {
        const QPoint point(108 + qRound(ms * 86.0 / 1000), 12);
        sendMouse(QEvent::MouseButtonPress, point, Qt::LeftButton);
        sendMouse(QEvent::MouseButtonRelease, point, Qt::NoButton);
        hydrocap::test::pumpEvents();
    };
    const QImage beforeSeek = preview->pixmap().toImage();
    ASSERT_FALSE(beforeSeek.isNull());
    seekPreviewPoint(1450);
    ASSERT_TRUE(hydrocap::test::spinUntil([&] {
        return !preview->pixmap().isNull() && preview->pixmap().toImage() != beforeSeek;
    }, 4000)) << "跳到效果内部后预览没有切换画面";
    const QImage baseline = preview->pixmap().toImage();
    ASSERT_FALSE(baseline.isNull());

    for (int i = 0; i < names.size(); ++i) {
        seekPreviewPoint(1190);
        effects->itemDoubleClicked(effects->item(i));
        hydrocap::test::pumpEvents();
        seekPreviewPoint(1450);
        ASSERT_TRUE(hydrocap::test::spinUntil([&] {
            return !preview->pixmap().isNull() && preview->pixmap().toImage() != baseline;
        }, 4000)) << "效果没有改变预览: " << names.at(i).toStdString();
        EXPECT_TRUE(remove->isEnabled());
        remove->click();
        ASSERT_TRUE(hydrocap::test::spinUntil([&] {
            return !preview->pixmap().isNull() && preview->pixmap().toImage() == baseline;
        }, 4000)) << "删除效果后预览没有恢复: " << names.at(i).toStdString();
    }
}

TEST(HydrocapGuiPlayer, EditorAssetLibraryShowsThumbnailsAndFilters)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg.exe is required for the editor asset library test";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString video = dir.filePath(QStringLiteral("alpha.mp4"));
    QString error;
    ASSERT_TRUE(makeRealClip(ffmpeg, video, &error)) << error.toStdString();
    const QString imagePath = dir.filePath(QStringLiteral("beta.png"));
    QImage still(160, 90, QImage::Format_RGB32);
    still.fill(QColor("#c0392b"));
    ASSERT_TRUE(still.save(imagePath));
    QFile notes(dir.filePath(QStringLiteral("notes.txt")));
    ASSERT_TRUE(notes.open(QIODevice::WriteOnly));
    notes.write("not media");
    notes.close();

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(dir.path());
    auto* list = recordings.findChild<QListWidget*>(QStringLiteral("playerPlaylist"));
    ASSERT_NE(list, nullptr);
    EXPECT_TRUE(list->selectedItems().isEmpty());
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto* assets = editorWindow->findChild<QListWidget*>(QStringLiteral("editorMediaLibrary"));
    auto* search = editorWindow->findChild<QLineEdit*>(QStringLiteral("editorMediaSearch"));
    auto* filter = editorWindow->findChild<QComboBox*>(QStringLiteral("editorMediaFilter"));
    auto* time = editorWindow->findChild<QLabel*>(QStringLiteral("editorTime"));
    ASSERT_NE(assets, nullptr);
    ASSERT_NE(search, nullptr);
    ASSERT_NE(filter, nullptr);
    ASSERT_NE(time, nullptr);
    ASSERT_EQ(assets->count(), 2) << "目录里的视频和图片应进入素材库，非媒体文件不应进入";

    const auto findItem = [assets](const QString& name) -> QListWidgetItem* {
        for (int i = 0; i < assets->count(); ++i) {
            if (assets->item(i)->text() == name) {
                return assets->item(i);
            }
        }
        return nullptr;
    };
    auto* videoItem = findItem(QStringLiteral("alpha.mp4"));
    auto* imageItem = findItem(QStringLiteral("beta.png"));
    ASSERT_NE(videoItem, nullptr);
    ASSERT_NE(imageItem, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([&] {
        return !videoItem->data(Qt::UserRole + 2).value<QImage>().isNull()
            && !imageItem->data(Qt::UserRole + 2).value<QImage>().isNull();
    }, 12000)) << "素材缩略图没有生成";
    EXPECT_EQ(videoItem->data(Qt::UserRole + 4).toInt(), 1);
    EXPECT_EQ(imageItem->data(Qt::UserRole + 4).toInt(), 2);
    EXPECT_TRUE(videoItem->data(Qt::UserRole + 3).toString().contains(QStringLiteral("×")));
    EXPECT_TRUE(videoItem->data(Qt::UserRole + 3).toString().contains(QStringLiteral("秒")));
    EXPECT_TRUE(imageItem->data(Qt::UserRole + 3).toString().contains(QStringLiteral("图片")));
    EXPECT_TRUE(videoItem->toolTip().contains(QStringLiteral("alpha.mp4")));

    filter->setCurrentIndex(1);
    hydrocap::test::pumpEvents();
    EXPECT_FALSE(videoItem->isHidden());
    EXPECT_TRUE(imageItem->isHidden());
    filter->setCurrentIndex(2);
    hydrocap::test::pumpEvents();
    EXPECT_TRUE(videoItem->isHidden());
    EXPECT_FALSE(imageItem->isHidden());
    filter->setCurrentIndex(0);
    search->setText(QStringLiteral("beta"));
    hydrocap::test::pumpEvents();
    EXPECT_TRUE(videoItem->isHidden());
    EXPECT_FALSE(imageItem->isHidden());
    search->clear();
    hydrocap::test::pumpEvents();
    EXPECT_FALSE(videoItem->isHidden());

    assets->itemDoubleClicked(imageItem);
    ASSERT_TRUE(hydrocap::test::spinUntil([time] {
        return time->text().contains(QStringLiteral("/ 00:04.000"));
    }, 4000)) << "图片素材应能按 4 秒默认时长加入时间线";
}

TEST(HydrocapGuiPlayer, EditorWorkspaceDocksCanSeparateAndReunite)
{
    hydrocap::gui::HydrocapEditorWindow editor;
    auto* workspace = editor.findChild<QMainWindow*>(QStringLiteral("editorDockWorkspace"));
    auto* media = editor.findChild<QDockWidget*>(QStringLiteral("editorMediaDock"));
    auto* effects = editor.findChild<QDockWidget*>(QStringLiteral("editorEffectsDock"));
    auto* properties = editor.findChild<QDockWidget*>(QStringLiteral("editorPropertiesDock"));
    ASSERT_TRUE(workspace && media && effects && properties);
    EXPECT_FALSE(workspace->isWindow());
    const auto expectDefaultLayout = [&] {
        EXPECT_EQ(workspace->dockWidgetArea(media), Qt::LeftDockWidgetArea);
        EXPECT_EQ(workspace->dockWidgetArea(effects), Qt::LeftDockWidgetArea);
        EXPECT_EQ(workspace->dockWidgetArea(properties), Qt::RightDockWidgetArea);
        EXPECT_EQ(workspace->tabifiedDockWidgets(media), QList<QDockWidget*>{effects});
        EXPECT_EQ(workspace->tabifiedDockWidgets(effects), QList<QDockWidget*>{media});
        EXPECT_TRUE(workspace->tabifiedDockWidgets(properties).isEmpty());
    };
    expectDefaultLayout();

    workspace->removeDockWidget(effects);
    workspace->addDockWidget(Qt::BottomDockWidgetArea, effects);
    effects->show();
    EXPECT_EQ(workspace->dockWidgetArea(effects), Qt::BottomDockWidgetArea);
    EXPECT_TRUE(workspace->tabifiedDockWidgets(media).isEmpty());
    EXPECT_TRUE(workspace->tabifiedDockWidgets(effects).isEmpty());
    EXPECT_EQ(workspace->dockWidgetArea(properties), Qt::RightDockWidgetArea);

    workspace->tabifyDockWidget(media, effects);
    media->raise();
    expectDefaultLayout();
}

TEST(HydrocapGuiPlayer, EditorThemeFollowsPaletteAndPreviewEditsEffects)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg.exe is required for the editor theme test";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString source = dir.filePath(QStringLiteral("theme-source.mp4"));
    QString error;
    ASSERT_TRUE(makeRealClip(ffmpeg, source, &error)) << error.toStdString();

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(dir.path());
    recordings.openFile(source);
    auto* listPlayer = recordings.findChild<QMediaPlayer*>();
    ASSERT_NE(listPlayer, nullptr);
    const auto hasFrame = [](QMediaPlayer* decoder) {
        return decoder->videoSink() && decoder->videoSink()->videoFrame().isValid();
    };
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return hasFrame(listPlayer); }, 8000));
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto* preview = editorWindow->findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* track = editorWindow->findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* effects = editorWindow->findChild<QListWidget*>(QStringLiteral("editorEffectLibrary"));
    auto* zoom = editorWindow->findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* remove = editorWindow->findChild<QPushButton*>(QStringLiteral("editorDeleteSelection"));
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(track, nullptr);
    ASSERT_NE(effects, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_NE(remove, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 8000));

    // 深色主题下，时间线和效果列表的背景都必须跟随 palette 变暗，而不是写死颜色。
    QPalette dark = editorWindow->palette();
    dark.setColor(QPalette::Window, QColor("#1b1f27"));
    dark.setColor(QPalette::WindowText, QColor("#e8edf5"));
    dark.setColor(QPalette::Base, QColor("#202631"));
    dark.setColor(QPalette::AlternateBase, QColor("#252c38"));
    dark.setColor(QPalette::Text, QColor("#e8edf5"));
    dark.setColor(QPalette::Button, QColor("#2a3140"));
    dark.setColor(QPalette::ButtonText, QColor("#e8edf5"));
    dark.setColor(QPalette::Highlight, QColor("#3d9be9"));
    dark.setColor(QPalette::HighlightedText, Qt::white);
    editorWindow->setPalette(dark);
    hydrocap::test::pumpEvents();
    const QImage darkTimeline = track->grab().toImage();
    const qreal timelineDpr = darkTimeline.devicePixelRatio();
    const QColor timelineBackground =
        darkTimeline.pixelColor(qRound(500 * timelineDpr), qRound(81 * timelineDpr));
    EXPECT_LT(timelineBackground.lightness(), 110) << "时间线背景没有跟随深色主题";
    auto* effectsDock = editorWindow->findChild<QDockWidget*>(QStringLiteral("editorEffectsDock"));
    ASSERT_NE(effectsDock, nullptr);
    effectsDock->raise();
    hydrocap::test::pumpEvents();
    const QImage darkEffects = effects->grab().toImage();
    const QColor effectsBackground = darkEffects.pixelColor(2, 2);
    EXPECT_LT(effectsBackground.lightness(), 110) << "效果库列表背景没有跟随深色主题";

    // 效果图标必须统一为单色（灰阶），不能仍然带各自的彩色底。
    effects->scrollToItem(effects->item(effects->count() - 1));
    hydrocap::test::pumpEvents();
    const QRect lastItem = effects->visualItemRect(effects->item(effects->count() - 1));
    ASSERT_TRUE(lastItem.isValid());
    const QRectF iconRect(lastItem.left() + 14, lastItem.top() + (lastItem.height() - 38) / 2.0,
                          38, 38);
    const QImage effectsImage = effects->grab().toImage();
    const qreal effectsDpr = effectsImage.devicePixelRatio();
    int sampled = 0;
    int colored = 0;
    for (int dx = 4; dx <= 34; dx += 5) {
        for (int dy = 4; dy <= 34; dy += 5) {
            const QColor sample = effectsImage.pixelColor(
                qRound((iconRect.left() + dx) * effectsDpr),
                qRound((iconRect.top() + dy) * effectsDpr));
            const int spread = std::max({sample.red(), sample.green(), sample.blue()})
                - std::min({sample.red(), sample.green(), sample.blue()});
            // 主题底色和选中描边允许带一点色偏，但不能像旧版那样整块图标按效果着色。
            if (spread > 30) {
                ++colored;
            }
            ++sampled;
        }
    }
    EXPECT_GT(sampled, 0);
    EXPECT_LT(colored * 4, sampled) << "效果库图标仍然带彩色";

    // 预览界面直接编辑：选中效果后拖动预览上的控制点，预览画面必须跟着改变。
    const auto sendMouse = [track](QEvent::Type type, const QPoint& point, Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, track->mapToGlobal(point), Qt::LeftButton, buttons,
                          Qt::NoModifier);
        QCoreApplication::sendEvent(track, &event);
    };
    zoom->setValue(86);
    hydrocap::test::pumpEvents();
    sendMouse(QEvent::MouseButtonPress, QPoint(108, 12), Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, QPoint(108, 12), Qt::NoButton);
    hydrocap::test::pumpEvents();
    effects->itemDoubleClicked(effects->item(0));
    hydrocap::test::pumpEvents();
    sendMouse(QEvent::MouseButtonPress, QPoint(151, 12), Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, QPoint(151, 12), Qt::NoButton);
    hydrocap::test::pumpEvents();
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 4000));
    const QImage beforeDrag = preview->pixmap().toImage();
    const QPoint center = preview->rect().center();
    const auto sendPreviewMouse = [preview](QEvent::Type type, const QPoint& point,
                                            Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, preview->mapToGlobal(point), Qt::LeftButton, buttons,
                          Qt::NoModifier);
        QCoreApplication::sendEvent(preview, &event);
    };
    sendPreviewMouse(QEvent::MouseButtonPress, center, Qt::LeftButton);
    sendPreviewMouse(QEvent::MouseMove, center + QPoint(20, 12), Qt::LeftButton);
    hydrocap::test::pumpEvents();
    const QImage midDrag = preview->pixmap().toImage();
    sendPreviewMouse(QEvent::MouseMove, center + QPoint(50, 30), Qt::LeftButton);
    hydrocap::test::pumpEvents();
    ASSERT_TRUE(hydrocap::test::spinUntil([preview, &midDrag] {
        return !preview->pixmap().isNull() && preview->pixmap().toImage() != midDrag;
    }, 4000)) << "预览拖动在第一次移动后中断";
    sendPreviewMouse(QEvent::MouseButtonRelease, center + QPoint(50, 30), Qt::NoButton);
    hydrocap::test::pumpEvents();

    // 点击空白处清除效果选中并重新定位，再通过时间线选中效果，随后应能继续在预览上拖动。
    sendMouse(QEvent::MouseButtonPress, QPoint(700, 95), Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, QPoint(700, 95), Qt::NoButton);
    hydrocap::test::pumpEvents();
    sendMouse(QEvent::MouseButtonPress, QPoint(151, 12), Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, QPoint(151, 12), Qt::NoButton);
    hydrocap::test::pumpEvents();
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] {
        return !preview->pixmap().isNull();
    }, 4000));
    const QImage beforeSelect = preview->pixmap().toImage();
    sendMouse(QEvent::MouseButtonPress, QPoint(150, 95), Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, QPoint(150, 95), Qt::NoButton);
    hydrocap::test::pumpEvents();
    sendPreviewMouse(QEvent::MouseButtonPress, center, Qt::LeftButton);
    sendPreviewMouse(QEvent::MouseMove, center + QPoint(30, 18), Qt::LeftButton);
    sendPreviewMouse(QEvent::MouseButtonRelease, center + QPoint(30, 18), Qt::NoButton);
    hydrocap::test::pumpEvents();
    ASSERT_TRUE(hydrocap::test::spinUntil([preview, &beforeSelect] {
        return !preview->pixmap().isNull() && preview->pixmap().toImage() != beforeSelect;
    }, 4000)) << "通过时间线重新选中效果后，无法在预览上拖动";
    remove->click();
    hydrocap::test::pumpEvents();
}

TEST(HydrocapGuiPlayer, EditorEffectDropOnVideoPicksAvailableTrack)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg.exe is required for the editor effect drop test";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString source = dir.filePath(QStringLiteral("effect-drop-source.mp4"));
    QString error;
    ASSERT_TRUE(makeRealClip(ffmpeg, source, &error)) << error.toStdString();

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(QFileInfo(source).absolutePath());
    recordings.openFile(source);
    auto* listPlayer = recordings.findChild<QMediaPlayer*>();
    ASSERT_NE(listPlayer, nullptr);
    const auto hasFrame = [](QMediaPlayer* decoder) {
        return decoder->videoSink() && decoder->videoSink()->videoFrame().isValid();
    };
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return hasFrame(listPlayer); }, 8000));
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto* preview = editorWindow->findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* track = editorWindow->findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* zoom = editorWindow->findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* timeLabel = editorWindow->findChild<QLabel*>(QStringLiteral("editorTime"));
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(track, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_NE(timeLabel, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 8000));

    zoom->setValue(86);
    hydrocap::test::pumpEvents();
    const QPoint videoPoint(280, 50);
    const QPoint effectPoint(280, 95);
    QMimeData effect;
    effect.setData(QStringLiteral("application/x-hydrocap-effect"), QByteArray::number(0));

    const auto scanRow = [track](int y) {
        const QImage image = track->grab().toImage();
        const qreal dpr = image.devicePixelRatio();
        const int yPx = qRound(y * dpr);
        const QColor highlight = track->palette().color(QPalette::Highlight);
        int first = -1;
        int last = -1;
        for (int x = qRound(108 * dpr); x < image.width(); ++x) {
            const QColor color = image.pixelColor(x, yPx);
            if (color == highlight) {
                continue;
            }
            if (color.blue() - color.red() > 30 && color.blue() - color.green() > 20
                && color.blue() > 100 && color.red() < 220) {
                if (first < 0) {
                    first = qRound(x / dpr);
                }
                last = qRound(x / dpr);
            }
        }
        return QPair<int, int>(first, last);
    };
    const auto dragPreview = [&](const QPoint& point) {
        QDragEnterEvent enter(point, Qt::CopyAction, &effect, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &enter);
        EXPECT_TRUE(enter.isAccepted());
        QDragMoveEvent move(point, Qt::CopyAction, &effect, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &move);
        EXPECT_TRUE(move.isAccepted());
        hydrocap::test::pumpEvents();
    };
    const auto dropAt = [&](const QPoint& point) {
        QDropEvent drop(point, Qt::CopyAction, &effect, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &drop);
        EXPECT_TRUE(drop.isAccepted());
        hydrocap::test::pumpEvents();
    };

    const QString timeBefore = timeLabel->text();
    // 拖到视频块上：第一条效果轨道为空，预览/落点应自动放到效果轨道。
    dragPreview(videoPoint);
    EXPECT_EQ(track->height(), 118);
    const auto firstGhost = scanRow(95);
    EXPECT_GE(firstGhost.first, 0);
    EXPECT_NEAR(firstGhost.first, 280, 6);
    dropAt(videoPoint);
    EXPECT_EQ(track->height(), 118);
    EXPECT_GE(scanRow(95).first, 0);
    EXPECT_EQ(timeLabel->text(), timeBefore);

    // 原有效果轨道在同一时段已占用：再拖到效果轨道时自动选下一轨道，预览不改变布局高度。
    dragPreview(effectPoint);
    EXPECT_EQ(track->height(), 118);
    EXPECT_GE(scanRow(95).first, 0);
    dropAt(effectPoint);
    EXPECT_EQ(track->height(), 163);
    EXPECT_GE(scanRow(140).first, 0);
    EXPECT_EQ(timeLabel->text(), timeBefore);

    // 两条效果轨道都被占用：拖到视频块上时预览第三条效果轨道，放下后真正新增。
    dragPreview(videoPoint);
    EXPECT_EQ(track->height(), 163);
    EXPECT_GE(scanRow(140).first, 0);
    dropAt(videoPoint);
    EXPECT_EQ(track->height(), 208);
    EXPECT_GE(scanRow(185).first, 0);
    EXPECT_EQ(timeLabel->text(), timeBefore);
}

TEST(HydrocapGuiPlayer, EditorZoomDropAddsEffectsForEveryRecordedClick)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg.exe is required for the editor click-drop test";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString source = dir.filePath(QStringLiteral("zoom-clicks-source.mp4"));
    QString error;
    ASSERT_TRUE(makeRealClip(ffmpeg, source, &error)) << error.toStdString();

    QFile sidecar(source + QStringLiteral(".input.json"));
    ASSERT_TRUE(sidecar.open(QIODevice::WriteOnly));
    sidecar.write(R"({"version":1,"events":[)"
                  R"({"kind":"click","ms":1000,"x":0.25,"y":0.25},)"
                  R"({"kind":"click","ms":1500,"x":0.5,"y":0.5},)"
                  R"({"kind":"click","ms":1800,"x":0.75,"y":0.75}]})");
    sidecar.close();

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(QFileInfo(source).absolutePath());
    recordings.openFile(source);
    auto* listPlayer = recordings.findChild<QMediaPlayer*>();
    ASSERT_NE(listPlayer, nullptr);
    const auto hasFrame = [](QMediaPlayer* decoder) {
        return decoder->videoSink() && decoder->videoSink()->videoFrame().isValid();
    };
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return hasFrame(listPlayer); }, 8000));
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto* preview = editorWindow->findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* track = editorWindow->findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* zoom = editorWindow->findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* timeLabel = editorWindow->findChild<QLabel*>(QStringLiteral("editorTime"));
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(track, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_NE(timeLabel, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 8000));

    zoom->setValue(86);
    hydrocap::test::pumpEvents();
    QMimeData effect;
    effect.setData(QStringLiteral("application/x-hydrocap-effect"), QByteArray::number(0));
    const QPoint videoPoint(280, 50);
    const auto scanRow = [track](int y) {
        const QImage image = track->grab().toImage();
        const qreal dpr = image.devicePixelRatio();
        const int yPx = qRound(y * dpr);
        const QColor highlight = track->palette().color(QPalette::Highlight);
        int first = -1;
        int last = -1;
        for (int x = qRound(108 * dpr); x < image.width(); ++x) {
            const QColor color = image.pixelColor(x, yPx);
            if (color == highlight) {
                continue;
            }
            if (color.blue() - color.red() > 30 && color.blue() - color.green() > 20
                && color.blue() > 100 && color.red() < 220) {
                if (first < 0) {
                    first = qRound(x / dpr);
                }
                last = qRound(x / dpr);
            }
        }
        return QPair<int, int>(first, last);
    };

    const QString timeBefore = timeLabel->text();
    QDragEnterEvent enter(videoPoint, Qt::CopyAction, &effect, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &enter);
    ASSERT_TRUE(enter.isAccepted());
    QDragMoveEvent move(videoPoint, Qt::CopyAction, &effect, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &move);
    ASSERT_TRUE(move.isAccepted());
    hydrocap::test::pumpEvents();

    // 三个点击添加三个放大效果，全部放在同一轨道；
    // 相邻点击重叠时缩短前一个效果，而不是额外增加轨道。
    EXPECT_EQ(track->height(), 118);
    const auto firstGhost = scanRow(95);
    ASSERT_GE(firstGhost.first, 0);
    EXPECT_NEAR(firstGhost.first, 155, 5); // 450 ms of lead-in before the first click.

    QDropEvent drop(videoPoint, Qt::CopyAction, &effect, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &drop);
    ASSERT_TRUE(drop.isAccepted());
    hydrocap::test::pumpEvents();
    EXPECT_EQ(track->height(), 118);
    const auto droppedRow = scanRow(95);
    EXPECT_NEAR(droppedRow.first, 155, 5);
    EXPECT_NEAR(droppedRow.second, 108 + qRound((1800 + 660 + 550) * .086), 8);
    EXPECT_EQ(timeLabel->text(), timeBefore);
}

TEST(HydrocapGuiPlayer, EditorEventEffectsAutoPlaceForCircleAndKey)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg.exe is required for the editor event drop test";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString source = dir.filePath(QStringLiteral("events-source.mp4"));
    QString error;
    ASSERT_TRUE(makeRealClip(ffmpeg, source, &error)) << error.toStdString();

    QFile sidecar(source + QStringLiteral(".input.json"));
    ASSERT_TRUE(sidecar.open(QIODevice::WriteOnly));
    sidecar.write(R"({"version":1,"events":[)"
                  R"({"kind":"click","ms":1000,"x":0.25,"y":0.25},)"
                  R"({"kind":"click","ms":1500,"x":0.5,"y":0.5},)"
                  R"({"kind":"key","ms":2600},)"
                  R"({"kind":"key","ms":2900}]})");
    sidecar.close();

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(QFileInfo(source).absolutePath());
    recordings.openFile(source);
    auto* listPlayer = recordings.findChild<QMediaPlayer*>();
    ASSERT_NE(listPlayer, nullptr);
    const auto hasFrame = [](QMediaPlayer* decoder) {
        return decoder->videoSink() && decoder->videoSink()->videoFrame().isValid();
    };
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return hasFrame(listPlayer); }, 8000));
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto* preview = editorWindow->findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* track = editorWindow->findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* zoom = editorWindow->findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* timeLabel = editorWindow->findChild<QLabel*>(QStringLiteral("editorTime"));
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(track, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_NE(timeLabel, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 8000));

    zoom->setValue(86);
    hydrocap::test::pumpEvents();
    const QPoint videoPoint(280, 50);
    const auto drag = [&](const QMimeData& mime) {
        QDragEnterEvent enter(videoPoint, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &enter);
        ASSERT_TRUE(enter.isAccepted());
        QDragMoveEvent move(videoPoint, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &move);
        ASSERT_TRUE(move.isAccepted());
        hydrocap::test::pumpEvents();
    };
    const auto drop = [&](const QMimeData& mime) {
        QDropEvent event(videoPoint, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(track, &event);
        ASSERT_TRUE(event.isAccepted());
        hydrocap::test::pumpEvents();
    };
    const auto coloredAt = [&](int time, int effectTrack) {
        const QImage image = track->grab().toImage();
        const qreal dpr = image.devicePixelRatio();
        const int x = qRound((108 + time * 86.0 / 1000.0) * dpr);
        const int y = qRound((28 + (1 + effectTrack) * 45 + 10) * dpr);
        if (x < 0 || x >= image.width() || y < 0 || y >= image.height()) {
            return false;
        }
        return image.pixelColor(x, y).hsvSaturation() > 60;
    };

    const QString timeBefore = timeLabel->text();
    QMimeData circle;
    circle.setData(QStringLiteral("application/x-hydrocap-effect"), QByteArray::number(1));
    drag(circle);
    EXPECT_EQ(track->height(), 118);
    drop(circle);
    EXPECT_EQ(track->height(), 118);
    EXPECT_TRUE(coloredAt(1100, 0));
    EXPECT_TRUE(coloredAt(1600, 0));
    EXPECT_FALSE(coloredAt(1100, 1));

    QMimeData key;
    key.setData(QStringLiteral("application/x-hydrocap-effect"), QByteArray::number(2));
    drag(key);
    EXPECT_EQ(track->height(), 118);
    drop(key);
    EXPECT_EQ(track->height(), 118);
    EXPECT_TRUE(coloredAt(3200, 0));
    EXPECT_TRUE(coloredAt(3000, 0));
    EXPECT_EQ(timeLabel->text(), timeBefore);
}

TEST(HydrocapGuiPlayer, EditorEventEffectsRenderAtAnchorsAndShowKeyNames)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString imagePath = dir.filePath(QStringLiteral("pixels.png"));
    QImage still(320, 180, QImage::Format_RGB32);
    for (int y = 0; y < still.height(); ++y) {
        auto* line = reinterpret_cast<QRgb*>(still.scanLine(y));
        for (int x = 0; x < still.width(); ++x) {
            line[x] = (((x / 8) + (y / 8)) % 2 == 0) ? qRgb(30, 90, 180) : qRgb(230, 140, 40);
        }
    }
    ASSERT_TRUE(still.save(imagePath));
    QFile sidecar(imagePath + QStringLiteral(".input.json"));
    ASSERT_TRUE(sidecar.open(QIODevice::WriteOnly));
    sidecar.write(R"({"version":1,"events":[)"
                  R"({"kind":"move","ms":800,"x":0.25,"y":0.25},)"
                  R"({"kind":"move","ms":1000,"x":0.25,"y":0.25},)"
                  R"({"kind":"move","ms":1300,"x":0.75,"y":0.75},)"
                  R"({"kind":"click","ms":1000,"x":0.5,"y":0.5},)"
                  R"({"kind":"key","ms":1000,"key":"A","vk":65},)"
                  R"({"kind":"key","ms":1500,"key":"B","vk":66}]})");
    sidecar.close();

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(dir.path());
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto* assets = editorWindow->findChild<QListWidget*>(QStringLiteral("editorMediaLibrary"));
    auto* effects = editorWindow->findChild<QListWidget*>(QStringLiteral("editorEffectLibrary"));
    auto* preview = editorWindow->findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* track = editorWindow->findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* zoom = editorWindow->findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* scroll = editorWindow->findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* remove = editorWindow->findChild<QPushButton*>(QStringLiteral("editorDeleteSelection"));
    auto* timeLabel = editorWindow->findChild<QLabel*>(QStringLiteral("editorTime"));
    ASSERT_NE(assets, nullptr);
    ASSERT_NE(effects, nullptr);
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(track, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(remove, nullptr);
    ASSERT_NE(timeLabel, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([assets] {
        return assets->count() == 1
            && !assets->item(0)->data(Qt::UserRole + 2).value<QImage>().isNull();
    }, 12000)) << "图片素材缩略图没有生成";
    assets->itemDoubleClicked(assets->item(0));
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 4000));

    zoom->setValue(86);
    hydrocap::test::pumpEvents();
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();
    const auto sendMouse = [track](QEvent::Type type, const QPoint& point, Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, track->mapToGlobal(point), Qt::LeftButton, buttons,
                          Qt::NoModifier);
        QCoreApplication::sendEvent(track, &event);
    };
    const auto seekTo = [&](qint64 ms) {
        const int x = 108 + int(qRound64(ms * 86.0 / 1000.0));
        sendMouse(QEvent::MouseButtonPress, QPoint(x, 12), Qt::LeftButton);
        sendMouse(QEvent::MouseButtonRelease, QPoint(x, 12), Qt::NoButton);
        hydrocap::test::pumpEvents();
    };
    const auto frame = [preview] {
        return preview->pixmap().toImage().convertToFormat(QImage::Format_RGB32);
    };
    const auto diffBounds = [](const QImage& before, const QImage& after) {
        if (before.size() != after.size() || before.isNull()) {
            return QRect();
        }
        QRect bounds;
        for (int y = 0; y < before.height(); ++y) {
            const auto* a = reinterpret_cast<const QRgb*>(before.constScanLine(y));
            const auto* b = reinterpret_cast<const QRgb*>(after.constScanLine(y));
            for (int x = 0; x < before.width(); ++x) {
                if (qAbs(qRed(a[x]) - qRed(b[x])) + qAbs(qGreen(a[x]) - qGreen(b[x]))
                        + qAbs(qBlue(a[x]) - qBlue(b[x])) > 24) {
                    bounds |= QRect(x, y, 1, 1);
                }
            }
        }
        return bounds;
    };
    const auto waitChanged = [&](const QImage& reference) {
        return hydrocap::test::spinUntil([&] { return !preview->pixmap().isNull()
            && preview->pixmap().toImage().convertToFormat(QImage::Format_RGB32) != reference; },
            4000);
    };
    const auto waitRestored = [&](const QImage& reference) {
        return hydrocap::test::spinUntil([&] { return !preview->pixmap().isNull()
            && preview->pixmap().toImage().convertToFormat(QImage::Format_RGB32) == reference; },
            4000);
    };

    seekTo(1100);
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return timeLabel->text().startsWith(QStringLiteral("00:01")); },
                                        3000));
    const QImage base = frame();
    ASSERT_FALSE(base.isNull());

    const double sourceAspect = 320.0 / 180.0;
    double frameWidth = base.width();
    double frameHeight = base.height();
    if (frameWidth / frameHeight > sourceAspect) {
        frameWidth = frameHeight * sourceAspect;
    } else {
        frameHeight = frameWidth / sourceAspect;
    }
    const QRectF frameRect((base.width() - frameWidth) / 2.0,
                           (base.height() - frameHeight) / 2.0,
                           frameWidth, frameHeight);
    const auto framePixel = [&](double x, double y) {
        return QPoint(int(qRound(frameRect.left() + x * frameRect.width())),
                      int(qRound(frameRect.top() + y * frameRect.height())));
    };
    const auto similarColor = [](const QColor& a, const QColor& b) {
        return qAbs(a.red() - b.red()) + qAbs(a.green() - b.green())
            + qAbs(a.blue() - b.blue()) <= 24;
    };

    // 圆圈聚焦跟随鼠标位置移动，不再固定在最近一次点击处。
    seekTo(1050);
    effects->itemDoubleClicked(effects->item(1));
    ASSERT_TRUE(waitChanged(base)) << "圆圈聚焦没有改变预览";
    seekTo(1100);
    ASSERT_TRUE(waitChanged(base));
    const QImage circleA = frame();
    const QPoint focusA = framePixel(5.0 / 12.0, 5.0 / 12.0);
    const QPoint focusB = framePixel(0.75, 0.75);
    const QPoint corner = framePixel(0.1, 0.1);
    EXPECT_TRUE(similarColor(base.pixelColor(focusA), circleA.pixelColor(focusA)))
        << "聚焦圆圈中心应跟随鼠标位置";
    EXPECT_FALSE(similarColor(base.pixelColor(corner), circleA.pixelColor(corner)))
        << "聚焦圆圈外应该被压暗";
    seekTo(1450);
    const QImage circleB = frame();
    EXPECT_TRUE(similarColor(base.pixelColor(focusB), circleB.pixelColor(focusB)))
        << "聚焦圆圈应继续跟随鼠标移动到新位置";
    EXPECT_FALSE(similarColor(base.pixelColor(focusA), circleB.pixelColor(focusA)));
    remove->click();
    ASSERT_TRUE(waitRestored(base));

    // 区域马赛克应围绕点击点渲染，而不是贴在左上角。
    seekTo(1050);
    effects->itemDoubleClicked(effects->item(3));
    ASSERT_TRUE(waitChanged(base)) << "区域马赛克没有改变预览";
    seekTo(1100);
    ASSERT_TRUE(waitChanged(base));
    const QImage mosaic = frame();
    const QRect mosaicBounds = diffBounds(base, mosaic);
    ASSERT_FALSE(mosaicBounds.isEmpty());
    const QPoint mosaicCenter = framePixel(5.0 / 12.0, 5.0 / 12.0);
    EXPECT_NEAR(mosaicBounds.center().x(), mosaicCenter.x(), 24);
    EXPECT_NEAR(mosaicBounds.center().y(), mosaicCenter.y(), 24);
    EXPECT_GT(mosaicBounds.left(), base.width() / 4) << "区域马赛克不应出现在左上角";
    remove->click();
    ASSERT_TRUE(waitRestored(base));

    // 点击闪光应产生足够明显的扩散亮环。
    seekTo(1050);
    effects->itemDoubleClicked(effects->item(4));
    ASSERT_TRUE(waitChanged(base)) << "点击闪光没有改变预览";
    seekTo(1100);
    ASSERT_TRUE(waitChanged(base));
    const QImage flash = frame();
    const QRect flashBounds = diffBounds(base, flash);
    ASSERT_FALSE(flashBounds.isEmpty());
    // 点击闪光也和圆圈一样跟随鼠标；1100ms 处于 1000ms(.25,.25) 到 1300ms(.75,.75)
    // 之间，鼠标位置是 (5/12, 5/12)。
    const QPoint flashCenter = framePixel(5.0 / 12.0, 5.0 / 12.0);
    EXPECT_NEAR(flashBounds.center().x(), flashCenter.x(), 24);
    EXPECT_NEAR(flashBounds.center().y(), flashCenter.y(), 24);
    EXPECT_GT(flashBounds.left(), base.width() / 4) << "点击闪光不应出现在左上角";
    EXPECT_GT(flashBounds.width(), 90);
    remove->click();
    ASSERT_TRUE(waitRestored(base));

    // 按键显示是按键帽，并随着不同的按键名称变化。
    seekTo(900);
    effects->itemDoubleClicked(effects->item(2));
    seekTo(1100);
    ASSERT_TRUE(waitChanged(base)) << "按键显示没有改变预览";
    const QImage keyA = frame();
    const QRect keyBounds = diffBounds(base, keyA);
    ASSERT_FALSE(keyBounds.isEmpty());
    EXPECT_NEAR(keyBounds.center().x(), base.width() / 2, 24);
    EXPECT_GT(keyBounds.center().y(), base.height() * 3 / 4);
    seekTo(1600);
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return !preview->pixmap().isNull()
        && preview->pixmap().toImage().convertToFormat(QImage::Format_RGB32) != keyA; }, 4000))
        << "不同的按键名称没有刷新按键帽";
    remove->click();
    ASSERT_TRUE(waitRestored(base));

    // 文字标注在画面中央，和底部按键帽是两种完全不同的效果。
    seekTo(1100);
    effects->itemDoubleClicked(effects->item(5));
    ASSERT_TRUE(waitRestored(base)) << "淡入的第一帧不应出现硬切";
    seekTo(1350);
    ASSERT_TRUE(waitChanged(base)) << "文字标注没有改变预览";
    const QImage label = frame();
    const QRect labelBounds = diffBounds(base, label);
    ASSERT_FALSE(labelBounds.isEmpty());
    EXPECT_NEAR(labelBounds.center().x(), base.width() / 2, 24);
    EXPECT_NEAR(labelBounds.center().y(), base.height() / 2, 30);
    EXPECT_NE(label, keyA);
}

QList<QDialog*> visibleEditorSettings(QWidget& editor)
{
    auto dialogs = editor.findChildren<QDialog*>(QStringLiteral("editorSettingsWindow"));
    dialogs.removeIf([](const QDialog* dialog) { return !dialog->isVisible(); });
    return dialogs;
}

void openEditorSettings(QWidget& editor, QWidget* track, const QPoint& point,
                        QMessageBox::StandardButton answer = QMessageBox::NoButton)
{
    const auto ownedModal = [&editor]() -> QDialog* {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        for (const QObject* parent = dialog; parent; parent = parent->parent()) {
            if (parent == &editor) {
                return dialog;
            }
        }
        return nullptr;
    };
    bool answered = false;
    QTimer response;
    QObject::connect(&response, &QTimer::timeout, &editor, [&] {
        auto* prompt = qobject_cast<QMessageBox*>(ownedModal());
        if (prompt && prompt->objectName() == QStringLiteral("editorUnsavedSettingsPrompt")) {
            if (auto* button = prompt->button(answer); button && button->isEnabled()) {
                response.stop();
                answered = true;
                button->click();
            }
        }
    });
    if (answer != QMessageBox::NoButton) {
        response.start(20);
    }

    // A regression to a modal settings form or an unexpected prompt must not hang the test.
    QTimer deadline;
    deadline.setSingleShot(true);
    QObject::connect(&deadline, &QTimer::timeout, &editor, [&] {
        if (auto* dialog = ownedModal()) {
            ADD_FAILURE() << "Unexpected or unanswered modal dialog while opening editor settings";
            dialog->reject();
        }
    });
    deadline.start(3000);
    QMouseEvent event(QEvent::MouseButtonDblClick, point, track->mapToGlobal(point),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(track, &event);
    if (answer != QMessageBox::NoButton) {
        EXPECT_TRUE(answered) << "Changing targets must prompt about the unsaved settings";
    }
}

template <typename Inspect>
void inspectEditorSettings(QWidget& editor, QWidget* track, const QPoint& point, Inspect inspect)
{
    openEditorSettings(editor, track, point);
    const auto dialogs = visibleEditorSettings(editor);
    ASSERT_EQ(dialogs.size(), 1) << "The timeline block must open one settings window";
    QPointer<QDialog> dialog(dialogs.front());
    EXPECT_EQ(dialog->windowModality(), Qt::NonModal);
    inspect(*dialog);
    // Close a window left open by a read-only inspection or a fatal assertion in the callback.
    if (dialog && dialog->isVisible()) {
        dialog->reject();
    }
}

TEST(HydrocapGuiPlayer, EditorEffectFollowCanBeDisabled)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString imagePath = dir.filePath(QStringLiteral("follow.png"));
    QImage still(320, 180, QImage::Format_RGB32);
    for (int y = 0; y < still.height(); ++y) {
        auto* line = reinterpret_cast<QRgb*>(still.scanLine(y));
        for (int x = 0; x < still.width(); ++x) {
            line[x] = (((x / 8) + (y / 8)) % 2 == 0) ? qRgb(30, 90, 180) : qRgb(230, 140, 40);
        }
    }
    ASSERT_TRUE(still.save(imagePath));
    QFile sidecar(imagePath + QStringLiteral(".input.json"));
    ASSERT_TRUE(sidecar.open(QIODevice::WriteOnly));
    sidecar.write(R"({"version":1,"events":[)"
                  R"({"kind":"move","ms":800,"x":0.25,"y":0.25},)"
                  R"({"kind":"click","ms":1000,"x":0.5,"y":0.5},)"
                  R"({"kind":"move","ms":1300,"x":0.75,"y":0.75}]})");
    sidecar.close();

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(dir.path());
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto* assets = editorWindow->findChild<QListWidget*>(QStringLiteral("editorMediaLibrary"));
    auto* effects = editorWindow->findChild<QListWidget*>(QStringLiteral("editorEffectLibrary"));
    auto* preview = editorWindow->findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* track = editorWindow->findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* zoom = editorWindow->findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* scroll = editorWindow->findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* timeLabel = editorWindow->findChild<QLabel*>(QStringLiteral("editorTime"));
    ASSERT_NE(assets, nullptr);
    ASSERT_NE(effects, nullptr);
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(track, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_NE(scroll, nullptr);
    ASSERT_NE(timeLabel, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([assets] {
        return assets->count() == 1
            && !assets->item(0)->data(Qt::UserRole + 2).value<QImage>().isNull();
    }, 12000));
    assets->itemDoubleClicked(assets->item(0));
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 4000));

    zoom->setValue(86);
    hydrocap::test::pumpEvents();
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();
    const auto sendMouse = [track](QEvent::Type type, const QPoint& point, Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, track->mapToGlobal(point), Qt::LeftButton, buttons,
                          Qt::NoModifier);
        QCoreApplication::sendEvent(track, &event);
    };
    const auto seekTo = [&](qint64 ms) {
        const int x = 108 + int(qRound64(ms * 86.0 / 1000.0));
        sendMouse(QEvent::MouseButtonPress, QPoint(x, 12), Qt::LeftButton);
        sendMouse(QEvent::MouseButtonRelease, QPoint(x, 12), Qt::NoButton);
        hydrocap::test::pumpEvents();
    };
    const auto frame = [preview] {
        return preview->pixmap().toImage().convertToFormat(QImage::Format_RGB32);
    };
    const auto similarColor = [](const QColor& a, const QColor& b) {
        return qAbs(a.red() - b.red()) + qAbs(a.green() - b.green())
            + qAbs(a.blue() - b.blue()) <= 24;
    };

    seekTo(1000);
    ASSERT_TRUE(hydrocap::test::spinUntil([&] {
        return timeLabel->text().startsWith(QStringLiteral("00:01"));
    }, 3000));
    hydrocap::test::pumpEvents();
    const QImage base = frame();
    ASSERT_FALSE(base.isNull());

    effects->itemDoubleClicked(effects->item(1));
    seekTo(1150);
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return frame() != base; }, 4000));

    const double sourceAspect = 320.0 / 180.0;
    double frameWidth = base.width();
    double frameHeight = base.height();
    if (frameWidth / frameHeight > sourceAspect) {
        frameWidth = frameHeight * sourceAspect;
    } else {
        frameHeight = frameWidth / sourceAspect;
    }
    const QRectF frameRect((base.width() - frameWidth) / 2.0,
                           (base.height() - frameHeight) / 2.0, frameWidth, frameHeight);
    const QPoint focusB(int(qRound(frameRect.left() + 0.75 * frameRect.width())),
                        int(qRound(frameRect.top() + 0.75 * frameRect.height())));

    seekTo(1400);
    ASSERT_TRUE(hydrocap::test::spinUntil([&] {
        return frame() != base
            && similarColor(base.pixelColor(focusB), frame().pixelColor(focusB));
    }, 4000)) << "圆圈聚焦应继续跟随鼠标轨迹";
    const QImage following = frame();

    inspectEditorSettings(*editorWindow, track, QPoint(210, 95), [](QDialog& dialog) {
        auto* follow = dialog.findChild<QCheckBox*>(QStringLiteral("editorEffectFollow"));
        auto* buttons = dialog.findChild<QDialogButtonBox*>();
        ASSERT_TRUE(follow && buttons && buttons->button(QDialogButtonBox::Ok));
        follow->setChecked(false);
        buttons->button(QDialogButtonBox::Ok)->click();
    });
    seekTo(1400);
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return frame() != following; }, 4000))
        << "取消跟随后预览应固定在点击位置";
    const QImage fixed = frame();
    EXPECT_FALSE(similarColor(base.pixelColor(focusB), fixed.pixelColor(focusB)))
        << "取消跟随后圆圈应固定在点击位置，不再高亮鼠标当前点";
}

TEST(HydrocapGuiPlayer, EditorAutoZoomMergesNearbyClicksButKeepsDistantTargets)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath(QStringLiteral("zoom-clusters.png"));
    QImage still(320, 180, QImage::Format_RGB32);
    still.fill(QColor("#507090"));
    ASSERT_TRUE(still.save(path));
    QFile sidecar(path + QStringLiteral(".input.json"));
    ASSERT_TRUE(sidecar.open(QIODevice::WriteOnly));
    sidecar.write(R"({"version":1,"events":[)"
                  R"({"kind":"click","ms":1000,"x":0.25,"y":0.25},)"
                  R"({"kind":"click","ms":1150,"x":0.27,"y":0.26},)"
                  R"({"kind":"click","ms":1800,"x":0.75,"y":0.75}]})");
    sidecar.close();

    hydrocap::gui::HydrocapEditorWindow editor;
    editor.openRecording(path, dir.path());
    auto* preview = editor.findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* track = editor.findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* zoom = editor.findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* scroll = editor.findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* remove = editor.findChild<QPushButton*>(QStringLiteral("editorDeleteSelection"));
    auto* selected = editor.findChild<QPushButton*>(QStringLiteral("editorToggleAnimation"));
    ASSERT_TRUE(preview && track && zoom && scroll && remove && selected);
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return !preview->pixmap().isNull(); }, 4000));
    zoom->setValue(86);
    hydrocap::test::pumpEvents();
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();

    const QPoint videoPoint(200, 50);
    QMimeData effect;
    effect.setData(QStringLiteral("application/x-hydrocap-effect"), QByteArray::number(0));
    QDragEnterEvent enter(videoPoint, Qt::CopyAction, &effect, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &enter);
    ASSERT_TRUE(enter.isAccepted());
    QDragMoveEvent move(videoPoint, Qt::CopyAction, &effect, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &move);
    ASSERT_TRUE(move.isAccepted());
    QDropEvent drop(videoPoint, Qt::CopyAction, &effect, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &drop);
    ASSERT_TRUE(drop.isAccepted());
    const auto selectAt = [track](int ms) {
        const QPoint point(108 + qRound(ms * 86.0 / 1000.0), 95);
        QMouseEvent press(QEvent::MouseButtonPress, point, track->mapToGlobal(point),
                          Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(track, &press);
        QMouseEvent release(QEvent::MouseButtonRelease, point, track->mapToGlobal(point),
                            Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(track, &release);
        hydrocap::test::pumpEvents();
    };
    selectAt(1850);
    ASSERT_TRUE(selected->isEnabled()) << "the distant click must get its own block";
    remove->click();
    selectAt(900);
    ASSERT_TRUE(selected->isEnabled()) << "the early click cluster must have a separate block";
    remove->click();
    selectAt(1300);
    EXPECT_FALSE(selected->isEnabled()) << "the nearby click must not create a third block";
}

TEST(HydrocapGuiPlayer, EditorAutoEffectChainAnimationDefaults)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString imagePath = dir.filePath(QStringLiteral("chain.png"));
    QImage still(320, 180, QImage::Format_RGB32);
    for (int y = 0; y < still.height(); ++y) {
        auto* line = reinterpret_cast<QRgb*>(still.scanLine(y));
        for (int x = 0; x < still.width(); ++x) {
            line[x] = qRgb(x * 230 / still.width(), y * 230 / still.height(), 100);
        }
    }
    ASSERT_TRUE(still.save(imagePath));
    QFile sidecar(imagePath + QStringLiteral(".input.json"));
    ASSERT_TRUE(sidecar.open(QIODevice::WriteOnly));
    sidecar.write(R"({"version":1,"events":[)"
                  R"({"kind":"move","ms":0,"x":0.5,"y":0.5},)"
                  R"({"kind":"click","ms":1000,"x":0.25,"y":0.25},)"
                  R"({"kind":"click","ms":1800,"x":0.75,"y":0.75},)"
                  R"({"kind":"click","ms":3800,"x":0.5,"y":0.5}]})");
    sidecar.close();

    hydrocap::gui::HydrocapPlayerPage recordings;
    recordings.setRecordingsDirectory(dir.path());
    auto* entry = recordings.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    ASSERT_NE(entry, nullptr);
    entry->click();
    auto* editorWindow = hydrocap::gui::HydrocapPlayerPageTestAccess::editorWindow(recordings);
    ASSERT_NE(editorWindow, nullptr);
    auto* assets = editorWindow->findChild<QListWidget*>(QStringLiteral("editorMediaLibrary"));
    auto* preview = editorWindow->findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* track = editorWindow->findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* zoom = editorWindow->findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* scroll = editorWindow->findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    ASSERT_NE(assets, nullptr);
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(track, nullptr);
    ASSERT_NE(zoom, nullptr);
    ASSERT_NE(scroll, nullptr);
    ASSERT_TRUE(hydrocap::test::spinUntil([assets] {
        return assets->count() == 1
            && !assets->item(0)->data(Qt::UserRole + 2).value<QImage>().isNull();
    }, 12000));
    assets->itemDoubleClicked(assets->item(0));
    ASSERT_TRUE(hydrocap::test::spinUntil([preview] { return !preview->pixmap().isNull(); }, 4000));

    zoom->setValue(86);
    hydrocap::test::pumpEvents();
    scroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();
    const auto sendMouse = [track](QEvent::Type type, const QPoint& point, Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, track->mapToGlobal(point), Qt::LeftButton, buttons,
                          Qt::NoModifier);
        QCoreApplication::sendEvent(track, &event);
    };
    const auto seekTo = [&](qint64 ms) {
        const int x = 108 + int(qRound64(ms * 86.0 / 1000.0));
        sendMouse(QEvent::MouseButtonPress, QPoint(x, 12), Qt::LeftButton);
        sendMouse(QEvent::MouseButtonRelease, QPoint(x, 12), Qt::NoButton);
        hydrocap::test::pumpEvents();
    };
    const auto frame = [preview] {
        return preview->pixmap().toImage().convertToFormat(QImage::Format_RGB32);
    };
    const auto sameImage = [](const QImage& a, const QImage& b) {
        if (a.size() != b.size() || a.format() != b.format() || a.isNull()) {
            return a.isNull() && b.isNull();
        }
        for (int y = 0; y < a.height(); ++y) {
            const size_t bytes = size_t(a.width()) * sizeof(QRgb);
            if (std::memcmp(a.constScanLine(y), b.constScanLine(y), bytes) != 0) {
                return false;
            }
        }
        return true;
    };

    const QPoint videoPoint(200, 50);
    QMimeData effect;
    effect.setData(QStringLiteral("application/x-hydrocap-effect"), QByteArray::number(0));
    QDragEnterEvent enter(videoPoint, Qt::CopyAction, &effect, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &enter);
    ASSERT_TRUE(enter.isAccepted());
    QDragMoveEvent move(videoPoint, Qt::CopyAction, &effect, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &move);
    ASSERT_TRUE(move.isAccepted());
    QDropEvent drop(videoPoint, Qt::CopyAction, &effect, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(track, &drop);
    ASSERT_TRUE(drop.isAccepted());
    hydrocap::test::pumpEvents();

    const auto difference = [](const QImage& a, const QImage& b) {
        if (a.isNull() || a.size() != b.size()) {
            return 1e6;
        }
        double total = 0;
        int count = 0;
        for (int y = 0; y < a.height(); y += 3) {
            for (int x = 0; x < a.width(); x += 3) {
                total += std::abs(qRed(a.pixel(x, y)) - qRed(b.pixel(x, y)));
                ++count;
            }
        }
        return total / std::max(1, count);
    };

    // 画面在点击前起势，并连续越过两个效果块的边界。边界处不应比整个平移更跳。
    seekTo(500);
    const QImage fullScreen = frame();
    seekTo(950);
    EXPECT_FALSE(sameImage(fullScreen, frame()));
    seekTo(1340);
    const QImage beforeBoundary = frame();
    seekTo(1370);
    const QImage afterBoundary = frame();
    seekTo(2450);
    const QImage secondFull = frame();
    EXPECT_LT(difference(beforeBoundary, afterBoundary), difference(beforeBoundary, secondFull) * 0.5);
    EXPECT_FALSE(sameImage(afterBoundary, fullScreen));
    seekTo(3180);
    EXPECT_TRUE(sameImage(frame(), fullScreen)) << "有空档时镜头应恢复全景";
    seekTo(1370);
    EXPECT_TRUE(sameImage(frame(), afterBoundary)) << "同一时间点的画面不依赖播放头移动方向";

    // 自动衔接可单独关闭，恢复该段的正常入退场。
    inspectEditorSettings(*editorWindow, track, QPoint(210, 95), [](QDialog& dialog) {
        auto* connects = dialog.findChild<QCheckBox*>(QStringLiteral("editorEffectConnectAuto"));
        auto* buttons = dialog.findChild<QDialogButtonBox*>();
        ASSERT_TRUE(connects && buttons && buttons->button(QDialogButtonBox::Ok));
        EXPECT_TRUE(connects->isChecked());
        connects->setChecked(false);
        buttons->button(QDialogButtonBox::Ok)->click();
    });
    seekTo(1370);
    EXPECT_LT(difference(frame(), fullScreen), difference(afterBoundary, fullScreen));
}

TEST(HydrocapGuiPlayer, EditorAnimationInterpolationAndTrimming)
{
    using namespace hydrocap::gui::editor;
    Channels channels;
    auto& scale = channels[int(Property::Scale)];
    putKey(scale, Keyframe{800, 4.0, Curve::EaseOut});
    putKey(scale, Keyframe{200, 2.0, Curve::Hold});
    EXPECT_DOUBLE_EQ(valueAt(scale, 0, 1), 2);
    EXPECT_DOUBLE_EQ(valueAt(scale, 799, 1), 2);
    EXPECT_DOUBLE_EQ(valueAt(scale, 800, 1), 4);
    EXPECT_DOUBLE_EQ(valueAt(scale, 1500, 1), 4);
    setValue(scale, 200, 2.5);
    ASSERT_EQ(scale.size(), 2);
    EXPECT_EQ(scale.front().curve, Curve::Hold);

    scale.front().curve = Curve::Bezier;
    scale.front().first = QPointF(0.55, 0.0);
    scale.front().second = QPointF(0.9, 0.4);
    const auto halfway = valueAt(scale, 500, 1);
    EXPECT_GT(halfway, 2.5);
    EXPECT_LT(halfway, 3.25);
    rebase(channels, 350);
    EXPECT_EQ(scale.front().time, -150);
    EXPECT_DOUBLE_EQ(valueAt(scale, 150, 1), halfway);
}

TEST(HydrocapGuiPlayer, EditorCameraHoldsThroughJitterAndSettlesOnSustainedDiagonalMotion)
{
    using namespace hydrocap::gui::editor;
    CameraSettings settings;
    settings.mode = CameraMode::Follow;
    const QPointF start(.38, .40);
    const QPointF goal(.62, .65);
    CameraPath samples{{0, start, 1.4}};
    for (int ms = 10; ms <= 280; ms += 10) {
        const double direction = ms % 20 == 0 ? 1 : -1;
        samples.append(CameraSample{ms, start + direction * QPointF(.024, .018), 1.4});
    }
    samples.append(CameraSample{290, start, 1.4});
    samples.append(CameraSample{300, {.49, .51}, 1.4});
    samples.append(CameraSample{340, {.55, .57}, 1.4});
    samples.append(CameraSample{380, {.60, .62}, 1.4});
    for (int ms : {420, 440, 460, 510, 590, 780, 1100}) {
        samples.append(CameraSample{ms, goal, 1.4});
    }

    const auto path = buildCameraPath(samples, settings);
    const auto at = [&path](qint64 ms) { return cameraSubjectAt(path, ms, {}); };
    for (int ms = 0; ms <= 280; ms += 5) {
        EXPECT_EQ(at(ms), start) << "jitter moved the camera at " << ms << " ms";
    }
    EXPECT_EQ(at(-20), start);
    EXPECT_EQ(at(380), start) << "motion needs time to be confirmed";
    QPointF previous = at(420);
    EXPECT_EQ(previous, start) << "retargeting should not jump";
    for (int ms : {440, 460, 510, 590, 780, 1100}) {
        const QPointF current = at(ms);
        EXPECT_GT(current.x(), previous.x());
        EXPECT_GT(current.y(), previous.y());
        EXPECT_LE(current.x(), goal.x());
        EXPECT_LE(current.y(), goal.y());
        previous = current;
    }
    EXPECT_LT(at(440).x() - start.x(), at(460).x() - at(440).x());
    EXPECT_LT(at(440).y() - start.y(), at(460).y() - at(440).y());
    EXPECT_EQ(at(450), (at(440) + at(460)) / 2);
    EXPECT_NEAR(at(780).x(), goal.x(), .006);
    EXPECT_NEAR(at(780).y(), goal.y(), .006);
    EXPECT_EQ(at(1200), at(1100));
    EXPECT_EQ(cameraSubjectAt({}, 100, goal), goal);

    const QPointF subtle = start + QPointF(.020, .015);
    const CameraPath subtleMotion{{0, start, 1.4}, {100, subtle, 1.4}, {120, subtle, 1.4},
        {160, subtle, 1.4}, {200, subtle, 1.4}, {240, subtle, 1.4}};
    EXPECT_EQ(cameraSubjectAt(buildCameraPath(subtleMotion, settings), 240, {}), start);
    settings.sensitivity = .02;
    settings.confirmMs = 20;
    const auto sensitive = buildCameraPath(subtleMotion, settings);
    settings.settleMs = 80;
    const auto fast = buildCameraPath(subtleMotion, settings);
    EXPECT_GT(cameraSubjectAt(sensitive, 200, {}).x(), start.x());
    EXPECT_GT(cameraSubjectAt(fast, 200, {}).x(), cameraSubjectAt(sensitive, 200, {}).x());
    EXPECT_NEAR(cameraSubjectAt(fast, 200, {}).x(), subtle.x(), .001);
    EXPECT_NEAR(cameraSubjectAt(fast, 200, {}).y(), subtle.y(), .001);
}

TEST(HydrocapGuiPlayer, EditorCameraPrioritizesClicksAndCanPanWhenTheSubjectReachesAnEdge)
{
    using namespace hydrocap::gui::editor;
    CameraSettings settings;
    settings.mode = CameraMode::Follow;
    const QPointF start(.4, .5);
    const QPointF target(.7, .5);
    const CameraPath samples{{0, start, 2}, {100, target, 2}, {140, target, 2},
        {180, target, 2}, {220, target, 2}, {260, target, 2}};
    const auto edged = buildCameraPath(samples, settings);
    settings.edgeMargin = 0;
    const auto ordinary = buildCameraPath(samples, settings);
    EXPECT_EQ(cameraSubjectAt(ordinary, 180, {}), start);
    EXPECT_GT(cameraSubjectAt(edged, 180, {}).x(), start.x());

    CameraPath clicks = samples;
    clicks.insert(2, CameraSample{100, target, 2, true});
    clicks.insert(3, CameraSample{100, {.1, .5}, 2});
    const auto prioritized = buildCameraPath(clicks, settings);
    ASSERT_EQ(prioritized.size(), samples.size());
    EXPECT_TRUE(prioritized.at(1).priority);
    EXPECT_EQ(cameraSubjectAt(prioritized, 100, {}), start) << "clicks retarget, not jump";
    const QPointF afterClick = cameraSubjectAt(prioritized, 180, {});
    EXPECT_GT(afterClick.x(), cameraSubjectAt(edged, 180, {}).x());
    EXPECT_LT(afterClick.x(), target.x());
    EXPECT_DOUBLE_EQ(afterClick.y(), start.y());

    const QPointF atSourceEdge(.25, .5);
    const QPointF cursorNearEdge(.03, .5);
    const CameraPath pinned{{0, atSourceEdge, 2}, {100, cursorNearEdge, 2}, {140, cursorNearEdge, 2},
        {180, cursorNearEdge, 2}};
    settings.edgeMargin = .13;
    EXPECT_EQ(cameraSubjectAt(buildCameraPath(pinned, settings), 180, {}), atSourceEdge)
        << "edge urgency cannot help a crop already against the source edge";
}

TEST(HydrocapGuiPlayer, EditorZoomHoldsItsSafeAreaAndPansOnlyAfterSustainedMovement)
{
    using namespace hydrocap::gui::editor;
    const auto zoom = zoomFollowDefaults();
    const QPointF start(.45, .45);
    constexpr double scale = 2.0;
    CameraPath samples{{0, start, scale}, {150, {.60, .60}, scale, true},
                       {400, {.31, .58}, scale, true}, {600, {.70, .45}, scale, true},
                       {750, start, scale}, {900, {.70, .45}, scale}};
    for (int time = 910; time <= 3500; time += 10) {
        const QPointF cursor(time < 2000 ? .70 : .70 + (time % 20 == 0 ? .012 : -.012), .45);
        samples.append(CameraSample{time, cursor, scale, time % 100 == 0});
    }
    const auto path = buildCameraPath(samples, zoom);
    const auto at = [&](int time) { return cameraSubjectAt(path, time, {}); };
    EXPECT_EQ(zoom.mode, CameraMode::Follow);
    EXPECT_EQ(at(900), start) << "Clicks inside the safe area and short excursions must not pan";
    EXPECT_EQ(at(1170), start) << "The pointer must stay outside before the camera starts moving";
    EXPECT_GT(at(1230).x(), start.x());
    EXPECT_LT(at(1260).x() - at(1230).x(), at(1290).x() - at(1260).x());
    EXPECT_NEAR(at(3500).x(), .56525, .002);
    EXPECT_DOUBLE_EQ(at(3500).y(), start.y());
    EXPECT_NEAR(at(3500).x(), at(3000).x(), .001);
    for (qsizetype i = 1; i < path.size(); ++i) {
        EXPECT_GE(path[i].subject.x(), path[i - 1].subject.x() - 1e-9);
    }
}

TEST(HydrocapGuiPlayer, EditorZoomSlowsItsEndsAndLimitsThePeakInShortEffects)
{
    using namespace hydrocap::gui::editor;
    const auto weight = [](double elapsed, double length, Curve curve = Curve::Smooth) {
        return zoomEnvelope(elapsed, length, 450, 550, curve, true);
    };
    EXPECT_DOUBLE_EQ(weight(0, 1800), 0.0);
    EXPECT_LT(weight(45, 1800), progress(Keyframe{}, .1));
    EXPECT_DOUBLE_EQ(weight(450, 1800), 1.0);
    EXPECT_DOUBLE_EQ(weight(1250, 1800), 1.0);
    EXPECT_NEAR(weight(1745, 1800), weight(45, 1800), .000001);
    EXPECT_DOUBLE_EQ(weight(1800, 1800), 0.0);
    EXPECT_NEAR(weight(225, 500), .50, .000001);
    EXPECT_DOUBLE_EQ(weight(500, 500), 0.0);
    EXPECT_DOUBLE_EQ(weight(45, 1800, Curve::Linear), .1);
    EXPECT_DOUBLE_EQ(zoomEnvelope(0, 300, 0, 0, Curve::Smooth, false), 1.0);
}

TEST(HydrocapGuiPlayer, EditorCameraMapsFramingAndClampsToSource)
{
    using namespace hydrocap::gui::editor;
    CameraSettings settings;
    settings.framing = {.65, .35};
    const QPointF subject(.60, .45);
    const CameraPose pose = cameraAt(subject, 2, settings);
    const QPointF mapped = pose.map(subject);
    EXPECT_NEAR(mapped.x(), settings.framing.x(), 1e-12);
    EXPECT_NEAR(mapped.y(), settings.framing.y(), 1e-12);
    const QPointF sample(.37, .72);
    const QPointF roundTrip = pose.unmap(pose.map(sample));
    EXPECT_NEAR(roundTrip.x(), sample.x(), 1e-12);
    EXPECT_NEAR(roundTrip.y(), sample.y(), 1e-12);

    const CameraPose clamped = clampCameraPose({{.05, .95}, 2}, true);
    EXPECT_EQ(clamped.center, QPointF(.25, .75));
    EXPECT_EQ(clamped.unmap(QPointF(0, 0)), QPointF(0, .5));
    EXPECT_EQ(clamped.unmap(QPointF(1, 1)), QPointF(.5, 1));
    EXPECT_EQ(clampCameraPose({{.05, .95}, 2}, false).center, QPointF(.05, .95));
    const CameraPose unity = cameraAt(subject, 1, settings);
    EXPECT_EQ(unity.center, QPointF(.5, .5));
    EXPECT_EQ(unity.map(sample), sample);
}

TEST(HydrocapGuiPlayer, EditorCameraAndZoomUseCollapsibleScrollableSettings)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath(QStringLiteral("camera.png"));
    QImage still(320, 180, QImage::Format_RGB32);
    still.fill(QColor("#507090"));
    ASSERT_TRUE(still.save(path));

    hydrocap::gui::HydrocapEditorWindow editor;
    editor.openRecording(path, dir.path());
    editor.show();
    auto* preview = editor.findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* effects = editor.findChild<QListWidget*>(QStringLiteral("editorEffectLibrary"));
    auto* track = editor.findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* timelineZoom = editor.findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* timelineScroll = editor.findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* remove = editor.findChild<QPushButton*>(QStringLiteral("editorDeleteSelection"));
    auto* inspector = editor.findChild<QWidget*>(QStringLiteral("editorEffectInspector"));
    ASSERT_TRUE(preview && effects && track && timelineZoom && timelineScroll && remove && inspector);
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return !preview->pixmap().isNull(); }, 4000));
    ASSERT_EQ(effects->count(), 7);
    auto* camera = effects->item(6);
    EXPECT_EQ(camera->text(), QStringLiteral("摄像机"));
    EXPECT_EQ(camera->data(Qt::UserRole).toInt(), 6);
    EXPECT_FALSE(camera->data(Qt::UserRole + 1).toString().isEmpty());

    timelineZoom->setValue(86);
    hydrocap::test::pumpEvents();
    timelineScroll->horizontalScrollBar()->setValue(0);
    hydrocap::test::pumpEvents();
    const auto checkForm = [](QWidget& form, bool cameraEffect) {
        auto* scroll = form.findChild<QScrollArea*>(QStringLiteral("editorEffectSettingsScroll"));
        auto* fold = form.findChild<QToolButton*>(cameraEffect
                ? QStringLiteral("editorCameraAdvanced") : QStringLiteral("editorCameraInheritance"));
        auto* zoom = form.findChild<QDoubleSpinBox*>(QStringLiteral("editorCameraZoom"));
        auto* follow = form.findChild<QCheckBox*>(QStringLiteral("editorEffectFollow"));
        auto* threshold = form.findChild<QDoubleSpinBox*>(QStringLiteral("editorCameraThreshold"));
        ASSERT_TRUE(scroll && scroll->widget() && fold && zoom && follow && threshold);
        EXPECT_TRUE(scroll->widgetResizable());
        EXPECT_TRUE(scroll->isAncestorOf(fold));
        EXPECT_TRUE(fold->isCheckable());
        EXPECT_FALSE(fold->isChecked());
        EXPECT_TRUE(zoom->isVisibleTo(scroll->widget()));
        EXPECT_EQ(follow->isVisibleTo(scroll->widget()), cameraEffect);
        EXPECT_FALSE(threshold->isVisibleTo(scroll->widget()));
        fold->click();
        EXPECT_TRUE(fold->isChecked());
        EXPECT_TRUE(follow->isVisibleTo(scroll->widget()));
        EXPECT_TRUE(threshold->isVisibleTo(scroll->widget()));
        fold->click();
        EXPECT_FALSE(threshold->isVisibleTo(scroll->widget()));
    };
    const auto checkSide = [&](bool cameraEffect) {
        auto* pane = inspector->findChild<QWidget*>(QStringLiteral("editorSettingsPane"));
        ASSERT_TRUE(pane && pane->isVisible());
        checkForm(*pane, cameraEffect);
    };

    const QPoint effectPoint(108 + 43, 95); // 500 ms, first effect track.
    effects->itemDoubleClicked(camera);
    ASSERT_TRUE(remove->isEnabled());
    checkSide(true);
    for (const bool change : {true, false}) {
        inspectEditorSettings(editor, track, effectPoint, [&](QDialog& dialog) {
            EXPECT_EQ(dialog.windowTitle(), camera->text());
            checkForm(dialog, true);
            auto* zoom = dialog.findChild<QDoubleSpinBox*>(QStringLiteral("editorCameraZoom"));
            auto* follow = dialog.findChild<QCheckBox*>(QStringLiteral("editorEffectFollow"));
            auto* threshold = dialog.findChild<QDoubleSpinBox*>(QStringLiteral("editorCameraThreshold"));
            ASSERT_TRUE(zoom && follow && threshold);
            EXPECT_EQ(follow->isChecked(), !change);
            if (change) {
                auto* buttons = dialog.findChild<QDialogButtonBox*>();
                ASSERT_TRUE(buttons && buttons->button(QDialogButtonBox::Ok));
                zoom->setValue(1.75);
                follow->setChecked(true);
                threshold->setValue(24);
                buttons->button(QDialogButtonBox::Ok)->click();
            } else {
                EXPECT_DOUBLE_EQ(zoom->value(), 1.75);
                EXPECT_DOUBLE_EQ(threshold->value(), 24);
            }
        });
    }
    remove->click();
    auto* zoom = effects->item(0);
    effects->itemDoubleClicked(zoom);
    ASSERT_TRUE(remove->isEnabled());
    checkSide(false);
    inspectEditorSettings(editor, track, effectPoint, [&](QDialog& dialog) {
        EXPECT_EQ(dialog.windowTitle(), zoom->text());
        checkForm(dialog, false);
    });
}

TEST(HydrocapGuiPlayer, EditorZoomSettingsPreviewUsesEditorAndIsTransactional)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath(QStringLiteral("settings-gradient.png"));
    QImage image(320, 180, QImage::Format_RGB32);
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            image.setPixel(x, y, qRgb(x * 255 / image.width(), y * 255 / image.height(), 110));
        }
    }
    ASSERT_TRUE(image.save(path));

    hydrocap::gui::HydrocapEditorWindow editor;
    editor.openRecording(path, dir.path());
    editor.show();
    auto* preview = editor.findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* time = editor.findChild<QLabel*>(QStringLiteral("editorTime"));
    auto* effects = editor.findChild<QListWidget*>(QStringLiteral("editorEffectLibrary"));
    auto* track = editor.findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* pixelsPerSecond = editor.findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* scroll = editor.findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    ASSERT_TRUE(preview && time && effects && track && pixelsPerSecond && scroll);
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return !preview->pixmap().isNull(); }, 4000));
    ASSERT_NE(effects->item(0), nullptr);
    EXPECT_EQ(effects->item(0)->text(), QStringLiteral("放大"));
    effects->itemDoubleClicked(effects->item(0));
    pixelsPerSecond->setValue(200);
    scroll->horizontalScrollBar()->setValue(0);
    const int x = 108 + 100; // 500 ms, inside the zoom effect and past its entry animation.
    const QPoint ruler(x, 12);
    QMouseEvent press(QEvent::MouseButtonPress, ruler, track->mapToGlobal(ruler),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(track, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, ruler, track->mapToGlobal(ruler),
                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(track, &release);
    ASSERT_TRUE(time->text().startsWith(QStringLiteral("00:00.500")));
    const QString committedTime = time->text();
    const QImage committedFrame = preview->pixmap().toImage();
    ASSERT_FALSE(committedFrame.isNull());

    const QPoint effectPoint(x, 95);
    const QPoint clipPoint(x, 50);
    const auto zoomField = [](QDialog* dialog) {
        return dialog->findChild<QDoubleSpinBox*>(QStringLiteral("editorCameraZoom"));
    };
    const auto trimField = [](QDialog* dialog) {
        return dialog->findChild<QDoubleSpinBox*>(QStringLiteral("editorClipTrimStart"));
    };
    for (const auto answer : {QMessageBox::Discard, QMessageBox::Save}) {
        openEditorSettings(editor, track, effectPoint);
        const auto effectDialogs = visibleEditorSettings(editor);
        ASSERT_EQ(effectDialogs.size(), 1);
        const QPointer<QDialog> effectDialog(effectDialogs.front());
        EXPECT_EQ(effectDialog->windowModality(), Qt::NonModal);
        EXPECT_EQ(effectDialog->findChild<QLabel*>(QStringLiteral("editorSettingsPreview")), nullptr);
        EXPECT_TRUE(effectDialog->findChildren<QSlider*>().isEmpty());
        auto* zoom = zoomField(effectDialog.data());
        ASSERT_NE(zoom, nullptr);
        auto* key = effectDialog->findChild<QToolButton*>(QStringLiteral("editorEffectScaleKey"));
        ASSERT_TRUE(key && key->isEnabled());
        EXPECT_EQ(key->parentWidget(), zoom->parentWidget());
        EXPECT_FALSE(key->isChecked()) << "Discard must also revert the trial keyframe";
        EXPECT_DOUBLE_EQ(zoom->value(), 1.8) << "Discard must not persist the trial zoom";
        ASSERT_TRUE(hydrocap::test::spinUntil([&] {
            return preview->pixmap().toImage() == committedFrame;
        }, 4000));
        zoom->setValue(2.5);
        if (answer == QMessageBox::Discard) {
            key->click();
            EXPECT_TRUE(key->isChecked());
        }
        ASSERT_TRUE(hydrocap::test::spinUntil([&] {
            const QImage after = preview->pixmap().toImage();
            return !after.isNull() && after.size() == committedFrame.size() && after != committedFrame;
        }, 4000)) << "Trial zoom must render in the main preview before saving";
        const QImage trialFrame = preview->pixmap().toImage();
        EXPECT_EQ(time->text(), committedTime);

        if (answer == QMessageBox::Discard) {
            openEditorSettings(editor, track, effectPoint);
            const auto repeated = visibleEditorSettings(editor);
            ASSERT_EQ(repeated.size(), 1);
            ASSERT_EQ(repeated.front(), effectDialog.data());
            ASSERT_NE(zoomField(repeated.front()), nullptr);
            EXPECT_DOUBLE_EQ(zoomField(repeated.front())->value(), 2.5)
                << "Reopening the same target must keep the draft";

            openEditorSettings(editor, track, clipPoint, QMessageBox::Cancel);
            const auto cancelled = visibleEditorSettings(editor);
            ASSERT_EQ(cancelled.size(), 1);
            ASSERT_EQ(cancelled.front(), effectDialog.data());
            ASSERT_NE(zoomField(cancelled.front()), nullptr);
            EXPECT_DOUBLE_EQ(zoomField(cancelled.front())->value(), 2.5);
            EXPECT_EQ(trimField(cancelled.front()), nullptr);
            EXPECT_EQ(time->text(), committedTime);
            EXPECT_EQ(preview->pixmap().toImage(), trialFrame);
        }

        openEditorSettings(editor, track, clipPoint, answer);
        const auto switched = visibleEditorSettings(editor);
        ASSERT_EQ(switched.size(), 1);
        EXPECT_EQ(switched.front()->windowModality(), Qt::NonModal);
        EXPECT_NE(trimField(switched.front()), nullptr);
        EXPECT_EQ(zoomField(switched.front()), nullptr);
        EXPECT_EQ(time->text(), committedTime);
        const QImage expected = answer == QMessageBox::Save ? trialFrame : committedFrame;
        EXPECT_TRUE(hydrocap::test::spinUntil([&] {
            return preview->pixmap().toImage() == expected;
        }, 4000));
    }
    inspectEditorSettings(editor, track, effectPoint, [&](QDialog& dialog) {
        auto* zoom = zoomField(&dialog);
        ASSERT_NE(zoom, nullptr);
        EXPECT_DOUBLE_EQ(zoom->value(), 2.5) << "Save must commit before switching targets";
    });
}

TEST(HydrocapGuiPlayer, ClosingEditorReleasesMediaAndReopenRestoresPreview)
{
    using namespace hydrocap::media;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath(QStringLiteral("close-editor.mp4"));
    HydrocapMediaExportSession encoding;
    std::string error;
    ASSERT_TRUE(encoding.open(path.toStdString(), HydrocapExportFormat::Mp4, 96, 64, 30, {}, &error))
        << error;
    HydrocapBgraFrame frame;
    frame.width = 96;
    frame.height = 64;
    frame.pixels.assign(96 * 64 * 4, 255);
    for (int i = 0; i < 30; ++i) {
        ASSERT_TRUE(encoding.writeFrame(frame, &error)) << error;
    }
    ASSERT_TRUE(encoding.finish(&error)) << error;

    hydrocap::gui::HydrocapEditorWindow editor;
    editor.openRecording(path, dir.path());
    auto* player = editor.findChild<QMediaPlayer*>();
    auto* sink = editor.findChild<QVideoSink*>();
    auto* preview = editor.findChild<QLabel*>(QStringLiteral("editorPreview"));
    ASSERT_TRUE(player && sink && preview);
    const auto previewReady = [&] {
        return !player->source().isEmpty() && sink->videoFrame().isValid() && !preview->pixmap().isNull();
    };
    ASSERT_TRUE(hydrocap::test::spinUntil(previewReady, 8000));
    const std::filesystem::path original(path.toStdWString());
    const std::filesystem::path renamed(dir.filePath(QStringLiteral("renamed.mp4")).toStdWString());
    for (bool escape : {false, true}) {
        if (escape) {
            QKeyEvent key(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
            QCoreApplication::sendEvent(&editor, &key);
        } else {
            ASSERT_TRUE(editor.close());
        }
        EXPECT_FALSE(editor.isVisible());
        EXPECT_TRUE(player->source().isEmpty());
        std::error_code moveError;
        ASSERT_TRUE(hydrocap::test::spinUntil([&] {
            std::filesystem::rename(original, renamed, moveError);
            return !moveError;
        })) << moveError.message();
        std::filesystem::rename(renamed, original, moveError);
        ASSERT_FALSE(moveError) << moveError.message();
        editor.openRecording(path, dir.path());
        ASSERT_TRUE(hydrocap::test::spinUntil(previewReady, 8000));
    }
}

TEST(HydrocapGuiPlayer, EditorClipSettingsPreviewSamplesTrimEndpointsWithoutCommitting)
{
    // Four runs of flat colors distinguish the hovered endpoints from the current playhead
    // and from the original final frame. Use the in-process exporter for a portable fixture.
    using namespace hydrocap::media;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath(QStringLiteral("settings-trim.mp4"));
    HydrocapMediaExportSession encoding;
    std::string error;
    ASSERT_TRUE(encoding.open(path.toStdString(), HydrocapExportFormat::Mp4, 96, 64, 20, {}, &error))
        << error;
    HydrocapBgraFrame frame;
    frame.width = 96;
    frame.height = 64;
    frame.pixels.resize(96 * 64 * 4);
    for (int i = 0; i < 60; ++i) {
        const int channel = i < 15 || i >= 54 ? 2 : i < 33 ? 1 : 0; // red, green, blue, red
        for (size_t offset = 0; offset < frame.pixels.size(); offset += 4) {
            for (int c = 0; c < 3; ++c) {
                frame.pixels[offset + c] = c == channel ? 255 : 0;
            }
            frame.pixels[offset + 3] = 255;
        }
        ASSERT_TRUE(encoding.writeFrame(frame, &error)) << error;
    }
    ASSERT_TRUE(encoding.finish(&error)) << error;
    HydrocapMediaProbe fixture;
    ASSERT_TRUE(HydrocapMediaEngine::probe(path.toStdString(), fixture, &error)) << error;
    ASSERT_GE(fixture.durationSeconds, 2.9);
    const double originalLength = qRound64(fixture.durationSeconds * 1000.0) / 1000.0;

    hydrocap::gui::HydrocapEditorWindow editor;
    editor.openRecording(path, dir.path());
    editor.show();
    auto* preview = editor.findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* time = editor.findChild<QLabel*>(QStringLiteral("editorTime"));
    auto* track = editor.findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* zoom = editor.findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* scroll = editor.findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* inspector = editor.findChild<QWidget*>(QStringLiteral("editorEffectInspector"));
    ASSERT_TRUE(preview && time && track && zoom && scroll && inspector);
    const auto showsColor = [](const QLabel* monitor, int component) {
        const QImage image = monitor->pixmap().toImage();
        if (image.isNull()) {
            return false;
        }
        const QRgb rgb = image.pixel(image.width() / 2, image.height() / 2);
        const int channels[] = {qRed(rgb), qGreen(rgb), qBlue(rgb)};
        return channels[component] > 160 && channels[(component + 1) % 3] < 75
            && channels[(component + 2) % 3] < 75;
    };
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return showsColor(preview, 0); }, 8000));
    zoom->setValue(200);
    scroll->horizontalScrollBar()->setValue(0);
    const QString originalTime = time->text();
    ASSERT_TRUE(originalTime.startsWith(QStringLiteral("00:00.000 / 00:03.")));

    for (const bool accept : {false, true}) {
        inspectEditorSettings(editor, track, QPoint(208, 50), [&](QDialog& dialog) {
            EXPECT_EQ(dialog.findChild<QLabel*>(QStringLiteral("editorSettingsPreview")), nullptr);
            auto* start = dialog.findChild<QDoubleSpinBox*>(QStringLiteral("editorClipTrimStart"));
            auto* end = dialog.findChild<QDoubleSpinBox*>(QStringLiteral("editorClipTrimEnd"));
            auto* buttons = dialog.findChild<QDialogButtonBox*>();
            ASSERT_TRUE(start && end && buttons);
            EXPECT_DOUBLE_EQ(start->value(), 0.0);
            EXPECT_DOUBLE_EQ(end->value(), originalLength);
            auto* side = inspector->findChild<QWidget*>(QStringLiteral("editorSettingsPane"));
            ASSERT_TRUE(side && side->isVisible());
            auto* sideStart = side->findChild<QDoubleSpinBox*>(QStringLiteral("editorClipTrimStart"));
            auto* sideEnd = side->findChild<QDoubleSpinBox*>(QStringLiteral("editorClipTrimEnd"));
            ASSERT_TRUE(sideStart && sideEnd);
            EXPECT_NE(sideStart, start);
            EXPECT_DOUBLE_EQ(sideStart->value(), 0.0);
            EXPECT_DOUBLE_EQ(sideEnd->value(), originalLength);
            ASSERT_TRUE(hydrocap::test::spinUntil([&] { return showsColor(preview, 0); }, 4000));
            const QImage committedTimeline = track->grab().toImage();
            start->setValue(1.350);
            ASSERT_TRUE(hydrocap::test::spinUntil([&] { return showsColor(preview, 1); }, 4000))
                << "Moving the start should preview the green frame at the new start";
            EXPECT_EQ(time->text(), originalTime);
            EXPECT_EQ(track->grab().toImage(), committedTimeline);
            end->setValue(2.450);
            ASSERT_TRUE(hydrocap::test::spinUntil([&] { return showsColor(preview, 2); }, 4000))
                << "Moving the end should preview the blue frame just inside the new end";
            EXPECT_EQ(time->text(), originalTime);
            EXPECT_EQ(track->grab().toImage(), committedTimeline);
            auto* close = buttons->button(accept ? QDialogButtonBox::Ok : QDialogButtonBox::Cancel);
            ASSERT_TRUE(close && close->isEnabled());
            close->click();
        });
        if (accept) {
            EXPECT_EQ(time->text(), QStringLiteral("00:00.000 / 00:02.450"));
            // The old playhead is now in a gap left by the accepted start trim.
            EXPECT_TRUE(preview->pixmap().isNull());
        } else {
            EXPECT_EQ(time->text(), originalTime);
            EXPECT_TRUE(hydrocap::test::spinUntil([&] { return showsColor(preview, 0); }, 4000));
        }
    }
    inspectEditorSettings(editor, track, QPoint(448, 50), [&](QDialog& dialog) {
        const auto* end = dialog.findChild<QDoubleSpinBox*>(QStringLiteral("editorClipTrimEnd"));
        ASSERT_NE(end, nullptr);
        EXPECT_DOUBLE_EQ(end->value(), 1.1) << "Reopening must show the retained 1.350–2.450 s clip";
    });
}

TEST(HydrocapGuiPlayer, EditorInspectorAndTimelineEditGroupedPositionKeys)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath(QStringLiteral("keyframe-lanes.png"));
    QImage image(320, 180, QImage::Format_RGB32);
    image.fill(QColor("#507090"));
    ASSERT_TRUE(image.save(path));

    hydrocap::gui::HydrocapEditorWindow editor;
    editor.openRecording(path, dir.path());
    editor.show();
    auto* preview = editor.findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* library = editor.findChild<QListWidget*>(QStringLiteral("editorEffectLibrary"));
    auto* track = editor.findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* scroll = editor.findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* zoom = editor.findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* time = editor.findChild<QLabel*>(QStringLiteral("editorTime"));
    auto* inspector = editor.findChild<QWidget*>(QStringLiteral("editorEffectInspector"));
    auto* toggle = editor.findChild<QAbstractButton*>(QStringLiteral("editorToggleKeyframeLanes"));
    auto* lane = editor.findChild<QWidget*>(QStringLiteral("editorKeyframeLane"));
    ASSERT_TRUE(preview && library && track && scroll && zoom && time && inspector && toggle && lane);
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return !preview->pixmap().isNull(); }, 4000));

    zoom->setValue(200); // 5 ms per pixel; the test times round-trip exactly.
    scroll->horizontalScrollBar()->setValue(0);
    const auto sendMouse = [](QWidget* widget, QEvent::Type type, const QPoint& point,
                              Qt::MouseButton button, Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, widget->mapToGlobal(point), button, buttons, Qt::NoModifier);
        QCoreApplication::sendEvent(widget, &event);
    };
    const auto click = [&](QWidget* widget, const QPoint& point) {
        sendMouse(widget, QEvent::MouseButtonPress, point, Qt::LeftButton, Qt::LeftButton);
        sendMouse(widget, QEvent::MouseButtonRelease, point, Qt::LeftButton, Qt::NoButton);
    };
    const auto timelineX = [zoom](int ms) { return 108 + qRound(ms * zoom->value() / 1000.0); };
    const auto seek = [&](int ms) { click(track, QPoint(timelineX(ms), 12)); };
    seek(200); // Begin the one-second Camera effect away from the timeline origin.
    ASSERT_TRUE(time->text().startsWith(QStringLiteral("00:00.200 /")));
    ASSERT_EQ(library->count(), 7);
    library->itemDoubleClicked(library->item(6));

    // The native pane follows the selected effect, and can be rebuilt after a timeline edit.
    QDoubleSpinBox* x = nullptr;
    QDoubleSpinBox* y = nullptr;
    QDoubleSpinBox* scale = nullptr;
    QToolButton* positionKey = nullptr;
    QToolButton* scaleKey = nullptr;
    const auto lookupRows = [&] {
        x = inspector->findChild<QDoubleSpinBox*>(QStringLiteral("editorEffectPositionX"));
        y = inspector->findChild<QDoubleSpinBox*>(QStringLiteral("editorEffectPositionY"));
        scale = inspector->findChild<QDoubleSpinBox*>(QStringLiteral("editorCameraZoom"));
        positionKey = inspector->findChild<QToolButton*>(QStringLiteral("editorEffectPositionKey"));
        scaleKey = inspector->findChild<QToolButton*>(QStringLiteral("editorEffectScaleKey"));
        return x && y && scale && positionKey && scaleKey;
    };
    ASSERT_TRUE(lookupRows());
    EXPECT_EQ(inspector->findChildren<QDoubleSpinBox*>(QStringLiteral("editorCameraZoom")).size(), 1);
    EXPECT_EQ(x->parentWidget(), positionKey->parentWidget());
    EXPECT_EQ(y->parentWidget(), positionKey->parentWidget());
    EXPECT_EQ(scale->parentWidget(), scaleKey->parentWidget());
    EXPECT_NE(positionKey->parentWidget(), scaleKey->parentWidget());
    ASSERT_TRUE(inspector->isVisible() && x->isVisible() && y->isVisible() && scale->isVisible());
    ASSERT_TRUE(x->isEnabled() && y->isEnabled() && scale->isEnabled() && positionKey->isEnabled());

    x->setValue(12.0);
    y->setValue(-10.0);
    seek(400);
    EXPECT_DOUBLE_EQ(x->value(), 12.0);
    EXPECT_DOUBLE_EQ(y->value(), -10.0);
    EXPECT_FALSE(positionKey->isChecked()) << "Static edits must not create a Position key";
    positionKey->click();
    ASSERT_TRUE(positionKey->isChecked());
    EXPECT_EQ(positionKey->text(), QStringLiteral("◆"));
    scale->setValue(2.25);
    EXPECT_FALSE(scaleKey->isChecked());

    seek(1000);
    EXPECT_DOUBLE_EQ(scale->value(), 2.25);
    EXPECT_EQ(positionKey->text(), QStringLiteral("◇"));
    y->setValue(50.0); // Already animated: editing Y keys the pair at this time.
    ASSERT_EQ(positionKey->text(), QStringLiteral("◆"));
    scaleKey->click();
    ASSERT_TRUE(scaleKey->isChecked());
    seek(850);
    const double yWithoutMiddleKey = y->value();
    seek(700);
    const double yAtMiddleKey = y->value();
    EXPECT_GT(yAtMiddleKey, -10.0);
    EXPECT_LT(yAtMiddleKey, 50.0) << "The first diamond must capture Y as well as X";
    ASSERT_GT(yWithoutMiddleKey, yAtMiddleKey);
    EXPECT_EQ(positionKey->text(), QStringLiteral("◇"));
    x->setValue(42.0); // This new key must also preserve the sampled Y value.
    ASSERT_EQ(positionKey->text(), QStringLiteral("◆"));

    ASSERT_TRUE(toggle->isCheckable());
    if (!toggle->isChecked()) {
        toggle->click();
    }
    hydrocap::test::pumpEvents();
    scroll->horizontalScrollBar()->setValue(0);
    ASSERT_TRUE(lane->isVisible());
    const auto marker = [&](int ms, int row) {
        const int xInLane = timelineX(ms) + scroll->viewport()->geometry().left()
            - scroll->horizontalScrollBar()->value();
        return QPoint(xInLane, (2 * row + 1) * lane->height() / 4); // Camera: Position, Scale.
    };
    seek(1350);
    EXPECT_FALSE(x->isEnabled());
    EXPECT_FALSE(y->isEnabled());
    EXPECT_FALSE(scale->isEnabled());
    ASSERT_TRUE(lane->rect().contains(marker(700, 0)));
    click(lane, marker(700, 0));
    ASSERT_TRUE(time->text().startsWith(QStringLiteral("00:00.700 /")));
    EXPECT_DOUBLE_EQ(x->value(), 42.0);

    sendMouse(lane, QEvent::MouseButtonPress, marker(700, 0), Qt::LeftButton, Qt::LeftButton);
    sendMouse(lane, QEvent::MouseMove, marker(850, 0), Qt::NoButton, Qt::LeftButton);
    sendMouse(lane, QEvent::MouseButtonRelease, marker(850, 0), Qt::LeftButton, Qt::NoButton);
    ASSERT_TRUE(time->text().startsWith(QStringLiteral("00:00.850 /")));
    ASSERT_TRUE(lookupRows());
    EXPECT_DOUBLE_EQ(x->value(), 42.0);
    EXPECT_DOUBLE_EQ(y->value(), yAtMiddleKey) << "Dragging Position must move both channels";
    EXPECT_EQ(positionKey->text(), QStringLiteral("◆"));

    QKeyEvent erase(QEvent::KeyPress, Qt::Key_Delete, Qt::NoModifier);
    QCoreApplication::sendEvent(lane, &erase);
    ASSERT_TRUE(lookupRows());
    ASSERT_TRUE(x->isEnabled() && y->isEnabled()) << "Delete must leave the selected effect intact";
    EXPECT_EQ(positionKey->text(), QStringLiteral("◇"));
    EXPECT_DOUBLE_EQ(x->value(), 12.0);
    EXPECT_DOUBLE_EQ(y->value(), yWithoutMiddleKey);
    click(lane, marker(1000, 1));
    EXPECT_TRUE(time->text().startsWith(QStringLiteral("00:01.000 /")));
    EXPECT_EQ(scaleKey->text(), QStringLiteral("◆")) << "Deleting Position must not touch the Scale lane";

    seek(650);
    EXPECT_EQ(positionKey->text(), QStringLiteral("◇"));
    const auto beforeDragX = x->value();
    const auto beforeDragY = y->value();
    const QPoint center = preview->rect().center();
    const QPoint right = center + QPoint(45, 0);
    sendMouse(preview, QEvent::MouseButtonPress, center, Qt::LeftButton, Qt::LeftButton);
    sendMouse(preview, QEvent::MouseMove, right, Qt::NoButton, Qt::LeftButton);
    sendMouse(preview, QEvent::MouseButtonRelease, right, Qt::LeftButton, Qt::NoButton);
    ASSERT_TRUE(lookupRows());
    EXPECT_EQ(positionKey->text(), QStringLiteral("◆")) << "Dragging the preview should record a Position key";
    EXPECT_LT(x->value(), beforeDragX);
    EXPECT_DOUBLE_EQ(y->value(), beforeDragY);
}

TEST(HydrocapGuiPlayer, EditorAnimationPanelEditsKeysInPreviewAndExport)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath(QStringLiteral("animation.png"));
    QImage image(320, 180, QImage::Format_RGB32);
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            image.setPixel(x, y, qRgb(x * 230 / image.width(), y * 230 / image.height(), 110));
        }
    }
    ASSERT_TRUE(image.save(path));

    hydrocap::gui::HydrocapEditorWindow editor;
    editor.openRecording(path, dir.path());
    editor.show();
    auto* preview = editor.findChild<QLabel*>(QStringLiteral("editorPreview"));
    auto* library = editor.findChild<QListWidget*>(QStringLiteral("editorEffectLibrary"));
    auto* track = editor.findChild<QWidget*>(QStringLiteral("editorTimeline"));
    auto* scroll = editor.findChild<QScrollArea*>(QStringLiteral("editorTimelineScroll"));
    auto* zoom = editor.findChild<QSlider*>(QStringLiteral("editorTimelineZoom"));
    auto* toggle = editor.findChild<QPushButton*>(QStringLiteral("editorToggleAnimation"));
    auto* key = editor.findChild<QPushButton*>(QStringLiteral("editorAddKey"));
    auto* previous = editor.findChild<QPushButton*>(QStringLiteral("editorPreviousKey"));
    auto* next = editor.findChild<QPushButton*>(QStringLiteral("editorNextKey"));
    auto* value = editor.findChild<QDoubleSpinBox*>(QStringLiteral("editorAnimationValue"));
    auto* curve = editor.findChild<QComboBox*>(QStringLiteral("editorKeyframeInterpolation"));
    auto* time = editor.findChild<QLabel*>(QStringLiteral("editorTime"));
    ASSERT_TRUE(preview && library && track && scroll && zoom && toggle && key && previous && next
                && value && curve && time);
    ASSERT_TRUE(hydrocap::test::spinUntil([&] { return !preview->pixmap().isNull(); }, 4000));
    library->itemDoubleClicked(library->item(0));
    ASSERT_TRUE(toggle->isEnabled());
    toggle->click();
    hydrocap::test::pumpEvents();
    zoom->setValue(200);
    scroll->horizontalScrollBar()->setValue(0);
    const auto seek = [track](int ms) {
        const QPoint point(108 + ms / 5, 12);
        QMouseEvent press(QEvent::MouseButtonPress, point, track->mapToGlobal(point),
                          Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(track, &press);
        QMouseEvent release(QEvent::MouseButtonRelease, point, track->mapToGlobal(point),
                            Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(track, &release);
    };
    seek(200);
    ASSERT_TRUE(key->isEnabled());
    key->click();
    value->setValue(2.0);
    seek(800);
    key->click();
    value->setValue(4.0);
    seek(500);
    EXPECT_DOUBLE_EQ(value->value(), 3.0);
    const QImage smoothPreview = preview->pixmap().toImage();
    ASSERT_FALSE(smoothPreview.isNull());
    ASSERT_TRUE(previous->isEnabled());
    previous->click();
    EXPECT_TRUE(time->text().startsWith(QStringLiteral("00:00.200")));
    ASSERT_TRUE(curve->isEnabled());
    const int hold = int(hydrocap::gui::editor::Curve::Hold);
    curve->setCurrentIndex(hold);
    curve->activated(hold);
    seek(500);
    EXPECT_DOUBLE_EQ(value->value(), 2.0);
    const auto heldPreview = preview->pixmap().toImage();
    EXPECT_NE(heldPreview, smoothPreview);

    auto* exportButton = editor.findChild<QPushButton*>(QStringLiteral("editorExport"));
    ASSERT_NE(exportButton, nullptr);
    const auto output = dir.filePath(QStringLiteral("keyframed.mp4"));
    int stage = 0;
    QTimer acceptDialogs;
    QObject::connect(&acceptDialogs, &QTimer::timeout, &editor, [&] {
        auto* modal = QApplication::activeModalWidget();
        if (stage == 0 && modal && modal->findChild<QComboBox*>(QStringLiteral("editorExportScope"))) {
            if (auto* buttons = modal->findChild<QDialogButtonBox*>()) {
                ++stage;
                buttons->button(QDialogButtonBox::Ok)->click();
            }
        } else if (stage == 1) {
            if (auto* file = qobject_cast<QFileDialog*>(modal)) {
                file->selectFile(output);
                if (auto* name = file->findChild<QLineEdit*>(QStringLiteral("fileNameEdit"))) {
                    name->setText(QFileInfo(output).fileName());
                }
                ++stage;
                QMetaObject::invokeMethod(file, "accept", Qt::QueuedConnection);
            }
        }
    });
    QTimer deadline;
    deadline.setSingleShot(true);
    QObject::connect(&deadline, &QTimer::timeout, &editor, [] {
        if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
            dialog->reject();
        }
    });
    acceptDialogs.start(20);
    deadline.start(5000);
    exportButton->click();
    deadline.stop();
    acceptDialogs.stop();
    ASSERT_EQ(stage, 2);
    ASSERT_TRUE(hydrocap::test::spinUntil([exportButton] {
        return exportButton->toolTip() == QStringLiteral("导出…");
    }, 15000));

    // Decode the exported frame using the in-process backend, not an external ffmpeg.exe fixture.
    using hydrocap::media::HydrocapMediaDecoder;
    HydrocapMediaDecoder decoder;
    hydrocap::media::HydrocapBgraFrame decoded;
    std::string error;
    ASSERT_TRUE(decoder.open(output.toStdString(), image.width(), image.height(), 30, 0.0, &error)) << error;
    for (int frame = 0; frame <= 15; ++frame) {
        ASSERT_EQ(decoder.read(decoded, &error), HydrocapMediaDecoder::ReadResult::Frame) << error;
    }
    ASSERT_EQ(decoded.width, image.width());
    ASSERT_EQ(decoded.height, image.height());
    const QImage exported(decoded.pixels.data(), decoded.width, decoded.height,
                          decoded.width * 4, QImage::Format_ARGB32);
    // Screen-space gradient measures zoom and is insensitive to small encoder color shifts.
    const auto redSpan = [](const QImage& frame) {
        double sum = 0;
        for (int i = 3; i <= 7; ++i) {
            const int y = frame.height() * i / 10;
            sum += qRed(frame.pixel(frame.width() * 3 / 4, y))
                 - qRed(frame.pixel(frame.width() / 4, y));
        }
        return sum / 5;
    };
    EXPECT_NEAR(redSpan(exported), redSpan(heldPreview), 8.0);
    EXPECT_GT(redSpan(exported), redSpan(smoothPreview) + 8.0);

    ASSERT_TRUE(next->isEnabled());
    next->click();
    EXPECT_TRUE(time->text().startsWith(QStringLiteral("00:00.800")));
    EXPECT_DOUBLE_EQ(value->value(), 4.0);
    auto* graph = editor.findChild<QWidget*>(QStringLiteral("editorAnimationCurve"));
    ASSERT_NE(graph, nullptr);
    const auto graphPoint = [graph, value](double tick, double scale) {
        return QPointF(64 + (graph->width() - 77) * tick,
                       graph->height() - 22 - (graph->height() - 33)
                           * (scale - value->minimum()) / (value->maximum() - value->minimum()));
    };
    const auto sendGraph = [graph](QEvent::Type type, const QPointF& point,
                                  Qt::MouseButton button, Qt::MouseButtons buttons) {
        QMouseEvent event(type, point, graph->mapToGlobal(point.toPoint()), button, buttons, Qt::NoModifier);
        QCoreApplication::sendEvent(graph, &event);
    };
    sendGraph(QEvent::MouseButtonPress, graphPoint(0.8, 4), Qt::LeftButton, Qt::LeftButton);
    sendGraph(QEvent::MouseMove, graphPoint(0.85, 4.5), Qt::NoButton, Qt::LeftButton);
    sendGraph(QEvent::MouseButtonRelease, graphPoint(0.85, 4.5), Qt::LeftButton, Qt::NoButton);
    EXPECT_TRUE(time->text().startsWith(QStringLiteral("00:00.850")));
    EXPECT_DOUBLE_EQ(value->value(), 4.5);
    key->click();
    seek(500);
    EXPECT_DOUBLE_EQ(value->value(), 2.0);
}

TEST(HydrocapGuiPlayer, RealBackendRendersClickFocus)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg.exe is required to generate and inspect the clip";
    }

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString source = dir.filePath(QStringLiteral("focus-source.mp4"));
    const QString output = dir.filePath(QStringLiteral("focus-output.mp4"));
    QString error;
    ASSERT_TRUE(makeRealClip(ffmpeg, source, &error)) << error.toStdString();

    hydrocap::mux::HydrocapLibavPostProcessFactory backend;
    auto transcoder = backend.createTranscoder();
    ASSERT_TRUE(transcoder.ok());
    hydrocap::port::HydrocapTranscodeRequest request;
    request.input = source.toStdWString();
    request.output = output.toStdWString();
    request.trimEnd = std::chrono::milliseconds(1500);
    request.clickFocus.push_back({std::chrono::milliseconds(200), .5, .5});
    hydrocap::port::HydrocapNullProgressObserver observer;
    const auto status = transcoder.value()->run(request, observer);
    ASSERT_TRUE(status.ok()) << status.message();

    const auto grayFrame = [&ffmpeg](const QString& path) {
        QProcess process;
        process.start(ffmpeg, {QStringLiteral("-v"), QStringLiteral("error"),
                               QStringLiteral("-ss"), QStringLiteral("0.4"),
                               QStringLiteral("-i"), path, QStringLiteral("-frames:v"),
                               QStringLiteral("1"), QStringLiteral("-pix_fmt"),
                               QStringLiteral("gray"), QStringLiteral("-f"),
                               QStringLiteral("rawvideo"), QStringLiteral("pipe:1")});
        if (!process.waitForFinished(15000) || process.exitCode() != 0) {
            return QByteArray();
        }
        return process.readAllStandardOutput();
    };
    const QByteArray original = grayFrame(source);
    const QByteArray focused = grayFrame(output);
    constexpr int width = 320;
    ASSERT_EQ(original.size(), width * 240);
    ASSERT_EQ(focused.size(), original.size());
    constexpr int center = 120 * width + 160;
    EXPECT_NEAR(static_cast<unsigned char>(focused[center]),
                static_cast<unsigned char>(original[center]), 10);
    const auto averageCorner = [](const QByteArray& image) {
        int sum = 0;
        for (int row = 0; row < 40; ++row) {
            for (int col = 0; col < 40; ++col) {
                sum += static_cast<unsigned char>(image[row * width + col]);
            }
        }
        return sum / 1600.0;
    };
    EXPECT_LT(averageCorner(focused), averageCorner(original) * 0.75);
}

TEST(HydrocapGuiPlayer, RealBackendSplitsAndJoinsOnDisk)
{
    // 本文件其余用例用假后端钉"界面递下去的请求"；这一条反过来，用真转码器/拼接器钉
    // "请求能变成盘上可播放的文件"——输出目录、`_partN` 命名、末尾 0 哨兵、合并顺序
    // 任何一处写错，假后端都看不出来。
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "找不到 ffmpeg.exe，跳过真文件链路";
    }
    const QString ffprobe =
        QFileInfo(ffmpeg).absoluteDir().filePath(QStringLiteral("ffprobe.exe"));
    if (!QFileInfo::exists(ffprobe)) {
        GTEST_SKIP() << "找不到与 ffmpeg 同目录的 ffprobe.exe";
    }

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString source = dir.filePath(QStringLiteral("source.mp4"));
    QString error;
    ASSERT_TRUE(makeRealClip(ffmpeg, source, &error)) << error.toStdString();

    [[maybe_unused]] HydrocapAutoDismissModal dismisser;
    hydrocap::mux::HydrocapLibavPostProcessFactory backend;
    HydrocapPlayerPage page(nullptr, true);
    page.setPostProcessFactory(&backend);
    page.openFile(source);
    auto* previewPlayer = page.findChild<QMediaPlayer*>();
    ASSERT_NE(previewPlayer, nullptr);
    ASSERT_NE(previewPlayer->videoSink(), nullptr);
    bool decodedFrame = false;
    const auto frameConnection = QObject::connect(previewPlayer->videoSink(), &QVideoSink::videoFrameChanged, &page,
        [&decodedFrame](const QVideoFrame& frame) { decodedFrame |= frame.isValid(); });
    const bool previewWorked = hydrocap::test::spinUntil([&decodedFrame] { return decodedFrame; }, 10000);
    QObject::disconnect(frameConnection);
    ASSERT_TRUE(previewWorked) << previewPlayer->errorString().toStdString();

    auto* splitSpin = page.findChild<QSpinBox*>(QStringLiteral("playerSplitPointSpin"));
    auto* splitExport = page.findChild<QPushButton*>(QStringLiteral("playerSplitExportButton"));
    auto* splitStatus = page.findChild<QLabel*>(QStringLiteral("playerSplitStatusLabel"));
    ASSERT_NE(splitSpin, nullptr);
    ASSERT_NE(splitExport, nullptr);
    ASSERT_NE(splitStatus, nullptr);
    // 刀口输入框的上限跟着播放器时长走；真实文件要等它加载完。
    ASSERT_TRUE(hydrocap::test::spinUntil([&splitSpin] { return splitSpin->maximum() >= 6000; },
                                        15000))
        << "真实文件加载后，刀口上限应该是时长（当前 " << splitSpin->maximum() << " ms）";

    addSplitPointAt(page, 2000);
    addSplitPointAt(page, 4000);
    splitExport->click();
    ASSERT_TRUE(hydrocap::test::spinUntil(
        [&splitStatus] { return splitStatus->text().contains(QStringLiteral("已导出 3 段")); },
        60000))
        << "真后端拆三段落盘失败：" << splitStatus->text().toStdString();

    const QString partsDir = dir.filePath(QStringLiteral("source_parts"));
    for (int part = 1; part <= 3; ++part) {
        const QString partPath =
            QDir(partsDir).filePath(QStringLiteral("source_part%1.mp4").arg(part));
        ASSERT_TRUE(QFileInfo::exists(partPath)) << partPath.toStdString();
        EXPECT_TRUE(hasAudioStream(ffprobe, partPath)) << "拆分不能丢音轨";
    }
    const QString firstPart = QDir(partsDir).filePath(QStringLiteral("source_part1.mp4"));
    const QString secondPart = QDir(partsDir).filePath(QStringLiteral("source_part2.mp4"));
    const double firstSeconds = probeDuration(ffprobe, firstPart).toDouble();
    const double secondSeconds = probeDuration(ffprobe, secondPart).toDouble();
    EXPECT_NEAR(firstSeconds, 2.0, 0.3) << "第一段应约 2 s，实际 " << firstSeconds;
    EXPECT_NEAR(secondSeconds, 2.0, 0.3) << "第二段应约 2 s，实际 " << secondSeconds;

    // 合并：按 [part1, part2] 顺序加入，产物应约 4 s 且带声音。
    auto* joinAddCurrent =
        page.findChild<QPushButton*>(QStringLiteral("playerJoinAddCurrentButton"));
    auto* joinOutput = page.findChild<QLineEdit*>(QStringLiteral("playerJoinOutputEdit"));
    auto* joinExport = page.findChild<QPushButton*>(QStringLiteral("playerJoinExportButton"));
    auto* joinStatus = page.findChild<QLabel*>(QStringLiteral("playerJoinStatusLabel"));
    ASSERT_NE(joinAddCurrent, nullptr);
    ASSERT_NE(joinOutput, nullptr);
    ASSERT_NE(joinExport, nullptr);
    ASSERT_NE(joinStatus, nullptr);

    page.openFile(firstPart);
    hydrocap::test::pumpEvents();
    joinAddCurrent->click();
    page.openFile(secondPart);
    hydrocap::test::pumpEvents();
    joinAddCurrent->click();

    const QString joined = dir.filePath(QStringLiteral("joined.mp4"));
    joinOutput->setText(joined);
    joinExport->click();
    ASSERT_TRUE(hydrocap::test::spinUntil(
        [&joinStatus] { return joinStatus->text().contains(QStringLiteral("已合并 2 段")); },
        60000))
        << "真后端合并失败：" << joinStatus->text().toStdString();

    ASSERT_TRUE(QFileInfo::exists(joined));
    EXPECT_TRUE(hasAudioStream(ffprobe, joined)) << "合并不能丢音轨";
    const double joinedSeconds = probeDuration(ffprobe, joined).toDouble();
    EXPECT_NEAR(joinedSeconds, 4.0, 0.4) << "合并两段 2 s 应约 4 s，实际 " << joinedSeconds;

    page.close();
}

} // namespace
