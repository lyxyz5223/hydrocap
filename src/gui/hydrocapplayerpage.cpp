#include "gui/hydrocapplayerpage.h"
#include "hydrocapiconbutton.h"

#include "gui/hydrocapicons.h"
#include "gui/hydrocapeditorwindow.h"
#include "gui/hydrocapsubtitledialog.h"
#include "hydrocap/port/ihydrocapfactories.h"

#include <QAbstractItemView>
#include <QAudio>
#include <QAudioOutput>
#include <QCloseEvent>
#include "hydrocapcombobox.h"
#include <QDateTime>
#include <QDir>
#include <QEvent>
#include <QFileInfo>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QVideoFrame>
#include <QVideoSink>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLineEdit>
#include <QLabel>
#include <QListWidget>
#include <QMediaPlayer>
#include "hydrocaperrornotice.h"
#include <QMessageBox>
#include <QPalette>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QVideoWidget>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace hydrocap::gui {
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
 * @brief 把 `HydrocapStatus` 折成一行能直接显示的中文。
 * @param[in] status 转码结果。
 * @return 有消息就用消息，没有就退到错误码的名字。
 * @note `message()` 是 `std::string_view`（可能带 UTF-8 上下文串），这里按显式长度
 *       转成 QString——`QString::fromStdString()` 要走 `std::string`，白拷一次。
 */
QString editStatusText(const HydrocapStatus& status)
{
    if (!status.message().empty()) {
        return QString::fromUtf8(status.message().data(),
                                 static_cast<int>(status.message().size()));
    }
    return QString::fromUtf8(toString(status.code()).data(),
                             static_cast<int>(toString(status.code()).size()));
}

/** @brief 与源文件同目录、同名的分段输出目录：`<目录>/<主名>_parts`。 */
QString splitDirectoryFor(const QString& sourceFile)
{
    const QFileInfo source(sourceFile);
    return source.absolutePath() + QLatin1Char('/') + source.completeBaseName()
        + QStringLiteral("_parts");
}

/**
 * @brief 源文件扩展名 → 转码器要的容器名。
 * @param[in] extension 小写扩展名（不含点）。
 * @return 容器名；不支持时为空串。
 * @note 输出名原样沿用源扩展名，而转码器只按 `container` 选复用器、根本不看目标扩展名；
 *       两边必须说同一件事，否则 `foo.avi` 里会装进 mp4 数据，做出一个名不副实的文件。
 *       `.mov` 与 `.mp4` 同属 ISO BMFF，统一走 "mp4"（与 containerFormatName() 一致）。
 */
[[nodiscard]] std::string containerForExtension(const QString& extension)
{
    if (extension == QStringLiteral("mp4") || extension == QStringLiteral("mov")) {
        return "mp4";
    }
    if (extension == QStringLiteral("mkv")) {
        return "mkv";
    }
    if (extension == QStringLiteral("avi") || extension == QStringLiteral("flv")
        || extension == QStringLiteral("wav")) {
        return extension.toStdString();
    }
    return {};
}

/**
 * @brief 把拆分从"每段各自汇报 0–1"折算成"整个任务 0–1"。
 * @note 转码器只知道自己这一段；界面要知道 3 段里现在到第几段。外层观察者仍然负责
 *       取消，本类只转发并在段与段之间记一个完成数。
 */
class HydrocapSplitProgress final : public port::IHydrocapProgressObserver {
public:
    HydrocapSplitProgress(port::IHydrocapProgressObserver& inner, int total)
        : m_inner(inner)
        , m_total(total > 0 ? total : 1)
    {
    }

    void onProgress(double fraction) override
    {
        const double local = std::isfinite(fraction) ? std::clamp(fraction, 0.0, 1.0) : 0.0;
        m_inner.onProgress((static_cast<double>(m_done) + local) / m_total);
    }

    [[nodiscard]] bool cancelled() const override { return m_inner.cancelled(); }

    void segmentDone()
    {
        ++m_done;
        onProgress(0.0);
    }

private:
    port::IHydrocapProgressObserver& m_inner;
    int m_total;
    int m_done{0};
};

} // namespace

class HydrocapEditTimeline final : public QWidget {
public:
    explicit HydrocapEditTimeline(QMediaPlayer& player, QWidget* parent)
        : QWidget(parent), m_player(player)
    {
        setMinimumHeight(150);
        setAccessibleName(tr("视频与输入事件时间线"));
        connect(&player, &QMediaPlayer::positionChanged, this, [this] { update(); });
        connect(&player, &QMediaPlayer::durationChanged, this, [this] { update(); });
    }

    QList<qint64> clicks;
    QList<qint64> keys;
    const std::vector<port::HydrocapClickFocus>* focus{nullptr};
    QSpinBox* trimBegin{nullptr};
    QSpinBox* trimEnd{nullptr};

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        const int span = std::max(1, width() - labelWidth - 8);
        const qint64 duration = std::max<qint64>(1, m_player.duration());
        const auto x = [span, duration](qint64 ms) {
            return labelWidth + static_cast<int>(span * std::clamp(ms, qint64(0), duration)
                                                 / double(duration));
        };
        painter.fillRect(rect(), palette().base());
        painter.setPen(palette().text().color());
        const int divisions = std::max(1, span / 105);
        for (int tick = 0; tick < divisions; ++tick) {
            const int px = labelWidth + span * tick / divisions;
            painter.drawLine(px, 18, px, 24);
            painter.drawText(px + 4, 15, formatClock(duration * tick / divisions));
        }
        const int rowHeight = std::max(29, (height() - 25) / 4);
        const QStringList names{tr("视频"), tr("鼠标点击"), tr("键盘活动"), tr("点击聚焦")};
        for (int row = 0; row < names.size(); ++row) {
            const int y = 24 + row * rowHeight;
            painter.fillRect(labelWidth, y + 1, span, rowHeight - 3, palette().alternateBase());
            painter.setPen(palette().text().color());
            painter.drawText(QRect(4, y, labelWidth - 4, 24), Qt::AlignVCenter, names[row]);
        }
        if (m_player.duration() <= 0) {
            return;
        }
        const int clipHeight = rowHeight - 10;
        painter.fillRect(labelWidth, 29, span, clipHeight, palette().highlight());
        if (trimBegin && trimEnd && trimEnd->value() > trimBegin->value()) {
            const int begin = x(trimBegin->value());
            const int end = x(trimEnd->value());
            painter.fillRect(labelWidth, 29, begin - labelWidth, clipHeight, QColor(0, 0, 0, 110));
            painter.fillRect(end, 29, labelWidth + span - end, clipHeight, QColor(0, 0, 0, 110));
            painter.fillRect(begin, 29, 2, clipHeight, palette().highlightedText());
            painter.fillRect(end - 2, 29, 2, clipHeight, palette().highlightedText());
        }
        painter.setPen(palette().highlightedText().color());
        painter.drawText(QRect(labelWidth + 8, 29, span - 16, clipHeight),
                         Qt::AlignVCenter, painter.fontMetrics().elidedText(
                             QFileInfo(m_player.source().toLocalFile()).fileName(),
                             Qt::ElideRight, std::max(0, span - 16)));
        for (const auto ms : clicks) {
            painter.fillRect(x(ms), 29 + rowHeight, 3, clipHeight, QColor(38, 166, 154));
        }
        for (const auto ms : keys) {
            painter.fillRect(x(ms), 29 + 2 * rowHeight, 2, clipHeight, QColor(126, 87, 194));
        }
        if (focus) {
            for (const auto& effect : *focus) {
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(effect.time).count();
                painter.fillRect(x(ms), 29 + 3 * rowHeight, std::max(2, x(ms + 800) - x(ms)), clipHeight,
                                 QColor(239, 147, 53));
            }
        }
        painter.setPen(palette().text().color());
        painter.drawLine(x(m_player.position()), 0, x(m_player.position()), height());
    }

    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton) {
            scrub(event->position().x());
        }
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        if (event->buttons().testFlag(Qt::LeftButton)) {
            scrub(event->position().x());
        }
    }

private:
    void scrub(double position)
    {
        const double fraction = std::clamp((position - labelWidth)
            / std::max(1, width() - labelWidth - 8), 0.0, 1.0);
        m_player.setPosition(static_cast<qint64>(fraction * m_player.duration()));
    }

    static constexpr int labelWidth = 82;
    QMediaPlayer& m_player;
};

HydrocapPlayerPage::HydrocapPlayerPage(QWidget* parent, bool editorMode)
    : QDialog(parent, Qt::Window | Qt::WindowMinMaxButtonsHint | Qt::WindowCloseButtonHint),
      m_editorMode(editorMode)
{
    setWindowTitle(m_editorMode ? tr("录制剪辑") : tr("播放器"));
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
    if (m_editorMode) {
        auto* preview = new QLabel(m_video);
        preview->setAttribute(Qt::WA_TransparentForMouseEvents);
        preview->setAlignment(Qt::AlignCenter);
        preview->hide();
        connect(m_video->videoSink(), &QVideoSink::videoFrameChanged, preview, [this, preview](const QVideoFrame& frame) {
            const auto time = std::chrono::duration_cast<media::HydrocapMediaTime>(
                std::chrono::microseconds(frame.startTime() >= 0
                    ? frame.startTime() : m_player->position() * 1000));
            const auto match = std::upper_bound(m_clickFocus.begin(), m_clickFocus.end(), time,
                [](auto position, const auto& effect) { return position < effect.time; });
            if (!frame.isValid() || match == m_clickFocus.begin()
                || time - std::prev(match)->time >= std::chrono::milliseconds(800)) {
                preview->hide();
                return;
            }
            const QSize size = frame.size().scaled(m_video->size(), Qt::KeepAspectRatio);
            if (size.isEmpty()) {
                preview->hide();
                return;
            }
            QPixmap image(size);
            image.fill(Qt::transparent);
            {
                const auto& focus = *std::prev(match);
                const QPointF center(focus.x * image.width(), focus.y * image.height());
                const qreal radius = std::min(image.width(), image.height()) / 12.0;
                QPainter painter(&image);
                painter.setRenderHint(QPainter::Antialiasing);
                QPainterPath shade;
                shade.addRect(QRectF(image.rect()));
                shade.addEllipse(center, radius, radius);
                painter.fillPath(shade, QColor(0, 0, 0, 128));
                painter.setPen(QPen(Qt::white, 2));
                painter.drawEllipse(center, radius, radius);
            }
            preview->setGeometry(m_video->rect());
            preview->setPixmap(image);
            preview->raise();
            preview->show();
        });
    }

    m_pathLabel = new QLabel(this);
    m_pathLabel->setObjectName(QStringLiteral("playerPathLabel"));
    m_pathLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_pathLabel->setWordWrap(true);

    m_positionSlider = new QSlider(Qt::Horizontal, this);
    m_positionSlider->setObjectName(QStringLiteral("playerPositionSlider"));
    m_positionSlider->setRange(0, 0);

    m_timeLabel = new QLabel(QStringLiteral("00:00 / 00:00"), this);
    m_timeLabel->setObjectName(QStringLiteral("playerTimeLabel"));

    m_playButton = new HydrocapIconButton(this);
    m_playButton->setObjectName(QStringLiteral("playerPlayButton"));
    m_playButton->setIcon(icon(HydrocapIcon::Play));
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

    m_muteButton = new HydrocapIconButton(this);
    m_muteButton->setObjectName(QStringLiteral("playerMuteButton"));
    m_muteButton->setIcon(icon(HydrocapIcon::Volume));
    m_muteButton->setIconSize(QSize(18, 18));
    m_muteButton->setFixedSize(32, 32);
    m_muteButton->setToolTip(tr("静音 / 取消静音"));
    m_muteButton->setAccessibleName(tr("静音"));

    m_speedCombo = new HydrocapComboBox(this);
    m_speedCombo->setObjectName(QStringLiteral("playerSpeedCombo"));
    m_speedCombo->setMinimumWidth(88);
    for (const double speed : {0.5, 1.0, 1.5, 2.0}) {
        m_speedCombo->addItem(QString::number(speed, 'g', 2) + QStringLiteral("×"), speed);
    }
    m_speedCombo->setCurrentIndex(1);

    m_fullscreenButton = new HydrocapIconButton(this);
    m_fullscreenButton->setObjectName(QStringLiteral("playerFullscreenButton"));
    m_fullscreenButton->setIcon(icon(HydrocapIcon::Expand));
    m_fullscreenButton->setIconSize(QSize(18, 18));
    m_fullscreenButton->setFixedSize(32, 32);
    m_fullscreenButton->setToolTip(tr("全屏（F11，Esc 退出）"));
    m_fullscreenButton->setAccessibleName(tr("全屏"));

    m_editToggleButton = new HydrocapFlatButton(tr("剪辑"), this);
    m_editToggleButton->setObjectName(QStringLiteral("playerEditToggleButton"));
    m_editToggleButton->setCheckable(m_editorMode);
    m_editToggleButton->setToolTip(tr("打开独立剪辑窗口"));
    auto* subtitleButton = new HydrocapFlatButton(tr("字幕"), this);
    subtitleButton->setObjectName(QStringLiteral("playerSubtitleButton"));
    subtitleButton->setToolTip(tr("编辑字幕、语音识别、生成配音"));

    // ------------------------------------------------------------------
    // 剪辑面板：三页共用一条“当前文件”，导出按钮在任务期间变成“取消导出”。
    // ------------------------------------------------------------------
    m_editPanel = new QWidget(this);
    m_editPanel->setObjectName(QStringLiteral("playerEditPanel"));
    auto* panelLayout = new QVBoxLayout(m_editPanel);
    panelLayout->setContentsMargins(0, 0, 0, 0);
    panelLayout->setSpacing(4);

    m_editTabs = new QTabWidget(m_editPanel);
    m_editTabs->setObjectName(QStringLiteral("playerEditTabs"));
    panelLayout->addWidget(m_editTabs);

    // ---- 裁剪页 -------------------------------------------------------
    auto* trimTab = new QWidget(m_editTabs);
    trimTab->setObjectName(QStringLiteral("playerTrimTab"));
    auto* trimLayout = new QHBoxLayout(trimTab);
    trimLayout->setContentsMargins(4, 4, 4, 4);
    trimLayout->setSpacing(6);

    auto* beginLabel = new QLabel(tr("起点"), trimTab);
    beginLabel->setObjectName(QStringLiteral("playerTrimBeginLabel"));
    m_trimBeginSpin = new QSpinBox(trimTab);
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
    m_trimUseBeginButton = new HydrocapFlatButton(tr("使用当前位置"), trimTab);
    m_trimUseBeginButton->setObjectName(QStringLiteral("playerTrimUseBeginButton"));
    m_trimUseBeginButton->setToolTip(tr("将当前播放位置设为起点"));

    auto* endLabel = new QLabel(tr("终点"), trimTab);
    endLabel->setObjectName(QStringLiteral("playerTrimEndLabel"));
    m_trimEndSpin = new QSpinBox(trimTab);
    m_trimEndSpin->setObjectName(QStringLiteral("playerTrimEndSpin"));
    m_trimEndSpin->setRange(0, 0);
    m_trimEndSpin->setMinimumWidth(120);
    m_trimEndSpin->setSuffix(QStringLiteral(" ms"));
    m_trimEndSpin->setSingleStep(100);
    m_trimEndSpin->setFocusPolicy(Qt::ClickFocus);
    m_trimEndSpin->setValue(0);
    m_trimUseEndButton = new HydrocapFlatButton(tr("使用当前位置"), trimTab);
    m_trimUseEndButton->setObjectName(QStringLiteral("playerTrimUseEndButton"));
    m_trimUseEndButton->setToolTip(tr("将当前播放位置设为终点"));

    m_trimExportButton = new HydrocapFlatButton(tr("导出片段"), trimTab);
    m_trimExportButton->setObjectName(QStringLiteral("playerTrimExportButton"));
    m_trimExportButton->setToolTip(tr("将起止区间另存为新文件"));

    // 进度与结果就写在面板里：导出可能要几十秒，弹一个模态框会把用户从正在看的
    // 画面上拽开，而且关掉之后什么也没留下。
    m_trimStatusLabel = new QLabel(trimTab);
    m_trimStatusLabel->setObjectName(QStringLiteral("playerTrimStatusLabel"));
    m_trimStatusLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);

    trimLayout->addWidget(beginLabel);
    trimLayout->addWidget(m_trimBeginSpin);
    trimLayout->addWidget(m_trimUseBeginButton);
    trimLayout->addWidget(endLabel);
    trimLayout->addWidget(m_trimEndSpin);
    trimLayout->addWidget(m_trimUseEndButton);
    trimLayout->addWidget(m_trimExportButton);
    trimLayout->addWidget(m_trimStatusLabel, 1);
    m_editTabs->addTab(trimTab, tr("裁剪"));
    if (m_editorMode) {
        auto* focusTab = new QWidget(m_editTabs);
        auto* layout = new QHBoxLayout(focusTab);
        auto* sourceColumn = new QVBoxLayout();
        auto* effectColumn = new QVBoxLayout();
        auto* add = new HydrocapFlatButton(tr("添加选中点击聚焦"), focusTab);
        auto* remove = new HydrocapFlatButton(tr("移除选中聚焦"), focusTab);
        add->setObjectName(QStringLiteral("editorAddClickFocus"));
        remove->setObjectName(QStringLiteral("editorRemoveClickFocus"));
        m_clickEvents = new QListWidget(focusTab);
        m_clickEvents->setObjectName(QStringLiteral("editorClickEvents"));
        m_focusEvents = new QListWidget(focusTab);
        m_focusEvents->setObjectName(QStringLiteral("editorFocusEffects"));
        for (auto* list : {m_clickEvents, m_focusEvents}) {
            list->setMinimumHeight(55);
            list->setMaximumHeight(105);
            connect(list, &QListWidget::itemActivated, this, [this](QListWidgetItem* item) {
                m_player->setPosition(item->data(Qt::UserRole).toLongLong());
            });
        }
        sourceColumn->addWidget(new QLabel(tr("鼠标点击"), focusTab));
        sourceColumn->addWidget(m_clickEvents);
        sourceColumn->addWidget(add);
        effectColumn->addWidget(new QLabel(tr("点击聚焦（0.8 秒）"), focusTab));
        effectColumn->addWidget(m_focusEvents);
        effectColumn->addWidget(remove);
        auto* exportFocus = new HydrocapFlatButton(tr("设置范围并导出"), focusTab);
        effectColumn->addWidget(exportFocus);
        connect(exportFocus, &QPushButton::clicked, this, [this, trimTab] {
            m_editTabs->setCurrentWidget(trimTab);
        });
        layout->addLayout(sourceColumn);
        layout->addLayout(effectColumn);
        m_editTabs->addTab(focusTab, tr("点击聚焦"));
        connect(add, &QPushButton::clicked, this, [this] {
            const auto* item = m_clickEvents->currentItem();
            if (!item || !item->data(Qt::UserRole).isValid()) {
                return;
            }
            const qint64 ms = item->data(Qt::UserRole).toLongLong();
            const auto time = std::chrono::milliseconds(ms);
            const port::HydrocapClickFocus effect{time, item->data(Qt::UserRole + 1).toDouble(),
                                                item->data(Qt::UserRole + 2).toDouble()};
            const auto position = std::upper_bound(m_clickFocus.begin(), m_clickFocus.end(), time,
                [](auto t, const auto& entry) { return t < entry.time; });
            if (position != m_clickFocus.begin() && std::prev(position)->time == time) {
                return;
            }
            m_clickFocus.insert(position, effect);
            refreshFocusTrack();
            m_player->setPosition(ms);
        });
        connect(remove, &QPushButton::clicked, this, [this] {
            const int row = m_focusEvents->currentRow();
            if (row >= 0) {
                m_clickFocus.erase(m_clickFocus.begin() + row);
                refreshFocusTrack();
            }
        });
    }

    // ---- 拆分页 -------------------------------------------------------
    auto* splitTab = new QWidget(m_editTabs);
    splitTab->setObjectName(QStringLiteral("playerSplitTab"));
    auto* splitLayout = new QVBoxLayout(splitTab);
    splitLayout->setContentsMargins(4, 4, 4, 4);
    splitLayout->setSpacing(4);

    auto* splitRow = new QHBoxLayout();
    splitRow->setSpacing(6);
    auto* splitPointLabel = new QLabel(tr("切点"), splitTab);
    splitPointLabel->setObjectName(QStringLiteral("playerSplitPointLabel"));
    m_splitPointSpin = new QSpinBox(splitTab);
    m_splitPointSpin->setObjectName(QStringLiteral("playerSplitPointSpin"));
    // 与裁剪一样由时长决定上限；媒体没解析出来时先钉在 0，就靠手动键入。
    m_splitPointSpin->setRange(0, 0);
    m_splitPointSpin->setMinimumWidth(120);
    m_splitPointSpin->setSuffix(QStringLiteral(" ms"));
    m_splitPointSpin->setSingleStep(100);
    m_splitPointSpin->setFocusPolicy(Qt::ClickFocus);
    m_splitAddButton = new HydrocapFlatButton(tr("添加切点"), splitTab);
    m_splitAddButton->setObjectName(QStringLiteral("playerSplitAddButton"));
    m_splitAddButton->setToolTip(tr("把切点加进下面的列表；切点表示“从这里切开”"));
    m_splitUsePositionButton = new HydrocapFlatButton(tr("取当前位置"), splitTab);
    m_splitUsePositionButton->setObjectName(QStringLiteral("playerSplitUsePositionButton"));
    m_splitUsePositionButton->setToolTip(tr("把当前播放位置填进切点框"));
    m_splitRemoveButton = new HydrocapFlatButton(tr("删除选中"), splitTab);
    m_splitRemoveButton->setObjectName(QStringLiteral("playerSplitRemoveButton"));
    m_splitClearButton = new HydrocapFlatButton(tr("清空"), splitTab);
    m_splitClearButton->setObjectName(QStringLiteral("playerSplitClearButton"));

    splitRow->addWidget(splitPointLabel);
    splitRow->addWidget(m_splitPointSpin);
    splitRow->addWidget(m_splitAddButton);
    splitRow->addWidget(m_splitUsePositionButton);
    splitRow->addWidget(m_splitRemoveButton);
    splitRow->addWidget(m_splitClearButton);
    splitRow->addStretch(1);

    m_splitList = new QListWidget(splitTab);
    m_splitList->setObjectName(QStringLiteral("playerSplitList"));
    m_splitList->setMaximumHeight(72);
    m_splitList->setToolTip(tr("切点按时间升序排列；导出时相邻切点之间就是一段"));

    auto* splitBottom = new QHBoxLayout();
    splitBottom->setSpacing(6);
    m_splitPreviewLabel = new QLabel(splitTab);
    m_splitPreviewLabel->setObjectName(QStringLiteral("playerSplitPreviewLabel"));
    m_splitPreviewLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_splitExportButton = new HydrocapFlatButton(tr("导出分段"), splitTab);
    m_splitExportButton->setObjectName(QStringLiteral("playerSplitExportButton"));
    m_splitExportButton->setToolTip(tr("按切点把当前文件切成 N 段，写进同名 _parts 目录"));
    m_splitStatusLabel = new QLabel(splitTab);
    m_splitStatusLabel->setObjectName(QStringLiteral("playerSplitStatusLabel"));
    m_splitStatusLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);

    splitBottom->addWidget(m_splitPreviewLabel, 1);
    splitBottom->addWidget(m_splitExportButton);
    splitBottom->addWidget(m_splitStatusLabel, 1);

    splitLayout->addLayout(splitRow);
    splitLayout->addWidget(m_splitList);
    splitLayout->addLayout(splitBottom);
    m_editTabs->addTab(splitTab, tr("拆分"));

    // ---- 合并页 -------------------------------------------------------
    auto* joinTab = new QWidget(m_editTabs);
    joinTab->setObjectName(QStringLiteral("playerJoinTab"));
    auto* joinLayout = new QVBoxLayout(joinTab);
    joinLayout->setContentsMargins(4, 4, 4, 4);
    joinLayout->setSpacing(4);

    m_joinList = new QListWidget(joinTab);
    m_joinList->setObjectName(QStringLiteral("playerJoinList"));
    m_joinList->setMaximumHeight(84);
    m_joinList->setToolTip(tr("清单顺序就是拼接顺序；用“上移 / 下移”调整"));

    auto* joinButtons = new QHBoxLayout();
    joinButtons->setSpacing(6);
    m_joinAddCurrentButton = new HydrocapFlatButton(tr("添加当前文件"), joinTab);
    m_joinAddCurrentButton->setObjectName(QStringLiteral("playerJoinAddCurrentButton"));
    m_joinAddSelectedButton = new HydrocapFlatButton(tr("添加所选录制"), joinTab);
    m_joinAddSelectedButton->setObjectName(QStringLiteral("playerJoinAddSelectedButton"));
    m_joinAddSelectedButton->setToolTip(tr("左侧历史里按住 Ctrl 可以多选"));
    m_joinRemoveButton = new HydrocapFlatButton(tr("移除"), joinTab);
    m_joinRemoveButton->setObjectName(QStringLiteral("playerJoinRemoveButton"));
    m_joinUpButton = new HydrocapFlatButton(tr("上移"), joinTab);
    m_joinUpButton->setObjectName(QStringLiteral("playerJoinUpButton"));
    m_joinDownButton = new HydrocapFlatButton(tr("下移"), joinTab);
    m_joinDownButton->setObjectName(QStringLiteral("playerJoinDownButton"));
    joinButtons->addWidget(m_joinAddCurrentButton);
    joinButtons->addWidget(m_joinAddSelectedButton);
    joinButtons->addWidget(m_joinRemoveButton);
    joinButtons->addWidget(m_joinUpButton);
    joinButtons->addWidget(m_joinDownButton);
    joinButtons->addStretch(1);

    auto* joinBottom = new QHBoxLayout();
    joinBottom->setSpacing(6);
    auto* joinOutputLabel = new QLabel(tr("输出"), joinTab);
    joinOutputLabel->setObjectName(QStringLiteral("playerJoinOutputLabel"));
    m_joinOutputEdit = new QLineEdit(joinTab);
    m_joinOutputEdit->setObjectName(QStringLiteral("playerJoinOutputEdit"));
    m_joinOutputEdit->setPlaceholderText(tr("合并后另存为…"));
    m_joinOutputEdit->setFocusPolicy(Qt::ClickFocus);
    m_joinExportButton = new HydrocapFlatButton(tr("合并"), joinTab);
    m_joinExportButton->setObjectName(QStringLiteral("playerJoinExportButton"));
    m_joinExportButton->setToolTip(tr("按列表顺序合并视频。各段的分辨率、帧率和编码设置须一致。"));
    m_joinStatusLabel = new QLabel(joinTab);
    m_joinStatusLabel->setObjectName(QStringLiteral("playerJoinStatusLabel"));
    m_joinStatusLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);

    joinBottom->addWidget(joinOutputLabel);
    joinBottom->addWidget(m_joinOutputEdit, 2);
    joinBottom->addWidget(m_joinExportButton);
    joinBottom->addWidget(m_joinStatusLabel, 1);

    joinLayout->addWidget(m_joinList);
    joinLayout->addLayout(joinButtons);
    joinLayout->addLayout(joinBottom);
    m_editTabs->addTab(joinTab, tr("合并"));

    m_editPanel->hide();

    // 时间框允许鼠标点进去编辑，但空格仍然要留给播放/暂停。编辑框是 QSpinBox 的内部
    // QLineEdit，按键先到它，所以两处都要过滤。
    for (QSpinBox* spin : {m_trimBeginSpin, m_trimEndSpin, m_splitPointSpin}) {
        spin->installEventFilter(this);
        if (QLineEdit* editor = spin->findChild<QLineEdit*>()) {
            editor->installEventFilter(this);
        }
    }

    // 轮询而不是让转码器回调刷界面：`run()` 在 worker 线程上同步跑完，回调里碰任何
    // QWidget 都是跨线程调用；观察者只写原子量，刷新留在主线程做。
    m_editPollTimer = new QTimer(this);
    m_editPollTimer->setInterval(100);

    // 空格要在任何位置都落到"播放/暂停"上，所以按钮与倍速框都不取焦点：按钮会让
    // 空格去点最后用鼠标按过的那个（静音、全屏都中招）；倍速框更直接——QComboBox 把
    // 空格当成"展开列表"的快捷键（Windows 的 ButtonPressKeys 含 Space），命中就
    // showPopup() 并 return。进度条与音量条保留焦点，它们的方向键有意义，而空格对
    // 滑块是 ignore()，会冒泡到本页。
    for (QPushButton* button :
         {m_playButton, m_muteButton, m_fullscreenButton, m_editToggleButton, m_trimUseBeginButton,
          m_trimUseEndButton, m_trimExportButton, m_splitAddButton, m_splitUsePositionButton,
          m_splitRemoveButton, m_splitClearButton, m_splitExportButton, m_joinAddCurrentButton,
          m_joinAddSelectedButton, m_joinRemoveButton, m_joinUpButton, m_joinDownButton,
          m_joinExportButton}) {
        button->setFocusPolicy(Qt::NoFocus);
    }
    m_speedCombo->setFocusPolicy(Qt::NoFocus);
    // 三个刀口框保留 ClickFocus：它们必须能用鼠标点进去键入毫秒数。空格会被
    // HydrocapPlayerPage::eventFilter 截住并转给播放/暂停，所以不会退化成"提交文本"。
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
    m_editToggleButton->setVisible(!m_editorMode);
    subtitleButton->setVisible(m_editorMode);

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
    // 合并页可以直接取历史里的选中项，所以允许多选；双击播放不受影响。
    m_playlist->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_playlist->setMinimumWidth(200);
    m_playlist->setMaximumWidth(280);
    m_playlist->setToolTip(m_editorMode ? tr("双击条目预览，合并时按住 Ctrl 可多选")
                                  : tr("双击条目播放，选中后可打开剪辑窗口"));
    m_refreshPlaylistButton = new HydrocapIconButton(m_playlistPanel);
    m_refreshPlaylistButton->setObjectName(QStringLiteral("playerPlaylistRefreshButton"));
    m_refreshPlaylistButton->setIcon(icon(HydrocapIcon::Refresh));
    m_refreshPlaylistButton->setIconSize(QSize(16, 16));
    m_refreshPlaylistButton->setFixedSize(28, 28);
    m_refreshPlaylistButton->setToolTip(tr("刷新录制历史"));
    m_refreshPlaylistButton->setAccessibleName(tr("刷新录制历史"));
    playlistLayout->addWidget(playlistTitle);
    playlistLayout->addWidget(m_playlist, 1);
    playlistLayout->addWidget(m_refreshPlaylistButton);

    auto* root = new QVBoxLayout(this);
    auto* playerHost = new QWidget(this);
    auto* playerColumn = new QVBoxLayout(playerHost);
    playerColumn->setContentsMargins(0, 0, 0, 0);
    playerColumn->addWidget(m_videoArea, 1);
    playerColumn->addWidget(m_pathLabel);
    playerColumn->addWidget(m_controlsBar);

    auto* content = new QHBoxLayout();
    content->setSpacing(10);
    m_contentLayout = content;
    content->addWidget(m_playlistPanel);
    content->addWidget(playerHost, 1);
    if (m_editorMode) {
        resize(1380, 840);
        auto* workspace = new QSplitter(Qt::Vertical, this);
        workspace->setChildrenCollapsible(false);
        auto* upper = new QWidget(workspace);
        upper->setLayout(content);
        m_editPanel->setMinimumWidth(320);
        m_editPanel->setMaximumWidth(420);
        content->addWidget(m_editPanel);
        m_timeline = new HydrocapEditTimeline(*m_player, workspace);
        m_timeline->focus = &m_clickFocus;
        m_timeline->trimBegin = m_trimBeginSpin;
        m_timeline->trimEnd = m_trimEndSpin;
        for (auto* mark : {m_trimBeginSpin, m_trimEndSpin}) {
            connect(mark, &QSpinBox::valueChanged, m_timeline, [this] { m_timeline->update(); });
        }
        workspace->addWidget(upper);
        workspace->addWidget(m_timeline);
        workspace->setStretchFactor(0, 3);
        workspace->setStretchFactor(1, 1);
        workspace->setSizes({610, 175});
        root->addWidget(workspace, 1);
        m_editToggleButton->setChecked(true);
        m_editPanel->show();
    } else {
        root->addLayout(content, 1);
    }
    connect(m_playButton, &QPushButton::clicked, this, &HydrocapPlayerPage::togglePlay);
    connect(m_player, &QMediaPlayer::durationChanged, this, &HydrocapPlayerPage::onDurationChanged);
    connect(m_player, &QMediaPlayer::positionChanged, this, &HydrocapPlayerPage::onPositionChanged);
    connect(m_player, &QMediaPlayer::playbackStateChanged, this,
            &HydrocapPlayerPage::onPlaybackStateChanged);
    connect(m_speedCombo, &QComboBox::currentIndexChanged, this, [this](int index) {
        m_player->setPlaybackRate(m_speedCombo->itemData(index).toDouble());
    });
    connect(m_volumeSlider, &QSlider::valueChanged, this, &HydrocapPlayerPage::onVolumeChanged);
    connect(m_muteButton, &QPushButton::clicked, this, &HydrocapPlayerPage::toggleMute);
    connect(m_fullscreenButton, &QPushButton::clicked, this, &HydrocapPlayerPage::toggleFullscreen);
    connect(m_playlist, &QListWidget::itemActivated, this, [this](QListWidgetItem* item) {
        if (item != nullptr) {
            openFile(item->data(Qt::UserRole).toString());
        }
    });
    connect(m_refreshPlaylistButton, &QPushButton::clicked, this,
            &HydrocapPlayerPage::reloadPlaylist);

    connect(m_editToggleButton, &QPushButton::clicked, this, &HydrocapPlayerPage::showEditPanel);
    connect(subtitleButton, &QPushButton::clicked, this, [this] {
        if (m_currentFile.isEmpty()) {
            QMessageBox::information(this, tr("未打开视频"), tr("请先打开录制文件。"));
            return;
        }
        HydrocapSubtitleDialog dialog(m_currentFile, this);
        dialog.exec();
    });
    connect(m_trimUseBeginButton, &QPushButton::clicked, this,
            &HydrocapPlayerPage::useCurrentPositionAsBegin);
    connect(m_trimUseEndButton, &QPushButton::clicked, this,
            &HydrocapPlayerPage::useCurrentPositionAsEnd);
    connect(m_trimExportButton, &QPushButton::clicked, this, [this] {
        if (m_editJob == EditJob::Trim) {
            cancelEditJob();
        } else {
            startTrimExport();
        }
    });
    connect(m_splitAddButton, &QPushButton::clicked, this, &HydrocapPlayerPage::addSplitPoint);
    connect(m_splitUsePositionButton, &QPushButton::clicked, this,
            &HydrocapPlayerPage::useCurrentPositionAsSplitPoint);
    connect(m_splitRemoveButton, &QPushButton::clicked, this,
            &HydrocapPlayerPage::removeSelectedSplitPoint);
    connect(m_splitClearButton, &QPushButton::clicked, this, &HydrocapPlayerPage::clearSplitPoints);
    connect(m_splitExportButton, &QPushButton::clicked, this, [this] {
        if (m_editJob == EditJob::Split) {
            cancelEditJob();
        } else {
            startSplitExport();
        }
    });
    connect(m_joinAddCurrentButton, &QPushButton::clicked, this,
            &HydrocapPlayerPage::addCurrentFileToJoin);
    connect(m_joinAddSelectedButton, &QPushButton::clicked, this,
            &HydrocapPlayerPage::addSelectedRecordingsToJoin);
    connect(m_joinRemoveButton, &QPushButton::clicked, this,
            &HydrocapPlayerPage::removeSelectedJoinItem);
    connect(m_joinUpButton, &QPushButton::clicked, this, [this] { moveJoinItem(-1); });
    connect(m_joinDownButton, &QPushButton::clicked, this, [this] { moveJoinItem(1); });
    connect(m_joinOutputEdit, &QLineEdit::textEdited, this, [this] {
        // 用户手动改过输出名之后，换清单不要再把它覆盖回默认值。
        m_joinOutputAuto = false;
    });
    connect(m_joinExportButton, &QPushButton::clicked, this, [this] {
        if (m_editJob == EditJob::Join) {
            cancelEditJob();
        } else {
            startJoinExport();
        }
    });
    connect(m_editPollTimer, &QTimer::timeout, this, &HydrocapPlayerPage::onEditPoll);
    connect(m_splitList, &QListWidget::itemSelectionChanged, this,
            &HydrocapPlayerPage::updateSplitPreview);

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

    // 媒体出错后保留文件信息，同时显示错误详情。
    connect(m_player, &QMediaPlayer::errorOccurred, this,
            [this](QMediaPlayer::Error error, const QString& errorString) {
                if (error == QMediaPlayer::NoError) {
                    return;
                }
                showErrorNotice(this, tr("无法播放预览"), errorString);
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

HydrocapPlayerPage::~HydrocapPlayerPage()
{
    // 这里不能只靠 closeEvent()/done()：被父窗口带着销毁时那两个都不会走，
    // 而一个 joinable 的 std::thread 在析构时直接 std::terminate。子控件此刻还在
    //（要到 ~QWidget 才随父销毁），所以和关窗共用同一条清理路径，不另开一份。
    abortEditJob();
    // 剪辑窗口没有父窗口（避免被系统当作 owned 窗口折叠到左下角），需要手动释放。
    delete m_editorWindow;
    m_editorWindow = nullptr;
}

void HydrocapPlayerPage::setPostProcessFactory(port::IHydrocapPostProcessFactory* factory)
{
    m_postProcessFactory = factory;
    if (!m_editorMode) {
        m_editToggleButton->setEnabled(true);
        return;
    }
    // 入口的可用性完全取决于后端在不在，所以在这里一次定死，而不是每次点击再判断：
    // 按钮灰着 + tooltip 说明原因，比让用户点开、设好刀口再被一句"不支持"打回来好。
    if (factory == nullptr) {
        m_editToggleButton->setEnabled(false);
        m_editToggleButton->setToolTip(tr("当前版本不支持视频剪辑"));
        // 后端被撤掉时把已经展开的面板一并收起来，免得留一个点不动的空面板。
        if (m_editToggleButton->isChecked()) {
            m_editToggleButton->setChecked(false);
            m_editPanel->hide();
        }
    } else {
        if (m_editorMode) {
            m_editToggleButton->setChecked(true);
            m_editPanel->setVisible(!isFullScreen());
        }
        m_editToggleButton->setEnabled(m_editJob == EditJob::None);
        m_editToggleButton->setToolTip(tr("打开独立剪辑窗口"));
    }
    setEditControlsEnabled(m_editJob == EditJob::None);
}

void HydrocapPlayerPage::showEditPanel()
{
    if (m_editorMode) {
        return;
    }
    const QList<QListWidgetItem*> selected = m_playlist->selectedItems();
    // 列表刚填好时 view 会把第一项设成 current；那不是用户的选择。
    // 只有用户真正选中的条目才带进剪辑页，否则进去就是空项目。
    const auto* item = selected.isEmpty() ? nullptr : selected.first();
    const QString file = item ? item->data(Qt::UserRole).toString() : QString();
    if (!m_editorWindow) {
        // 不挂在播放器窗口下面：有 owner 的窗口最小化时会折叠到左下角，无法正常进任务栏。
        m_editorWindow = new HydrocapEditorWindow(nullptr);
    }
    releasePlayback();
    m_editorWindow->openRecording(file, m_recordingsDirectory);
}

void HydrocapPlayerPage::loadInputEvents()
{
    m_timeline->clicks.clear();
    m_timeline->keys.clear();
    m_clickEvents->clear();
    m_clickFocus.clear();
    refreshFocusTrack();

    QFile file(m_currentFile + QStringLiteral(".input.json"));
    if (file.open(QIODevice::ReadOnly)) {
        const auto document = QJsonDocument::fromJson(file.readAll()).object();
        const auto events = document.value(QStringLiteral("events")).toArray();
        if (document.value(QStringLiteral("version")).toInt() == 1) {
            for (const auto& value : events) {
                const auto event = value.toObject();
                const qint64 ms = event.value(QStringLiteral("ms")).toInteger(-1);
                if (ms < 0) {
                    continue;
                }
                const auto kind = event.value(QStringLiteral("kind")).toString();
                if (kind == QStringLiteral("key")) {
                    m_timeline->keys.append(ms);
                } else if (kind == QStringLiteral("click")) {
                    const double x = event.value(QStringLiteral("x")).toDouble(-1);
                    const double y = event.value(QStringLiteral("y")).toDouble(-1);
                    if (x < 0 || x > 1 || y < 0 || y > 1) {
                        continue;
                    }
                    m_timeline->clicks.append(ms);
                    auto* item = new QListWidgetItem(
                        tr("%1.%2").arg(formatClock(ms)).arg(ms % 1000, 3, 10, QLatin1Char('0')),
                        m_clickEvents);
                    item->setData(Qt::UserRole, ms);
                    item->setData(Qt::UserRole + 1, x);
                    item->setData(Qt::UserRole + 2, y);
                }
            }
        }
    }
    if (m_clickEvents->count() == 0) {
        auto* empty = new QListWidgetItem(tr("无鼠标点击记录"), m_clickEvents);
        empty->setFlags(Qt::NoItemFlags);
    }
}

void HydrocapPlayerPage::refreshFocusTrack()
{
    m_focusEvents->clear();
    for (const auto& effect : m_clickFocus) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(effect.time).count();
        auto* item = new QListWidgetItem(
            tr("%1.%2").arg(formatClock(ms)).arg(ms % 1000, 3, 10, QLatin1Char('0')),
            m_focusEvents);
        item->setData(Qt::UserRole, QVariant::fromValue<qint64>(ms));
    }
    m_timeline->update();
}

void HydrocapPlayerPage::applyTrimRange(qint64 duration)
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
    if (m_splitPointSpin != nullptr) {
        m_splitPointSpin->setMaximum(milliseconds);
        if (m_splitPointSpin->value() > milliseconds) {
            m_splitPointSpin->setValue(milliseconds);
        }
    }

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

    // 时长解析出来之后，超界的切点已经没有意义了；留在列表里只会在导出时被一句
    // "切点必须落在文件里"打回来。这里直接剔掉，并刷新"将拆成几段"。
    if (m_splitList != nullptr) {
        for (int row = m_splitList->count() - 1; row >= 0; --row) {
            QListWidgetItem* item = m_splitList->item(row);
            if (item != nullptr && item->data(Qt::UserRole).toLongLong() >= milliseconds) {
                delete m_splitList->takeItem(row);
            }
        }
    }
    updateSplitPreview();
}

void HydrocapPlayerPage::useCurrentPositionAsBegin()
{
    // 只写刀口，不动播放位置：用户是想"记住这一刻"，不是想跳过去。
    m_trimBeginSpin->setValue(static_cast<int>(m_player->position()));
}

void HydrocapPlayerPage::useCurrentPositionAsEnd()
{
    m_trimEndSpin->setValue(static_cast<int>(m_player->position()));
}

// ---------------------------------------------------------------------------
// 拆分
// ---------------------------------------------------------------------------

void HydrocapPlayerPage::useCurrentPositionAsSplitPoint()
{
    m_splitPointSpin->setValue(static_cast<int>(m_player->position()));
}

void HydrocapPlayerPage::addSplitPoint()
{
    if (m_currentFile.isEmpty()) {
        m_splitStatusLabel->setText(tr("请先选择文件"));
        return;
    }
    const qint64 point = m_splitPointSpin->value();
    if (point <= 0) {
        m_splitStatusLabel->setText(tr("切点必须大于 0"));
        return;
    }
    const qint64 duration = m_player->duration();
    if (duration > 0 && point >= duration) {
        m_splitStatusLabel->setText(tr("切点必须落在文件时长内"));
        return;
    }
    for (int row = 0; row < m_splitList->count(); ++row) {
        if (m_splitList->item(row)->data(Qt::UserRole).toLongLong() == point) {
            m_splitStatusLabel->setText(tr("该切点已存在"));
            return;
        }
    }

    // 插到第一个比它大的切点前面：列表始终升序，用户先加 4 s 再加 2 s 也不会乱序，
    // 导出的分段顺序与看到的一致。
    int insertRow = m_splitList->count();
    for (int row = 0; row < m_splitList->count(); ++row) {
        if (m_splitList->item(row)->data(Qt::UserRole).toLongLong() > point) {
            insertRow = row;
            break;
        }
    }
    // 先建好、再插到正确位置：带父控件构造会先追加到末尾，insertItem() 对"已经在
    // 列表里"的条目不会移动，先加 4 s 再加 2 s 就会得到 [4 s, 2 s] 的顺序。
    auto* item = new QListWidgetItem(tr("%1  ·  %2 ms").arg(formatClock(point)).arg(point));
    item->setData(Qt::UserRole, point);
    m_splitList->insertItem(insertRow, item);
    m_splitList->setCurrentItem(item);
    m_splitStatusLabel->clear();
    updateSplitPreview();
}

void HydrocapPlayerPage::removeSelectedSplitPoint()
{
    if (QListWidgetItem* item = m_splitList->currentItem(); item != nullptr) {
        delete m_splitList->takeItem(m_splitList->row(item));
        updateSplitPreview();
    }
}

void HydrocapPlayerPage::clearSplitPoints()
{
    m_splitList->clear();
    updateSplitPreview();
}

QList<qint64> HydrocapPlayerPage::splitPoints() const
{
    QList<qint64> points;
    if (m_splitList == nullptr) {
        return points;
    }
    points.reserve(m_splitList->count());
    for (int row = 0; row < m_splitList->count(); ++row) {
        points.append(m_splitList->item(row)->data(Qt::UserRole).toLongLong());
    }
    return points;
}

void HydrocapPlayerPage::updateSplitPreview()
{
    if (m_splitPreviewLabel == nullptr) {
        return;
    }
    const int parts = (m_splitList != nullptr ? m_splitList->count() : 0) + 1;
    if (m_currentFile.isEmpty()) {
        m_splitPreviewLabel->setText(tr("将拆成 %1 段").arg(parts));
        return;
    }
    m_splitPreviewLabel->setText(
        tr("将拆成 %1 段，输出到 %2")
            .arg(parts)
            .arg(QDir::toNativeSeparators(splitDirectoryFor(m_currentFile))));
}

void HydrocapPlayerPage::startSplitExport()
{
    if (m_editJob != EditJob::None) {
        return;
    }
    if (m_postProcessFactory == nullptr) {
        m_splitStatusLabel->setText(tr("当前版本不支持视频剪辑"));
        return;
    }
    if (m_currentFile.isEmpty()) {
        m_splitStatusLabel->setText(tr("请先选择文件"));
        return;
    }

    const QList<qint64> points = splitPoints();
    if (points.isEmpty()) {
        m_splitStatusLabel->setText(tr("请至少添加一个切点"));
        return;
    }

    const QFileInfo source(m_currentFile);
    const QString suffix = source.suffix().toLower();
    if (suffix != QStringLiteral("mp4") && suffix != QStringLiteral("mkv")) {
        m_splitStatusLabel->setText(tr("拆分只支持 mp4 / mkv 文件"));
        return;
    }
    const qint64 duration = m_player->duration();
    if (duration > 0) {
        for (const qint64 point : points) {
            if (point >= duration) {
                m_splitStatusLabel->setText(tr("切点必须落在文件时长内"));
                return;
            }
        }
    }

    const QString directory = splitDirectoryFor(m_currentFile);
    if (!QDir().mkpath(directory)) {
        m_splitStatusLabel->setText(tr("无法创建输出目录：%1")
                                        .arg(QDir::toNativeSeparators(directory)));
        return;
    }

    // 刀口两端各补一个边界：0 起点 + 末尾的 0（表示到结尾）。这样"切 N 段"就是
    // N+1 个点两两成段，循环里不必为第一段和最后一段写特例。
    QList<qint64> boundaries;
    boundaries.append(0);
    for (const qint64 point : points) {
        boundaries.append(point);
    }
    boundaries.append(0);

    const QString stem = source.completeBaseName();
    std::vector<port::HydrocapTranscodeRequest> requests;
    requests.reserve(static_cast<std::size_t>(points.size() + 1));
    for (int index = 0; index + 1 < static_cast<int>(boundaries.size()); ++index) {
        const QString outputPath = directory + QLatin1Char('/') + stem
            + QStringLiteral("_part%1.").arg(index + 1) + suffix;
        if (QFileInfo::exists(outputPath)) {
            m_splitStatusLabel->setText(
                tr("目标文件已存在：%1").arg(QFileInfo(outputPath).fileName()));
            return;
        }
        port::HydrocapTranscodeRequest request;
        request.input = std::filesystem::path(m_currentFile.toStdWString());
        request.output = std::filesystem::path(outputPath.toStdWString());
        request.trimBegin = std::chrono::milliseconds(boundaries[index]);
        request.trimEnd = std::chrono::milliseconds(boundaries[index + 1]);
        request.container = (suffix == QStringLiteral("mkv")) ? std::string("mkv")
                                                             : std::string("mp4");
        // 拆分只是换刀口，画面本身不该被重压一遍；入点不在关键帧上时由转码器自己降级。
        request.clickFocus = m_clickFocus;
        request.copyStreams = request.clickFocus.empty();
        requests.push_back(std::move(request));
    }

    HydrocapResult<std::unique_ptr<port::IHydrocapTranscoder>> created =
        m_postProcessFactory->createTranscoder();
    if (!created.ok()) {
        m_splitStatusLabel->setText(tr("拆分失败：%1").arg(editStatusText(created.status())));
        return;
    }
    // std::function 要求可拷贝，而转码器是 unique_ptr：转成 shared_ptr 之后再进捕获。
    auto transcoder = std::shared_ptr<port::IHydrocapTranscoder>(std::move(created).value());

    m_splitStatusLabel->setText(tr("拆分中 0%"));
    const int total = static_cast<int>(requests.size());
    startEditJob(EditJob::Split,
                 [this, transcoder, requests = std::move(requests), total](
                     port::IHydrocapProgressObserver& observer) {
                     HydrocapSplitProgress progress(observer, total);
                     for (const port::HydrocapTranscodeRequest& request : requests) {
                         if (observer.cancelled()) {
                             m_editResult = HydrocapStatus{HydrocapErrorCode::Cancelled, "cancelled"};
                             return;
                         }
                         const HydrocapStatus status = transcoder->run(request, progress);
                         if (!status.ok()) {
                             m_editResult = status;
                             return;
                         }
                         m_editOutputs.append(
                             QString::fromStdWString(request.output.wstring()));
                         progress.segmentDone();
                     }
                     m_editResult = HydrocapStatus();
                 });
}

// ---------------------------------------------------------------------------
// 合并
// ---------------------------------------------------------------------------

void HydrocapPlayerPage::addCurrentFileToJoin()
{
    if (m_currentFile.isEmpty()) {
        m_joinStatusLabel->setText(tr("请先选择文件"));
        return;
    }
    addToJoinList(m_currentFile);
}

void HydrocapPlayerPage::addSelectedRecordingsToJoin()
{
    const QList<QListWidgetItem*> selected = m_playlist->selectedItems();
    if (selected.isEmpty()) {
        m_joinStatusLabel->setText(tr("请先在左侧历史里选中文件（可按住 Ctrl 多选）"));
        return;
    }
    for (QListWidgetItem* item : selected) {
        addToJoinList(item->data(Qt::UserRole).toString());
    }
}

void HydrocapPlayerPage::addToJoinList(const QString& filePath)
{
    const QFileInfo info(filePath);
    if (!info.exists() || !info.isFile()) {
        m_joinStatusLabel->setText(tr("文件不存在：%1")
                                       .arg(QDir::toNativeSeparators(filePath)));
        return;
    }
    for (int row = 0; row < m_joinList->count(); ++row) {
        if (m_joinList->item(row)->data(Qt::UserRole).toString() == info.absoluteFilePath()) {
            m_joinStatusLabel->setText(tr("该文件已在合并列表里"));
            return;
        }
    }
    auto* item = new QListWidgetItem(icon(HydrocapIcon::Video), info.fileName(), m_joinList);
    item->setData(Qt::UserRole, info.absoluteFilePath());
    item->setToolTip(QDir::toNativeSeparators(info.absoluteFilePath()));
    m_joinList->setCurrentItem(item);
    m_joinStatusLabel->clear();
    updateJoinOutputDefault();
}

void HydrocapPlayerPage::removeSelectedJoinItem()
{
    if (QListWidgetItem* item = m_joinList->currentItem(); item != nullptr) {
        delete m_joinList->takeItem(m_joinList->row(item));
        updateJoinOutputDefault();
    }
}

void HydrocapPlayerPage::moveJoinItem(int delta)
{
    const int row = m_joinList->currentRow();
    const int target = row + delta;
    if (row < 0 || target < 0 || target >= m_joinList->count()) {
        return;
    }
    QListWidgetItem* item = m_joinList->takeItem(row);
    m_joinList->insertItem(target, item);
    m_joinList->setCurrentItem(item);
}

void HydrocapPlayerPage::updateJoinOutputDefault()
{
    if (m_joinOutputEdit == nullptr) {
        return;
    }
    if (m_joinList->count() == 0) {
        if (m_joinOutputAuto) {
            m_joinOutputEdit->clear();
        }
        return;
    }
    if (!m_joinOutputAuto && !m_joinOutputEdit->text().trimmed().isEmpty()) {
        return;
    }
    const QFileInfo first(m_joinList->item(0)->data(Qt::UserRole).toString());
    m_joinOutputAuto = true;
    m_joinOutputEdit->setText(first.absolutePath() + QLatin1Char('/') + first.completeBaseName()
                              + QStringLiteral("_joined.") + first.suffix().toLower());
}

QStringList HydrocapPlayerPage::joinSegments() const
{
    QStringList segments;
    for (int row = 0; row < m_joinList->count(); ++row) {
        segments.append(m_joinList->item(row)->data(Qt::UserRole).toString());
    }
    return segments;
}

void HydrocapPlayerPage::startJoinExport()
{
    if (m_editJob != EditJob::None) {
        return;
    }
    if (m_postProcessFactory == nullptr) {
        m_joinStatusLabel->setText(tr("当前版本不支持视频剪辑"));
        return;
    }

    const QStringList segments = joinSegments();
    if (segments.size() < 2) {
        m_joinStatusLabel->setText(tr("合并至少需要两段"));
        return;
    }
    for (const QString& segment : segments) {
        if (!QFileInfo::exists(segment)) {
            m_joinStatusLabel->setText(tr("文件不存在：%1")
                                           .arg(QDir::toNativeSeparators(segment)));
            return;
        }
    }

    QString output = m_joinOutputEdit->text().trimmed();
    if (output.isEmpty()) {
        m_joinStatusLabel->setText(tr("请填写合并后的输出文件"));
        return;
    }
    if (QFileInfo(output).isRelative()) {
        // 相对路径按第一段所在的目录解析：用户最可能就是在录制目录里工作。
        output = QFileInfo(segments.front()).absolutePath() + QLatin1Char('/') + output;
    }
    const QString suffix = QFileInfo(output).suffix().toLower();
    if (suffix != QStringLiteral("mp4") && suffix != QStringLiteral("mov")
        && suffix != QStringLiteral("mkv")) {
        m_joinStatusLabel->setText(tr("输出文件必须是 .mp4 / .mov / .mkv"));
        return;
    }
    // 拼接器本身也不会覆盖，这里提前拦下并说清是哪个文件，免得在工作线程里才失败。
    if (QFileInfo::exists(output)) {
        m_joinStatusLabel->setText(tr("目标文件已存在，请换一个名字"));
        return;
    }

    HydrocapResult<std::unique_ptr<port::IHydrocapSegmentJoiner>> created =
        m_postProcessFactory->createJoiner();
    if (!created.ok()) {
        m_joinStatusLabel->setText(tr("合并失败：%1").arg(editStatusText(created.status())));
        return;
    }
    auto joiner = std::shared_ptr<port::IHydrocapSegmentJoiner>(std::move(created).value());

    std::vector<std::filesystem::path> paths;
    paths.reserve(static_cast<std::size_t>(segments.size()));
    for (const QString& segment : segments) {
        paths.emplace_back(segment.toStdWString());
    }
    const std::filesystem::path outputPath(output.toStdWString());

    m_joinStatusLabel->setText(tr("合并中…"));
    startEditJob(EditJob::Join,
                 [this, joiner, paths = std::move(paths), outputPath](
                     port::IHydrocapProgressObserver& observer) {
                     if (observer.cancelled()) {
                         m_editResult = HydrocapStatus{HydrocapErrorCode::Cancelled, "cancelled"};
                         return;
                     }
                     const auto joined = joiner->join(paths, outputPath, observer);
                     // 取消位优先于结果：用户点了取消之后，拼接器可能在下一个检查点之前先撞上
                     // 别的错误（或赶在取消生效前就写完了）。这时按它返回的错误去写"合并失败：…"
                     // 是错的——用户就是要它停。无论它返回成功还是错误，产物都删掉，
                     // 保持"取消不留半成品"的约定（拼接器自己也会删，这里兜底一次）。
                     if (observer.cancelled()) {
                         std::error_code ignored;
                         std::filesystem::remove(outputPath, ignored);
                         m_editResult = HydrocapStatus{HydrocapErrorCode::Cancelled, "cancelled"};
                         return;
                     }
                     if (!joined.ok()) {
                         m_editResult = joined.status();
                         return;
                     }
                     m_editOutputs.append(QString::fromStdWString(outputPath.wstring()));
                     m_editResult = HydrocapStatus();
                 });
}

// ---------------------------------------------------------------------------
// 三个入口共用的工作线程
// ---------------------------------------------------------------------------

HydrocapPlayerPage::HydrocapTrimObserver::HydrocapTrimObserver(std::atomic<double>& progress,
                                                         std::atomic<bool>& cancel)
    : m_progress(progress)
    , m_cancel(cancel)
{
}

void HydrocapPlayerPage::HydrocapTrimObserver::onProgress(double fraction)
{
    // 转码器给的是 0–1 的比例，还可能因为估算失败给出 NaN/∞；这里换算成百分数并夹住，
    // 越界或非有限值都会变成 0 或 100，界面那边不需要再防一次。
    const double percent = std::isfinite(fraction) ? fraction * 100.0 : 0.0;
    m_progress.store(std::clamp(percent, 0.0, 100.0));
}

bool HydrocapPlayerPage::HydrocapTrimObserver::cancelled() const
{
    return m_cancel.load();
}

void HydrocapPlayerPage::startEditJob(EditJob job,
                                    std::function<void(port::IHydrocapProgressObserver&)> task)
{
    if (m_editJob != EditJob::None || !task) {
        return;
    }
    m_editJob = job;
    m_editTask = std::move(task);
    m_editCancel.store(false);
    m_editFinished.store(false);
    m_editProgress.store(0.0);
    m_editResult = HydrocapStatus();
    m_editOutputs.clear();
    // 先禁控件再起线程：线程可能在第一次轮询之前就跑完，界面状态必须已经是"忙"。
    setEditControlsEnabled(false);

    // 转码器是同步的，放主线程里会把窗口冻住几十秒，所以整段丢给工作线程；线程自己
    // 只写原子量和 m_editResult/m_editOutputs，界面更新一律由 onEditPoll() 在主线程做。
    // 线程体必须自带 catch：任务里任何一个不走 error_code 的抛出都会变成 std::terminate，
    // 整个程序直接退出，连"关窗先把线程收干净"这条路都来不及走。
    try {
        m_editThread = std::thread([this] {
            try {
                HydrocapTrimObserver observer(m_editProgress, m_editCancel);
                m_editTask(observer);
            } catch (const std::exception& error) {
                m_editResult = HydrocapStatus{HydrocapErrorCode::Internal, error.what()};
            } catch (...) {
                m_editResult = HydrocapStatus{HydrocapErrorCode::Internal, "worker exception"};
            }
            m_editFinished.store(true);
        });
    } catch (const std::system_error& error) {
        // 线程起不来（句柄耗尽）：控件已经禁了、job 已经占了，必须原样退回空闲态，
        // 否则按钮显示"取消导出"却没人消费取消位，只能关页面才能恢复。
        const QString reason = tr("无法启动导出任务：%1").arg(QString::fromUtf8(error.what()));
        m_editJob = EditJob::None;
        m_editTask = nullptr;
        setEditControlsEnabled(true);
        // 不能借 setEditStatusText()：它按 m_editJob 选标签，这里已经清成 None，
        // 得把消息写到刚才那一页的标签上（job 参数还在手边）。
        switch (job) {
        case EditJob::Trim:
            m_trimStatusLabel->setText(reason);
            break;
        case EditJob::Split:
            m_splitStatusLabel->setText(reason);
            break;
        case EditJob::Join:
            m_joinStatusLabel->setText(reason);
            break;
        case EditJob::None:
            break;
        }
        return;
    }
    m_editPollTimer->start();
}

void HydrocapPlayerPage::onEditPoll()
{
    if (m_editJob == EditJob::None) {
        m_editPollTimer->stop();
        return;
    }
    if (m_editFinished.load()) {
        finishEditJob();
        return;
    }
    if (m_editCancel.load()) {
        // 取消已登记但任务还没在检查点上停下：这里必须保持"正在取消…"，不能再按
        // 进度重写成"导出中 N%"/"合并中…"。后端的取消检查点按包/按段走，最长要等
        // 完当前一整段的拷贝，界面在这段时间里若一直显示"合并中…"，用户看到的
        // 就是"点了取消没反应"，只能反复点，最后以为按钮坏了。
        return;
    }
    const int percent = static_cast<int>(m_editProgress.load());
    switch (m_editJob) {
    case EditJob::Trim:
        m_trimStatusLabel->setText(tr("导出中 %1%").arg(percent));
        break;
    case EditJob::Split:
        m_splitStatusLabel->setText(tr("拆分中 %1%").arg(percent));
        break;
    case EditJob::Join:
        m_joinStatusLabel->setText(tr("合并中…"));
        break;
    case EditJob::None:
        break;
    }
}

void HydrocapPlayerPage::cancelEditJob()
{
    if (m_editJob == EditJob::None) {
        return;
    }
    m_editCancel.store(true);
    setEditStatusText(tr("正在取消…"));
}

void HydrocapPlayerPage::finishEditJob()
{
    stopEditThread();
    const EditJob job = m_editJob;
    m_editJob = EditJob::None;
    m_editTask = nullptr;
    // 先写结论、再放开控件：测试与用户都以"按钮恢复"为结束信号，若先放开控件，
    // 会出现"按钮已经能点了、状态栏还停在 0%/合并中"的一帧。
    if (job == EditJob::Trim) {
        finishTrimResult();
    } else if (job == EditJob::Split || job == EditJob::Join) {
        finishSplitOrJoinResult(job);
    }
    // 失败任务也要放开，否则面板会一直灰着。
    setEditControlsEnabled(true);
}

void HydrocapPlayerPage::finishTrimResult()
{
    const QString exported = m_editOutputs.isEmpty() ? QString() : m_editOutputs.front();
    m_editOutputs.clear();

    if (!m_editResult.ok()) {
        if (m_editResult.code() == HydrocapErrorCode::Cancelled) {
            m_trimStatusLabel->setText(tr("已取消导出"));
        } else {
            m_trimStatusLabel->setText(tr("导出失败：%1").arg(editStatusText(m_editResult)));
            showErrorNotice(this, tr("导出失败"), editStatusText(m_editResult));
        }
        return;
    }

    m_trimStatusLabel->setText(
        tr("已导出：%1").arg(QFileInfo(exported).fileName()));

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

void HydrocapPlayerPage::finishSplitOrJoinResult(EditJob job)
{
    const bool split = job == EditJob::Split;

    if (!m_editResult.ok()) {
        const QString message = [&] {
            if (m_editResult.code() == HydrocapErrorCode::Cancelled) {
                return split ? tr("已取消（已完成的段落保留）") : tr("已取消合并");
            }
            // 拼接是纯重封装：两段的编码参数（分辨率、像素格式、帧率、SPS/PPS）必须一致，
            // 否则拼出来的是花屏或变速文件。转码器为此报 InvalidArgument，但它的消息是
            // 给日志看的英文（"segment frame rate differs at stream 0: …"），
            // 直接甩给用户等于什么都没说。这里换成一句能指导下一步操作的话：
            // 用户真正能做的只有"改用重新编码"，而那个入口在别处。
            if (!split && m_editResult.code() == HydrocapErrorCode::InvalidArgument) {
                return tr("合并失败：所选视频的编码参数不一致（分辨率、帧率或编码配置不同），"
                          "无法直接拼接。请先统一转码后再合并。");
            }
            return split ? tr("拆分失败：%1").arg(editStatusText(m_editResult))
                         : tr("合并失败：%1").arg(editStatusText(m_editResult));
        }();
        if (split) {
            m_splitStatusLabel->setText(message);
        } else {
            m_joinStatusLabel->setText(message);
        }
        if (m_editResult.code() != HydrocapErrorCode::Cancelled) {
            showErrorNotice(this, split ? tr("拆分失败") : tr("合并失败"), message);
        }
        m_editOutputs.clear();
        return;
    }

    if (split) {
        const int parts = m_editOutputs.size();
        const QString directory =
            parts > 0 ? QFileInfo(m_editOutputs.front()).absolutePath() : QString();
        m_splitStatusLabel->setText(
            tr("已导出 %1 段：%2")
                .arg(parts)
                .arg(QDir::toNativeSeparators(directory)));
        m_editOutputs.clear();
        return;
    }

    const QString joined = m_editOutputs.isEmpty() ? QString() : m_editOutputs.front();
    m_editOutputs.clear();
    m_joinStatusLabel->setText(tr("已合并 %1 段：%2")
                                   .arg(m_joinList->count())
                                   .arg(QFileInfo(joined).fileName()));
    // 输出落在录制目录里时让它出现在历史列表并选中；落在别处就没必要重扫。
    const QFileInfo output(joined);
    if (QDir::cleanPath(output.absolutePath()) == QDir::cleanPath(m_recordingsDirectory)) {
        reloadPlaylist();
        for (int row = 0; row < m_playlist->count(); ++row) {
            QListWidgetItem* item = m_playlist->item(row);
            if (item != nullptr && item->data(Qt::UserRole).toString() == joined) {
                m_playlist->setCurrentItem(item);
                m_playlist->scrollToItem(item);
                break;
            }
        }
    }
}

void HydrocapPlayerPage::setEditStatusText(const QString& text)
{
    switch (m_editJob) {
    case EditJob::Trim:
        m_trimStatusLabel->setText(text);
        break;
    case EditJob::Split:
        m_splitStatusLabel->setText(text);
        break;
    case EditJob::Join:
        m_joinStatusLabel->setText(text);
        break;
    case EditJob::None:
        break;
    }
}

void HydrocapPlayerPage::setEditControlsEnabled(bool enabled)
{
    const bool idle = enabled;
    const bool hasBackend = m_postProcessFactory != nullptr;
    m_editToggleButton->setEnabled(idle && hasBackend);

    // 三页的输入一律在任务期间禁用；只有"正在跑的那一页"的导出按钮留在可用状态，
    // 文案改成「取消导出」——这样取消入口就在用户刚才按下去的地方。
    const auto configureExport = [this, idle, hasBackend](QPushButton* button, EditJob job,
                                                          const QString& idleText) {
        button->setEnabled((idle || m_editJob == job) && hasBackend);
        button->setText((!idle && m_editJob == job) ? tr("取消导出") : idleText);
    };
    configureExport(m_trimExportButton, EditJob::Trim, tr("导出片段"));
    configureExport(m_splitExportButton, EditJob::Split, tr("导出分段"));
    configureExport(m_joinExportButton, EditJob::Join, tr("合并"));

    m_trimBeginSpin->setEnabled(idle);
    m_trimEndSpin->setEnabled(idle);
    m_trimUseBeginButton->setEnabled(idle);
    m_trimUseEndButton->setEnabled(idle);

    m_splitPointSpin->setEnabled(idle);
    m_splitAddButton->setEnabled(idle);
    m_splitUsePositionButton->setEnabled(idle);
    m_splitRemoveButton->setEnabled(idle);
    m_splitClearButton->setEnabled(idle);
    m_splitList->setEnabled(idle);

    m_joinList->setEnabled(idle);
    m_joinAddCurrentButton->setEnabled(idle);
    m_joinAddSelectedButton->setEnabled(idle);
    m_joinRemoveButton->setEnabled(idle);
    m_joinUpButton->setEnabled(idle);
    m_joinDownButton->setEnabled(idle);
    m_joinOutputEdit->setEnabled(idle);
}

void HydrocapPlayerPage::stopEditThread()
{
    if (m_editPollTimer != nullptr) {
        m_editPollTimer->stop();
    }
    if (m_editThread.joinable()) {
        // 先让转码器看见取消，再 join：直接 join 的话，一个正在切十分钟素材的任务会把
        // 关窗动作拖到它自己跑完。取消之后它会在下一个检查点返回 Cancelled。
        m_editCancel.store(true);
        m_editThread.join();
    }
    m_editFinished.store(false);
}

void HydrocapPlayerPage::abortEditJob()
{
    // 关窗路径只关心"线程收干净"，不关心结果：转储结论、刷新历史都没有意义，窗口已经
    // 要没了。但 job 状态与控件必须复位——主窗口只在指针为空时 new 这一页，下一次打开
    // 复用的还是同一个对象；不复位的话「剪辑」与三个导出按钮会一直灰着，状态栏也停在
    // 上一次的「导出中 x%」，直到重启程序。
    stopEditThread();
    m_editJob = EditJob::None;
    m_editTask = nullptr;
    m_editResult = HydrocapStatus();
    m_editOutputs.clear();
    m_editProgress.store(0.0);
    // 取消位也要归零：stopEditThread() 会把它置 true，留着的话下一次派活之前的任何
    // 一次读取（比如 startEditJob 之前就查 cancelled 的拼接任务）都会看到假的取消。
    m_editCancel.store(false);
    // 不能借 setEditStatusText()：它按 m_editJob 选标签，这里已经清成 None，三个都得直接清。
    m_trimStatusLabel->clear();
    m_splitStatusLabel->clear();
    m_joinStatusLabel->clear();
    setEditControlsEnabled(true);
}

void HydrocapPlayerPage::startTrimExport()
{
    // 重入保护：按钮在导出期间是灰的，但键盘/测试仍可能再触发一次点击。
    if (m_editJob != EditJob::None) {
        return;
    }
    if (m_postProcessFactory == nullptr) {
        m_trimStatusLabel->setText(tr("当前版本不支持视频剪辑"));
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
    // 容器必须跟着扩展名走：转码器按 container 选复用器，不看输出文件名。提前拦下不支持
    // 的后缀，比在工作线程里才失败、或者写出一个扩展名与内容不符的文件都好懂。
    const std::string container = containerForExtension(extension);
    if (container.empty()) {
        m_trimStatusLabel->setText(tr("裁剪只支持 mp4 / mov / mkv / avi / flv / wav 文件"));
        return;
    }
    const QString outputPath = source.absolutePath() + QLatin1Char('/') + source.completeBaseName()
        + QStringLiteral("_trim.") + extension;

    // 转码器不会覆盖已存在的文件，提前拦下来并说清原因，比让它在工作线程里失败更好懂。
    if (QFileInfo::exists(outputPath)) {
        m_trimStatusLabel->setText(tr("目标文件已存在，请重命名或删除该文件"));
        return;
    }

    port::HydrocapTranscodeRequest request;
    // Windows 上 std::filesystem::path 走宽字符，QString 转 wstring 不会丢非 ASCII 路径。
    request.input = std::filesystem::path(m_currentFile.toStdWString());
    request.output = std::filesystem::path(outputPath.toStdWString());
    request.trimBegin = std::chrono::milliseconds(begin);
    request.trimEnd = std::chrono::milliseconds(end);
    request.container = container;
    // 点击聚焦需要修改视频帧，因此启用效果时必须重编码。
    request.clickFocus = m_clickFocus;
    request.copyStreams = request.clickFocus.empty();

    HydrocapResult<std::unique_ptr<port::IHydrocapTranscoder>> created =
        m_postProcessFactory->createTranscoder();
    if (!created.ok()) {
        m_trimStatusLabel->setText(tr("导出失败：%1").arg(editStatusText(created.status())));
        return;
    }
    auto transcoder = std::shared_ptr<port::IHydrocapTranscoder>(std::move(created).value());

    m_trimStatusLabel->setText(tr("导出中 0%"));
    startEditJob(EditJob::Trim,
                 [this, request, transcoder](port::IHydrocapProgressObserver& observer) {
                     m_editResult = transcoder->run(request, observer);
                     if (m_editResult.ok()) {
                         m_editOutputs.append(
                             QString::fromStdWString(request.output.wstring()));
                     }
                 });
}

void HydrocapPlayerPage::openFile(const QString& filePath)
{
    const QFileInfo info(filePath);
    if (!info.exists() || !info.isFile()) {
        showErrorNotice(this, tr("无法播放"), tr("文件不存在：%1")
                                                      .arg(QDir::toNativeSeparators(filePath)));
        return;
    }

    const QString absolutePath = info.absoluteFilePath();
    // 同一份文件的再次打开（双击历史里正在播的那条、"打开录制…"又选了同一份）不是"换文件"：
    // 不能拿它去取消正在跑的导出——那会给出"已切换文件，导出已取消"，而用户根本没换。
    // 前提是播放器还挂着这份源：releasePlayback() 之后源被放掉了，此时必须重走一遍，
    // 否则页面会停在"当前文件有值、播放器没源"的黑屏态。
    if (absolutePath == m_currentFile && m_player->source().isLocalFile()
        && QFileInfo(m_player->source().toLocalFile()).absoluteFilePath() == absolutePath) {
        selectCurrentInPlaylist();
        show();
        raise();
        activateWindow();
        return;
    }

    // 切文件时旧任务还在跑的话，它的结论会写回这一页：状态栏变成上一个文件的"已导出"，
    // 历史列表还会选中旧产物——用户会以为那是新文件的结果。先就地收掉，和关窗共用一条路。
    EditJob cancelledJob = m_editJob;
    if (cancelledJob != EditJob::None) {
        if (m_editFinished.load()) {
            // 任务已经跑完、只差一次轮询：这是**成功**，不能当取消丢掉。产物早落了盘，
            // 走 abort 会让状态栏写"导出已取消"（事实错误），还会跳过刷新历史这一步；
            // 而下面同目录换文件只调 selectCurrentInPlaylist()、不重扫列表，用户就找不到
            // 刚导出的那个文件，只能手动点刷新。
            finishEditJob();
            cancelledJob = EditJob::None;
        } else {
            abortEditJob();
        }
    }

    const bool fileChanged = m_currentFile != absolutePath;
    m_currentFile = absolutePath;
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
    m_playButton->setIcon(icon(HydrocapIcon::Play));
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
    // 切点是相对于上一个文件的时间点，换文件后留着只会切错地方。
    if (m_splitList != nullptr) {
        m_splitList->clear();
    }
    if (m_splitPointSpin != nullptr) {
        m_splitPointSpin->setValue(0);
    }
    updateSplitPreview();
    // 上一份文件的导出结论留在这里没有意义，反而会被当成这一次的结果。
    if (m_trimStatusLabel != nullptr) {
        m_trimStatusLabel->clear();
    }
    if (m_splitStatusLabel != nullptr) {
        m_splitStatusLabel->clear();
    }
    // 取消的提示必须写在复位之后：上面的清空是给新文件腾地方，写早了下一行就被清掉。
    switch (cancelledJob) {
    case EditJob::Trim:
        m_trimStatusLabel->setText(tr("已切换文件，导出已取消"));
        break;
    case EditJob::Split:
        m_splitStatusLabel->setText(tr("已切换文件，导出已取消"));
        break;
    case EditJob::Join:
        m_joinStatusLabel->setText(tr("已切换文件，导出已取消"));
        break;
    case EditJob::None:
        break;
    }
    // 合并清单是跨文件挑选的，不随"当前播放哪一个"清空；只刷新默认输出名。

    m_pathLabel->setText(QDir::toNativeSeparators(info.absoluteFilePath()));
    if (m_editorMode && fileChanged) {
        loadInputEvents();
    }
    m_player->setSource(QUrl::fromLocalFile(info.absoluteFilePath()));
    m_player->play();

    show();
    raise();
    activateWindow();
    // 焦点给画面，空格 / F11 才不会落到某个残留焦点上。
    m_video->setFocus();
}

void HydrocapPlayerPage::setRecordingsDirectory(const QString& directory)
{
    m_recordingsDirectory = directory;
    reloadPlaylist();
    updateJoinOutputDefault();
}

void HydrocapPlayerPage::showRecordingList()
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

QString HydrocapPlayerPage::currentFilePath() const
{
    return m_currentFile;
}

void HydrocapPlayerPage::reloadPlaylist()
{
    if (m_playlist == nullptr) {
        return;
    }
    m_playlist->clear();

    QDir dir(m_recordingsDirectory);
    // `*.mov` 也要列：合并页允许把产物写成 .mov，产物落在录制目录里时这里重扫列表，
    // 漏掉它用户看到的就是"合并成功、历史里却找不到"。
    const QStringList filters{QStringLiteral("*.mp4"), QStringLiteral("*.mkv"),
                              QStringLiteral("*.mov"), QStringLiteral("*.avi"),
                              QStringLiteral("*.flv"), QStringLiteral("*.wav")};
    const QFileInfoList files = dir.entryInfoList(filters, QDir::Files, QDir::Time);
    for (const QFileInfo& info : files) {
        const QString text = tr("%1  ·  %2  ·  %3")
                                 .arg(info.fileName(),
                                      info.lastModified().toString(QStringLiteral("MM-dd HH:mm")),
                                      formatSize(info.size()));
        auto* item = new QListWidgetItem(icon(HydrocapIcon::Video), text, m_playlist);
        item->setData(Qt::UserRole, info.absoluteFilePath());
        item->setToolTip(QDir::toNativeSeparators(info.absoluteFilePath()));
    }

    if (m_playlist->count() == 0) {
        auto* empty = new QListWidgetItem(tr("暂无录制文件"), m_playlist);
        empty->setFlags(Qt::NoItemFlags);
    }
    selectCurrentInPlaylist();
    if (m_currentFile.isEmpty()) {
        // QListWidget 在填入条目后默认会把第一项设为 current（在界面上看起来就是选中了第一项）。
        // 还没打开过任何录制时，这份“默认选中”不能当成用户选择，否则点剪辑会把第一项自动带进去。
        m_playlist->clearSelection();
        m_playlist->setCurrentItem(nullptr);
    }
}

void HydrocapPlayerPage::selectCurrentInPlaylist()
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

void HydrocapPlayerPage::closeEvent(QCloseEvent* event)
{
    // 窗口真的在关（点 X、Alt+F4）。探针实测三种情形：显示中的窗口 `close()` 发
    // `QCloseEvent`，随后 `QDialog::closeEvent` → reject() → done()，等于和 done() 里各走
    // 一遍（所以必须幂等）；**从未显示过**的窗口 `close()` 只发 `QCloseEvent`、不经过
    // done()，就靠这一次；已经被 done() 关掉又没再显示的窗口，`close()` 连事件都不发。
    releasePlayback();
    QDialog::closeEvent(event);
}

void HydrocapPlayerPage::done(int result)
{
    // Esc 与"关闭"都走 reject()，点右上角的 X 走 `QDialog::closeEvent` → reject()，
    // 两条都落到这里。以前只写在 closeEvent 里：Esc 那条路是 `QDialog::keyPressEvent`
    // 直接 reject()，而且 Qt 6.3 起 `QDialogPrivate::close()` 会临时装一个
    // `CloseEventEater` 把 QCloseEvent 吃掉（注释原话 "so eat those events"），
    // 于是窗口没了声音还在放。
    releasePlayback();
    QDialog::done(result);
}

void HydrocapPlayerPage::releasePlayback()
{
    // 先收导出线程再停播放：线程还在跑的时候窗口就没了的话，它写的是已销毁对象上的
    // 原子量和状态，下一次轮询回调也是打给幽灵的。这里用 abortEditJob() 而不是
    // stopEditThread()：页面会被复用，光停线程会把"导出中"的禁用态永久留在控件上。
    abortEditJob();
    // 先停再放源：只放源也能停，但显式停一次，语义不用靠 Qt 的实现细节去推。
    m_player->stop();
    // 源也一起放掉：关掉的窗口不该继续攥着这份媒体，下次 openFile() 会重新挂。
    m_player->setSource(QUrl());
    // "当前文件"必须一起归零：这一页会被主窗口反复复用，留着旧路径的话，下次从托盘或
    // 菜单"录制历史"打开的是一个没挂源的窗口，而裁剪/拆分/合并三个按钮仍按旧路径可用——
    // 用户可以对"他以为已经关掉的那份文件"直接发起导出。
    m_currentFile.clear();
    if (m_pathLabel != nullptr) {
        m_pathLabel->clear();
    }
}

void HydrocapPlayerPage::keyPressEvent(QKeyEvent* event)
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

bool HydrocapPlayerPage::eventFilter(QObject* watched, QEvent* event)
{
    if (event->type() == QEvent::KeyPress) {
        auto* key = static_cast<QKeyEvent*>(event);
        const auto isSpin = [this, watched](QSpinBox* spin) {
            return spin != nullptr
                && (watched == spin || watched == spin->findChild<QLineEdit*>());
        };
        if ((isSpin(m_trimBeginSpin) || isSpin(m_trimEndSpin) || isSpin(m_splitPointSpin))
            && key->key() == Qt::Key_Space) {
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

void HydrocapPlayerPage::togglePlay()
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

void HydrocapPlayerPage::toggleFullscreen()
{
    if (isFullScreen()) {
        // 先把控件条放回来再退出全屏：反过来的话中间会闪一帧没有控件的画面。
        m_controlsBar->show();
        m_pathLabel->show();
        if (m_timeline) {
            m_timeline->show();
        }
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
        m_fullscreenButton->setIcon(icon(HydrocapIcon::Expand));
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
    if (m_timeline) {
        m_timeline->hide();
    }
    if (m_editPanel != nullptr) {
        m_editPanel->hide();
    }
    m_fullscreenButton->setIcon(icon(HydrocapIcon::Minimize));
    m_fullscreenButton->setToolTip(tr("退出全屏（Esc）"));
    m_fullscreenButton->setAccessibleName(tr("退出全屏"));
    showFullScreen();
}

void HydrocapPlayerPage::toggleMute()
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

void HydrocapPlayerPage::onVolumeChanged(int percent)
{
    // 滑块是"听着多大"的刻度，而 `QAudioOutput::setVolume()` 吃的是线性振幅：直接拿
    // percent / 100 的话，50% 就是 −6 dB，听感接近满音量，滑块上半段几乎没差别。
    // 换成对数曲线，滑块的每一步听感才大致均匀。
    m_audio->setVolume(QAudio::convertVolume(static_cast<float>(percent) / 100.0f,
                                             QAudio::LogarithmicVolumeScale,
                                             QAudio::LinearVolumeScale));
    // 按钮图标跟着音量走：拖到 0 也算静音，此时按钮该是"取消静音"。
    const bool muted = percent == 0;
    m_muteButton->setIcon(icon(muted ? HydrocapIcon::VolumeMute : HydrocapIcon::Volume));
    m_muteButton->setToolTip(muted ? tr("取消静音") : tr("静音"));
    m_muteButton->setAccessibleName(muted ? tr("取消静音") : tr("静音"));
}

void HydrocapPlayerPage::onDurationChanged(qint64 duration)
{
    m_positionSlider->setRange(0, static_cast<int>(duration));
    m_timeLabel->setText(QStringLiteral("00:00 / %1").arg(formatClock(duration)));
    // 刀口范围跟着时长走，这里一并刷新：换文件、媒体解析完成都会走到这里。
    applyTrimRange(duration);
}

void HydrocapPlayerPage::onPositionChanged(qint64 position)
{
    if (!m_userSeeking) {
        m_positionSlider->setValue(static_cast<int>(position));
        m_timeLabel->setText(QStringLiteral("%1 / %2")
                                 .arg(formatClock(position))
                                 .arg(formatClock(m_player->duration())));
    }
}

void HydrocapPlayerPage::onPlaybackStateChanged(int state)
{
    const bool playing = state == QMediaPlayer::PlayingState;
    m_playButton->setIcon(icon(playing ? HydrocapIcon::Pause : HydrocapIcon::Play));
    m_playButton->setToolTip(playing ? tr("暂停（空格）") : tr("播放（空格）"));
    m_playButton->setAccessibleName(playing ? tr("暂停") : tr("播放"));
}

void HydrocapPlayerPage::seekTo(int value)
{
    m_player->setPosition(value);
}

} // namespace hydrocap::gui
