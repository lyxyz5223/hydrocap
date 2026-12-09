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

#include "gui/wpsrecffmpeg.h"
#include "gui/wpsrecplayerpage.h"
#include "mux/wpsreclibavmuxerfactory.h"

#include "guieventpump.h"
#include "wpsrec/port/iwpsrecfactories.h"

#include <QApplication>
#include <QAudioOutput>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QKeyEvent>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QListWidget>
#include <QMediaPlayer>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QTemporaryDir>
#include <QTimer>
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

namespace wpsrec::gui {

/**
 * @brief 测试接缝：直接驱动页面的私有方法。
 *
 * `wpsrecplayerpage.h` 里已经 `friend struct WpsRecPlayerPageTestAccess;`，但一直没有
 * 定义，等于白留。这里补上定义，只暴露确实需要绕过界面的那一个入口：`applyTrimRange()`
 * 是"媒体时长到达"的回调，测试里的假文件解析不出时长，只能自己把时长喂进去。
 */
struct WpsRecPlayerPageTestAccess {
    static void applyTrimRange(WpsRecPlayerPage& page, qint64 duration)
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
    static bool editFinished(WpsRecPlayerPage& page) { return page.m_editFinished.load(); }
};

} // namespace wpsrec::gui

namespace {

using wpsrec::gui::WpsRecPlayerPage;

TEST(WpsRecGuiPlayer, SpeedComboOffersTheFourRates)
{
    WpsRecPlayerPage page;
    auto* speed = page.findChild<QComboBox*>(QStringLiteral("playerSpeedCombo"));
    ASSERT_NE(speed, nullptr);

    ASSERT_EQ(speed->count(), 4) << "需求 FR-B5-1 只要求 0.5 / 1 / 1.5 / 2 这四档";
    EXPECT_DOUBLE_EQ(speed->itemData(0).toDouble(), 0.5);
    EXPECT_DOUBLE_EQ(speed->itemData(1).toDouble(), 1.0);
    EXPECT_DOUBLE_EQ(speed->itemData(2).toDouble(), 1.5);
    EXPECT_DOUBLE_EQ(speed->itemData(3).toDouble(), 2.0);
    EXPECT_DOUBLE_EQ(speed->currentData().toDouble(), 1.0) << "默认应当是原速";
}

TEST(WpsRecGuiPlayer, VolumeSliderDrivesTheAudioOutput)
{
    WpsRecPlayerPage page;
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

TEST(WpsRecGuiPlayer, VolumeSliderFollowsAPerceptualCurve)
{
    WpsRecPlayerPage page;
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

TEST(WpsRecGuiPlayer, NoControlStealsTheSpaceKey)
{
    WpsRecPlayerPage page;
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

TEST(WpsRecGuiPlayer, MuteButtonAndSliderAreOneState)
{
    WpsRecPlayerPage page;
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

TEST(WpsRecGuiPlayer, RecordingsListIsInsideThePlayerAndStaysOpen)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    for (const char* name : {"demo.mp4", "second.mkv"}) {
        QFile file(dir.filePath(QString::fromLatin1(name)));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        file.write("not a real video");
        file.close();
    }

    WpsRecPlayerPage page;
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

TEST(WpsRecGuiPlayer, FullscreenHidesTheChromeAndComesBack)
{
    WpsRecPlayerPage page;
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

TEST(WpsRecGuiPlayer, LeavingFullscreenKeepsTheMaximizedState)
{
    WpsRecPlayerPage page;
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

TEST(WpsRecGuiPlayer, EscapeClosesAndReleasesTheMedia)
{
    WpsRecPlayerPage page;
    auto* player = page.findChild<QMediaPlayer*>();
    ASSERT_NE(player, nullptr) << "播放器必须是本页的子对象";

    // 不给真文件：这里钉的是"关掉之后播放器还攥着这份媒体"这条路径。真解码是
    // Qt Multimedia 的事；而且挂上源之后只要转一次事件循环，加载失败就会弹模态提示。
    const QUrl url =
        QUrl::fromLocalFile(QDir::temp().filePath(QStringLiteral("wpsrec-escape-probe.mp4")));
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
TEST(WpsRecGuiPlayer, EscapeLeavesFullscreenWithoutClosingTheWindow)
{
    WpsRecPlayerPage page;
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
struct WpsRecTranscodeCapture {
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
class WpsRecFakePostProcessFactory;

class WpsRecFakeTranscoder final : public wpsrec::port::IWpsRecTranscoder {
public:
    explicit WpsRecFakeTranscoder(WpsRecFakePostProcessFactory& factory);

    wpsrec::WpsRecStatus run(const wpsrec::port::WpsRecTranscodeRequest& request,
                             wpsrec::port::IWpsRecProgressObserver& observer) override;

private:
    WpsRecFakePostProcessFactory& m_factory;
};

/** @brief 假拼接器：只记账，不做真正的拼接；用它可以钉住"清单顺序原样传下去"。 */
class WpsRecFakeJoiner final : public wpsrec::port::IWpsRecSegmentJoiner {
public:
    explicit WpsRecFakeJoiner(WpsRecFakePostProcessFactory& factory)
        : m_factory(factory)
    {
    }

    wpsrec::WpsRecResult<std::filesystem::path> join(
        const std::vector<std::filesystem::path>& segments,
        const std::filesystem::path& output,
        wpsrec::port::IWpsRecProgressObserver& observer) override;

private:
    WpsRecFakePostProcessFactory& m_factory;
};

/** @brief 假工厂：给出上面的转码器/拼接器，并数一数它们被要过几次。 */
class WpsRecFakePostProcessFactory final : public wpsrec::port::IWpsRecPostProcessFactory {
public:
    WpsRecFakePostProcessFactory() = default;

    wpsrec::WpsRecResult<std::unique_ptr<wpsrec::port::IWpsRecTranscoder>> createTranscoder() override
    {
        ++m_createCount;
        return std::unique_ptr<wpsrec::port::IWpsRecTranscoder>(new WpsRecFakeTranscoder(*this));
    }

    wpsrec::WpsRecResult<std::unique_ptr<wpsrec::port::IWpsRecSegmentJoiner>> createJoiner() override
    {
        ++m_joinerCount;
        return std::unique_ptr<wpsrec::port::IWpsRecSegmentJoiner>(new WpsRecFakeJoiner(*this));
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
    void setJoinError(wpsrec::WpsRecErrorCode code) noexcept { m_joinError.store(code); }

    /** @brief 假拼接器要返回的错误码；Ok 表示成功。 */
    [[nodiscard]] wpsrec::WpsRecErrorCode joinError() const noexcept { return m_joinError.load(); }

    void recordTranscode(const wpsrec::port::WpsRecTranscodeRequest& request)
    {
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            WpsRecTranscodeCapture capture;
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
    [[nodiscard]] WpsRecTranscodeCapture capture() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_captures.empty() ? WpsRecTranscodeCapture{} : m_captures.back();
    }
    /** @brief 所有转码请求，按调用顺序。 */
    [[nodiscard]] std::vector<WpsRecTranscodeCapture> captures() const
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
    std::vector<WpsRecTranscodeCapture> m_captures;
    std::vector<std::filesystem::path> m_joinSegments;
    std::filesystem::path m_joinOutput;
    std::atomic<bool> m_called{false};
    std::atomic<bool> m_joinCalled{false};
    std::atomic<bool> m_blockUntilCancelled{false};
    std::atomic<bool> m_materializeJoinOutput{false};
    std::atomic<bool> m_materializeTranscodeOutput{false};
    std::atomic<bool> m_blockJoinUntilCancelled{false};
    std::atomic<bool> m_joinReleased{false};
    std::atomic<wpsrec::WpsRecErrorCode> m_joinError{wpsrec::WpsRecErrorCode::Ok};
    std::atomic<int> m_failTranscodeCall{0};
    std::atomic<int> m_transcodeCalls{0};
    std::atomic<int> m_createCount{0};
    std::atomic<int> m_joinerCount{0};
};

WpsRecFakeTranscoder::WpsRecFakeTranscoder(WpsRecFakePostProcessFactory& factory)
    : m_factory(factory)
{
}

wpsrec::WpsRecStatus WpsRecFakeTranscoder::run(
    const wpsrec::port::WpsRecTranscodeRequest& request,
    wpsrec::port::IWpsRecProgressObserver& observer)
{
    m_factory.recordTranscode(request);
    if (m_factory.failTranscodeCall() == m_factory.noteTranscodeCall()) {
        // 注入点放在"已经记账"之后：断言仍能拿到失败那一次请求。
        return wpsrec::WpsRecStatus{wpsrec::WpsRecErrorCode::IoError, "simulated io error"};
    }
    if (m_factory.blockUntilCancelled()) {
        // 关窗用例要的任务是"还在跑"：一直等到界面点亮取消位再返回，这样 releasePlayback()
        // 的 cancel+join 才真的发生在任务中途，而不是等它自己跑完。
        while (!observer.cancelled()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return wpsrec::WpsRecStatus{wpsrec::WpsRecErrorCode::Cancelled, "cancelled"};
    }
    observer.onProgress(1.0);
    if (m_factory.materializeTranscodeOutput()) {
        // 写一行占位内容就够：列表只按文件名和大小列出来，不读内容。
        std::ofstream stream(request.output, std::ios::binary | std::ios::trunc);
        stream << "trimmed";
    }
    return wpsrec::WpsRecStatus();
}

wpsrec::WpsRecResult<std::filesystem::path> WpsRecFakeJoiner::join(
    const std::vector<std::filesystem::path>& segments,
    const std::filesystem::path& output,
    wpsrec::port::IWpsRecProgressObserver& observer)
{
    m_factory.recordJoin(segments, output);
    // 错误注入放在记账之后：断言仍能拿到那一次请求。
    // 这条必须在阻塞分支之前判断，否则"注入失败"会被阻塞分支吞掉。
    if (m_factory.joinError() != wpsrec::WpsRecErrorCode::Ok) {
        return wpsrec::WpsRecStatus{m_factory.joinError(), "segment frame rate differs at stream 0"};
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
class WpsRecAutoDismissModal final {
public:
    WpsRecAutoDismissModal()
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
QString openFakeRecording(WpsRecPlayerPage& page, const QTemporaryDir& dir, const QString& name)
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
    wpsrec::test::pumpEvents();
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

TEST(WpsRecGuiPlayer, EditEntryFollowsTheBackendAvailability)
{
    WpsRecPlayerPage page;
    auto* toggle = page.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    auto* panel = page.findChild<QWidget*>(QStringLiteral("playerEditPanel"));
    ASSERT_NE(toggle, nullptr) << "控件条上要有「剪辑」入口";
    ASSERT_NE(panel, nullptr);
    EXPECT_EQ(toggle->text(), QStringLiteral("剪辑"));
    EXPECT_TRUE(toggle->isCheckable()) << "展开与否要能在按钮上看出来";
    // 用 isHidden() 而不是 isVisible()：窗口还没 show()，isVisible() 对任何子控件都恒为
    // false，那样断言等于没写。isHidden() 查的是"有没有被显式 hide()"。
    EXPECT_TRUE(panel->isHidden()) << "面板默认收起";

    // 没接后端时入口是灰的：让人点开、设好刀口、最后才被一句"不支持"打回来最糟。
    EXPECT_FALSE(toggle->isEnabled()) << "没有剪辑后端时不该让人点进去";
    EXPECT_TRUE(toggle->toolTip().contains(QStringLiteral("后端")))
        << toggle->toolTip().toStdString();

    page.setPostProcessFactory(nullptr);
    EXPECT_FALSE(toggle->isEnabled()) << "显式传 nullptr 同样是不提供剪辑能力";

    WpsRecFakePostProcessFactory factory;
    page.setPostProcessFactory(&factory);
    EXPECT_TRUE(toggle->isEnabled()) << "接上后端之后入口必须放开";
    EXPECT_FALSE(toggle->toolTip().contains(QStringLiteral("没有可用的剪辑后端")));

    // 点一下展开、再点一下收起：面板可见性只跟着这一个开关走。
    page.show();
    QCoreApplication::processEvents();
    toggle->click();
    QCoreApplication::processEvents();
    EXPECT_TRUE(panel->isVisible()) << "勾上之后剪辑条要露出来";
    toggle->click();
    QCoreApplication::processEvents();
    EXPECT_FALSE(panel->isVisible()) << "再点一下收起，画面位置还回去";

    page.close();
}

/**
 * @brief 撤掉剪辑后端时，已经展开的面板要跟着收起。
 *
 * 主窗口在运行时重建/断开后端时会调 `setPostProcessFactory(nullptr)`；如果只把入口
 * 置灰、不收起面板，用户会留下一个点不动、也关不掉的空面板。这里还钉住
 * `showEditPanel()` 在无后端时不能绕过开关把面板重新撑开。
 */
TEST(WpsRecGuiPlayer, RemovingTheBackendCollapsesTheOpenPanel)
{
    WpsRecFakePostProcessFactory factory;
    WpsRecPlayerPage page;
    page.setPostProcessFactory(&factory);

    auto* toggle = page.findChild<QPushButton*>(QStringLiteral("playerEditToggleButton"));
    auto* panel = page.findChild<QWidget*>(QStringLiteral("playerEditPanel"));
    ASSERT_NE(toggle, nullptr);
    ASSERT_NE(panel, nullptr);

    page.show();
    QCoreApplication::processEvents();
    toggle->click();
    QCoreApplication::processEvents();
    ASSERT_TRUE(panel->isVisible()) << "前提：面板已经展开";

    page.setPostProcessFactory(nullptr);
    EXPECT_FALSE(toggle->isChecked()) << "后端没了，开关不能还停在勾上";
    EXPECT_TRUE(panel->isHidden()) << "已展开的面板要跟着收起，不能留一个空壳";

    page.showEditPanel();
    EXPECT_TRUE(panel->isHidden()) << "没有后端时 showEditPanel() 不能把面板重新撑开";
    EXPECT_FALSE(toggle->isChecked());

    page.close();
}

TEST(WpsRecGuiPlayer, TrimExportPassesTheCutPointsDown)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    // 真播放的文件加载失败会弹模态提示；下面要转事件循环等导出线程，先挂好自动点掉。
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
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

    page.showEditPanel();
    allowTrimRange(begin, end);
    begin->setValue(1000);
    end->setValue(3000);

    exportButton->click();

    // 导出在 std::thread 上跑，界面靠 100 ms 定时器收尾：这里转事件循环等它，不睡死等。
    ASSERT_TRUE(wpsrec::test::spinUntil([&factory] { return factory.transcodeCalled(); }, 2000))
        << "点了导出，转码器应该被调起来";
    // 导出按钮在任务期间变成「取消导出」且保持可点（那是取消入口），所以不能用
    // "按钮恢复可用"当结束信号；结束信号是状态栏写出结论。
    ASSERT_TRUE(wpsrec::test::spinUntil(
        [&status] { return status->text().contains(QStringLiteral("已导出")); }, 3000))
        << "导出结束要把结论写进状态栏：" << status->text().toStdString();

    const WpsRecTranscodeCapture& capture = factory.capture();
    // 流拷贝：录制剪辑绝大多数只是掐头尾，重编码既慢又掉画质。
    EXPECT_TRUE(capture.copyStreams) << "剪辑应当走流拷贝";
    // 按纳秒比：两边的类型都是 WpsRecMediaTime（std::chrono::nanoseconds），拿 count()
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

TEST(WpsRecGuiPlayer, TrimExportRejectsAnEmptyRange)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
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

    page.showEditPanel();
    allowTrimRange(begin, end);
    begin->setValue(3000);
    end->setValue(3000);

    exportButton->click();
    wpsrec::test::pumpEvents();

    EXPECT_EQ(factory.createCount(), 0) << "刀口不成立时不该去要转码器";
    EXPECT_FALSE(factory.transcodeCalled());
    EXPECT_TRUE(status->text().contains(QStringLiteral("起点必须早于终点")))
        << status->text().toStdString();
    EXPECT_TRUE(exportButton->isEnabled()) << "打回来之后还要能改刀口重来";

    page.close();
}

TEST(WpsRecGuiPlayer, TrimExportRefusesToOverwrite)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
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

    page.showEditPanel();
    allowTrimRange(begin, end);
    begin->setValue(0);
    end->setValue(2000);

    exportButton->click();
    wpsrec::test::pumpEvents();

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
TEST(WpsRecGuiPlayer, ClosingDuringTrimExportRestoresTheEditControls)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    // 让转码器停在任务中途：否则 cancel+join 发生在它跑完之后，测不到"中途关窗"。
    factory.setBlockUntilCancelled(true);
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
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

    page.showEditPanel();
    allowTrimRange(begin, end);
    begin->setValue(1000);
    end->setValue(3000);
    exportButton->click();

    ASSERT_TRUE(wpsrec::test::spinUntil([&factory] { return factory.transcodeCalled(); }, 2000))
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
    page.showEditPanel();
    allowTrimRange(begin, end);
    begin->setValue(0);
    end->setValue(2000);
    exportButton->click();
    ASSERT_TRUE(wpsrec::test::spinUntil(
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
TEST(WpsRecGuiPlayer, TrimExportMapsTheSourceExtensionToItsContainer)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
    page.setPostProcessFactory(&factory);
    page.showEditPanel();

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
        ASSERT_TRUE(wpsrec::test::spinUntil(
            [&factory, before] { return factory.captures().size() > before; }, 3000))
            << "点了导出，转码器应该被调起来";
        ASSERT_TRUE(wpsrec::test::spinUntil(
            [&status] { return status->text().contains(QStringLiteral("已导出")); }, 3000))
            << "导出结束要把结论写进状态栏：" << status->text().toStdString();

        const WpsRecTranscodeCapture capture = factory.capture();
        EXPECT_EQ(capture.container, std::string(testCase.container))
            << "容器名必须跟着源扩展名走，不能写死 mp4";
        EXPECT_EQ(QString::fromStdWString(capture.output.filename().wstring()),
                  QStringLiteral("demo_trim.") + QLatin1String(testCase.extension));
    }

    page.close();
}

/** @brief 后缀不支持时要在派活之前拒绝，不能做出扩展名与内容不符的文件。 */
TEST(WpsRecGuiPlayer, TrimExportRejectsAnUnsupportedSourceExtension)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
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

    page.showEditPanel();
    allowTrimRange(begin, end);
    begin->setValue(0);
    end->setValue(2000);
    exportButton->click();
    wpsrec::test::pumpEvents();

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
TEST(WpsRecGuiPlayer, EditControlsKeepFocusAwayFromSpace)
{
    WpsRecPlayerPage page;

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
    // 空格由 WpsRecPlayerPage::eventFilter 转给播放/暂停。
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
void addSplitPointAt(WpsRecPlayerPage& page, int milliseconds)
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

TEST(WpsRecGuiPlayer, SplitExportSendsEveryBoundaryToTheTranscoder)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("clip.mp4")).isEmpty());
    page.showEditPanel();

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
    ASSERT_TRUE(wpsrec::test::spinUntil(
        [&factory, &status] {
            return factory.captures().size() == 3
                && status->text().contains(QStringLiteral("已导出 3 段"));
        },
        4000))
        << "三个刀口应该切出三段；结束后状态栏写出结论：" << status->text().toStdString();

    const std::vector<WpsRecTranscodeCapture> captures = factory.captures();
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
    for (const WpsRecTranscodeCapture& capture : captures) {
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
TEST(WpsRecGuiPlayer, SplitStopsAtTheFailingSegment)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    // 第 2 次 run() 返回 I/O 错误：第 1 段成功、第 2 段失败。
    factory.setFailTranscodeCall(2);
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("failing.mp4")).isEmpty());
    page.showEditPanel();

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
    ASSERT_TRUE(wpsrec::test::spinUntil(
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
TEST(WpsRecGuiPlayer, SplitReportsAnUncreatableOutputDirectory)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("blocked.mp4")).isEmpty());
    page.showEditPanel();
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
    wpsrec::test::pumpEvents();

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
TEST(WpsRecGuiPlayer, OutOfRangeSplitPointIsDroppedWhenDurationArrives)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("six.mp4")).isEmpty());
    page.showEditPanel();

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
    wpsrec::gui::WpsRecPlayerPageTestAccess::applyTrimRange(page, 6000);

    ASSERT_EQ(list->count(), 1) << "越界切点应当被剔除";
    EXPECT_EQ(list->item(0)->data(Qt::UserRole).toLongLong(), 2000)
        << "界内的切点不能被误删";
    EXPECT_EQ(pointSpin->maximum(), 6000) << "切点框上限要跟着时长收紧";
    EXPECT_TRUE(preview->text().contains(QStringLiteral("将拆成 2 段")))
        << preview->text().toStdString();

    page.close();
}

TEST(WpsRecGuiPlayer, SplitExportRejectsAnEmptyPointList)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("nopoints.mp4")).isEmpty());
    page.showEditPanel();

    auto* exportButton = page.findChild<QPushButton*>(QStringLiteral("playerSplitExportButton"));
    auto* status = page.findChild<QLabel*>(QStringLiteral("playerSplitStatusLabel"));
    ASSERT_NE(exportButton, nullptr);
    ASSERT_NE(status, nullptr);

    exportButton->click();
    wpsrec::test::pumpEvents();

    EXPECT_EQ(factory.createCount(), 0) << "没有切点时不该去要转码器";
    EXPECT_TRUE(status->text().contains(QStringLiteral("请至少添加一个切点")))
        << status->text().toStdString();

    page.close();
}

TEST(WpsRecGuiPlayer, SplitExportRefusesToOverwriteAnExistingPart)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
    page.setPostProcessFactory(&factory);
    ASSERT_FALSE(openFakeRecording(page, dir, QStringLiteral("taken.mp4")).isEmpty());
    page.showEditPanel();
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
    wpsrec::test::pumpEvents();

    EXPECT_EQ(factory.createCount(), 0);
    EXPECT_TRUE(status->text().contains(QStringLiteral("已存在"))) << status->text().toStdString();

    page.close();
}

TEST(WpsRecGuiPlayer, JoinExportSendsSegmentsInListOrder)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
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
    ASSERT_TRUE(wpsrec::test::spinUntil(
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
TEST(WpsRecGuiPlayer, CancelJoinRemovesTheOutputFile)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    factory.setBlockJoinUntilCancelled(true);
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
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

    ASSERT_TRUE(wpsrec::test::spinUntil([&factory] { return factory.joinCalled(); }, 2000))
        << "点了合并，拼接器应该被调起来";
    // 假拼接器先写产物、再阻塞：等文件真的出现，才算复现"写完才被取消"。
    ASSERT_TRUE(wpsrec::test::spinUntil(
        [&outputPath] { return QFileInfo::exists(outputPath); }, 2000))
        << "前提：拼接器已经把半成品写到磁盘";
    ASSERT_EQ(exportButton->text(), QStringLiteral("取消导出"));

    // 再点一次同一个按钮 = 取消；页面把取消位置 true，但不 join 线程。
    exportButton->click();
    factory.releaseBlockedJoin();

    ASSERT_TRUE(wpsrec::test::spinUntil(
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
TEST(WpsRecGuiPlayer, CancellingKeepsTheCancellingStatusUntilTheWorkerStops)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    factory.setBlockJoinUntilCancelled(true);
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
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

    ASSERT_TRUE(wpsrec::test::spinUntil([&factory] { return factory.joinCalled(); }, 2000))
        << "点了合并，拼接器应该被调起来";
    ASSERT_EQ(exportButton->text(), QStringLiteral("取消导出"))
        << "前提：任务还在跑，按钮是取消入口";

    // 点取消：任务此刻仍阻塞在拼接器里，正是"取消已登记、尚未停下"的真空档。
    exportButton->click();
    ASSERT_EQ(status->text(), QStringLiteral("正在取消…"))
        << "点下取消的当场就要给出登记反馈：" << status->text().toStdString();

    // 刻意转足事件循环，让 100 ms 的轮询至少跑过几轮：它不该把这行文案改写掉。
    for (int round = 0; round < 4; ++round) {
        wpsrec::test::pumpEvents(2);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    EXPECT_EQ(status->text(), QStringLiteral("正在取消…"))
        << "轮询不能覆盖取消反馈，否则用户会以为取消没生效：" << status->text().toStdString();
    EXPECT_FALSE(status->text().contains(QStringLiteral("合并中")))
        << "取消登记之后不能再报进行中：" << status->text().toStdString();

    // 放行之后仍然按取消收尾，不留半成品。
    const QString outputPath = output->text();
    factory.releaseBlockedJoin();
    ASSERT_TRUE(wpsrec::test::spinUntil(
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
TEST(WpsRecGuiPlayer, SwitchingFilesCancelsTheRunningTrimExport)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    factory.setBlockUntilCancelled(true);
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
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

    page.showEditPanel();
    allowTrimRange(begin, end);
    begin->setValue(0);
    end->setValue(1500);
    exportButton->click();
    ASSERT_TRUE(wpsrec::test::spinUntil([&factory] { return factory.transcodeCalled(); }, 2000))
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
TEST(WpsRecGuiPlayer, ReopeningTheSameFileDoesNotCancelTheExport)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    // 让任务停在取消位上：只有"还在跑"，才能看出同文件的二次打开有没有把它收掉。
    factory.setBlockUntilCancelled(true);
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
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

    page.showEditPanel();
    allowTrimRange(begin, end);
    begin->setValue(0);
    end->setValue(1500);
    exportButton->click();
    ASSERT_TRUE(wpsrec::test::spinUntil([&factory] { return factory.transcodeCalled(); }, 2000))
        << "点了导出，转码器应该被调起来";
    ASSERT_TRUE(status->text().contains(QStringLiteral("导出中")))
        << "先确认任务真的在跑：" << status->text().toStdString();

    // 同一个路径再打开一次：走的是"同文件短路"，任务与状态栏都不该被动到。
    page.openFile(path);
    wpsrec::test::pumpEvents();

    EXPECT_FALSE(status->text().contains(QStringLiteral("已取消")))
        << "同文件重开不是取消，状态栏不能写取消提示：" << status->text().toStdString();
    EXPECT_TRUE(status->text().contains(QStringLiteral("导出中")))
        << "任务还在跑，状态栏就该继续报进度：" << status->text().toStdString();
    EXPECT_EQ(exportButton->text(), QStringLiteral("取消导出"))
        << "导出仍在进行，按钮应当还是取消入口";
    EXPECT_EQ(factory.createCount(), 1) << "同文件重开不该重起任务";
    // 顺带钉住"短路不等于提前返回半个状态"：页面依旧挂在这次导出上。
    EXPECT_FALSE(wpsrec::gui::WpsRecPlayerPageTestAccess::editFinished(page))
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
TEST(WpsRecGuiPlayer, SwitchingFilesAfterTheExportFinishedKeepsItsResult)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    // 不阻塞（默认）+ 让产物真的落盘：历史列表只列真实存在的文件，"重扫过"才看得出来。
    factory.setMaterializeTranscodeOutput(true);
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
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

    page.showEditPanel();
    allowTrimRange(begin, end);
    begin->setValue(0);
    end->setValue(1500);
    exportButton->click();

    // 忙等线程跑完，绝不 processEvents：轮询一定还没跑过，这正是要测的窗口。
    ASSERT_TRUE(waitWithoutPumping([&page] {
        return wpsrec::gui::WpsRecPlayerPageTestAccess::editFinished(page);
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

    wpsrec::test::pumpEvents();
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
TEST(WpsRecGuiPlayer, JoinedMovInTheRecordingsDirectoryShowsUpInHistory)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    // 让假拼接器把产物真的写到磁盘上：历史列表只列真实存在的文件。
    factory.setMaterializeJoinOutput(true);
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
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
    ASSERT_TRUE(wpsrec::test::spinUntil(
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

TEST(WpsRecGuiPlayer, JoinExportNeedsAtLeastTwoSegments)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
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
    wpsrec::test::pumpEvents();

    EXPECT_EQ(factory.joinerCount(), 0) << "一段拼不起来，不该去要拼接器";
    EXPECT_TRUE(status->text().contains(QStringLiteral("至少需要两段")))
        << status->text().toStdString();

    page.close();
}

TEST(WpsRecGuiPlayer, JoinFailureForMismatchedCodecsIsExplainedInChinese)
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

    WpsRecFakePostProcessFactory factory;
    factory.setJoinError(wpsrec::WpsRecErrorCode::InvalidArgument);
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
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

    ASSERT_TRUE(wpsrec::test::spinUntil(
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

TEST(WpsRecGuiPlayer, JoinExportRejectsANonVideoOutputExtension)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    WpsRecFakePostProcessFactory factory;
    [[maybe_unused]] WpsRecAutoDismissModal dismisser;

    WpsRecPlayerPage page;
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
    wpsrec::test::pumpEvents();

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

TEST(WpsRecGuiPlayer, RealBackendSplitsAndJoinsOnDisk)
{
    // 本文件其余用例用假后端钉"界面递下去的请求"；这一条反过来，用真转码器/拼接器钉
    // "请求能变成盘上可播放的文件"——输出目录、`_partN` 命名、末尾 0 哨兵、合并顺序
    // 任何一处写错，假后端都看不出来。
    const QString ffmpeg = wpsrec::gui::WpsRecFfmpegRunner::resolveFfmpegExecutable();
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

    [[maybe_unused]] WpsRecAutoDismissModal dismisser;
    wpsrec::mux::WpsRecLibavPostProcessFactory backend;
    WpsRecPlayerPage page;
    page.setPostProcessFactory(&backend);
    page.openFile(source);
    page.showEditPanel();

    auto* splitSpin = page.findChild<QSpinBox*>(QStringLiteral("playerSplitPointSpin"));
    auto* splitExport = page.findChild<QPushButton*>(QStringLiteral("playerSplitExportButton"));
    auto* splitStatus = page.findChild<QLabel*>(QStringLiteral("playerSplitStatusLabel"));
    ASSERT_NE(splitSpin, nullptr);
    ASSERT_NE(splitExport, nullptr);
    ASSERT_NE(splitStatus, nullptr);
    // 刀口输入框的上限跟着播放器时长走；真实文件要等它加载完。
    ASSERT_TRUE(wpsrec::test::spinUntil([&splitSpin] { return splitSpin->maximum() >= 6000; },
                                        15000))
        << "真实文件加载后，刀口上限应该是时长（当前 " << splitSpin->maximum() << " ms）";

    addSplitPointAt(page, 2000);
    addSplitPointAt(page, 4000);
    splitExport->click();
    ASSERT_TRUE(wpsrec::test::spinUntil(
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
    wpsrec::test::pumpEvents();
    joinAddCurrent->click();
    page.openFile(secondPart);
    wpsrec::test::pumpEvents();
    joinAddCurrent->click();

    const QString joined = dir.filePath(QStringLiteral("joined.mp4"));
    joinOutput->setText(joined);
    joinExport->click();
    ASSERT_TRUE(wpsrec::test::spinUntil(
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
