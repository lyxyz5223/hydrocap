#include "gui/wpsrecplayerpage.h"

#include "gui/wpsrecicons.h"
#include "gui/wpsrecsubtitledialog.h"
#include "wpsrec/port/iwpsrecfactories.h"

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
#include <QLineEdit>
#include <QLabel>
#include <QListWidget>
#include <QMediaPlayer>
#include <QMessageBox>
#include <QPalette>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>
#include <QVideoWidget>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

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

/**
 * @brief 把 `WpsRecStatus` 折成一行能直接显示的中文。
 * @param[in] status 转码结果。
 * @return 有消息就用消息，没有就退到错误码的名字。
 * @note `message()` 是 `std::string_view`（可能带 UTF-8 上下文串），这里按显式长度
 *       转成 QString——`QString::fromStdString()` 要走 `std::string`，白拷一次。
 */
QString trimStatusText(const WpsRecStatus& status)
{
    if (!status.message().empty()) {
        return QString::fromUtf8(status.message().data(),
                                 static_cast<int>(status.message().size()));
    }
    return QString::fromUtf8(toString(status.code()).data(),
                             static_cast<int>(toString(status.code()).size()));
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
    m_speedCombo->setMinimumWidth(88);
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

    // 「剪辑」是控件条上的一个开关，不是另开一页：录制结束自动弹到这一页，用户接着
    // 就能掐头尾，不必先去找菜单。做成 checkable 让"展开与否"在按钮上看得见。
    m_editToggleButton = new QPushButton(tr("剪辑"), this);
    m_editToggleButton->setObjectName(QStringLiteral("playerEditToggleButton"));
    m_editToggleButton->setCheckable(true);
    m_editToggleButton->setToolTip(tr("展开剪辑面板，裁剪片头与片尾"));
    auto* subtitleButton = new QPushButton(tr("字幕"), this);
    subtitleButton->setObjectName(QStringLiteral("playerSubtitleButton"));
    subtitleButton->setToolTip(tr("编辑字幕、语音识别、生成配音"));

    // 面板默认收起：平时只是看回放，整条剪辑条一直杵在那儿只会挤掉画面。
    m_editPanel = new QWidget(this);
    m_editPanel->setObjectName(QStringLiteral("playerEditPanel"));
    auto* editLayout = new QHBoxLayout(m_editPanel);
    editLayout->setContentsMargins(0, 0, 0, 0);
    editLayout->setSpacing(6);

    auto* beginLabel = new QLabel(tr("起点"), m_editPanel);
    beginLabel->setObjectName(QStringLiteral("playerTrimBeginLabel"));
    m_trimBeginSpin = new QSpinBox(m_editPanel);
    m_trimBeginSpin->setObjectName(QStringLiteral("playerTrimBeginSpin"));
    // 上限由播放器给出（见 onDurationChanged）：媒体还没解析出来时先钉在 0，
    // 免得用户在没有时长的情况下填一个越界的刀口。
    m_trimBeginSpin->setRange(0, 0);
    m_trimBeginSpin->setMinimumWidth(120);
    m_trimBeginSpin->setSuffix(QStringLiteral(" ms"));
    // 毫秒输入按 100 ms 步进：默认的 1 ms 既没有操作意义，也容易让用户以为按钮坏了。
    m_trimBeginSpin->setSingleStep(100);
    m_trimBeginSpin->setFocusPolicy(Qt::ClickFocus);
    m_trimBeginSpin->setValue(0);
    m_trimUseBeginButton = new QPushButton(tr("使用当前位置"), m_editPanel);
    m_trimUseBeginButton->setObjectName(QStringLiteral("playerTrimUseBeginButton"));
    m_trimUseBeginButton->setToolTip(tr("将当前播放位置设为起点"));

    auto* endLabel = new QLabel(tr("终点"), m_editPanel);
    endLabel->setObjectName(QStringLiteral("playerTrimEndLabel"));
    m_trimEndSpin = new QSpinBox(m_editPanel);
    m_trimEndSpin->setObjectName(QStringLiteral("playerTrimEndSpin"));
    m_trimEndSpin->setRange(0, 0);
    m_trimEndSpin->setMinimumWidth(120);
    m_trimEndSpin->setSuffix(QStringLiteral(" ms"));
    m_trimEndSpin->setSingleStep(100);
    m_trimEndSpin->setFocusPolicy(Qt::ClickFocus);
    m_trimEndSpin->setValue(0);
    m_trimUseEndButton = new QPushButton(tr("使用当前位置"), m_editPanel);
    m_trimUseEndButton->setObjectName(QStringLiteral("playerTrimUseEndButton"));
    m_trimUseEndButton->setToolTip(tr("将当前播放位置设为终点"));

    m_trimExportButton = new QPushButton(tr("导出片段"), m_editPanel);
    m_trimExportButton->setObjectName(QStringLiteral("playerTrimExportButton"));
    m_trimExportButton->setToolTip(tr("将起止区间另存为新文件"));

    // 进度与结果就写在面板里：导出可能要几十秒，弹一个模态框会把用户从正在看的
    // 画面上拽开，而且关掉之后什么也没留下。
    m_trimStatusLabel = new QLabel(m_editPanel);
    m_trimStatusLabel->setObjectName(QStringLiteral("playerTrimStatusLabel"));
    m_trimStatusLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);

    // 时间框允许鼠标点进去编辑，但空格仍然要留给播放/暂停。编辑框是 QSpinBox 的内部
    // QLineEdit，按键先到它，所以两处都要过滤。
    for (QSpinBox* spin : {m_trimBeginSpin, m_trimEndSpin}) {
        spin->installEventFilter(this);
        if (QLineEdit* editor = spin->findChild<QLineEdit*>()) {
            editor->installEventFilter(this);
        }
    }

    editLayout->addWidget(beginLabel);
    editLayout->addWidget(m_trimBeginSpin);
    editLayout->addWidget(m_trimUseBeginButton);
    editLayout->addWidget(endLabel);
    editLayout->addWidget(m_trimEndSpin);
    editLayout->addWidget(m_trimUseEndButton);
    editLayout->addWidget(m_trimExportButton);
    editLayout->addWidget(m_trimStatusLabel, 1);
    m_editPanel->hide();

    // 轮询而不是让转码器回调刷界面：`run()` 在 worker 线程上同步跑完，回调里碰任何
    // QWidget 都是跨线程调用；观察者只写原子量，刷新留在主线程做。
    m_trimPollTimer = new QTimer(this);
    m_trimPollTimer->setInterval(100);

    // 空格要在任何位置都落到"播放/暂停"上，所以按钮与倍速框都不取焦点：按钮会让
    // 空格去点最后用鼠标按过的那个（静音、全屏都中招）；倍速框更直接——QComboBox 把
    // 空格当成"展开列表"的快捷键（Windows 的 ButtonPressKeys 含 Space），命中就
    // showPopup() 并 return。进度条与音量条保留焦点，它们的方向键有意义，而空格对
    // 滑块是 ignore()，会冒泡到本页。
    for (QPushButton* button :
         {m_playButton, m_muteButton, m_fullscreenButton, m_editToggleButton, m_trimUseBeginButton,
          m_trimUseEndButton, m_trimExportButton}) {
        button->setFocusPolicy(Qt::NoFocus);
    }
    m_speedCombo->setFocusPolicy(Qt::NoFocus);
    // 两个刀口框保留 ClickFocus：它们必须能用鼠标点进去键入毫秒数。空格会被
    // WpsRecPlayerPage::eventFilter 截住并转给播放/暂停，所以不会退化成"提交文本"。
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
    controls->addWidget(m_editToggleButton);
    controls->addWidget(subtitleButton);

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
    m_playlist->setToolTip(tr("双击条目开始播放；播放期间历史列表保持显示"));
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
    // 剪辑条夹在画面和控件条之间：展开时贴着播放控件，收起时高度为 0，布局自己就收上去。
    playerColumn->addWidget(m_editPanel);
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

    connect(m_editToggleButton, &QPushButton::toggled, this,
            &WpsRecPlayerPage::onEditToggleClicked);
    connect(subtitleButton, &QPushButton::clicked, this, [this] {
        if (m_currentFile.isEmpty()) {
            QMessageBox::information(this, tr("未打开视频"), tr("请先打开录制文件。"));
            return;
        }
        WpsRecSubtitleDialog dialog(m_currentFile, this);
        dialog.exec();
    });
    connect(m_trimUseBeginButton, &QPushButton::clicked, this,
            &WpsRecPlayerPage::useCurrentPositionAsBegin);
    connect(m_trimUseEndButton, &QPushButton::clicked, this,
            &WpsRecPlayerPage::useCurrentPositionAsEnd);
    connect(m_trimExportButton, &QPushButton::clicked, this, &WpsRecPlayerPage::startTrimExport);
    connect(m_trimPollTimer, &QTimer::timeout, this, &WpsRecPlayerPage::onTrimPoll);

    // 刀口改了顺手映到进度条上，用户拨一下就知道切哪儿；只动滑块、不 seek：
    // `setPosition()` 会打断正在放的声音，而这里只是想看一眼位置。反过来不成立——
    // 拖进度条不会改刀口，那是两件事。
    const auto reflectTrimMark = [this](int value) {
        if (m_syncingTrimRange) {
            // 程序自己改刀口（换文件、时长解析出来）时不算"用户在看这里"，别去拽进度条。
            return;
        }
        m_positionSlider->setValue(value);
        // 进度条被程序改过之后那句时间文本得跟着写一遍：同步它的槽只在用户拖动时
        // （`m_userSeeking`）才更新，否则会留下"滑块在 3 秒、文字还写 0 秒"。
        m_timeLabel->setText(QStringLiteral("%1 / %2")
                                 .arg(formatClock(value))
                                 .arg(formatClock(m_player->duration())));
    };
    // 这里取的是 `valueChanged(int)`：本仓库用 Qt6，它只留了这一个重载（Qt5 里还有
    // 一个吃 QString 的，那才需要 QOverload 消歧义）。
    connect(m_trimBeginSpin, &QSpinBox::valueChanged, this, reflectTrimMark);
    connect(m_trimEndSpin, &QSpinBox::valueChanged, this, reflectTrimMark);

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
                                     tr("无法播放该文件：%1").arg(errorString));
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

    // 默认没有剪辑后端（构造时还没人接上），入口先关着；主窗口拿到 runtime 后会调
    // setPostProcessFactory() 放开它。
    setPostProcessFactory(nullptr);
}

WpsRecPlayerPage::~WpsRecPlayerPage()
{
    // 这里不能只靠 closeEvent()/done()：被父窗口带着销毁时那两个都不会走，
    // 而一个 joinable 的 std::thread 在析构时直接 std::terminate。
    stopTrimThread();
}

void WpsRecPlayerPage::setPostProcessFactory(port::IWpsRecPostProcessFactory* factory)
{
    m_postProcessFactory = factory;
    // 入口的可用性完全取决于后端在不在，所以在这里一次定死，而不是每次点击再判断：
    // 按钮灰着 + tooltip 说明原因，比让用户点开、设好刀口再被一句"不支持"打回来好。
    if (factory == nullptr) {
        m_editToggleButton->setEnabled(false);
        m_editToggleButton->setToolTip(tr("当前没有可用的剪辑后端"));
        // 后端被撤掉时把已经展开的面板一并收起来，免得留一个点不动的空面板。
        if (m_editToggleButton->isChecked()) {
            m_editToggleButton->setChecked(false);
        }
        return;
    }
    m_editToggleButton->setEnabled(true);
    m_editToggleButton->setToolTip(tr("展开剪辑面板，裁剪片头与片尾"));
}

void WpsRecPlayerPage::showEditPanel()
{
    if (m_editToggleButton == nullptr || !m_editToggleButton->isEnabled()) {
        return;
    }
    // 只翻按钮，面板可见性由 onEditToggleClicked 统一负责，两个入口不会各写一套。
    m_editToggleButton->setChecked(true);
    // 面板刚打开时补一次刀口范围：如果媒体早就解析完了，onDurationChanged 不会再发，
    // 不补的话两个框还停在 0..0，填什么都填不进去。
    applyTrimRange(m_player->duration());
}

void WpsRecPlayerPage::onEditToggleClicked(bool checked)
{
    if (m_editPanel == nullptr) {
        return;
    }
    m_editPanel->setVisible(checked);
    if (checked) {
        applyTrimRange(m_player->duration());
    }
}

void WpsRecPlayerPage::applyTrimRange(qint64 duration)
{
    if (m_trimBeginSpin == nullptr || m_trimEndSpin == nullptr) {
        return;
    }
    if (duration <= 0) {
        // 时长为 0 意味着"还不知道"（刚 setSource、或者后端解析失败），不是"零长度"。
        // 这时把上限压成 0 会把用户已经设好的刀口连同可填范围一起抹掉，而一旦真的
        // 解析失败就再也不会来第二次 durationChanged，面板就此永远填不进去。
        return;
    }
    // qint64 的时长按毫秒塞进 QSpinBox 的 int 量程：正常录制远到不了 int 上限，
    // 真到了也宁可截断，不能让 static_cast 溢出成负数把范围搞成空的。
    const int milliseconds = static_cast<int>(std::min<qint64>(
        std::max<qint64>(duration, 0), std::numeric_limits<int>::max()));

    m_trimBeginSpin->setMaximum(milliseconds);
    m_trimEndSpin->setMaximum(milliseconds);

    // 下面这两处 setValue() 是"跟着媒体时长对齐"，不是用户在指位置：期间把刀口 → 进度条
    // 那条同步掐掉，否则刚 load 完文件进度条就被拽到结尾，看着像已经播完了。
    m_syncingTrimRange = true;
    // 终点跟着时长走：媒体一解析出来就把"到结尾"表达成 duration，用户不用先点一次
    // 「用当前位置」。之前设过的刀口仍留在范围内就不动它。
    if (m_trimBeginSpin->value() > milliseconds) {
        m_trimBeginSpin->setValue(0);
    }
    if (m_trimEndSpin->value() <= 0 || m_trimEndSpin->value() > milliseconds) {
        m_trimEndSpin->setValue(milliseconds);
    }
    m_syncingTrimRange = false;
}

void WpsRecPlayerPage::useCurrentPositionAsBegin()
{
    // 只写刀口，不动播放位置：用户是想"记住这一刻"，不是想跳过去。
    m_trimBeginSpin->setValue(static_cast<int>(m_player->position()));
}

void WpsRecPlayerPage::useCurrentPositionAsEnd()
{
    m_trimEndSpin->setValue(static_cast<int>(m_player->position()));
}

WpsRecPlayerPage::WpsRecTrimObserver::WpsRecTrimObserver(std::atomic<double>& progress,
                                                         std::atomic<bool>& cancel)
    : m_progress(progress)
    , m_cancel(cancel)
{
}

void WpsRecPlayerPage::WpsRecTrimObserver::onProgress(double fraction)
{
    // 转码器给的是 0–1 的比例，还可能因为估算失败给出 NaN/∞；这里换算成百分数并夹住，
    // 越界或非有限值都会变成 0 或 100，界面那边不需要再防一次。
    const double percent = std::isfinite(fraction) ? fraction * 100.0 : 0.0;
    m_progress.store(std::clamp(percent, 0.0, 100.0));
}

bool WpsRecPlayerPage::WpsRecTrimObserver::cancelled() const
{
    return m_cancel.load();
}

void WpsRecPlayerPage::startTrimExport()
{
    // 重入保护：按钮在导出期间是灰的，但键盘/测试仍可能再触发一次点击。
    if (m_trimExporting) {
        return;
    }
    if (m_postProcessFactory == nullptr) {
        m_trimStatusLabel->setText(tr("当前没有可用的剪辑后端"));
        return;
    }
    if (m_currentFile.isEmpty()) {
        m_trimStatusLabel->setText(tr("请先选择文件"));
        return;
    }

    const int begin = m_trimBeginSpin->value();
    const int end = m_trimEndSpin->value();
    if (begin >= end) {
        m_trimStatusLabel->setText(tr("起点必须早于终点"));
        return;
    }

    const QFileInfo source(m_currentFile);
    // 扩展名原样带过去：流拷贝要求容器与源一致，改扩展名只会做出一个名不副实的文件。
    const QString suffix = source.suffix().toLower();
    const QString extension = suffix.isEmpty() ? QStringLiteral("mp4") : suffix;
    const QString outputPath = source.absolutePath() + QLatin1Char('/') + source.completeBaseName()
        + QStringLiteral("_trim.") + extension;

    // 转码器不会覆盖已存在的文件，提前拦下来并说清原因，比让它在工作线程里失败更好懂。
    if (QFileInfo::exists(outputPath)) {
        m_trimStatusLabel->setText(tr("目标文件已存在，请重命名或删除该文件"));
        return;
    }

    port::WpsRecTranscodeRequest request;
    // Windows 上 std::filesystem::path 走宽字符，QString 转 wstring 不会丢非 ASCII 路径。
    request.input = std::filesystem::path(m_currentFile.toStdWString());
    request.output = std::filesystem::path(outputPath.toStdWString());
    request.trimBegin = std::chrono::milliseconds(begin);
    request.trimEnd = std::chrono::milliseconds(end);
    request.container = (extension == QStringLiteral("mkv")) ? std::string("mkv") : std::string("mp4");
    // 录制的剪辑绝大多数只是掐头尾，轨道本身不用重编码：流拷贝既快又不会二次损失画质。
    request.copyStreams = true;

    WpsRecResult<std::unique_ptr<port::IWpsRecTranscoder>> created =
        m_postProcessFactory->createTranscoder();
    if (!created.ok()) {
        m_trimStatusLabel->setText(tr("导出失败：%1").arg(trimStatusText(created.status())));
        return;
    }
    std::unique_ptr<port::IWpsRecTranscoder> transcoder = std::move(created).value();

    m_trimCancel.store(false);
    m_trimFinished.store(false);
    m_trimProgress.store(0.0);
    m_trimResult = WpsRecStatus();
    m_trimOutputFile = outputPath;
    m_trimExporting = true;
    setTrimControlsEnabled(false);
    m_trimStatusLabel->setText(tr("导出中 0%"));

    // 转码器是同步的，放主线程里会把窗口冻住几十秒，所以整段丢给工作线程；线程自己
    // 只写原子量和 m_trimResult，界面更新一律由 onTrimPoll() 在主线程做。
    m_trimThread = std::thread([this, request, transcoder = std::move(transcoder)]() mutable {
        WpsRecTrimObserver observer(m_trimProgress, m_trimCancel);
        m_trimResult = transcoder->run(request, observer);
        transcoder.reset();
        m_trimFinished.store(true);
    });
    m_trimPollTimer->start();
}

void WpsRecPlayerPage::onTrimPoll()
{
    if (!m_trimExporting) {
        m_trimPollTimer->stop();
        return;
    }
    if (m_trimFinished.load()) {
        finishTrimExport();
        return;
    }
    m_trimStatusLabel->setText(tr("导出中 %1%")
                                   .arg(static_cast<int>(m_trimProgress.load())));
}

void WpsRecPlayerPage::finishTrimExport()
{
    stopTrimThread();
    // 先放开控件再写结论：用户看到结果的同时就能改刀口再来一次。两个分支都要放开，
    // 失败后面板留在原地等用户重试，不能一直是灰的。
    setTrimControlsEnabled(true);

    const QString exported = m_trimOutputFile;
    m_trimOutputFile.clear();

    if (!m_trimResult.ok()) {
        m_trimStatusLabel->setText(tr("导出失败：%1").arg(trimStatusText(m_trimResult)));
        return;
    }

    m_trimStatusLabel->setText(tr("已导出：%1").arg(QFileInfo(exported).fileName()));

    // 新文件就地出现在左边的历史里并选中它——用户刚做完一件事，下一眼应该能看到成果。
    // 只改选中，不碰 m_currentFile：那一位代表"正在播的"，播放并没有切到新文件上。
    reloadPlaylist();
    for (int row = 0; row < m_playlist->count(); ++row) {
        QListWidgetItem* item = m_playlist->item(row);
        if (item != nullptr && item->data(Qt::UserRole).toString() == exported) {
            m_playlist->setCurrentItem(item);
            m_playlist->scrollToItem(item);
            break;
        }
    }
}

void WpsRecPlayerPage::setTrimControlsEnabled(bool enabled)
{
    m_trimExportButton->setEnabled(enabled);
    m_trimBeginSpin->setEnabled(enabled);
    m_trimEndSpin->setEnabled(enabled);
    m_trimUseBeginButton->setEnabled(enabled);
    m_trimUseEndButton->setEnabled(enabled);
    // 导出中不许收起面板：收起只是把进度藏起来，用户会以为已经卡死了。
    m_editToggleButton->setEnabled(enabled && m_postProcessFactory != nullptr);
}

void WpsRecPlayerPage::stopTrimThread()
{
    if (m_trimPollTimer != nullptr) {
        m_trimPollTimer->stop();
    }
    if (m_trimThread.joinable()) {
        // 先让转码器看见取消，再 join：直接 join 的话，一个正在切十分钟素材的任务会把
        // 关窗动作拖到它自己跑完。取消之后它会在下一个检查点返回 Cancelled。
        m_trimCancel.store(true);
        m_trimThread.join();
    }
    m_trimExporting = false;
    m_trimFinished.store(false);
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
    // 刀口也跟着归零：上一个文件的终点留在框里，会被误当成"到结尾"，而它现在指向的
    // 是另一个文件里的某个时刻。归零之后新的时长一解析出来，终点会自动变回结尾。
    // 这一段同样掐掉刀口 → 进度条的回写：进度条这时候刚被清成 0，不需要再推一次。
    m_syncingTrimRange = true;
    if (m_trimBeginSpin != nullptr) {
        m_trimBeginSpin->setValue(0);
    }
    if (m_trimEndSpin != nullptr) {
        m_trimEndSpin->setValue(0);
    }
    m_syncingTrimRange = false;
    // 上一份文件的导出结论留在这里没有意义，反而会被当成这一次的结果。
    if (m_trimStatusLabel != nullptr) {
        m_trimStatusLabel->clear();
    }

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
        auto* empty = new QListWidgetItem(tr("暂无录制文件"), m_playlist);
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
    // 先收导出线程再停播放：线程还在跑的时候窗口就没了的话，它写的是已销毁对象上的
    // 原子量和状态，下一次轮询回调也是打给幽灵的。cancel + join 之后才动播放器。
    stopTrimThread();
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
    if (event->type() == QEvent::KeyPress) {
        auto* key = static_cast<QKeyEvent*>(event);
        const bool trimSpin = watched == m_trimBeginSpin || watched == m_trimEndSpin
            || (m_trimBeginSpin != nullptr
                && watched == m_trimBeginSpin->findChild<QLineEdit*>())
            || (m_trimEndSpin != nullptr
                && watched == m_trimEndSpin->findChild<QLineEdit*>());
        if (trimSpin && key->key() == Qt::Key_Space) {
            togglePlay();
            return true;
        }
    }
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
        // 剪辑条只恢复它自己的开关状态：全屏前没展开的，退出全屏也不该被撑开。
        if (m_editPanel != nullptr && m_editToggleButton->isChecked()) {
            m_editPanel->show();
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
    // 剪辑条也是"chrome"，全屏时一起收起。开关状态留着不动，退出全屏时按它恢复，
    // 这样用户在全屏里只是想看画面，回来的时候摆着的还是原来那一套。
    if (m_editPanel != nullptr) {
        m_editPanel->hide();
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
    // 刀口范围跟着时长走，这里一并刷新：换文件、媒体解析完成都会走到这里。
    applyTrimRange(duration);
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
