#include "gui/wpsrecplayerpage.h"

#include <QAudio>
#include <QAudioOutput>
#include <QCloseEvent>
#include <QComboBox>
#include <QDir>
#include <QEvent>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMediaPlayer>
#include <QMessageBox>
#include <QPushButton>
#include <QSlider>
#include <QVBoxLayout>
#include <QVideoWidget>

namespace wpsrec::gui {
namespace {

/**
 * @brief 毫秒转 `mm:ss`（长片用 `h:mm:ss`）。
 * @param[in] milliseconds 毫秒。
 * @return 定宽文本。
 */
QString formatClock(qint64 milliseconds)
{
    if (milliseconds < 0) {
        milliseconds = 0;
    }
    const qint64 total = milliseconds / 1000;
    if (total >= 3600) {
        return QString::asprintf("%lld:%02lld:%02lld", static_cast<long long>(total / 3600),
                                 static_cast<long long>((total / 60) % 60),
                                 static_cast<long long>(total % 60));
    }
    return QString::asprintf("%02lld:%02lld", static_cast<long long>(total / 60),
                             static_cast<long long>(total % 60));
}

} // namespace

WpsRecPlayerPage::WpsRecPlayerPage(QWidget* parent)
    : QDialog(parent)
{
    setWindowTitle(tr("播放器"));
    resize(960, 600);

    m_player = new QMediaPlayer(this);
    m_audio = new QAudioOutput(this);
    m_player->setAudioOutput(m_audio);

    m_video = new QVideoWidget(this);
    m_player->setVideoOutput(m_video);

    m_pathLabel = new QLabel(this);
    m_pathLabel->setObjectName(QStringLiteral("playerPathLabel"));
    m_pathLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_pathLabel->setWordWrap(true);

    m_positionSlider = new QSlider(Qt::Horizontal, this);
    m_positionSlider->setObjectName(QStringLiteral("playerPositionSlider"));
    m_positionSlider->setRange(0, 0);

    m_timeLabel = new QLabel(QStringLiteral("00:00 / 00:00"), this);
    m_timeLabel->setObjectName(QStringLiteral("playerTimeLabel"));

    m_playButton = new QPushButton(tr("播放"), this);
    m_playButton->setObjectName(QStringLiteral("playerPlayButton"));

    m_volumeSlider = new QSlider(Qt::Horizontal, this);
    m_volumeSlider->setObjectName(QStringLiteral("playerVolumeSlider"));
    m_volumeSlider->setRange(0, 100);
    m_volumeSlider->setValue(100);
    m_volumeSlider->setFixedWidth(90);
    m_volumeSlider->setToolTip(tr("音量"));

    m_muteButton = new QPushButton(tr("静音"), this);
    m_muteButton->setObjectName(QStringLiteral("playerMuteButton"));
    m_muteButton->setToolTip(tr("静音 / 取消静音"));

    m_speedCombo = new QComboBox(this);
    m_speedCombo->setObjectName(QStringLiteral("playerSpeedCombo"));
    for (const double speed : {0.5, 1.0, 1.5, 2.0}) {
        m_speedCombo->addItem(QString::number(speed, 'g', 2) + QStringLiteral("×"), speed);
    }
    m_speedCombo->setCurrentIndex(1);

    m_fullscreenButton = new QPushButton(tr("全屏"), this);
    m_fullscreenButton->setObjectName(QStringLiteral("playerFullscreenButton"));
    m_fullscreenButton->setToolTip(tr("全屏（F11，Esc 退出）"));

    // 空格要在任何位置都落到"播放/暂停"上，所以按钮与倍速框都不取焦点：按钮会让
    // 空格去点最后用鼠标按过的那个（静音、全屏都中招）；倍速框更直接——QComboBox 把
    // 空格当成"展开列表"的快捷键（Windows 的 ButtonPressKeys 含 Space），命中就
    // showPopup() 并 return。进度条与音量条保留焦点，它们的方向键有意义，而空格对
    // 滑块是 ignore()，会冒泡到本页。
    for (QPushButton* button : {m_playButton, m_muteButton, m_fullscreenButton}) {
        button->setFocusPolicy(Qt::NoFocus);
    }
    m_speedCombo->setFocusPolicy(Qt::NoFocus);
    // 取舍：这样键盘就换不了倍速了（鼠标可以）。空格是主要操作，先保住它。

    // 底部控件条做成独立 widget：全屏时要整条隐藏，直接铺在 root 上的布局藏不掉。
    m_controlsBar = new QWidget(this);
    auto* controls = new QHBoxLayout(m_controlsBar);
    controls->setContentsMargins(0, 0, 0, 0);
    controls->addWidget(m_playButton);
    controls->addWidget(m_positionSlider, 1);
    controls->addWidget(m_timeLabel);
    controls->addWidget(m_volumeSlider);
    controls->addWidget(m_muteButton);
    controls->addWidget(m_speedCombo);
    controls->addWidget(m_fullscreenButton);

    auto* root = new QVBoxLayout(this);
    root->addWidget(m_video, 1);
    root->addWidget(m_pathLabel);
    root->addWidget(m_controlsBar);

    connect(m_playButton, &QPushButton::clicked, this, &WpsRecPlayerPage::togglePlay);
    connect(m_player, &QMediaPlayer::durationChanged, this, &WpsRecPlayerPage::onDurationChanged);
    connect(m_player, &QMediaPlayer::positionChanged, this, &WpsRecPlayerPage::onPositionChanged);
    connect(m_player, &QMediaPlayer::playbackStateChanged, this,
            &WpsRecPlayerPage::onPlaybackStateChanged);
    connect(m_speedCombo, &QComboBox::currentIndexChanged, this, [this](int index) {
        m_player->setPlaybackRate(m_speedCombo->itemData(index).toDouble());
    });
    connect(m_volumeSlider, &QSlider::valueChanged, this, &WpsRecPlayerPage::onVolumeChanged);
    connect(m_muteButton, &QPushButton::clicked, this, &WpsRecPlayerPage::toggleMute);
    connect(m_fullscreenButton, &QPushButton::clicked, this, &WpsRecPlayerPage::toggleFullscreen);

    // 画面双击切全屏。`QVideoWidget` 不转发双击事件，只能自己装事件过滤器。
    m_video->installEventFilter(this);
    m_video->setFocusPolicy(Qt::StrongFocus);

    // 放不出来时说清原因：`errorString` 至少能区分"文件坏了"和"没有解码器"，
    // 而这两者用户能做的事完全不同（重录 / 装解码包）。
    connect(m_player, &QMediaPlayer::errorOccurred, this,
            [this](QMediaPlayer::Error error, const QString& errorString) {
                if (error == QMediaPlayer::NoError) {
                    return;
                }
                QMessageBox::warning(this, tr("无法播放"),
                                     tr("这个文件放不出来：%1").arg(errorString));
            });

    // 控件初值与音频出口对齐：QAudioOutput 默认 1.0，这里显式走一遍，免得以后
    // 改了滑块初值而声音仍按 100% 放。
    onVolumeChanged(m_volumeSlider->value());

    // 拖动进度条时先记下"用户在拖"，避免 positionChanged 把滑块拽回去；
    // 松手才 seek，拖动过程中不反复起播。
    connect(m_positionSlider, &QSlider::sliderPressed, this,
            [this] { m_userSeeking = true; });
    connect(m_positionSlider, &QSlider::sliderReleased, this, [this] {
        m_userSeeking = false;
        seekTo(m_positionSlider->value());
    });
    connect(m_positionSlider, &QSlider::valueChanged, this, [this](int value) {
        if (m_userSeeking) {
            m_timeLabel->setText(QStringLiteral("%1 / %2")
                                     .arg(formatClock(value))
                                     .arg(formatClock(m_player->duration())));
        }
    });
}

void WpsRecPlayerPage::openFile(const QString& filePath)
{
    const QFileInfo info(filePath);
    if (!info.exists() || !info.isFile()) {
        QMessageBox::warning(this, tr("无法播放"), tr("文件不存在：%1")
                                                      .arg(QDir::toNativeSeparators(filePath)));
        return;
    }

    // 换文件前先停：不停的话上一份的 positionChanged 还会继续往进度条上写。
    m_player->stop();
    m_positionSlider->setRange(0, 0);
    m_positionSlider->setValue(0);
    m_timeLabel->setText(QStringLiteral("00:00 / 00:00"));
    m_playButton->setText(tr("播放"));

    m_pathLabel->setText(QDir::toNativeSeparators(info.absoluteFilePath()));
    m_player->setSource(QUrl::fromLocalFile(info.absoluteFilePath()));
    m_player->play();

    show();
    raise();
    activateWindow();
    // 焦点给画面，空格 / F11 才不会落到某个残留焦点上。
    m_video->setFocus();
}

void WpsRecPlayerPage::closeEvent(QCloseEvent* event)
{
    // 窗口真的在关（点 X、Alt+F4）。探针实测三种情形：显示中的窗口 `close()` 发
    // `QCloseEvent`，随后 `QDialog::closeEvent` → reject() → done()，等于和 done() 里各走
    // 一遍（所以必须幂等）；**从未显示过**的窗口 `close()` 只发 `QCloseEvent`、不经过
    // done()，就靠这一次；已经被 done() 关掉又没再显示的窗口，`close()` 连事件都不发。
    releasePlayback();
    QDialog::closeEvent(event);
}

void WpsRecPlayerPage::done(int result)
{
    // Esc 与"关闭"都走 reject()，点右上角的 X 走 `QDialog::closeEvent` → reject()，
    // 两条都落到这里。以前只写在 closeEvent 里：Esc 那条路是 `QDialog::keyPressEvent`
    // 直接 reject()，而且 Qt 6.3 起 `QDialogPrivate::close()` 会临时装一个
    // `CloseEventEater` 把 QCloseEvent 吃掉（注释原话 "so eat those events"），
    // 于是窗口没了声音还在放。
    releasePlayback();
    QDialog::done(result);
}

void WpsRecPlayerPage::releasePlayback()
{
    // 先停再放源：只放源也能停，但显式停一次，语义不用靠 Qt 的实现细节去推。
    m_player->stop();
    // 源也一起放掉：关掉的窗口不该继续攥着这份媒体，下次 openFile() 会重新挂。
    m_player->setSource(QUrl());
}

void WpsRecPlayerPage::keyPressEvent(QKeyEvent* event)
{
    switch (event->key()) {
    case Qt::Key_Space:
        togglePlay();
        event->accept();
        return;
    case Qt::Key_F11:
        toggleFullscreen();
        event->accept();
        return;
    case Qt::Key_Escape:
        // 全屏时的 Esc 是"退出全屏"，不是关窗；否则用户想退出全屏会顺手把播放器关掉。
        // 不在全屏时交给基类：它走 reject() → done()，停播放与放源都在那里。
        if (isFullScreen()) {
            toggleFullscreen();
            event->accept();
            return;
        }
        break;
    default:
        break;
    }
    QDialog::keyPressEvent(event);
}

bool WpsRecPlayerPage::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_video && event->type() == QEvent::MouseButtonDblClick) {
        toggleFullscreen();
        return true;
    }
    return QDialog::eventFilter(watched, event);
}

void WpsRecPlayerPage::togglePlay()
{
    if (m_player->playbackState() == QMediaPlayer::PlayingState) {
        m_player->pause();
        return;
    }
    // 放到结尾之后再点"播放"：从头开始，与常见播放器一致。
    if (m_player->position() > 0 && m_player->position() >= m_player->duration()) {
        m_player->setPosition(0);
    }
    m_player->play();
}

void WpsRecPlayerPage::toggleFullscreen()
{
    if (isFullScreen()) {
        // 先把控件条放回来再退出全屏：反过来的话中间会闪一帧没有控件的画面。
        m_controlsBar->show();
        m_pathLabel->show();
        // 全屏时不带最大化状态，`isMaximized()` 在那里恒为 false，所以进全屏前记了一眼。
        // 不记的话，从最大化进去再出来会掉成普通尺寸。
        if (m_wasMaximized) {
            showMaximized();
        } else {
            showNormal();
        }
        return;
    }
    m_wasMaximized = isMaximized();
    m_controlsBar->hide();
    m_pathLabel->hide();
    showFullScreen();
}

void WpsRecPlayerPage::toggleMute()
{
    // 没有独立的静音开关：静音就是把音量拖到 0。只有一份状态，不会出现
    // "按钮显示已静音、声音还在放"这种两套状态各说各话的情况。
    if (m_volumeSlider->value() == 0) {
        m_volumeSlider->setValue(m_volumeBeforeMute > 0 ? m_volumeBeforeMute : 100);
        return;
    }
    m_volumeBeforeMute = m_volumeSlider->value();
    m_volumeSlider->setValue(0);
}

void WpsRecPlayerPage::onVolumeChanged(int percent)
{
    // 滑块是"听着多大"的刻度，而 `QAudioOutput::setVolume()` 吃的是线性振幅：直接拿
    // percent / 100 的话，50% 就是 −6 dB，听感接近满音量，滑块上半段几乎没差别。
    // 换成对数曲线，滑块的每一步听感才大致均匀。
    m_audio->setVolume(QAudio::convertVolume(static_cast<float>(percent) / 100.0f,
                                             QAudio::LogarithmicVolumeScale,
                                             QAudio::LinearVolumeScale));
    // 按钮文案跟着音量走：拖到 0 也算静音，此时按钮该是"取消静音"。
    m_muteButton->setText(percent == 0 ? tr("取消静音") : tr("静音"));
}

void WpsRecPlayerPage::onDurationChanged(qint64 duration)
{
    m_positionSlider->setRange(0, static_cast<int>(duration));
    m_timeLabel->setText(QStringLiteral("00:00 / %1").arg(formatClock(duration)));
}

void WpsRecPlayerPage::onPositionChanged(qint64 position)
{
    if (!m_userSeeking) {
        m_positionSlider->setValue(static_cast<int>(position));
        m_timeLabel->setText(QStringLiteral("%1 / %2")
                                 .arg(formatClock(position))
                                 .arg(formatClock(m_player->duration())));
    }
}

void WpsRecPlayerPage::onPlaybackStateChanged(int state)
{
    m_playButton->setText(state == QMediaPlayer::PlayingState ? tr("暂停") : tr("播放"));
}

void WpsRecPlayerPage::seekTo(int value)
{
    m_player->setPosition(value);
}

} // namespace wpsrec::gui
