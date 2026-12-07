/**
 * @file testguiplayerpage.cpp
 * @brief 播放器页的接线：倍速档位、音量曲线、静音、全屏收起控件条、Esc 关窗后放掉媒体，
 *        以及剪辑面板递下去的刀口与输出路径。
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

#include "gui/wpsrecplayerpage.h"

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
#include <memory>
#include <string>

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

// ---------------------------------------------------------------------------
// 剪辑面板
// ---------------------------------------------------------------------------

/**
 * @brief 假转码器记下来的那一次请求。
 * @note 线程里填、主线程读，靠 `WpsRecFakePostProcessFactory::transcodeCalled()` 那个
 *       原子量做先后约定：断言只在"已经看到它为真"之后才碰这里的字段。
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
class WpsRecFakeTranscoder final : public wpsrec::port::IWpsRecTranscoder {
public:
    /**
     * @brief 构造。
     * @param[in] capture 记账位置，调用方保证它活得比本对象久。
     * @param[in] called  被调用标志。
     */
    WpsRecFakeTranscoder(WpsRecTranscodeCapture& capture, std::atomic<bool>& called)
        : m_capture(capture)
        , m_called(called)
    {
    }

    wpsrec::WpsRecStatus run(const wpsrec::port::WpsRecTranscodeRequest& request,
                             wpsrec::port::IWpsRecProgressObserver& observer) override
    {
        m_capture.input = request.input;
        m_capture.output = request.output;
        m_capture.trimBegin = request.trimBegin;
        m_capture.trimEnd = request.trimEnd;
        m_capture.container = request.container;
        m_capture.copyStreams = request.copyStreams;
        // 先记账再置标志：读方看到 called 为真时，上面几个字段一定已经写完。
        m_called.store(true);
        observer.onProgress(1.0);
        return wpsrec::WpsRecStatus();
    }

private:
    WpsRecTranscodeCapture& m_capture;
    std::atomic<bool>& m_called;
};

/** @brief 假工厂：给出上面那个转码器，并数一数它被要过几次。 */
class WpsRecFakePostProcessFactory final : public wpsrec::port::IWpsRecPostProcessFactory {
public:
    WpsRecFakePostProcessFactory() = default;

    wpsrec::WpsRecResult<std::unique_ptr<wpsrec::port::IWpsRecTranscoder>> createTranscoder() override
    {
        ++m_createCount;
        return std::unique_ptr<wpsrec::port::IWpsRecTranscoder>(
            new WpsRecFakeTranscoder(m_capture, m_called));
    }

    wpsrec::WpsRecResult<std::unique_ptr<wpsrec::port::IWpsRecSegmentJoiner>> createJoiner() override
    {
        return wpsrec::WpsRecStatus(wpsrec::WpsRecErrorCode::NotSupported, "本用例不做拼接");
    }

    /** @brief 收到的那次请求。 */
    [[nodiscard]] const WpsRecTranscodeCapture& capture() const noexcept { return m_capture; }
    /** @brief 转码器有没有真的被调起来。 */
    [[nodiscard]] bool transcodeCalled() const noexcept { return m_called.load(); }
    /** @brief 工厂被要过几次转码器。 */
    [[nodiscard]] int createCount() const noexcept { return m_createCount; }

private:
    WpsRecTranscodeCapture m_capture;
    std::atomic<bool> m_called{false};
    int m_createCount{0};
};

/**
 * @brief 自动点掉接下来弹出的模态提示框。
 *
 * `openFile()` 会把真媒体源挂给 Qt Multimedia，测试里那个"文件"不是真视频，加载失败时
 * `errorOccurred` 会排队投递到本页那个弹 `QMessageBox::warning` 的槽里；一旦转事件循环
 * （等导出线程必须转），模态框就会把用例卡死。这里按主窗口测试同一套办法把它点掉：
 * 定时器在 `exec()` 的嵌套事件循环里照样跑。
 */
class WpsRecAutoDismissModal final {
public:
    WpsRecAutoDismissModal()
    {
        m_timer.setInterval(10);
        QObject::connect(&m_timer, &QTimer::timeout, [] {
            if (QWidget* modal = QApplication::activeModalWidget(); modal != nullptr) {
                modal->close();
            }
        });
        m_timer.start();
    }

private:
    QTimer m_timer;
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
    EXPECT_TRUE(wpsrec::test::spinUntil([&exportButton] { return exportButton->isEnabled(); }, 2000))
        << "导出结束要把控件恢复可用";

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

TEST(WpsRecGuiPlayer, EditControlsKeepTheSpaceKeyForPlayback)
{
    WpsRecPlayerPage page;

    // 这几个按钮都带文字，没法并进 NoControlStealsTheSpaceKey 那条"纯图标按钮"的循环，
    // 但空格同样不能落到它们身上：拿到焦点之后空格会去点最后一个用鼠标按过的按钮。
    for (const char* name : {"playerEditToggleButton", "playerTrimUseBeginButton",
                             "playerTrimUseEndButton", "playerTrimExportButton"}) {
        auto* button = page.findChild<QPushButton*>(QString::fromLatin1(name));
        ASSERT_NE(button, nullptr) << name;
        EXPECT_EQ(button->focusPolicy(), Qt::NoFocus)
            << name << " 拿到焦点的话，空格会去点它而不是播放/暂停";
    }

    // 时间框要能点进去改数字，所以不能用 NoFocus（那样鼠标点进去也打不了字）；
    // 空格由 WpsRecPlayerPage::eventFilter 转给播放/暂停。
    for (const char* name : {"playerTrimBeginSpin", "playerTrimEndSpin"}) {
        auto* spin = page.findChild<QSpinBox*>(QString::fromLatin1(name));
        ASSERT_NE(spin, nullptr) << name;
        EXPECT_TRUE(spin->focusPolicy() & Qt::ClickFocus) << name << " 必须能用鼠标获得焦点";
        QLineEdit* editor = spin->findChild<QLineEdit*>();
        ASSERT_NE(editor, nullptr);
        EXPECT_FALSE(editor->isReadOnly()) << name << " 必须能直接键入";
        EXPECT_EQ(spin->singleStep(), 100) << name << " 毫秒步进不应是 1";
    }
}

TEST(WpsRecGuiPlayer, TrimSpinBoxesAcceptTypedMilliseconds)
{
    WpsRecPlayerPage page;
    auto* begin = page.findChild<QSpinBox*>(QStringLiteral("playerTrimBeginSpin"));
    ASSERT_NE(begin, nullptr);
    begin->setRange(0, 60000);
    QLineEdit* editor = begin->findChild<QLineEdit*>();
    ASSERT_NE(editor, nullptr);

    editor->selectAll();
    editor->insert(QStringLiteral("1250"));
    begin->interpretText();
    EXPECT_EQ(begin->value(), 1250);
}

} // namespace
