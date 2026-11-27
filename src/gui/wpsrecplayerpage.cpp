#include "gui/wpsrecplayerpage.h"

#include <QAudioOutput>
#include <QCloseEvent>
#include <QComboBox>
#include <QDir>
#include <QFileInfo>
#include <QHBoxLayout>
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

    m_speedCombo = new QComboBox(this);
    m_speedCombo->setObjectName(QStringLiteral("playerSpeedCombo"));
    for (const double speed : {0.5, 1.0, 1.5, 2.0}) {
        m_speedCombo->addItem(QString::number(speed, 'g', 2) + QStringLiteral("×"), speed);
    }
    m_speedCombo->setCurrentIndex(1);

    auto* controls = new QHBoxLayout();
    controls->addWidget(m_playButton);
    controls->addWidget(m_positionSlider, 1);
    controls->addWidget(m_timeLabel);
    controls->addWidget(m_speedCombo);

    auto* root = new QVBoxLayout(this);
    root->addWidget(m_video, 1);
    root->addWidget(m_pathLabel);
    root->addLayout(controls);

    connect(m_playButton, &QPushButton::clicked, this, &WpsRecPlayerPage::togglePlay);
    connect(m_player, &QMediaPlayer::durationChanged, this, &WpsRecPlayerPage::onDurationChanged);
    connect(m_player, &QMediaPlayer::positionChanged, this, &WpsRecPlayerPage::onPositionChanged);
    connect(m_player, &QMediaPlayer::playbackStateChanged, this,
            &WpsRecPlayerPage::onPlaybackStateChanged);
    connect(m_speedCombo, &QComboBox::currentIndexChanged, this, [this](int index) {
        m_player->setPlaybackRate(m_speedCombo->itemData(index).toDouble());
    });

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

    m_pathLabel->setText(QDir::toNativeSeparators(info.absoluteFilePath()));
    m_player->setSource(QUrl::fromLocalFile(info.absoluteFilePath()));
    m_player->play();
    show();
    raise();
    activateWindow();
}

void WpsRecPlayerPage::closeEvent(QCloseEvent* event)
{
    // 关窗就停：没人看着的时候继续解码只是白烧 CPU。
    m_player->stop();
    QDialog::closeEvent(event);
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
