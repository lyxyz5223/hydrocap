#include "gui/wpsrecplayerpage.h"

#include "gui/wpsrecicons.h"

#include <QAudio>
#include <QAudioOutput>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QEvent>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QMediaPlayer>
#include <QMessageBox>
#include <QPalette>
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

/** @brief 列表里显示的文件大小。 */
QString formatSize(qint64 bytes)
{
    if (bytes >= 1024LL * 1024LL * 1024LL) {
        return QStringLiteral("%1 GB").arg(bytes / (1024.0 * 1024.0 * 1024.0), 0, 'f', 2);
    }
    if (bytes >= 1024LL * 1024LL) {
        return QStringLiteral("%1 MB").arg(bytes / (1024.0 * 1024.0), 0, 'f', 1);
    }
    return QStringLiteral("%1 KB").arg(bytes / 1024.0, 0, 'f', 0);
}

} // namespace

WpsRecPlayerPage::WpsRecPlayerPage(QWidget* parent)
    : QDialog(parent)
{
    setWindowTitle(tr("播放器"));
    resize(1100, 650);

    m_player = new QMediaPlayer(this);
    m_audio = new QAudioOutput(this);
    m_player->setAudioOutput(m_audio);

    // 纯黑画面容器：QVideoWidget 按比例留黑边时，露出来的是这层黑底而不是窗口白底；
    // 全屏时把页面边距也收成 0，画面四周就不会再出现一条白边。
    m_videoArea = new QWidget(this);
    m_videoArea->setObjectName(QStringLiteral("playerVideoArea"));
    m_videoArea->setAutoFillBackground(true);
    QPalette videoPalette = m_videoArea->palette();
    videoPalette.setColor(QPalette::Window, Qt::black);
    m_videoArea->setPalette(videoPalette);
    auto* videoLayout = new QVBoxLayout(m_videoArea);
    videoLayout->setContentsMargins(0, 0, 0, 0);
    m_video = new QVideoWidget(m_videoArea);
    m_video->setStyleSheet(QStringLiteral("background:#000;"));
    videoLayout->addWidget(m_video);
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

    m_playButton = new QPushButton(this);
    m_playButton->setObjectName(QStringLiteral("playerPlayButton"));
    m_playButton->setIcon(icon(WpsRecIcon::Play));
    m_playButton->setIconSize(QSize(18, 18));
    m_playButton->setFixedSize(32, 32);
    m_playButton->setToolTip(tr("播放（空格）"));
    m_playButton->setAccessibleName(tr("播放"));

    m_volumeSlider = new QSlider(Qt::Horizontal, this);
    m_volumeSlider->setObjectName(QStringLiteral("playerVolumeSlider"));
    m_volumeSlider->setRange(0, 100);
    m_volumeSlider->setValue(100);
    m_volumeSlider->setFixedWidth(90);
    m_volumeSlider->setToolTip(tr("音量"));

    m_muteButton = new QPushButton(this);
    m_muteButton->setObjectName(QStringLiteral("playerMuteButton"));
    m_muteButton->setIcon(icon(WpsRecIcon::Volume));
    m_muteButton->setIconSize(QSize(18, 18));
    m_muteButton->setFixedSize(32, 32);
    m_muteButton->setToolTip(tr("静音 / 取消静音"));
    m_muteButton->setAccessibleName(tr("静音"));

    m_speedCombo = new QComboBox(this);
    m_speedCombo->setObjectName(QStringLiteral("playerSpeedCombo"));
    for (const double speed : {0.5, 1.0, 1.5, 2.0}) {
        m_speedCombo->addItem(QString::number(speed, 'g', 2) + QStringLiteral("×"), speed);
    }
    m_speedCombo->setCurrentIndex(1);

    m_fullscreenButton = new QPushButton(this);
    m_fullscreenButton->setObjectName(QStringLiteral("playerFullscreenButton"));
    m_fullscreenButton->setIcon(icon(WpsRecIcon::Expand));
    m_fullscreenButton->setIconSize(QSize(18, 18));
    m_fullscreenButton->setFixedSize(32, 32);
    m_fullscreenButton->setToolTip(tr("全屏（F11，Esc 退出）"));
    m_fullscreenButton->setAccessibleName(tr("全屏"));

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

    // 左侧录制历史 + 右侧播放区：列表和播放器在同一个窗口里，点列表项播放不会把列表关掉。
    m_playlistPanel = new QWidget(this);
    m_playlistPanel->setObjectName(QStringLiteral("playerPlaylistPanel"));
    auto* playlistLayout = new QVBoxLayout(m_playlistPanel);
    playlistLayout->setContentsMargins(0, 0, 0, 0);
    playlistLayout->setSpacing(6);
    auto* playlistTitle = new QLabel(tr("录制历史"), m_playlistPanel);
    playlistTitle->setObjectName(QStringLiteral("playerPlaylistTitle"));
    QFont playlistTitleFont = playlistTitle->font();
    playlistTitleFont.setBold(true);
    playlistTitle->setFont(playlistTitleFont);
    m_playlist = new QListWidget(m_playlistPanel);
    m_playlist->setObjectName(QStringLiteral("playerPlaylist"));
    m_playlist->setAlternatingRowColors(true);
    m_playlist->setMinimumWidth(200);
    m_playlist->setMaximumWidth(280);
    m_playlist->setToolTip(tr("双击一项播放；播放时历史列表不会关闭"));
    m_refreshPlaylistButton = new QPushButton(m_playlistPanel);
    m_refreshPlaylistButton->setObjectName(QStringLiteral("playerPlaylistRefreshButton"));
    m_refreshPlaylistButton->setIcon(icon(WpsRecIcon::Refresh));
    m_refreshPlaylistButton->setIconSize(QSize(16, 16));
    m_refreshPlaylistButton->setFixedSize(28, 28);
    m_refreshPlaylistButton->setToolTip(tr("刷新录制历史"));
    m_refreshPlaylistButton->setAccessibleName(tr("刷新录制历史"));
    playlistLayout->addWidget(playlistTitle);
    playlistLayout->addWidget(m_playlist, 1);
    playlistLayout->addWidget(m_refreshPlaylistButton);

    auto* playerColumn = new QVBoxLayout();
    playerColumn->setContentsMargins(0, 0, 0, 0);
    playerColumn->addWidget(m_videoArea, 1);
    playerColumn->addWidget(m_pathLabel);
    playerColumn->addWidget(m_controlsBar);

    auto* content = new QHBoxLayout();
    content->setSpacing(10);
    content->addWidget(m_playlistPanel);
    content->addLayout(playerColumn, 1);
    m_contentLayout = content;

    auto* root = new QVBoxLayout(this);
    root->addLayout(content, 1);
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
    connect(m_playlist, &QListWidget::itemActivated, this, [this](QListWidgetItem* item) {
        if (item != nullptr) {
            openFile(item->data(Qt::UserRole).toString());
        }
    });
    connect(m_refreshPlaylistButton, &QPushButton::clicked, this,
            &WpsRecPlayerPage::reloadPlaylist);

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

    m_currentFile = info.absoluteFilePath();
    // 文件不在当前列表目录里（例如从"打开录制…"选了别处的文件）时，列表跟着换目录；
    // 已在列表里则只改选中，不重扫、不丢滚动位置。
    if (m_recordingsDirectory != info.absolutePath()) {
        m_recordingsDirectory = info.absolutePath();
        reloadPlaylist();
    } else {
        selectCurrentInPlaylist();
    }

    // 换文件前先停：不停的话上一份的 positionChanged 还会继续往进度条上写。
    m_player->stop();
    m_positionSlider->setRange(0, 0);
    m_positionSlider->setValue(0);
    m_timeLabel->setText(QStringLiteral("00:00 / 00:00"));
    m_playButton->setIcon(icon(WpsRecIcon::Play));
    m_playButton->setToolTip(tr("播放（空格）"));
    m_playButton->setAccessibleName(tr("播放"));

    m_pathLabel->setText(QDir::toNativeSeparators(info.absoluteFilePath()));
    m_player->setSource(QUrl::fromLocalFile(info.absoluteFilePath()));
    m_player->play();

    show();
    raise();
    activateWindow();
    // 焦点给画面，空格 / F11 才不会落到某个残留焦点上。
    m_video->setFocus();
}

void WpsRecPlayerPage::setRecordingsDirectory(const QString& directory)
{
    m_recordingsDirectory = directory;
    reloadPlaylist();
}

void WpsRecPlayerPage::showRecordingList()
{
    if (m_playlist != nullptr && m_playlist->count() == 0 && !m_recordingsDirectory.isEmpty()) {
        reloadPlaylist();
    }
    show();
    raise();
    activateWindow();
    if (m_playlist != nullptr) {
        m_playlist->setFocus();
    }
}

QString WpsRecPlayerPage::currentFilePath() const
{
    return m_currentFile;
}

void WpsRecPlayerPage::reloadPlaylist()
{
    if (m_playlist == nullptr) {
        return;
    }
    m_playlist->clear();

    QDir dir(m_recordingsDirectory);
    const QStringList filters{QStringLiteral("*.mp4"), QStringLiteral("*.mkv"),
                              QStringLiteral("*.avi"), QStringLiteral("*.flv"),
                              QStringLiteral("*.wav")};
    const QFileInfoList files = dir.entryInfoList(filters, QDir::Files, QDir::Time);
    for (const QFileInfo& info : files) {
        const QString text = tr("%1  ·  %2  ·  %3")
                                 .arg(info.fileName(),
                                      info.lastModified().toString(QStringLiteral("MM-dd HH:mm")),
                                      formatSize(info.size()));
        auto* item = new QListWidgetItem(icon(WpsRecIcon::Video), text, m_playlist);
        item->setData(Qt::UserRole, info.absoluteFilePath());
        item->setToolTip(QDir::toNativeSeparators(info.absoluteFilePath()));
    }

    if (m_playlist->count() == 0) {
        auto* empty = new QListWidgetItem(tr("还没有录制文件"), m_playlist);
        empty->setFlags(Qt::NoItemFlags);
    }
    selectCurrentInPlaylist();
}

void WpsRecPlayerPage::selectCurrentInPlaylist()
{
    if (m_playlist == nullptr || m_currentFile.isEmpty()) {
        return;
    }
    for (int row = 0; row < m_playlist->count(); ++row) {
        QListWidgetItem* item = m_playlist->item(row);
        if (item != nullptr && item->data(Qt::UserRole).toString() == m_currentFile) {
            m_playlist->setCurrentItem(item);
            m_playlist->scrollToItem(item);
            return;
        }
    }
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
        if (m_playlistPanel != nullptr) {
            m_playlistPanel->show();
        }
        if (layout() != nullptr) {
            layout()->setContentsMargins(m_normalMargins);
        }
        if (m_contentLayout != nullptr) {
            m_contentLayout->setSpacing(m_normalContentSpacing);
        }
        setStyleSheet(QString());
        m_fullscreenButton->setIcon(icon(WpsRecIcon::Expand));
        m_fullscreenButton->setToolTip(tr("全屏（F11，Esc 退出）"));
        m_fullscreenButton->setAccessibleName(tr("全屏"));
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
    if (layout() != nullptr) {
        m_normalMargins = layout()->contentsMargins();
        layout()->setContentsMargins(0, 0, 0, 0);
    }
    if (m_contentLayout != nullptr) {
        m_normalContentSpacing = m_contentLayout->spacing();
        m_contentLayout->setSpacing(0);
    }
    // 全屏时整页黑底，画面按比例留的边也是黑的，不会再露一条窗口白边。
    setStyleSheet(QStringLiteral("QDialog { background: black; }"));
    m_controlsBar->hide();
    m_pathLabel->hide();
    if (m_playlistPanel != nullptr) {
        m_playlistPanel->hide();
    }
    m_fullscreenButton->setIcon(icon(WpsRecIcon::Minimize));
    m_fullscreenButton->setToolTip(tr("退出全屏（Esc）"));
    m_fullscreenButton->setAccessibleName(tr("退出全屏"));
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
    // 按钮图标跟着音量走：拖到 0 也算静音，此时按钮该是"取消静音"。
    const bool muted = percent == 0;
    m_muteButton->setIcon(icon(muted ? WpsRecIcon::VolumeMute : WpsRecIcon::Volume));
    m_muteButton->setToolTip(muted ? tr("取消静音") : tr("静音"));
    m_muteButton->setAccessibleName(muted ? tr("取消静音") : tr("静音"));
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
    const bool playing = state == QMediaPlayer::PlayingState;
    m_playButton->setIcon(icon(playing ? WpsRecIcon::Pause : WpsRecIcon::Play));
    m_playButton->setToolTip(playing ? tr("暂停（空格）") : tr("播放（空格）"));
    m_playButton->setAccessibleName(playing ? tr("暂停") : tr("播放"));
}

void WpsRecPlayerPage::seekTo(int value)
{
    m_player->setPosition(value);
}

} // namespace wpsrec::gui
