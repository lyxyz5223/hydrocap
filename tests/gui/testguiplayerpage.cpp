/**
 * @file testguiplayerpage.cpp
 * @brief 播放器页的接线：倍速档位、音量曲线、静音、全屏收起控件条、Esc 关窗后放掉媒体。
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
 */

#include "gui/wpsrecplayerpage.h"

#include <QAudioOutput>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QKeyEvent>
#include <QLabel>
#include <QLayout>
#include <QListWidget>
#include <QMediaPlayer>
#include <QPushButton>
#include <QSlider>
#include <QTemporaryDir>
#include <QUrl>

#include <gtest/gtest.h>

#include <cmath>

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

} // namespace
