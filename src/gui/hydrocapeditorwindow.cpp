#include "gui/hydrocapeditorwindow.h"

#include "gui/hydrocaperrornotice.h"
#include "gui/hydrocapicons.h"
#include "media/hydrocapmediaengine.h"

#include <QAudioOutput>
#include "hydrocapiconbutton.h"
#include "hydrocapsegmentedbuttons.h"
#include <QCheckBox>
#include <QContextMenuEvent>
#include <QDebug>
#include <QInputDialog>
#include <QMenu>
#include <QMessageBox>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QWheelEvent>
#include "hydrocapcombobox.h"
#include <QDialogButtonBox>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QLineEdit>
#include <QHash>
#include <QImage>
#include <QLinearGradient>
#include <QPixmap>
#include <QQueue>
#include <QRadialGradient>
#include <QStyleOptionViewItem>
#include <QStyledItemDelegate>
#include <QDoubleSpinBox>
#include <QDrag>
#include <QDragEnterEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QMediaPlayer>
#include <QMediaMetaData>
#include <QMimeData>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPolygonF>
#include <QPushButton>
#include <QStyle>
#include <QResizeEvent>
#include <QScrollArea>
#include <QSet>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QStandardPaths>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QVector>
#include <QVideoFrame>
#include <QVideoSink>
#include <QtConcurrentRun>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <utility>

namespace hydrocap::gui {
namespace {

constexpr QSize renderSize(960, 540);
constexpr int fps = 30;
enum class EffectKind { Zoom, Circle, Key, Mosaic, Flash, Label };
constexpr EffectKind effectKinds[] = {EffectKind::Zoom, EffectKind::Circle, EffectKind::Key,
                                      EffectKind::Mosaic, EffectKind::Flash, EffectKind::Label};

QString effectName(EffectKind kind)
{
    switch (kind) {
    case EffectKind::Zoom: return QObject::tr("放大");
    case EffectKind::Circle: return QObject::tr("圆圈聚焦");
    case EffectKind::Key: return QObject::tr("按键显示");
    case EffectKind::Mosaic: return QObject::tr("区域马赛克");
    case EffectKind::Flash: return QObject::tr("点击闪光");
    case EffectKind::Label: return QObject::tr("文字标注");
    }
    return {};
}

bool followsMouse(EffectKind kind)
{
    return kind == EffectKind::Zoom || kind == EffectKind::Circle
        || kind == EffectKind::Mosaic || kind == EffectKind::Flash;
}

QString effectDescription(EffectKind kind)
{
    switch (kind) {
    case EffectKind::Zoom: return QObject::tr("跟随每一次点击平滑推近，适合突出操作位置");
    case EffectKind::Circle: return QObject::tr("压暗四周并圈出当前操作区域，支持柔和过渡");
    case EffectKind::Key: return QObject::tr("在按键发生时弹出对应按键的按键帽提示");
    case EffectKind::Mosaic: return QObject::tr("对当前操作区域做实时像素化遮挡");
    case EffectKind::Flash: return QObject::tr("在点击处扩散高亮涟漪");
    case EffectKind::Label: return QObject::tr("在画面中显示自定义说明文字");
    }
    return {};
}

QColor effectColor(EffectKind kind)
{
    switch (kind) {
    case EffectKind::Zoom: return QColor("#6551a5");
    case EffectKind::Circle: return QColor("#976024");
    case EffectKind::Key: return QColor("#23715c");
    case EffectKind::Mosaic: return QColor("#3d6ea8");
    case EffectKind::Flash: return QColor("#a86f2d");
    case EffectKind::Label: return QColor("#a14e73");
    }
    return QColor("#6551a5");
}

QColor mixColor(const QColor& from, const QColor& to, double amount)
{
    const double t = std::clamp(amount, 0.0, 1.0);
    return QColor::fromRgbF(from.redF() + (to.redF() - from.redF()) * t,
                            from.greenF() + (to.greenF() - from.greenF()) * t,
                            from.blueF() + (to.blueF() - from.blueF()) * t,
                            from.alphaF() + (to.alphaF() - from.alphaF()) * t);
}

constexpr int assetThumbRole = Qt::UserRole + 2;
constexpr int assetMetaRole = Qt::UserRole + 3;
constexpr int assetKindRole = Qt::UserRole + 4; // 1 = video, 2 = image
constexpr int effectDescriptionRole = Qt::UserRole + 1;

struct Click {
    qint64 time;
    QPointF point;
};

struct KeyEvent {
    qint64 time;
    QString label;
};

struct Asset {
    QString path;
    qint64 length{0};
    bool image{false};
    bool audio{false};
    QSize videoSize;
    QList<Click> clicks;
    QList<Click> moves;
    QList<KeyEvent> keys;
};

struct Slice {
    Asset asset;
    qint64 in{0};
    qint64 length{0};
};

struct Clip {
    QList<Slice> slices;
    qint64 start{0};
    int track{0};
    qint64 length() const
    {
        qint64 total = 0;
        for (const auto& slice : slices) {
            total += slice.length;
        }
        return total;
    }
    qint64 end() const { return start + length(); }
};

struct Effect {
    EffectKind kind;
    qint64 start;
    qint64 length{1000};
    QPointF offset;
    double zoom{1.8};
    double radius{0.14};
    double blockSize{0.04};
    int animation{180};
    int curve{1};
    QString text;
    int track{0};
    bool follow{true};
    bool enterAnimation{true};
    bool exitAnimation{true};
};

Effect makeEffect(EffectKind kind, qint64 start, qint64 length)
{
    Effect effect{kind, start, length};
    switch (kind) {
    case EffectKind::Zoom:
        effect.zoom = 1.8;
        effect.animation = 200;
        break;
    case EffectKind::Circle:
        effect.radius = 0.14;
        effect.animation = 200;
        break;
    case EffectKind::Key:
        effect.animation = 180;
        break;
    case EffectKind::Mosaic:
        effect.radius = 0.16;
        effect.blockSize = 0.04;
        effect.animation = 120;
        break;
    case EffectKind::Flash:
        effect.radius = 0.16;
        effect.animation = 520;
        break;
    case EffectKind::Label:
        effect.text = QObject::tr("文字标注");
        effect.zoom = 1.0;
        effect.animation = 160;
        break;
    }
    return effect;
}

struct Hit {
    Slice slice;
    qint64 timelineStart;
};

struct Project {
    QList<Clip> clips;
    QList<Effect> effects;
    QStringList videoTracks{QObject::tr("视频 1")};
    QStringList tracks{QObject::tr("效果 1")};

    bool canPlace(const Effect& candidate, int ignored = -1) const
    {
        if (candidate.track < 0 || candidate.track >= tracks.size() || candidate.start < 0
            || candidate.length < 100 || candidate.start + candidate.length > duration()) {
            return false;
        }
        for (int i = 0; i < effects.size(); ++i) {
            const auto& other = effects[i];
            if (i != ignored && other.track == candidate.track
                && candidate.start < other.start + other.length
                && other.start < candidate.start + candidate.length) {
                return false;
            }
        }
        return true;
    }

    qint64 duration() const
    {
        qint64 result = 0;
        for (const auto& clip : clips) {
            result = std::max(result, clip.end());
        }
        return result;
    }

    int clipIndexAt(qint64 position, int track = -1) const
    {
        for (int i = 0; i < clips.size(); ++i) {
            if (track >= 0 && clips[i].track != track) {
                continue;
            }
            if (position >= clips[i].start && position < clips[i].end()) {
                return i;
            }
        }
        return -1;
    }

    qint64 nextClipStart(qint64 position) const
    {
        qint64 next = duration();
        for (const auto& clip : clips) {
            if (clip.start > position) {
                next = std::min(next, clip.start);
            }
        }
        return next;
    }

    bool canPlaceClip(const Clip& candidate, int ignored = -1) const
    {
        if (candidate.track < 0 || candidate.track >= videoTracks.size()
            || candidate.start < 0 || candidate.length() <= 0) {
            return false;
        }
        for (int i = 0; i < clips.size(); ++i) {
            if (i == ignored || clips[i].track != candidate.track) {
                continue;
            }
            const auto& other = clips[i];
            if (candidate.start < other.end() && other.start < candidate.end()) {
                return false;
            }
        }
        return true;
    }

    Hit at(qint64 position) const
    {
        if (position < 0) {
            return {};
        }
        // The first video track is the topmost layer when tracks overlap in time.
        for (int track = 0; track < videoTracks.size(); ++track) {
            for (const auto& clip : clips) {
                if (clip.track != track || position < clip.start || position >= clip.end()) {
                    continue;
                }
                qint64 start = clip.start;
                qint64 local = position - clip.start;
                for (const auto& slice : clip.slices) {
                    if (local < slice.length) {
                        return {slice, start};
                    }
                    local -= slice.length;
                    start += slice.length;
                }
            }
        }
        return {};
    }
};

bool effectActiveAt(const Project& project, qint64 time)
{
    for (const auto& effect : project.effects) {
        if (time >= effect.start && time < effect.start + effect.length) {
            return true;
        }
    }
    return false;
}

QString seconds(qint64 time)
{
    return QString::number(time / 1000.0, 'f', 3);
}

QString clockText(qint64 time)
{
    return QStringLiteral("%1:%2.%3").arg(time / 60000, 2, 10, QLatin1Char('0'))
        .arg(time / 1000 % 60, 2, 10, QLatin1Char('0'))
        .arg(time % 1000, 3, 10, QLatin1Char('0'));
}

void loadInputEvents(const QString& path, Asset& result)
{
    QFile sidecar(path + QStringLiteral(".input.json"));
    if (!sidecar.open(QIODevice::ReadOnly)) {
        return;
    }
    const auto doc = QJsonDocument::fromJson(sidecar.readAll()).object();
    if (doc.value(QStringLiteral("version")).toInt() != 1) {
        return;
    }
    for (const auto& value : doc.value(QStringLiteral("events")).toArray()) {
        const auto event = value.toObject();
        const auto time = event.value(QStringLiteral("ms")).toInteger(-1);
        if (time < 0 || time >= result.length) {
            continue;
        }
        const auto kind = event.value(QStringLiteral("kind")).toString();
        if (kind == QStringLiteral("key")) {
            QString label = event.value(QStringLiteral("key")).toString();
            if (label.isEmpty()) {
                const int vk = event.value(QStringLiteral("vk")).toInt(-1);
                if (vk >= 0) {
                    label = QStringLiteral("0x%1").arg(vk, 2, 16, QLatin1Char('0')).toUpper();
                }
            }
            result.keys.append({time, label});
        } else if (kind == QStringLiteral("click")) {
            result.clicks.append({time, {event.value(QStringLiteral("x")).toDouble(.5),
                                         event.value(QStringLiteral("y")).toDouble(.5)}});
        } else if (kind == QStringLiteral("move")) {
            result.moves.append({time, {event.value(QStringLiteral("x")).toDouble(.5),
                                        event.value(QStringLiteral("y")).toDouble(.5)}});
        }
    }
    std::sort(result.keys.begin(), result.keys.end(), [](const KeyEvent& a, const KeyEvent& b) {
        return a.time < b.time;
    });
    std::sort(result.clicks.begin(), result.clicks.end(), [](const Click& a, const Click& b) {
        return a.time < b.time;
    });
    std::sort(result.moves.begin(), result.moves.end(), [](const Click& a, const Click& b) {
        return a.time < b.time;
    });
}

Asset inspectAsset(const QString& path, bool allowPlayer = true)
{
    QImageReader reader(path);
    if (reader.canRead()) {
        Asset image{path, 4000, true, false, reader.size()};
        loadInputEvents(path, image);
        return image;
    }

    Asset result;
    result.path = path;
    media::HydrocapMediaProbe info;
    std::string error;
    if (media::HydrocapMediaEngine::probe(path.toStdString(), info, &error)) {
        const double duration = info.durationSeconds;
        if (std::isfinite(duration) && duration > 0 && duration < 864000) {
            result.length = qRound64(duration * 1000);
        }
        if (info.width > 0 && info.height > 0) {
            result.videoSize = QSize(info.width, info.height);
        }
        result.audio = info.hasAudio;
    } else {
        qWarning().noquote() << "[editor] 素材探测失败 path=" << path
                             << "error=" << QString::fromStdString(error);
    }
    if (allowPlayer && (result.length <= 0 || !result.videoSize.isValid())) {
        qInfo().noquote() << "[editor] 素材信息不足，回退播放器探测 path=" << path
                          << "duration=" << result.length << "size=" << result.videoSize;
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        QMediaPlayer player;
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        QObject::connect(&player, &QMediaPlayer::mediaStatusChanged, &loop,
                         [&loop](QMediaPlayer::MediaStatus status) {
            if (status == QMediaPlayer::LoadedMedia || status == QMediaPlayer::InvalidMedia) {
                loop.quit();
            }
        });
        timeout.start(3000);
        player.setSource(QUrl::fromLocalFile(path));
        if (player.mediaStatus() != QMediaPlayer::LoadedMedia
            && player.mediaStatus() != QMediaPlayer::InvalidMedia) {
            loop.exec(QEventLoop::ExcludeUserInputEvents);
        }
        if (!player.hasVideo() || player.duration() <= 0) {
            return {};
        }
        result.length = player.duration();
        result.audio = player.hasAudio();
        result.videoSize = player.metaData().value(QMediaMetaData::Resolution).toSize();
        if (!result.videoSize.isValid()) {
            result.videoSize = renderSize;
        }
    }
    loadInputEvents(path, result);
    return result;
}

QImage makeAssetThumbnail(const QString& path, bool image)
{
    const QSize target(192, 108);
    QImage source;
    if (image) {
        QImageReader reader(path);
        reader.setAutoTransform(true);
        const QSize size = reader.size();
        if (size.isValid()) {
            reader.setScaledSize(size.scaled(target, Qt::KeepAspectRatioByExpanding));
        }
        source = reader.read();
    } else {
        media::HydrocapBgraFrame frame;
        std::string error;
        if (media::HydrocapMediaEngine::thumbnail(path.toStdString(), target.width(), target.height(),
                                                frame, &error)
            && frame.width > 0 && frame.height > 0
            && frame.pixels.size() >= std::size_t(frame.width) * frame.height * 4) {
            source = QImage(reinterpret_cast<const uchar*>(frame.pixels.data()), frame.width,
                            frame.height, frame.width * 4, QImage::Format_ARGB32).copy();
        } else {
            qWarning().noquote() << "[editor] 生成视频缩略图失败 path=" << path
                                 << "error=" << QString::fromStdString(error);
        }
    }
    if (source.isNull()) {
        return {};
    }
    source = source.scaled(target, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
    const QRect crop((source.width() - target.width()) / 2,
                     (source.height() - target.height()) / 2,
                     target.width(), target.height());
    return source.copy(crop);
}

struct AssetLoadResult {
    QString path;
    Asset asset;
    QImage thumbnail;
};

QList<Slice> section(const Clip& clip, qint64 begin, qint64 end)
{
    QList<Slice> result;
    qint64 start = 0;
    for (const auto& source : clip.slices) {
        auto slice = source;
        const qint64 left = std::max(begin, start);
        const qint64 right = std::min(end, start + slice.length);
        if (left < right) {
            slice.in += left - start;
            slice.length = right - left;
            result.append(slice);
        }
        start += source.length;
    }
    return result;
}

QString normalizedAssetPath(const QString& path)
{
    const QFileInfo info(path);
    const QString canonical = info.canonicalFilePath();
    return canonical.isEmpty() ? QDir::cleanPath(info.absoluteFilePath()) : canonical;
}

qint64 clickSnapDistance(double pixelsPerSecond)
{
    // 吸附距离用屏幕像素表示，随缩放比例换算成毫秒，避免放大后吸附范围跟着变大。
    constexpr double snapPixels = 8.0;
    return std::max<qint64>(1, qRound64(snapPixels * 1000.0 / std::max(1.0, pixelsPerSecond)));
}

double effectMix(const Effect& effect, qint64 time)
{
    if (effect.animation <= 0) {
        return 1.0;
    }
    const qint64 elapsed = time - effect.start;
    const qint64 incoming = effect.enterAnimation
        ? elapsed : std::numeric_limits<qint64>::max();
    const qint64 outgoing = effect.exitAnimation
        ? effect.length - elapsed : std::numeric_limits<qint64>::max();
    double mix = std::clamp(std::min(incoming, outgoing) / double(effect.animation),
                            0.0, 1.0);
    if (effect.curve == 1) {
        mix = mix * mix * (3 - 2 * mix);
    } else if (effect.curve == 2) {
        mix = 1 - std::pow(1 - mix, 3);
    }
    return std::clamp(mix, 0.0, 1.0);
}

struct EffectClick {
    QPointF point{.5, .5};
    qint64 age{-1};
    bool hasEvents{false};
};

QPointF clickedPoint(const Project& project, const Effect& effect, qint64 time,
                     EffectClick& result)
{
    auto hit = project.at(time);
    if (hit.slice.length <= 0) {
        hit = project.at(effect.start);
    }
    QPointF point(.5, .5);
    result = {};
    const qint64 focusTime = effect.follow ? time : effect.start;
    if (hit.slice.length > 0) {
        const auto& clicks = hit.slice.asset.clicks;
        result.hasEvents = !clicks.isEmpty();
        qint64 bestTime = -1;
        qint64 nearDistance = std::numeric_limits<qint64>::max();
        QPointF bestPoint(.5, .5);
        QPointF nearPoint(.5, .5);
        for (const auto& click : clicks) {
            if (click.time < hit.slice.in || click.time >= hit.slice.in + hit.slice.length) {
                continue;
            }
            const qint64 eventTime = hit.timelineStart + click.time - hit.slice.in;
            if (eventTime <= focusTime && eventTime >= effect.start - 50 && eventTime > bestTime) {
                bestTime = eventTime;
                bestPoint = click.point;
            }
            const qint64 distance = std::llabs(eventTime - effect.start);
            if (distance < nearDistance) {
                nearDistance = distance;
                nearPoint = click.point;
            }
        }
        if (bestTime >= 0) {
            point = bestPoint;
            result.age = time - bestTime;
        } else if (nearDistance <= 500) {
            point = nearPoint;
        }
    }
    point += effect.offset;
    result.point = QPointF(std::clamp(point.x(), 0.0, 1.0),
                           std::clamp(point.y(), 0.0, 1.0));
    return result.point;
}

QPointF cursorPoint(const Project& project, const Effect& effect, qint64 time)
{
    const qint64 sampleTime = effect.follow ? time : effect.start;
    auto hit = project.at(sampleTime);
    if (hit.slice.length <= 0) {
        hit = project.at(effect.start);
    }
    const auto interpolateClickPath = [&]() -> std::optional<QPointF> {
        if (hit.slice.length <= 0 || hit.slice.asset.clicks.isEmpty()) {
            return std::nullopt;
        }
        const auto& clicks = hit.slice.asset.clicks;
        const qint64 local = std::clamp(hit.slice.in + sampleTime - hit.timelineStart,
                                        hit.slice.in, hit.slice.in + hit.slice.length - 1);
        const auto next = std::upper_bound(clicks.begin(), clicks.end(), local,
            [](qint64 value, const Click& click) { return value < click.time; });
        if (next == clicks.begin()) {
            return clicks.front().point;
        }
        const auto& previous = *std::prev(next);
        if (next == clicks.end() || next->time <= previous.time) {
            return previous.point;
        }
        const double mix = std::clamp((local - previous.time)
                                          / double(next->time - previous.time), 0.0, 1.0);
        return previous.point + (next->point - previous.point) * mix;
    };
    if (hit.slice.length > 0) {
        const auto& moves = hit.slice.asset.moves;
        const qint64 sliceBegin = hit.slice.in;
        const qint64 sliceEnd = hit.slice.in + hit.slice.length;
        const auto begin = std::lower_bound(moves.begin(), moves.end(), sliceBegin,
                                            [](const Click& move, qint64 value) { return move.time < value; });
        const auto end = std::lower_bound(begin, moves.end(), sliceEnd,
                                          [](const Click& move, qint64 value) { return move.time < value; });
        if (begin != end) {
            const qint64 local = std::clamp(hit.slice.in + sampleTime - hit.timelineStart,
                                            sliceBegin, sliceEnd - 1);
            const auto next = std::upper_bound(begin, end, local,
                [](qint64 value, const Click& move) { return value < move.time; });
            QPointF point = begin->point;
            bool sampled = false;
            if (next != begin) {
                const auto& previous = *std::prev(next);
                point = previous.point;
                sampled = true;
                if (next != end && next->time > previous.time) {
                    const double mix = std::clamp((local - previous.time)
                                                      / double(next->time - previous.time),
                                                  0.0, 1.0);
                    point = previous.point + (next->point - previous.point) * mix;
                }
            }
            if (!sampled) {
                // 片段起点早于第一条 move 时，不能用未来的鼠标位置；优先退回点击轨迹。
                if (const auto path = interpolateClickPath()) {
                    point = *path;
                }
            }
            point += effect.offset;
            return QPointF(std::clamp(point.x(), 0.0, 1.0),
                           std::clamp(point.y(), 0.0, 1.0));
        }
        if (const auto path = interpolateClickPath()) {
            const QPointF point = *path + effect.offset;
            return QPointF(std::clamp(point.x(), 0.0, 1.0),
                           std::clamp(point.y(), 0.0, 1.0));
        }
    }
    EffectClick click;
    return clickedPoint(project, effect, sampleTime, click);
}

bool keyEventAge(const Project& project, const Effect& effect, qint64 time,
                 qint64& age, qint64& visibleMs, QString& label)
{
    const auto hit = project.at(time);
    if (hit.slice.length <= 0) {
        return false;
    }
    visibleMs = std::max<qint64>(300, effect.length);
    label.clear();
    const auto& keys = hit.slice.asset.keys;
    if (keys.isEmpty()) {
        age = -1;
        return true;
    }
    const qint64 local = hit.slice.in + time - hit.timelineStart;
    const auto event = std::upper_bound(keys.begin(), keys.end(), local,
                                        [](qint64 value, const KeyEvent& key) {
                                            return value < key.time;
                                        });
    if (event == keys.begin()) {
        return false;
    }
    const auto& key = *std::prev(event);
    if (key.time < hit.slice.in) {
        return false;
    }
    const qint64 eventTime = hit.timelineStart + key.time - hit.slice.in;
    if (eventTime < effect.start - 50 || eventTime >= effect.start + effect.length) {
        return false;
    }
    age = time - eventTime;
    if (age < 0 || age >= visibleMs) {
        return false;
    }
    label = key.label;
    return true;
}

QPointF effectAnchor(const Project& project, const Effect& effect, qint64 time)
{
    if (effect.kind == EffectKind::Key) {
        return QPointF(std::clamp(0.5 + effect.offset.x(), 0.0, 1.0),
                       std::clamp(0.86 + effect.offset.y(), 0.0, 1.0));
    }
    if (effect.kind == EffectKind::Label) {
        return QPointF(std::clamp(0.5 + effect.offset.x(), 0.0, 1.0),
                       std::clamp(0.5 + effect.offset.y(), 0.0, 1.0));
    }
    if (followsMouse(effect.kind)) {
        return cursorPoint(project, effect, time);
    }
    EffectClick click;
    return clickedPoint(project, effect, time, click);
}

QList<int> activeZoomOrder(const Project& project, qint64 time, int skipIndex)
{
    QList<int> zooms;
    for (int index = 0; index < project.effects.size(); ++index) {
        const auto& effect = project.effects[index];
        if (index != skipIndex && effect.kind == EffectKind::Zoom
            && time >= effect.start && time < effect.start + effect.length) {
            zooms.append(index);
        }
    }
    std::stable_sort(zooms.begin(), zooms.end(), [&project](int a, int b) {
        return project.effects[a].track > project.effects[b].track;
    });
    return zooms;
}

QPointF applyZooms(const Project& project, qint64 time, QPointF point, int skipIndex = -1)
{
    const auto zooms = activeZoomOrder(project, time, skipIndex);
    for (auto it = zooms.crbegin(); it != zooms.crend(); ++it) {
        const auto& effect = project.effects[*it];
        const double mix = effectMix(effect, time);
        const double zoom = 1 + (effect.zoom - 1) * mix;
        const QPointF center = effectAnchor(project, effect, time);
        point = center + (point - center) * zoom;
    }
    return point;
}

QPointF unapplyZooms(const Project& project, qint64 time, QPointF point, int skipIndex = -1)
{
    const auto zooms = activeZoomOrder(project, time, skipIndex);
    for (const int index : zooms) {
        const auto& effect = project.effects[index];
        const double mix = effectMix(effect, time);
        const double zoom = std::max(0.05, 1 + (effect.zoom - 1) * mix);
        const QPointF center = effectAnchor(project, effect, time);
        point = center + (point - center) / zoom;
    }
    return point;
}

QImage renderFrame(const QImage& source, const Project& project, qint64 time,
                   const QSize& size)
{
    QImage result(size, QImage::Format_RGB32);
    result.fill(Qt::black);
    QPainter painter(&result);
    painter.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
    const QSize scaled = source.size().scaled(size, Qt::KeepAspectRatio);
    const QRectF frame(QPointF((size.width() - scaled.width()) / 2.0,
                               (size.height() - scaled.height()) / 2.0), scaled);
    const auto framePoint = [&](const QPointF& point) {
        return frame.topLeft() + QPointF(point.x() * frame.width(), point.y() * frame.height());
    };
    QList<const Effect*> enabled;
    for (const auto& effect : project.effects) {
        if (time >= effect.start && time < effect.start + effect.length) {
            enabled.append(&effect);
        }
    }
    std::stable_sort(enabled.begin(), enabled.end(), [](const Effect* a, const Effect* b) {
        return a->track > b->track;
    });

    painter.save();
    for (const auto* item : enabled) {
        const auto& effect = *item;
        if (effect.kind != EffectKind::Zoom) {
            continue;
        }
        const double mix = effectMix(effect, time);
        const double zoom = 1 + (effect.zoom - 1) * mix;
        const QPointF center = framePoint(effectAnchor(project, effect, time));
        painter.translate(center);
        painter.scale(zoom, zoom);
        painter.translate(-center);
    }
    painter.drawImage(frame, source);
    const QTransform zoomTransform = painter.transform();
    painter.restore();

    for (const auto* item : enabled) {
        const auto& effect = *item;
        const double mix = effectMix(effect, time);
        const double presence = effect.animation == 0 ? 1.0
            : std::clamp(0.35 + 0.65 * mix, 0.0, 1.0);
        switch (effect.kind) {
        case EffectKind::Zoom:
            break;
        case EffectKind::Circle: {
            const QPointF center = zoomTransform.map(framePoint(cursorPoint(project, effect, time)));
            const double radius = std::max(8.0, size.height() * effect.radius);
            QPainterPath shade;
            shade.addRect(QRectF(result.rect()));
            shade.addEllipse(center, radius, radius);
            painter.fillPath(shade, QColor(0, 0, 0, qRound(150 * presence)));
            painter.setPen(QPen(QColor(255, 255, 255, qRound(235 * presence)),
                                std::max(2.0, radius / 16)));
            painter.setBrush(Qt::NoBrush);
            painter.drawEllipse(center, radius, radius);
            painter.setPen(QPen(QColor(255, 214, 120, qRound(200 * presence)), 2));
            painter.drawEllipse(center, radius * 0.72, radius * 0.72);
            break;
        }
        case EffectKind::Key: {
            qint64 age = -1;
            qint64 visibleMs = 0;
            QString keyLabel;
            if (!keyEventAge(project, effect, time, age, visibleMs, keyLabel)) {
                break;
            }
            const QPointF base(std::clamp(0.5 + effect.offset.x(), 0.0, 1.0),
                               std::clamp(0.86 + effect.offset.y(), 0.0, 1.0));
            const QPointF center = zoomTransform.map(framePoint(base));
            double pop = 1.0;
            double alpha = presence;
            if (age >= 0) {
                const double progress = std::clamp(age / double(std::max<qint64>(1, visibleMs)),
                                                   0.0, 1.0);
                pop = 0.88 + 0.12 * std::min(1.0, progress * 6.0);
                alpha *= std::min(1.0, (1.0 - progress) * 3.0);
            }
            QFont font;
            font.setPixelSize(std::max(20, int(size.height() * 0.065)));
            font.setBold(true);
            painter.setFont(font);
            const double pad = std::max(18, int(size.height() * 0.035));
            const double keyHeight = std::max(64.0, double(size.height()) * 0.14);
            const double keyWidth = keyLabel.isEmpty()
                ? keyHeight
                : std::max(64.0, painter.fontMetrics().horizontalAdvance(keyLabel) + pad * 2);
            painter.save();
            painter.translate(center);
            painter.scale(pop, pop);
            painter.setOpacity(alpha);
            const QRectF cap(-keyWidth / 2.0, -keyHeight / 2.0, keyWidth, keyHeight);
            QPainterPath shadow;
            shadow.addRoundedRect(cap.translated(0, 8), 12, 12);
            painter.fillPath(shadow, QColor(0, 0, 0, 120));
            QLinearGradient side(0, cap.top(), 0, cap.bottom() + 8);
            side.setColorAt(0, QColor("#c8d2e2"));
            side.setColorAt(1, QColor("#8f9db3"));
            painter.setPen(Qt::NoPen);
            painter.setBrush(side);
            painter.drawRoundedRect(cap.translated(0, 5), 12, 12);
            QLinearGradient face(0, cap.top(), 0, cap.bottom());
            face.setColorAt(0, QColor("#ffffff"));
            face.setColorAt(0.55, QColor("#eef3fb"));
            face.setColorAt(1, QColor("#d7e0ed"));
            painter.setPen(QPen(QColor(255, 255, 255, 210), 1.5));
            painter.setBrush(face);
            painter.drawRoundedRect(cap, 12, 12);
            painter.setPen(QPen(QColor(255, 255, 255, 150), 1));
            painter.setBrush(Qt::NoBrush);
            painter.drawRoundedRect(cap.adjusted(4, 4, -4, -4), 9, 9);
            if (!keyLabel.isEmpty()) {
                painter.setPen(QColor("#1d2533"));
                painter.drawText(cap, Qt::AlignCenter, keyLabel);
            } else {
                // 没有记录具体按键名时画一个按键帽图标，而不是文字提示。
                const double cellW = std::max(7.0, keyWidth * 0.12);
                const double cellH = std::max(5.0, keyHeight * 0.10);
                const double gap = cellW * 0.35;
                const double totalW = 3 * cellW + 2 * gap;
                const double totalH = 2 * cellH + gap;
                const QPointF origin(-totalW / 2.0, -totalH / 2.0);
                painter.setPen(Qt::NoPen);
                painter.setBrush(QColor("#334155"));
                for (int row = 0; row < 2; ++row) {
                    for (int col = 0; col < 3; ++col) {
                        painter.drawRoundedRect(
                            QRectF(origin.x() + col * (cellW + gap), origin.y() + row * (cellH + gap),
                                   cellW, cellH), 2, 2);
                    }
                }
            }
            painter.restore();
            break;
        }
        case EffectKind::Mosaic: {
            const QPointF center = zoomTransform.map(framePoint(cursorPoint(project, effect, time)));
            const double radius = std::max(8.0, size.height() * effect.radius);
            const QRect region = QRectF(center.x() - radius, center.y() - radius,
                                        radius * 2, radius * 2)
                                     .toAlignedRect().intersected(result.rect());
            if (region.isEmpty()) {
                break;
            }
            const int block = std::max(3, int(size.height() * effect.blockSize));
            const int smallWidth = std::max(1, region.width() / block);
            const int smallHeight = std::max(1, region.height() / block);
            const QImage patch = result.copy(region);
            const QImage pixel = patch.scaled(smallWidth, smallHeight, Qt::IgnoreAspectRatio,
                                              Qt::FastTransformation)
                                     .scaled(region.size(), Qt::IgnoreAspectRatio,
                                             Qt::FastTransformation);
            painter.save();
            painter.setOpacity(presence);
            QPainterPath clip;
            clip.addEllipse(center, radius, radius);
            painter.setClipPath(clip);
            painter.drawImage(region.topLeft(), pixel);
            painter.restore();
            painter.setPen(QPen(QColor(255, 255, 255, qRound(180 * presence)), 2));
            painter.setBrush(Qt::NoBrush);
            painter.drawEllipse(center, radius, radius);
            break;
        }
        case EffectKind::Flash: {
            EffectClick click;
            const QPointF clickAnchor = clickedPoint(project, effect, time, click);
            const QPointF anchor = followsMouse(effect.kind)
                ? cursorPoint(project, effect, time)
                : clickAnchor;
            const QPointF center = zoomTransform.map(framePoint(anchor));
            const qint64 elapsed = time - effect.start;
            double progress = 0.0;
            bool active = true;
            if (click.hasEvents) {
                if (click.age < 0 || click.age > effect.animation) {
                    active = false;
                } else {
                    progress = std::clamp(click.age / double(std::max<qint64>(1, effect.animation)),
                                          0.0, 1.0);
                }
            } else {
                const qint64 period = std::max<qint64>(350, effect.animation);
                progress = (elapsed % period) / double(period);
            }
            if (!active) {
                break;
            }
            const double baseRadius = std::max(24.0, size.height() * effect.radius);
            const double radius = baseRadius * (0.55 + progress * 1.15);
            const double alpha = (1.0 - progress) * presence;
            QRadialGradient glow(center, radius * 1.6);
            glow.setColorAt(0, QColor(255, 255, 240, qRound(230 * alpha)));
            glow.setColorAt(0.35, QColor(255, 220, 120, qRound(170 * alpha)));
            glow.setColorAt(1, QColor(255, 170, 60, 0));
            painter.setPen(Qt::NoPen);
            painter.setBrush(glow);
            painter.drawEllipse(center, radius * 1.6, radius * 1.6);
            const double core = baseRadius * (0.32 + 0.18 * progress);
            painter.setBrush(QColor(255, 252, 235, qRound(210 * alpha * (1.0 - progress * 0.7))));
            painter.drawEllipse(center, core, core);
            painter.setBrush(Qt::NoBrush);
            for (int ring = 0; ring < 3; ++ring) {
                const double r = radius * (0.55 + ring * 0.32);
                const double ringAlpha = alpha * (1.0 - ring * 0.22);
                painter.setPen(QPen(QColor(255, 232, 155, qRound(240 * ringAlpha)),
                                    std::max(2.5, baseRadius * 0.075 - ring * 1.2)));
                painter.drawEllipse(center, r, r);
            }
            painter.setPen(QPen(QColor(255, 245, 200, qRound(210 * alpha)),
                                std::max(2.0, baseRadius * 0.045)));
            const double arm = radius * 1.15;
            painter.drawLine(QPointF(center.x() - arm, center.y()),
                             QPointF(center.x() + arm, center.y()));
            painter.drawLine(QPointF(center.x(), center.y() - arm),
                             QPointF(center.x(), center.y() + arm));
            break;
        }
        case EffectKind::Label: {
            const QPointF base(std::clamp(0.5 + effect.offset.x(), 0.0, 1.0),
                               std::clamp(0.5 + effect.offset.y(), 0.0, 1.0));
            const QPointF center = zoomTransform.map(framePoint(base));
            QFont font;
            font.setPixelSize(std::max(16, int(size.height() * 0.055
                                               * std::max(0.3, effect.zoom))));
            font.setBold(true);
            painter.setFont(font);
            auto text = effect.text.isEmpty() ? QObject::tr("文字标注") : effect.text;
            text = painter.fontMetrics().elidedText(text, Qt::ElideRight,
                                                    int(size.width() * 0.78));
            const int padX = std::max(14, int(size.height() * 0.035));
            const double w = painter.fontMetrics().horizontalAdvance(text) + padX * 2;
            const double h = painter.fontMetrics().height() + 20;
            const QRectF box(center.x() - w / 2.0, center.y() - h / 2.0, w, h);
            painter.save();
            painter.setOpacity(presence);
            QPainterPath shadow;
            shadow.addRoundedRect(box.translated(0, 4), 10, 10);
            painter.fillPath(shadow, QColor(0, 0, 0, 95));
            painter.setPen(QPen(QColor(255, 255, 255, 90), 1));
            painter.setBrush(QColor(15, 21, 31, 200));
            painter.drawRoundedRect(box, 10, 10);
            painter.setPen(QColor("#f7fbff"));
            painter.drawText(box, Qt::AlignCenter, text);
            painter.restore();
            break;
        }
        }
    }
    painter.end();
    return result;
}

const QString effectMime = QStringLiteral("application/x-hydrocap-effect");
const QString assetMime = QStringLiteral("application/x-hydrocap-asset");

class Library final : public QListWidget {
public:
    explicit Library(QString type, QWidget* parent = nullptr)
        : QListWidget(parent), m_type(std::move(type))
    {
        setDragEnabled(true);
        setUniformItemSizes(true);
    }

protected:
    void startDrag(Qt::DropActions) override
    {
        if (!currentItem()) {
            return;
        }
        QDrag drag(this);
        auto* mime = new QMimeData;
        mime->setData(m_type, currentItem()->data(Qt::UserRole).toString().toUtf8());
        drag.setMimeData(mime);
        drag.exec(Qt::CopyAction);
    }
private:
    QString m_type;
};

QString assetMetaText(const Asset& asset)
{
    QStringList parts;
    parts << (asset.image ? QObject::tr("图片") : QObject::tr("视频"));
    if (asset.videoSize.isValid()) {
        parts << QStringLiteral("%1×%2").arg(asset.videoSize.width()).arg(asset.videoSize.height());
    }
    if (asset.image) {
        parts << QObject::tr("静态");
    } else {
        parts << QObject::tr("%1 秒").arg(seconds(asset.length));
    }
    if (asset.audio) {
        parts << QObject::tr("含音频");
    }
    return parts.join(QStringLiteral(" · "));
}

class EffectDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex&) const override
    {
        return {option.rect.width(), 72};
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override
    {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);
        const QPalette& pal = option.palette;
        const QColor base = pal.color(QPalette::Base);
        const QColor window = pal.color(QPalette::Window);
        const QColor text = pal.color(QPalette::Text);
        const QColor highlight = pal.color(QPalette::Highlight);
        const QColor cardBase = mixColor(base, window, 0.25);
        const QColor border = mixColor(base, text, 0.20);
        const QColor muted = mixColor(text, base, 0.42);
        const QRectF card = QRectF(option.rect).adjusted(4, 3, -4, -3);
        const bool hovered = option.state & QStyle::State_MouseOver;
        const bool selected = option.state & QStyle::State_Selected;
        painter->fillRect(QRectF(option.rect), base);
        painter->setPen(QPen(selected ? highlight : border, selected ? 1.5 : 1.0));
        painter->setBrush(selected ? mixColor(cardBase, highlight, 0.22)
                                   : (hovered ? mixColor(cardBase, highlight, 0.10) : cardBase));
        painter->drawRoundedRect(card, 8, 8);
        const auto kind = static_cast<EffectKind>(index.data(Qt::UserRole).toInt());
        const QRectF icon(card.left() + 10, card.top() + (card.height() - 38) / 2, 38, 38);
        painter->setPen(QPen(selected ? highlight : mixColor(base, text, 0.24), 1));
        painter->setBrush(mixColor(base, text, selected ? 0.09 : 0.05));
        painter->drawRoundedRect(icon, 10, 10);
        painter->setPen(QPen(selected ? highlight : mixColor(text, base, 0.10), 1.8));
        painter->setBrush(Qt::NoBrush);
        const QPointF c = icon.center();
        switch (kind) {
        case EffectKind::Zoom:
            painter->drawEllipse(c + QPointF(-2, -2), 7, 7);
            painter->drawLine(c + QPointF(3, 3), c + QPointF(10, 10));
            break;
        case EffectKind::Circle:
            painter->drawEllipse(c, 10, 10);
            painter->drawEllipse(c, 4, 4);
            break;
        case EffectKind::Key:
            painter->drawRoundedRect(QRectF(c.x() - 11, c.y() - 8, 22, 16), 4, 4);
            painter->drawLine(c + QPointF(-5, 1), c + QPointF(5, 1));
            break;
        case EffectKind::Mosaic:
            for (int row = 0; row < 2; ++row) {
                for (int column = 0; column < 2; ++column) {
                    const QRectF square(c.x() - 10 + column * 11, c.y() - 10 + row * 11, 9, 9);
                    painter->drawRect(square);
                }
            }
            break;
        case EffectKind::Flash:
            for (int ray = 0; ray < 8; ++ray) {
                const double angle = ray * 3.14159265358979323846 / 4;
                painter->drawLine(c + QPointF(4 * std::cos(angle), 4 * std::sin(angle)),
                                  c + QPointF(11 * std::cos(angle), 11 * std::sin(angle)));
            }
            painter->drawEllipse(c, 3, 3);
            break;
        case EffectKind::Label: {
            QFont glyph = option.font;
            glyph.setBold(true);
            glyph.setPixelSize(20);
            painter->setFont(glyph);
            painter->drawText(icon, Qt::AlignCenter, QStringLiteral("T"));
            break;
        }
        }
        QFont title = option.font;
        title.setBold(true);
        title.setPixelSize(13);
        painter->setFont(title);
        painter->setPen(text);
        const double textLeft = icon.right() + 10;
        const double textWidth = std::max(10.0, card.right() - textLeft - 8);
        painter->drawText(QRectF(textLeft, card.top() + 6, textWidth, 20),
                          Qt::AlignLeft | Qt::AlignVCenter, index.data(Qt::DisplayRole).toString());
        QFont description = option.font;
        description.setPixelSize(11);
        painter->setFont(description);
        painter->setPen(muted);
        painter->drawText(QRectF(textLeft, card.top() + 27, textWidth, card.height() - 32),
                          Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap,
                          index.data(effectDescriptionRole).toString());
        painter->restore();
    }
};

class AssetDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex&) const override
    {
        return {option.rect.width(), 84};
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override
    {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);
        const QPalette& pal = option.palette;
        const QColor base = pal.color(QPalette::Base);
        const QColor window = pal.color(QPalette::Window);
        const QColor text = pal.color(QPalette::Text);
        const QColor highlight = pal.color(QPalette::Highlight);
        const QColor cardBase = mixColor(base, window, 0.20);
        const QColor border = mixColor(base, text, 0.18);
        const QColor muted = mixColor(text, base, 0.45);
        const QRectF card = QRectF(option.rect).adjusted(4, 3, -4, -3);
        const bool hovered = option.state & QStyle::State_MouseOver;
        const bool selected = option.state & QStyle::State_Selected;
        painter->fillRect(QRectF(option.rect), base);
        painter->setPen(QPen(selected ? highlight : border, selected ? 1.5 : 1.0));
        painter->setBrush(selected ? mixColor(cardBase, highlight, 0.22)
                                   : (hovered ? mixColor(cardBase, highlight, 0.10) : cardBase));
        painter->drawRoundedRect(card, 8, 8);
        const QRectF thumb(card.left() + 8, card.top() + (card.height() - 63) / 2, 112, 63);
        const QImage image = index.data(assetThumbRole).value<QImage>();
        if (image.isNull()) {
            QLinearGradient gradient(thumb.topLeft(), thumb.bottomRight());
            gradient.setColorAt(0, mixColor(base, text, 0.10));
            gradient.setColorAt(1, mixColor(base, text, 0.04));
            painter->setBrush(gradient);
            painter->setPen(QPen(border, 1));
            painter->drawRoundedRect(thumb, 6, 6);
            painter->setPen(QPen(muted, 1.6));
            painter->setBrush(Qt::NoBrush);
            const QPointF c = thumb.center();
            painter->drawRoundedRect(QRectF(c.x() - 17, c.y() - 12, 34, 24), 4, 4);
            painter->drawLine(c + QPointF(-9, -2), c + QPointF(9, -2));
            painter->drawLine(c + QPointF(-9, 4), c + QPointF(9, 4));
        } else {
            painter->setBrush(Qt::NoBrush);
            painter->setPen(QPen(mixColor(base, text, 0.25), 1));
            painter->drawRoundedRect(thumb, 6, 6);
            QPainterPath clip;
            clip.addRoundedRect(thumb, 6, 6);
            painter->setClipPath(clip);
            const QSize scaled = image.size().scaled(thumb.size().toSize(), Qt::KeepAspectRatioByExpanding);
            const QRectF target(QPointF(thumb.center().x() - scaled.width() / 2.0,
                                        thumb.center().y() - scaled.height() / 2.0), QSizeF(scaled));
            painter->drawImage(target, image);
            painter->setClipping(false);
        }
        const int kind = index.data(assetKindRole).toInt();
        if (kind == 2) {
            const QColor badgeBackground = mixColor(text, base, 0.15);
            const QColor badgeText = mixColor(base, text, 0.05);
            painter->setPen(Qt::NoPen);
            painter->setBrush(QColor(badgeBackground.red(), badgeBackground.green(),
                                     badgeBackground.blue(), 215));
            painter->drawRoundedRect(QRectF(thumb.left() + 5, thumb.top() + 5, 34, 18), 4, 4);
            painter->setPen(badgeText);
            QFont badge = option.font;
            badge.setPixelSize(10);
            painter->setFont(badge);
            painter->drawText(QRectF(thumb.left() + 5, thumb.top() + 5, 34, 18),
                              Qt::AlignCenter, QObject::tr("图片"));
        }
        QFont title = option.font;
        title.setBold(true);
        title.setPixelSize(13);
        painter->setFont(title);
        painter->setPen(text);
        const double textLeft = thumb.right() + 9;
        const double textWidth = std::max(10.0, card.right() - textLeft - 8);
        const QString name = painter->fontMetrics().elidedText(
            index.data(Qt::DisplayRole).toString(), Qt::ElideMiddle, int(textWidth));
        painter->drawText(QRectF(textLeft, card.top() + 12, textWidth, 20),
                          Qt::AlignLeft | Qt::AlignVCenter, name);
        QFont meta = option.font;
        meta.setPixelSize(11);
        painter->setFont(meta);
        painter->setPen(muted);
        painter->drawText(QRectF(textLeft, card.top() + 33, textWidth, 18),
                          Qt::AlignLeft | Qt::AlignVCenter,
                          painter->fontMetrics().elidedText(
                              index.data(assetMetaRole).toString(), Qt::ElideRight, int(textWidth)));
        painter->drawText(QRectF(textLeft, card.top() + 51, textWidth, 16),
                          Qt::AlignLeft | Qt::AlignVCenter,
                          painter->fontMetrics().elidedText(
                              index.data(Qt::UserRole).toString(), Qt::ElideMiddle, int(textWidth)));
        painter->restore();
    }
};

struct PreviewHandle {
    QPointF position;
    int kind{0}; // 0 = move, 1 = radius
};

class PreviewView final : public QLabel {
public:
    explicit PreviewView(QWidget* parent = nullptr) : QLabel(parent)
    {
        setAlignment(Qt::AlignCenter);
        setMouseTracking(true);
        setFocusPolicy(Qt::StrongFocus);
        setToolTip(tr("选中时间线上的效果后，可在预览上拖动调整位置；圆圈、马赛克和闪光效果可拖动圆点调整范围；滚轮调整倍率或范围；双击打开完整属性。"));
    }

    void setHandles(const QVector<PreviewHandle>& values)
    {
        handles = values;
        if (handles.isEmpty()) {
            // 拖动期间刷新预览会先清空再设置控制点，不能因此中断当前拖动。
            if (activeHandle < 0) {
                unsetCursor();
            }
        } else if (activeHandle >= handles.size()) {
            activeHandle = -1;
        }
        update();
    }

    std::function<void(int, const QPointF&)> onPressed;
    std::function<void(const QPointF&)> onMoved;
    std::function<void()> onReleased;
    std::function<void(int)> onWheel;
    std::function<void()> onDoubleClicked;

protected:
    void paintEvent(QPaintEvent* event) override
    {
        QLabel::paintEvent(event);
        if (handles.isEmpty() || pixmap().isNull()) {
            return;
        }
        const QRectF frame = imageRect();
        if (frame.isEmpty()) {
            return;
        }
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        const QColor accent = palette().color(QPalette::Highlight);
        for (const auto& handle : handles) {
            const QPointF point = widgetPoint(handle.position, frame);
            if (handle.kind == 1) {
                painter.setPen(QPen(QColor(0, 0, 0, 90), 4));
                painter.setBrush(accent);
                painter.drawEllipse(point, 7, 7);
                painter.setPen(QPen(QColor(255, 255, 255, 230), 1.5));
                painter.setBrush(Qt::NoBrush);
                painter.drawEllipse(point, 7, 7);
            } else {
                painter.setPen(QPen(QColor(0, 0, 0, 90), 5));
                painter.setBrush(Qt::NoBrush);
                painter.drawEllipse(point, 11, 11);
                painter.setPen(QPen(QColor(255, 255, 255, 230), 2));
                painter.drawEllipse(point, 11, 11);
                painter.setPen(QPen(accent, 2));
                painter.drawLine(point + QPointF(-6, 0), point + QPointF(6, 0));
                painter.drawLine(point + QPointF(0, -6), point + QPointF(0, 6));
            }
        }
    }

    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton && !handles.isEmpty()) {
            const QRectF frame = imageRect();
            if (!frame.isEmpty() && frame.contains(event->position())) {
                int chosen = 0;
                for (int index = handles.size() - 1; index >= 0; --index) {
                    const QPointF handlePoint = widgetPoint(handles[index].position, frame);
                    const double distance = std::hypot(event->position().x() - handlePoint.x(),
                                                       event->position().y() - handlePoint.y());
                    if (distance <= (handles[index].kind == 1 ? 14.0 : 16.0)) {
                        chosen = index;
                        break;
                    }
                }
                activeHandle = chosen;
                dragKind = handles[chosen].kind;
                if (onPressed) {
                    onPressed(dragKind, normalized(event->position(), frame));
                }
                event->accept();
                return;
            }
        }
        QLabel::mousePressEvent(event);
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        const QRectF frame = imageRect();
        if (!frame.isEmpty() && (event->buttons() & Qt::LeftButton) && activeHandle >= 0) {
            if (onMoved) {
                onMoved(normalized(event->position(), frame));
            }
            event->accept();
            return;
        }
        if (!handles.isEmpty() && !frame.isEmpty()) {
            const QPointF point = event->position();
            if (frame.contains(point)) {
                bool radiusHandle = false;
                for (const auto& handle : handles) {
                    if (handle.kind != 1) {
                        continue;
                    }
                    const QPointF handlePoint = widgetPoint(handle.position, frame);
                    if (std::hypot(point.x() - handlePoint.x(), point.y() - handlePoint.y()) <= 14.0) {
                        radiusHandle = true;
                        break;
                    }
                }
                setCursor(radiusHandle ? Qt::SizeFDiagCursor : Qt::SizeAllCursor);
            } else {
                unsetCursor();
            }
        }
        QLabel::mouseMoveEvent(event);
    }

    void mouseReleaseEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton && activeHandle >= 0) {
            activeHandle = -1;
            if (onReleased) {
                onReleased();
            }
            event->accept();
            return;
        }
        QLabel::mouseReleaseEvent(event);
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton && !handles.isEmpty()
            && imageRect().contains(event->position())) {
            if (onDoubleClicked) {
                onDoubleClicked();
            }
            event->accept();
            return;
        }
        QLabel::mouseDoubleClickEvent(event);
    }

    void wheelEvent(QWheelEvent* event) override
    {
        if (!handles.isEmpty() && onWheel && event->angleDelta().y() != 0) {
            onWheel(event->angleDelta().y() > 0 ? 1 : -1);
            event->accept();
            return;
        }
        QLabel::wheelEvent(event);
    }

private:
    QRectF imageRect() const
    {
        const QPixmap current = pixmap();
        if (current.isNull() || width() <= 0 || height() <= 0) {
            return {};
        }
        const qreal ratio = current.devicePixelRatio() > 0 ? current.devicePixelRatio() : 1.0;
        const QSizeF logical(current.width() / ratio, current.height() / ratio);
        return QRectF(QPointF((width() - logical.width()) / 2.0,
                              (height() - logical.height()) / 2.0), logical);
    }

    static QPointF widgetPoint(const QPointF& normalized, const QRectF& frame)
    {
        return QPointF(frame.left() + normalized.x() * frame.width(),
                       frame.top() + normalized.y() * frame.height());
    }

    static QPointF normalized(const QPointF& point, const QRectF& frame)
    {
        return QPointF(std::clamp((point.x() - frame.left()) / frame.width(), 0.0, 1.0),
                       std::clamp((point.y() - frame.top()) / frame.height(), 0.0, 1.0));
    }

    QVector<PreviewHandle> handles;
    int activeHandle{-1};
    int dragKind{0};
};

class Timeline final : public QWidget {
public:
    enum class Tool { Select, Scissors };

    explicit Timeline(Project& project, QWidget* parent = nullptr)
        : QWidget(parent), project(project)
    {
        setAcceptDrops(true);
        setMouseTracking(true);
        setFixedHeight(top + rowHeight * 2);
        setFocusPolicy(Qt::StrongFocus);
        setToolTip(tr("右键轨道头可添加、重命名、移动或删除轨道；双击轨道头可重命名"));
        edgeTimer = new QTimer(this);
        edgeTimer->setInterval(30);
        connect(edgeTimer, &QTimer::timeout, this, [this] { autoEdgeScroll(); });
    }

    Project& project;
    qint64 position{0};
    qint64 rangeBegin{-1};
    qint64 rangeEnd{-1};
    int selectedEffect{-1};
    QSet<int> selectedClips;
    double pixelsPerSecond{86};
    QScrollArea* scroll{nullptr};
    QSlider* zoomSlider{nullptr};
    int activeVideoTrack{0};
    int activeTrack{0};
    Tool tool{Tool::Select};
    qint64 cutPreview{-1};
    int lastScroll{0};
    std::function<void(qint64)> seek;
    std::function<void()> stopPlayback;
    std::function<void(QString, qint64, int)> addMedia;
    std::function<qint64(const QString&)> mediaLength;
    std::function<bool(EffectKind, qint64, int)> addEffect;
    std::function<bool(const QVector<Effect>&)> addEffects;
    std::function<void(int)> editEffect;
    std::function<void()> changed;
    std::function<void()> removeSelection;
    std::function<void(qint64, int)> cutAt;
    std::function<void(int)> editClip;
    std::function<void()> finishTrim;

    int videoCount() const { return int(project.videoTracks.size()); }
    int totalRows() const { return videoCount() + int(project.tracks.size()); }
    bool isVideoRow(int row) const { return row >= 0 && row < videoCount(); }
    bool isEffectRow(int row) const { return row >= videoCount() && row < totalRows(); }
    int effectTrackAtRow(int row) const { return row - videoCount(); }
    int effectRow(int track) const { return videoCount() + track; }

    struct DropPreview {
        bool visible{false};
        bool effect{false};
        int kind{0};
        QString path;
        qint64 start{0};
        qint64 length{0};
        int track{0};
        QString title;
        QVector<Effect> effects;
    };

    void setTool(Tool value)
    {
        if (tool == value) {
            return;
        }
        tool = value;
        cutting = false;
        cutPreview = -1;
        scrub = false;
        draggedClip = -1;
        draggingClip = false;
        draggingEffect = false;
        if (edgeTimer) {
            edgeTimer->stop();
        }
        hoverEffect = -1;
        hoverClip = -1;
        hoverEdge = 0;
        unsetCursor();
        update();
    }

    bool isScrubbing() const { return scrub; }
    bool isDragging() const { return draggingClip || draggingEffect; }

    void resetHover()
    {
        hoverEffect = -1;
        hoverClip = -1;
        hoverEdge = 0;
        update();
    }

    int x(qint64 time) const
    {
        const qint64 pixels = gutter + qRound64(time * pixelsPerSecond / 1000.0);
        return int(std::clamp<qint64>(pixels, 0, 20'000'000));
    }

    qint64 timeAt(double point) const
    {
        return std::max<qint64>(0, qRound64((point - gutter) * 1000.0 / pixelsPerSecond));
    }

    int clipAt(qint64 time) const
    {
        return project.clipIndexAt(time);
    }

    void addTrack()
    {
        int number = int(project.tracks.size()) + 1;
        QString name;
        do {
            name = tr("效果 %1").arg(number++);
        } while (project.tracks.contains(name));
        project.tracks.append(name);
        activeTrack = int(project.tracks.size()) - 1;
        changed();
        if (scroll) {
            scroll->ensureVisible(headerOffset() + gutter, top + effectRow(activeTrack) * rowHeight,
                                  0, rowHeight);
        }
    }

    void addVideoTrack()
    {
        int number = int(project.videoTracks.size()) + 1;
        QString name;
        do {
            name = tr("视频 %1").arg(number++);
        } while (project.videoTracks.contains(name));
        project.videoTracks.append(name);
        activeVideoTrack = int(project.videoTracks.size()) - 1;
        changed();
        if (scroll) {
            scroll->ensureVisible(headerOffset() + gutter, top + activeVideoTrack * rowHeight,
                                  0, rowHeight);
        }
    }

    void renameVideoTrack(int track)
    {
        if (track < 0 || track >= project.videoTracks.size()) {
            return;
        }
        bool accepted = false;
        const QString name = QInputDialog::getText(this, tr("重命名视频轨道"),
            tr("名称"), QLineEdit::Normal, project.videoTracks[track], &accepted).trimmed();
        if (accepted && !name.isEmpty()) {
            project.videoTracks[track] = name;
            changed();
        }
    }

    void removeVideoTrack(int track)
    {
        if (track < 0 || track >= project.videoTracks.size() || project.videoTracks.size() <= 1) {
            return;
        }
        const auto count = std::count_if(project.clips.begin(), project.clips.end(),
            [track](const Clip& clip) { return clip.track == track; });
        if (count > 0) {
            const auto answer = QMessageBox::question(this, tr("删除视频轨道"),
                tr("轨道“%1”上有 %2 个片段，删除轨道会一并删除这些片段。")
                    .arg(project.videoTracks[track]).arg(count),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (answer != QMessageBox::Yes) {
                return;
            }
        }
        for (int i = project.clips.size() - 1; i >= 0; --i) {
            if (project.clips[i].track == track) {
                project.clips.removeAt(i);
            } else if (project.clips[i].track > track) {
                --project.clips[i].track;
            }
        }
        project.videoTracks.removeAt(track);
        selectedClips.clear();
        if (track < activeVideoTrack) {
            --activeVideoTrack;
        } else if (track == activeVideoTrack) {
            activeVideoTrack = std::min(track, int(project.videoTracks.size()) - 1);
        }
        activeVideoTrack = std::clamp(activeVideoTrack, 0,
                                      int(project.videoTracks.size()) - 1);
        resetHover();
        if (finishTrim) {
            finishTrim();
        }
        changed();
    }

    void moveVideoTrack(int from, int to)
    {
        if (from < 0 || to < 0 || from >= project.videoTracks.size()
            || to >= project.videoTracks.size() || from == to) {
            return;
        }
        project.videoTracks.swapItemsAt(from, to);
        for (auto& clip : project.clips) {
            if (clip.track == from) {
                clip.track = to;
            } else if (clip.track == to) {
                clip.track = from;
            }
        }
        activeVideoTrack = to;
        resetHover();
        changed();
    }

    void renameTrack(int track)
    {
        if (track < 0 || track >= project.tracks.size()) {
            return;
        }
        bool accepted = false;
        const QString name = QInputDialog::getText(this, tr("重命名轨道"),
            tr("名称"), QLineEdit::Normal, project.tracks[track], &accepted).trimmed();
        if (accepted && !name.isEmpty()) {
            project.tracks[track] = name;
            changed();
        }
    }

    void removeTrack(int track)
    {
        if (track < 0 || track >= project.tracks.size() || project.tracks.size() <= 1) {
            return;
        }
        const QList<Effect> effects = std::as_const(project.effects);
        const auto count = std::count_if(effects.begin(), effects.end(),
            [track](const Effect& effect) { return effect.track == track; });
        if (count > 0) {
            const auto answer = QMessageBox::question(this, tr("删除轨道"),
                tr("轨道“%1”上有 %2 个效果，删除轨道会一并删除这些效果。").arg(project.tracks[track]).arg(count),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (answer != QMessageBox::Yes) {
                return;
            }
        }
        for (int i = project.effects.size() - 1; i >= 0; --i) {
            if (project.effects[i].track == track) {
                project.effects.removeAt(i);
            } else if (project.effects[i].track > track) {
                --project.effects[i].track;
            }
        }
        project.tracks.removeAt(track);
        selectedEffect = -1;
        if (track < activeTrack) {
            --activeTrack;
        } else if (track == activeTrack) {
            activeTrack = std::min(track, int(project.tracks.size()) - 1);
        }
        activeTrack = std::clamp(activeTrack, 0, int(project.tracks.size()) - 1);
        resetHover();
        changed();
    }

    void setZoom(int value, double anchorContentX)
    {
        if (value == pixelsPerSecond) {
            if (zoomSlider && zoomSlider->value() != value) {
                const QSignalBlocker blocker(zoomSlider);
                zoomSlider->setValue(value);
            }
            return;
        }
        const int generation = ++zoomGeneration;
        qint64 anchor = 0;
        double viewportX = 0;
        if (scroll) {
            const double clampedX = std::max(anchorContentX, double(headerOffset() + gutter));
            anchor = timeAt(clampedX);
            viewportX = x(anchor) - headerOffset();
        }
        pixelsPerSecond = value;
        updateGeometryForDuration();
        if (scroll) {
            auto* bar = scroll->horizontalScrollBar();
            bar->setValue(qRound(x(anchor) - viewportX));
            // The scroll area updates its scrollbar range on the next layout pass; restore the
            // intended offset then so zooming keeps the time under the cursor fixed. The
            // generation check makes rapid wheel/slider zooms keep only the latest anchor.
            QTimer::singleShot(0, this, [this, anchor, viewportX, generation] {
                if (!scroll || generation != zoomGeneration) {
                    return;
                }
                scroll->horizontalScrollBar()->setValue(qRound(x(anchor) - viewportX));
            });
        }
        if (zoomSlider && zoomSlider->value() != value) {
            const QSignalBlocker blocker(zoomSlider);
            zoomSlider->setValue(value);
        }
    }

    qint64 previewEnd() const
    {
        if (!dropPreview.visible) {
            return 0;
        }
        qint64 end = dropPreview.start + dropPreview.length;
        for (const auto& effect : dropPreview.effects) {
            end = std::max(end, effect.start + effect.length);
        }
        return end;
    }

    qint64 contentDuration() const
    {
        qint64 duration = project.duration();
        if (dropPreview.visible) {
            duration = std::max(duration, previewEnd());
        }
        return std::min<qint64>(duration, 24 * 3600000);
    }

    void updateGeometryForDuration()
    {
        const qint64 duration = contentDuration();
        const qint64 content = qint64(gutter) + qRound64(duration * pixelsPerSecond / 1000.0) + 80;
        setMinimumWidth(int(std::clamp<qint64>(std::max<qint64>(680, content), 680, 20'000'000)));
        setFixedHeight(top + rowHeight * totalRows());
        if (scroll) {
            const int bar = scroll->horizontalScrollBar()->sizeHint().height();
            const int desired = height() + bar + 2;
            const int available = std::max(140, scroll->window()->height() - 340);
            scroll->setFixedHeight(std::min(desired, available));
        }
        update();
    }

    qint64 tickStep() const
    {
        static constexpr qint64 steps[] = {20, 50, 100, 200, 500, 1000, 2000, 5000, 10000, 15000,
                                           30000, 60000, 120000, 300000, 600000, 1800000, 3600000,
                                           7200000, 21600000, 86400000};
        for (const qint64 step : steps) {
            if (step * pixelsPerSecond / 1000.0 >= 80.0) {
                return step;
            }
        }
        return 86400000;
    }

    QString tickLabel(qint64 time, qint64 step) const
    {
        const QString text = clockText(time);
        if (step >= 1000) {
            return text.left(5);
        }
        if (step >= 100) {
            return text.left(7);
        }
        if (step >= 50) {
            return text.left(8);
        }
        return text;
    }

protected:
    void paintEvent(QPaintEvent* event) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QPalette& pal = palette();
        const QColor base = pal.color(QPalette::Base);
        const QColor text = pal.color(QPalette::Text);
        const QColor highlight = pal.color(QPalette::Highlight);
        const QColor rowEven = base;
        const QColor rowOdd = mixColor(base, text, 0.035);
        const QColor gridMinor = mixColor(base, text, 0.12);
        const QColor gridMajor = mixColor(base, text, 0.22);
        const QColor tickText = mixColor(text, base, 0.10);
        const QColor headerBase = mixColor(base, text, 0.06);
        const QColor headerActive = mixColor(base, highlight, 0.28);
        const QColor labelBackground = mixColor(base, text, 0.90);
        const QColor labelText = mixColor(base, text, 0.04);
        const QColor previewOutline = mixColor(base, text, 0.78);
        p.fillRect(event->rect(), base);
        QStringList labels = project.videoTracks + project.tracks;
        const int contentBottom = top + rowHeight * labels.size();
        for (int row = 0; row < labels.size(); ++row) {
            const int y = top + row * rowHeight;
            p.fillRect(QRect(gutter, y, width() - gutter, rowHeight - 1),
                       row % 2 ? rowOdd : rowEven);
        }
        const qint64 step = tickStep();
        const qint64 minor = step / 5;
        const qint64 duration = contentDuration();
        const int visibleLeft = std::max(event->rect().left(), headerOffset() + gutter);
        const int visibleRight = std::min(event->rect().right(), x(duration));
        if (minor >= 20 && minor * pixelsPerSecond / 1000.0 >= 8.0) {
            p.setPen(gridMinor);
            for (qint64 t = timeAt(visibleLeft) / minor * minor; x(t) <= visibleRight; t += minor) {
                p.drawLine(x(t), top, x(t), contentBottom);
            }
        }
        for (qint64 t = timeAt(visibleLeft) / step * step; x(t) <= visibleRight; t += step) {
            p.setPen(gridMajor);
            p.drawLine(x(t), top - 6, x(t), contentBottom);
            p.setPen(tickText);
            p.drawText(x(t) + 4, 17, tickLabel(t, step));
        }
        if (rangeBegin >= 0 && rangeEnd > rangeBegin) {
            QColor selection = highlight;
            selection.setAlpha(60);
            p.fillRect(QRect(x(rangeBegin), top, x(rangeEnd) - x(rangeBegin), contentBottom - top),
                       selection);
        }
        const auto block = [&](QRect rect, const QString& title, QColor color, bool selected,
                               bool hovered, int edge) {
            if (hovered) {
                color = color.lighter(selected ? 125 : 155);
            }
            const QColor outline = selected ? (hovered ? QColor("#ffffff") : QColor("#cfe8ff"))
                : hovered ? QColor("#e6f6ff") : color.lighter(135);
            p.setPen(QPen(outline, selected || hovered ? 2 : 1));
            p.setBrush(color);
            p.drawRoundedRect(rect.adjusted(1, 2, -1, -2), 5, 5);
            const QRect body = rect.adjusted(2, 4, -2, -4);
            if (hovered || selected) {
                const bool wide = body.width() >= 18;
                for (int side : {-1, 1}) {
                    const bool active = hovered && edge == side;
                    const int thickness = wide ? (active ? 7 : 4) : (active ? 3 : 1);
                    const int xPos = side < 0 ? rect.left() + 2
                                              : rect.right() - 2 - thickness + 1;
                    const QRectF grip(xPos, rect.top() + 6, thickness, rect.height() - 12);
                    p.setPen(active ? QPen(QColor("#ffffff"), 1) : Qt::NoPen);
                    p.setBrush(active ? QColor("#ffd166") : QColor(224, 240, 255, 190));
                    p.drawRoundedRect(grip, 2, 2);
                }
                if (hovered && edge != 0 && wide) {
                    const int arrowX = edge < 0 ? body.left() + 12 : body.right() - 12;
                    const int direction = edge < 0 ? 1 : -1;
                    p.setPen(QPen(QColor("#ffffff"), 2));
                    p.drawLine(arrowX, body.center().y(), arrowX + direction * 6, body.center().y());
                    p.drawLine(arrowX + direction * 2, body.center().y() - 4,
                               arrowX + direction * 6, body.center().y());
                    p.drawLine(arrowX + direction * 2, body.center().y() + 4,
                               arrowX + direction * 6, body.center().y());
                }
            }
            if (body.width() > 18) {
                p.setPen(QColor("#ffffff"));
                p.drawText(rect.adjusted(10, 0, -8, 0), Qt::AlignVCenter,
                           p.fontMetrics().elidedText(title, Qt::ElideRight, rect.width() - 19));
            }
        };
        for (int i = 0; i < project.clips.size(); ++i) {
            const auto& clip = project.clips[i];
            const QString title = clip.slices.size() == 1
                ? QFileInfo(clip.slices.front().asset.path).fileName()
                : tr("合并素材 · %1 段").arg(clip.slices.size());
            const bool hovered = hoverClip == i;
            const int clipRow = clip.track;
            block(blockRect(clip.start, clip.length(), clipRow),
                  title, QColor("#245d80"), selectedClips.contains(i), hovered,
                  hovered ? hoverEdge : 0);
            qint64 sliceStart = clip.start;
            for (const auto& slice : clip.slices) {
                const auto marker = [&](qint64 ms, const QColor& color, int y) {
                    if (ms >= slice.in && ms < slice.in + slice.length) {
                        p.fillRect(x(sliceStart + ms - slice.in), y, 2, 7, color);
                    }
                };
                const int markerY = top + clipRow * rowHeight;
                for (const auto& click : slice.asset.clicks) {
                    marker(click.time, QColor("#efbd69"), markerY + rowHeight - 19);
                }
                for (const auto& key : slice.asset.keys) {
                    marker(key.time, QColor("#72dbb2"), markerY + rowHeight - 10);
                }
                sliceStart += slice.length;
            }
        }

        for (int i = 0; i < project.effects.size(); ++i) {
            const auto& effect = project.effects[i];
            const int row = effectRow(effect.track);
            const bool hovered = hoverEffect == i;
            block(blockRect(effect.start, effect.length, row),
                  effectName(effect.kind), effectColor(effect.kind), selectedEffect == i, hovered,
                  hovered ? hoverEdge : 0);
        }
        if (dropPreview.visible) {
            const auto drawPreview = [&](const Effect& effect) {
                const bool newTrack = effect.track >= project.tracks.size();
                int row = effectRow(effect.track);
                if (newTrack) {
                    // 预览时不为新轨道改变布局高度，暂画在最后一条已有轨道上。
                    row = effectRow(std::max(0, int(project.tracks.size()) - 1));
                }
                if (row < 0) {
                    return;
                }
                p.save();
                p.setOpacity(newTrack ? 0.42 : 0.62);
                block(blockRect(effect.start, effect.length, row),
                      (newTrack ? tr("新轨道 · ") : QString()) + effectName(effect.kind)
                          + QStringLiteral(" · 放置预览"),
                      effectColor(effect.kind), false, false, 0);
                p.restore();
                p.setBrush(Qt::NoBrush);
                QPen previewPen(previewOutline, 2, Qt::DashLine);
                previewPen.setDashPattern({6, 4});
                p.setPen(previewPen);
                p.drawRoundedRect(blockRect(effect.start, effect.length, row)
                                      .adjusted(1, 2, -1, -2), 5, 5);
            };
            if (dropPreview.effect && !dropPreview.effects.isEmpty()) {
                for (const auto& effect : dropPreview.effects) {
                    drawPreview(effect);
                }
            } else {
                const int row = dropPreviewRow();
                if (row >= 0) {
                    p.save();
                    p.setOpacity(0.62);
                    block(blockRect(dropPreview.start, dropPreview.length, row),
                          dropPreview.title, QColor("#245d80"), false, false, 0);
                    p.restore();
                    p.setBrush(Qt::NoBrush);
                    QPen previewPen(previewOutline, 2, Qt::DashLine);
                    previewPen.setDashPattern({6, 4});
                    p.setPen(previewPen);
                    p.drawRoundedRect(blockRect(dropPreview.start, dropPreview.length, row)
                                          .adjusted(1, 2, -1, -2), 5, 5);
                }
            }
        }
        const int header = headerOffset();
        p.fillRect(QRect(header, 0, gutter, contentBottom), headerBase);
        for (int row = 0; row < labels.size(); ++row) {
            const int y = top + row * rowHeight;
            const bool active = (isVideoRow(row) && row == activeVideoTrack)
                || (isEffectRow(row) && effectTrackAtRow(row) == activeTrack);
            if (active) {
                p.fillRect(QRect(header, y, gutter, rowHeight - 1), headerActive);
            }
            p.setPen(text);
            const QString label = active ? QStringLiteral("▶ ") + labels[row] : labels[row];
            p.drawText(QRect(header + 10, y, gutter - 16, rowHeight), Qt::AlignVCenter,
                       p.fontMetrics().elidedText(label, Qt::ElideRight, gutter - 16));
        }
        p.save();
        p.setClipRect(QRect(header + gutter, 0, std::max(0, width() - header - gutter), height()));
        p.setPen(QPen(highlight, 2));
        p.drawLine(x(position), 0, x(position), contentBottom);
        p.fillRect(x(position) - 4, 0, 9, 7, highlight);
        p.restore();
        if (tool == Tool::Scissors && cutPreview >= 0) {
            const int cutX = x(cutPreview);
            const QPen glow(QColor(255, 202, 97, 55), 8);
            p.setPen(glow);
            p.drawLine(cutX, top, cutX, contentBottom);
            QPen cutPen(QColor("#ffca61"), 2, Qt::DashLine);
            cutPen.setDashPattern({6, 4});
            p.setPen(cutPen);
            p.drawLine(cutX, top, cutX, contentBottom);
            p.setPen(Qt::NoPen);
            p.setBrush(QColor("#ffca61"));
            QPolygonF marker;
            marker << QPointF(cutX - 6, 0) << QPointF(cutX + 6, 0) << QPointF(cutX, 10);
            p.drawPolygon(marker);
            const QString label = clockText(cutPreview);
            const int labelWidth = p.fontMetrics().horizontalAdvance(label) + 12;
            int labelLeft = cutX + 9;
            if (labelLeft + labelWidth > width()) {
                labelLeft = cutX - 9 - labelWidth;
            }
            const QRect labelRect(std::max(0, labelLeft), top + 2, labelWidth, 20);
            p.setPen(Qt::NoPen);
            p.setBrush(labelBackground);
            p.drawRoundedRect(labelRect, 3, 3);
            p.setPen(labelText);
            p.drawText(labelRect, Qt::AlignCenter, label);
        }
        const auto rangeLabel = [&](qint64 start, qint64 length, int y, const QColor& accent) {
            if (length <= 0) {
                return;
            }
            const QString text = clockText(start) + QStringLiteral(" – ") + clockText(start + length);
            const int labelWidth = p.fontMetrics().horizontalAdvance(text) + 12;
            const int minLeft = header + gutter + 2;
            const int left = std::clamp(x(start) + 4, minLeft,
                                        std::max(minLeft, width() - labelWidth - 2));
            const QRect labelBox(left, std::max(1, y), labelWidth, 18);
            p.setPen(QPen(accent, 1));
            p.setBrush(labelBackground);
            p.drawRoundedRect(labelBox, 3, 3);
            p.setPen(labelText);
            p.drawText(labelBox, Qt::AlignCenter, text);
        };
        if (draggedClip >= 0 && moved && draggedClip < project.clips.size()) {
            const auto& clip = project.clips[draggedClip];
            rangeLabel(clip.start, clip.length(), top + clip.track * rowHeight + 2, highlight);
        }
        if (draggingEffect && selectedEffect >= 0 && selectedEffect < project.effects.size()) {
            const auto& effect = project.effects[selectedEffect];
            rangeLabel(effect.start, effect.length,
                       top + effectRow(effect.track) * rowHeight + 2, highlight);
        }
        if (rangeBegin >= 0 && rangeEnd > rangeBegin) {
            rangeLabel(rangeBegin, rangeEnd - rangeBegin, top + 2, highlight);
        }
    }

    void wheelEvent(QWheelEvent* event) override
    {
        if (!scroll || !zoomSlider) {
            QWidget::wheelEvent(event);
            return;
        }
        auto* horizontal = scroll->horizontalScrollBar();
        auto* vertical = scroll->verticalScrollBar();
        const QPoint delta = event->pixelDelta().isNull() ? event->angleDelta() : event->pixelDelta();
        const int amount = delta.y() != 0 ? delta.y() : delta.x();
        if (event->modifiers() & Qt::ControlModifier) {
            const double multiplier = std::pow(1.20, amount / 120.0);
            const int value = std::clamp(qRound(zoomSlider->value() * multiplier),
                                         zoomSlider->minimum(), zoomSlider->maximum());
            setZoom(value, event->position().x());
        } else if (event->modifiers() & Qt::ShiftModifier || delta.x() != 0 || vertical->maximum() == 0) {
            horizontal->setValue(horizontal->value() - amount);
        } else {
            vertical->setValue(vertical->value() - amount);
        }
        event->accept();
    }

    void dragEnterEvent(QDragEnterEvent* event) override
    {
        const auto* mime = event->mimeData();
        dragActive = false;
        dragEffect = false;
        dragKind = -1;
        dragPath.clear();
        dragLength = 0;
        if (mime->hasFormat(effectMime)) {
            dragKind = mime->data(effectMime).toInt();
            dragEffect = true;
            dragActive = dragKind >= int(EffectKind::Zoom)
                && dragKind <= int(EffectKind::Label);
        } else if (mime->hasFormat(assetMime)) {
            dragPath = QString::fromUtf8(mime->data(assetMime));
            dragLength = mediaLength ? mediaLength(dragPath) : 0;
            dragActive = true;
        }
        if (dragActive) {
            updateDropPreview(event->position());
            event->acceptProposedAction();
        } else {
            event->ignore();
        }
    }

    void dragMoveEvent(QDragMoveEvent* event) override
    {
        if (!dragActive) {
            event->ignore();
            return;
        }
        updateEdgeScroll(event->position());
        if (updateDropPreview(event->position())) {
            event->acceptProposedAction();
        } else {
            event->ignore();
        }
        update();
    }

    void dragLeaveEvent(QDragLeaveEvent* event) override
    {
        clearDropPreview();
        QWidget::dragLeaveEvent(event);
    }

    void dropEvent(QDropEvent* event) override
    {
        if (!dragActive || !computeDropPreview(event->position())) {
            clearDropPreview();
            event->ignore();
            return;
        }
        bool accepted = false;
        if (dropPreview.effect) {
            const auto kind = static_cast<EffectKind>(dropPreview.kind);
            if (!dropPreview.effects.isEmpty()) {
                accepted = addEffects && addEffects(dropPreview.effects);
            } else {
                accepted = addEffect && addEffect(kind, dropPreview.start, dropPreview.track);
            }
        } else {
            if (addMedia) {
                addMedia(dropPreview.path, dropPreview.start, dropPreview.track);
            }
            accepted = true;
        }
        clearDropPreview();
        if (accepted) {
            event->acceptProposedAction();
        } else {
            event->ignore();
        }
    }

    void contextMenuEvent(QContextMenuEvent* event) override
    {
        const QPoint point = event->pos();
        const int row = rowAt(point);
        const int index = effectAt(point);
        QMenu menu(this);
        const qint64 at = timeAt(point.x());
        if (index >= 0) {
            selectedClips.clear();
            selectedEffect = index;
            activeTrack = project.effects[index].track;
            resetHover();
            update();
            menu.addAction(tr("在此剪开"), this, [this, at, row] { cutAt(at, row); });
            menu.addAction(tr("编辑效果…"), this, [this, index] { editEffect(index); });
            if (followsMouse(project.effects[index].kind)) {
                menu.addAction(project.effects[index].follow ? tr("取消跟随鼠标") : tr("跟随鼠标"),
                               this, [this, index] {
                    if (index < 0 || index >= project.effects.size()) {
                        return;
                    }
                    project.effects[index].follow = !project.effects[index].follow;
                    if (changed) {
                        changed();
                    }
                    update();
                });
            }
            if (index >= 0 && index < project.effects.size()) {
                auto* enterAction = menu.addAction(tr("开始动画"));
                enterAction->setCheckable(true);
                enterAction->setChecked(project.effects[index].enterAnimation);
                QObject::connect(enterAction, &QAction::triggered, this, [this, index](bool checked) {
                    if (index < 0 || index >= project.effects.size()) {
                        return;
                    }
                    project.effects[index].enterAnimation = checked;
                    if (changed) {
                        changed();
                    }
                    update();
                });
                auto* exitAction = menu.addAction(tr("退出动画"));
                exitAction->setCheckable(true);
                exitAction->setChecked(project.effects[index].exitAnimation);
                QObject::connect(exitAction, &QAction::triggered, this, [this, index](bool checked) {
                    if (index < 0 || index >= project.effects.size()) {
                        return;
                    }
                    project.effects[index].exitAnimation = checked;
                    if (changed) {
                        changed();
                    }
                    update();
                });
            }
            menu.addAction(tr("删除效果"), this, [this] { removeSelection(); });
        } else if (isVideoRow(row) && point.x() >= headerOffset() + gutter
                   && clipAtPoint(point) >= 0) {
            const int clip = clipAtPoint(point);
            selectedEffect = -1;
            if (!selectedClips.contains(clip)) {
                selectedClips = {clip};
            }
            resetHover();
            update();
            menu.addAction(tr("在此剪开"), this, [this, at, row] { cutAt(at, row); });
            menu.addAction(tr("编辑素材区间…"), this, [this, clip] { editClip(clip); });
            menu.addAction(tr("删除选中"), this, [this] { removeSelection(); });
        } else {
            menu.addAction(tr("添加视频轨道"), this, [this] { addVideoTrack(); });
            menu.addAction(tr("添加效果轨道"), this, [this] { addTrack(); });
            if (isVideoRow(row)) {
                const int track = row;
                menu.addAction(tr("重命名视频轨道…"), this,
                               [this, track] { renameVideoTrack(track); });
                menu.addAction(tr("上移视频轨道"), this,
                               [this, track] { moveVideoTrack(track, track - 1); })
                    ->setEnabled(track > 0);
                menu.addAction(tr("下移视频轨道"), this,
                               [this, track] { moveVideoTrack(track, track + 1); })
                    ->setEnabled(track + 1 < project.videoTracks.size());
                menu.addAction(tr("删除视频轨道"), this,
                               [this, track] { removeVideoTrack(track); })
                    ->setEnabled(project.videoTracks.size() > 1);
            } else if (isEffectRow(row)) {
                const int track = effectTrackAtRow(row);
                menu.addAction(tr("重命名轨道…"), this, [this, track] { renameTrack(track); });
                menu.addAction(tr("上移轨道"), this, [this, track] { moveTrack(track, track - 1); })
                    ->setEnabled(track > 0);
                menu.addAction(tr("下移轨道"), this, [this, track] { moveTrack(track, track + 1); })
                    ->setEnabled(track + 1 < project.tracks.size());
                menu.addAction(tr("删除轨道"), this, [this, track] { removeTrack(track); })
                    ->setEnabled(project.tracks.size() > 1);
            }
        }
        menu.exec(event->globalPos());
    }

    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() != Qt::LeftButton) {
            return;
        }
        if (stopPlayback) {
            stopPlayback();
        }
        press = event->position();
        moved = false;
        resizeSide = 0;
        scrub = false;
        draggedClip = -1;
        draggingClip = false;
        draggingEffect = false;
        cutting = false;
        hoverEffect = -1;
        hoverClip = -1;
        hoverEdge = 0;
        if (edgeTimer) {
            edgeTimer->stop();
        }
        const qint64 time = timeAt(press.x());
        const int row = rowAt(press);
        if (press.x() < headerOffset() + gutter) {
            if (isVideoRow(row)) {
                activeVideoTrack = row;
                update();
            } else if (isEffectRow(row)) {
                activeTrack = effectTrackAtRow(row);
                update();
            }
            return;
        }
        if (tool == Tool::Scissors) {
            if (row < 0 || row >= totalRows()) {
                scrub = true;
                seek(time);
                update();
                return;
            }
            cutting = true;
            cutPreview = time;
            setCursor(Qt::CrossCursor);
            update();
            return;
        }
        if (row < 0) {
            scrub = true;
            seek(time);
            update();
            return;
        }
        selectedEffect = -1;
        if (isVideoRow(row)) {
            activeVideoTrack = row;
            const int clip = clipAtPoint(press);
            if (clip < 0) {
                if (!(event->modifiers() & Qt::ControlModifier)) {
                    selectedClips.clear();
                }
                scrub = true;
                seek(time);
                update();
                return;
            }
            if (event->modifiers() & Qt::ControlModifier) {
                if (selectedClips.contains(clip)) {
                    selectedClips.remove(clip);
                } else {
                    selectedClips.insert(clip);
                }
            } else {
                selectedClips.clear();
                selectedClips.insert(clip);
            }
            if (selectedClips.contains(clip)) {
                draggedClip = clip;
                draggingClip = true;
                originalClip = project.clips[clip];
                resizeSide = edgeAt(press.x(), originalClip.start, originalClip.length());
            }
            if (changed) {
                changed();
            }
            update();
            return;
        } else if (isEffectRow(row)) {
            selectedClips.clear();
            activeTrack = effectTrackAtRow(row);
            selectedEffect = effectAt(press);
            if (selectedEffect >= 0) {
                original = project.effects[selectedEffect];
                resizeSide = edgeAt(press.x(), original.start, original.length);
                draggingEffect = true;
                if (changed) {
                    changed();
                }
                update();
                return;
            }
            scrub = true;
        } else {
            selectedClips.clear();
            scrub = true;
        }
        seek(time);
        update();
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        const auto point = event->position();
        if (!(event->buttons() & Qt::LeftButton)) {
            updateHover(point);
            return;
        }
        if (scrub) {
            updateEdgeScroll(point);
            seek(timeAt(point.x()));
            return;
        }
        if (tool == Tool::Scissors) {
            if (cutting) {
                updateEdgeScroll(point);
                const int row = rowAt(point);
                if (point.x() >= headerOffset() + gutter && row >= 0
                    && row < totalRows()) {
                    cutPreview = timeAt(point.x());
                    update();
                }
            }
            return;
        }
        if (!draggingClip && !draggingEffect) {
            return;
        }
        updateEdgeScroll(point);
        dragTo(point);
    }

    void mouseReleaseEvent(QMouseEvent* event) override
    {
        if (tool == Tool::Scissors && cutting) {
            cutting = false;
            const int row = rowAt(event->position());
            if (cutPreview >= 0 && row >= 0 && row < totalRows()) {
                cutAt(cutPreview, row);
            }
            if (edgeTimer) {
                edgeTimer->stop();
            }
            updateHover(event->position());
            return;
        }
        if (draggedClip >= 0 && moved) {
            finishTrim();
            seek(position);
        }
        draggedClip = -1;
        draggingClip = false;
        draggingEffect = false;
        scrub = false;
        resizeSide = 0;
        moved = false;
        if (edgeTimer) {
            edgeTimer->stop();
        }
        updateHover(event->position());
        if (changed) {
            changed();
        }
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override
    {
        if (tool == Tool::Scissors) {
            return;
        }
        const int effect = effectAt(event->position());
        if (effect >= 0) {
            editEffect(effect);
        } else if (event->position().x() < headerOffset() + gutter) {
            const int row = rowAt(event->position());
            if (isVideoRow(row)) {
                renameVideoTrack(row);
            } else if (isEffectRow(row)) {
                renameTrack(effectTrackAtRow(row));
            }
        } else if (isVideoRow(rowAt(event->position()))) {
            const int clip = clipAtPoint(event->position());
            if (clip >= 0) {
                editClip(clip);
            }
        }
    }

    void leaveEvent(QEvent* event) override
    {
        cutting = false;
        if (edgeTimer) {
            edgeTimer->stop();
        }
        if (hoverEffect >= 0 || hoverClip >= 0 || cutPreview >= 0) {
            hoverEffect = -1;
            hoverClip = -1;
            hoverEdge = 0;
            cutPreview = -1;
            update();
        }
        unsetCursor();
        QWidget::leaveEvent(event);
    }

private:
    int headerOffset() const { return scroll ? scroll->horizontalScrollBar()->value() : 0; }

    int rowAt(const QPointF& point) const
    {
        return point.y() < top ? -1 : int((point.y() - top) / rowHeight);
    }

    QRect blockRect(qint64 start, qint64 length, int row) const
    {
        const int left = x(start);
        const int right = std::max(left + 3, x(start + length));
        return QRect(left, top + row * rowHeight, right - left, rowHeight);
    }

    int clipAtPoint(const QPointF& point) const
    {
        const int row = rowAt(point);
        if (point.x() < headerOffset() + gutter || !isVideoRow(row)) {
            return -1;
        }
        for (int i = 0; i < project.clips.size(); ++i) {
            const auto& clip = project.clips[i];
            if (clip.track == row
                && blockRect(clip.start, clip.length(), row).contains(point.toPoint())) {
                return i;
            }
        }
        return -1;
    }

    int effectAt(const QPointF& point) const
    {
        if (point.x() < headerOffset() + gutter) {
            return -1;
        }
        const int row = rowAt(point);
        if (!isEffectRow(row)) {
            return -1;
        }
        const int track = effectTrackAtRow(row);
        for (int i = 0; i < project.effects.size(); ++i) {
            const auto& effect = project.effects[i];
            if (effect.track == track
                && blockRect(effect.start, effect.length, row).contains(point.toPoint())) {
                return i;
            }
        }
        return -1;
    }

    int edgeAt(double point, qint64 start, qint64 length) const
    {
        const int left = x(start);
        const int right = std::max(left + 3, x(start + length));
        const int width = right - left;
        if (width <= 4) {
            return 0;
        }
        const int edge = std::min(8, std::max(2, width / 4));
        if (width <= edge * 2) {
            return 0;
        }
        return std::abs(point - right) <= edge ? 1
            : std::abs(point - left) <= edge ? -1 : 0;
    }

    void updateHover(const QPointF& point)
    {
        if (tool == Tool::Scissors) {
            qint64 preview = -1;
            const int row = rowAt(point);
            if (point.x() >= headerOffset() + gutter && row >= 0 && row < totalRows()) {
                preview = timeAt(point.x());
            }
            setCursor(preview >= 0 ? Qt::CrossCursor : Qt::ArrowCursor);
            if (cutPreview != preview || hoverEffect != -1 || hoverClip != -1 || hoverEdge != 0) {
                cutPreview = preview;
                hoverEffect = -1;
                hoverClip = -1;
                hoverEdge = 0;
                update();
            }
            return;
        }
        cutPreview = -1;
        const int effect = effectAt(point);
        int clip = -1;
        int edge = 0;
        if (effect >= 0) {
            const auto& item = project.effects[effect];
            edge = edgeAt(point.x(), item.start, item.length);
            setCursor(edge ? Qt::SizeHorCursor : Qt::ArrowCursor);
        } else if (isVideoRow(rowAt(point)) && point.x() >= headerOffset() + gutter) {
            clip = clipAtPoint(point);
            if (clip >= 0) {
                const auto& item = project.clips[clip];
                edge = edgeAt(point.x(), item.start, item.length());
                setCursor(edge ? Qt::SizeHorCursor : Qt::ArrowCursor);
            } else {
                unsetCursor();
            }
        } else {
            unsetCursor();
        }
        if (hoverEffect != effect || hoverClip != clip || hoverEdge != edge) {
            hoverEffect = effect;
            hoverClip = clip;
            hoverEdge = edge;
            update();
        }
    }

    void dragTo(const QPointF& point)
    {
        const auto delta = qRound64((point.x() - press.x()) * 1000 / pixelsPerSecond);
        if (std::abs(point.x() - press.x()) < 3 && rowAt(point) == rowAt(press) && !moved) {
            return;
        }
        moved = true;
        if (draggingClip && draggedClip >= 0) {
            Clip candidate = originalClip;
            if (resizeSide == -1) {
                const auto length = originalClip.length();
                const auto minLength = std::min<qint64>(100, length);
                const auto extend = std::min(originalClip.slices.front().in, originalClip.start);
                const auto begin = std::clamp(delta, -extend, length - minLength);
                if (begin < 0) {
                    candidate.slices = originalClip.slices;
                    candidate.slices.first().in += begin;
                    candidate.slices.first().length -= begin;
                } else {
                    candidate.slices = section(originalClip, begin, length);
                }
                candidate.start = originalClip.start + begin;
            } else if (resizeSide == 1) {
                const auto length = originalClip.length();
                const auto minLength = std::min<qint64>(100, length);
                const auto last = originalClip.slices.back();
                const auto extend = std::max<qint64>(0, last.asset.length - last.in - last.length);
                const auto end = std::clamp(length + delta, minLength, length + extend);
                if (end > length) {
                    candidate.slices = originalClip.slices;
                    candidate.slices.last().length += end - length;
                } else {
                    candidate.slices = section(originalClip, 0, end);
                }
                candidate.start = originalClip.start;
            } else {
                const int targetRow = rowAt(point);
                const int targetTrack = isVideoRow(targetRow) ? targetRow : originalClip.track;
                qint64 left = 0;
                qint64 right = std::numeric_limits<qint64>::max();
                for (int i = 0; i < project.clips.size(); ++i) {
                    if (i == draggedClip) {
                        continue;
                    }
                    const auto& other = project.clips[i];
                    if (other.track != targetTrack) {
                        continue;
                    }
                    if (other.end() <= originalClip.start) {
                        left = std::max(left, other.end());
                    } else if (other.start >= originalClip.end()) {
                        right = std::min(right, other.start);
                    }
                }
                const qint64 latest = right == std::numeric_limits<qint64>::max()
                    ? std::numeric_limits<qint64>::max() - originalClip.length()
                    : right - originalClip.length();
                candidate.track = targetTrack;
                candidate.start = std::clamp(originalClip.start + delta, left, std::max(left, latest));
            }
            const bool allowed = project.canPlaceClip(candidate, draggedClip);
            setCursor(resizeSide != 0 ? Qt::SizeHorCursor
                                      : allowed ? Qt::ArrowCursor : Qt::ForbiddenCursor);
            if (allowed) {
                project.clips[draggedClip] = candidate;
                activeVideoTrack = candidate.track;
                changed();
            }
            return;
        }
        if (!draggingEffect || selectedEffect < 0 || project.duration() < 100) {
            return;
        }
        Effect candidate = original;
        const qint64 end = original.start + original.length;
        if (resizeSide == 1) {
            candidate.length = std::clamp(original.length + delta, qint64(100),
                                          project.duration() - original.start);
        } else if (resizeSide == -1) {
            candidate.start = std::clamp(original.start + delta, qint64(0), end - 100);
            candidate.length = end - candidate.start;
        } else {
            candidate.start = std::clamp(original.start + delta, qint64(0),
                                         project.duration() - original.length);
            candidate.track = effectTrackAtRow(rowAt(point));
        }
        const bool allowed = project.canPlace(candidate, selectedEffect);
        setCursor(!allowed ? Qt::ForbiddenCursor
                           : resizeSide != 0 ? Qt::SizeHorCursor : Qt::ArrowCursor);
        if (allowed) {
            project.effects[selectedEffect] = candidate;
            activeTrack = candidate.track;
            changed();
        }
    }

    void updateEdgeScroll(const QPointF& point)
    {
        if (!scroll || !edgeTimer) {
            return;
        }
        edgePoint = point;
        const double viewportX = point.x() - headerOffset();
        const int width = scroll->viewport()->width();
        if (viewportX < 26 || viewportX > width - 26) {
            if (!edgeTimer->isActive()) {
                edgeTimer->start();
            }
        } else {
            edgeTimer->stop();
        }
    }

    void autoEdgeScroll()
    {
        if (!scroll || !edgeTimer) {
            return;
        }
        auto* bar = scroll->horizontalScrollBar();
        const double viewportX = edgePoint.x() - headerOffset();
        const int width = scroll->viewport()->width();
        const int step = viewportX < 26 ? -28 : viewportX > width - 26 ? 28 : 0;
        if (step == 0) {
            edgeTimer->stop();
            return;
        }
        const int old = bar->value();
        const int value = std::clamp(old + step, bar->minimum(), bar->maximum());
        if (value == old) {
            edgeTimer->stop();
            return;
        }
        bar->setValue(value);
        edgePoint.setX(edgePoint.x() + (value - old));
        if (scrub) {
            seek(timeAt(edgePoint.x()));
        } else if (tool == Tool::Scissors && cutting) {
            const int row = rowAt(edgePoint);
            if (edgePoint.x() >= headerOffset() + gutter && row >= 0
                && row < totalRows()) {
                cutPreview = timeAt(edgePoint.x());
                update();
            }
        } else if (draggingClip || draggingEffect) {
            dragTo(edgePoint);
        } else if (dragActive) {
            updateDropPreview(edgePoint);
            update();
        }
    }

    void moveTrack(int from, int to)
    {
        project.tracks.swapItemsAt(from, to);
        for (auto& effect : project.effects) {
            if (effect.track == from) {
                effect.track = to;
            } else if (effect.track == to) {
                effect.track = from;
            }
        }
        activeTrack = to;
        resetHover();
        changed();
    }

public:
    static constexpr int gutter = 108;
private:
    static constexpr int top = 28;
    static constexpr int rowHeight = 45;
    QPointF press;
    Effect original{EffectKind::Zoom, 0};
    Clip originalClip;
    int resizeSide{0};
    int draggedClip{-1};
    int hoverEffect{-1};
    int hoverClip{-1};
    int hoverEdge{0};
    bool moved{false};
    bool scrub{false};
    bool cutting{false};
    bool draggingClip{false};
    bool draggingEffect{false};
    int zoomGeneration{0};
    QTimer* edgeTimer{nullptr};
    QPointF edgePoint;
    DropPreview dropPreview;
    bool dragActive{false};
    bool dragEffect{false};
    int dragKind{-1};
    QString dragPath;
    qint64 dragLength{0};
    int dropPreviewRow() const
    {
        return dropPreview.effect ? effectRow(dropPreview.track) : dropPreview.track;
    }
    int placeEffectCandidate(const Effect& base, int preferred,
                             const QVector<Effect>& planned, int& nextNewTrack) const
    {
        const auto fits = [&](int track) {
            if (track < 0 || base.start < 0 || base.length < 100
                || base.start + base.length > project.duration()) {
                return false;
            }
            for (const auto& other : project.effects) {
                if (other.track == track && base.start < other.start + other.length
                    && other.start < base.start + base.length) {
                    return false;
                }
            }
            for (const auto& other : planned) {
                if (other.track == track && base.start < other.start + other.length
                    && other.start < base.start + base.length) {
                    return false;
                }
            }
            return true;
        };
        if (fits(preferred)) {
            return preferred;
        }
        for (int t = 0; t < project.tracks.size(); ++t) {
            if (fits(t)) {
                return t;
            }
        }
        const int chosen = std::max(nextNewTrack, int(project.tracks.size()));
        nextNewTrack = chosen + 1;
        return chosen;
    }
    bool computeDropPreview(const QPointF& point)
    {
        DropPreview next;
        const int row = rowAt(point);
        const qint64 duration = project.duration();
        if (!dragActive || point.x() < headerOffset() + gutter || row < 0 || row >= totalRows()) {
            dropPreview = next;
            return false;
        }
        if (dragEffect) {
            if (!dragActive || dragKind < int(EffectKind::Zoom)
                || dragKind > int(EffectKind::Label) || duration < 100
                || (!isVideoRow(row) && !isEffectRow(row))) {
                dropPreview = next;
                return false;
            }
            const int clipIndex = isVideoRow(row) ? clipAtPoint(point) : -1;
            if (isVideoRow(row) && clipIndex < 0) {
                dropPreview = next;
                return false;
            }
            int preferredTrack = activeTrack;
            const int kind = dragKind;
            QVector<Effect> planned;
            int nextNewTrack = int(project.tracks.size());
            const auto place = [&](qint64 start) {
                const qint64 length = std::min<qint64>(1000, duration - start);
                if (length < 100) {
                    return;
                }
                Effect candidate = makeEffect(static_cast<EffectKind>(kind), start, length);
                candidate.start = start;
                candidate.length = length;
                candidate.track = placeEffectCandidate(candidate, preferredTrack, planned,
                                                       nextNewTrack);
                planned.append(candidate);
            };
            if (isVideoRow(row)) {
                const auto& targetClip = project.clips[clipIndex];
                if (targetClip.length() < 100) {
                    dropPreview = next;
                    return false;
                }
                const qint64 minStart = targetClip.start;
                const qint64 maxStart = std::min<qint64>(duration - 100, targetClip.end() - 100);
                const bool clickBased = kind == int(EffectKind::Zoom)
                    || kind == int(EffectKind::Circle) || kind == int(EffectKind::Mosaic)
                    || kind == int(EffectKind::Flash);
                const bool keyBased = kind == int(EffectKind::Key);
                if (clickBased || keyBased) {
                    QVector<qint64> eventTimes;
                    qint64 sliceStart = targetClip.start;
                    for (const auto& slice : targetClip.slices) {
                        if (clickBased) {
                            for (const auto& click : slice.asset.clicks) {
                                if (click.time >= slice.in
                                    && click.time < slice.in + slice.length) {
                                    eventTimes.append(sliceStart + click.time - slice.in);
                                }
                            }
                        } else {
                            for (const auto& key : slice.asset.keys) {
                                if (key.time >= slice.in && key.time < slice.in + slice.length) {
                                    eventTimes.append(sliceStart + key.time - slice.in);
                                }
                            }
                        }
                        sliceStart += slice.length;
                    }
                    std::sort(eventTimes.begin(), eventTimes.end());
                    eventTimes.erase(std::unique(eventTimes.begin(), eventTimes.end()),
                                     eventTimes.end());
                    QVector<qint64> starts;
                    for (const qint64 eventTime : eventTimes) {
                        const qint64 start = std::clamp(eventTime, minStart, maxStart);
                        if (!starts.isEmpty() && start - starts.last() < 100) {
                            continue;
                        }
                        starts.append(start);
                    }
                    if (!starts.isEmpty()) {
                        QVector<Effect> candidates;
                        qint64 previousEnd = -1;
                        for (int i = 0; i < starts.size(); ++i) {
                            qint64 length = std::min<qint64>(1000, duration - starts[i]);
                            if (i + 1 < starts.size()) {
                                length = std::min(length, starts[i + 1] - starts[i]);
                            }
                            if (length < 100) {
                                continue;
                            }
                            Effect candidate = makeEffect(static_cast<EffectKind>(kind), starts[i], length);
                            candidate.track = 0;
                            // 与上一段紧挨着时取消开始动画，避免连续片段之间出现重复的入场。
                            candidate.enterAnimation = previousEnd != starts[i];
                            // 只有紧挨着下一段的片段才默认取消退出动画。
                            candidate.exitAnimation = !(i + 1 < starts.size()
                                && starts[i] + length == starts[i + 1]);
                            previousEnd = starts[i] + length;
                            candidates.append(candidate);
                        }
                        const auto fitsTrack = [&](int track) {
                            for (const auto& candidate : candidates) {
                                for (const auto& other : project.effects) {
                                    if (other.track == track
                                        && candidate.start < other.start + other.length
                                        && other.start < candidate.start + candidate.length) {
                                        return false;
                                    }
                                }
                            }
                            return true;
                        };
                        int chosen = -1;
                        if (preferredTrack >= 0 && preferredTrack < project.tracks.size()
                            && fitsTrack(preferredTrack)) {
                            chosen = preferredTrack;
                        } else {
                            for (int t = 0; t < project.tracks.size(); ++t) {
                                if (fitsTrack(t)) {
                                    chosen = t;
                                    break;
                                }
                            }
                        }
                        if (chosen < 0) {
                            chosen = std::max(nextNewTrack, int(project.tracks.size()));
                            nextNewTrack = chosen + 1;
                        }
                        for (auto& candidate : candidates) {
                            candidate.track = chosen;
                            planned.append(candidate);
                        }
                    }
                }
                if (planned.isEmpty()) {
                    // 没有录制点击（或不是点击放大）：仍在指针处放一个效果。
                    const qint64 start = std::clamp<qint64>(timeAt(point.x()), minStart, maxStart);
                    const int kindValue = kind;
                    if (kindValue != int(EffectKind::Key)) {
                        const auto hit = project.at(start);
                        qint64 distance = clickSnapDistance(pixelsPerSecond);
                        qint64 snapped = start;
                        for (const auto& click : hit.slice.asset.clicks) {
                            const qint64 clickTime = hit.timelineStart + click.time - hit.slice.in;
                            if (clickTime >= hit.timelineStart
                                && clickTime < hit.timelineStart + hit.slice.length
                                && std::abs(clickTime - start) < distance) {
                                distance = std::abs(clickTime - start);
                                snapped = clickTime;
                            }
                        }
                        place(std::clamp(snapped, minStart, maxStart));
                    } else {
                        place(start);
                    }
                }
            } else {
                preferredTrack = effectTrackAtRow(row);
                qint64 start = std::clamp<qint64>(timeAt(point.x()), 0, duration - 100);
                if (kind != int(EffectKind::Key)) {
                    const auto hit = project.at(start);
                    qint64 distance = clickSnapDistance(pixelsPerSecond);
                    qint64 snapped = start;
                    for (const auto& click : hit.slice.asset.clicks) {
                        const qint64 clickTime = hit.timelineStart + click.time - hit.slice.in;
                        if (clickTime >= hit.timelineStart
                            && clickTime < hit.timelineStart + hit.slice.length
                            && std::abs(clickTime - start) < distance) {
                            distance = std::abs(clickTime - start);
                            snapped = clickTime;
                        }
                    }
                    start = std::clamp(snapped, qint64(0), duration - 100);
                }
                place(start);
            }
            if (planned.isEmpty()) {
                dropPreview = next;
                return false;
            }
            next.visible = true;
            next.effect = true;
            next.kind = kind;
            next.start = planned.front().start;
            next.length = planned.front().length;
            next.track = planned.front().track;
            next.title = planned.size() > 1
                ? tr("%1 × %2 · 放置预览").arg(effectName(static_cast<EffectKind>(kind)))
                      .arg(planned.size())
                : effectName(static_cast<EffectKind>(kind)) + QStringLiteral(" · 放置预览");
            next.effects = planned;
            dropPreview = next;
            return true;
        }
        if (!isVideoRow(row) || dragLength <= 0) {
            dropPreview = next;
            return false;
        }
        // 第一个素材还没有任何项目时长可以限制，必须允许直接放到指针所在的时间位置。
        const qint64 latestStart = std::max<qint64>(0, qint64(24 * 3600000) - dragLength);
        qint64 start = std::clamp<qint64>(timeAt(point.x()), 0, latestStart);
        // 素材的吸附同样按屏幕像素换算：离同轨片段边缘在 8px 内才吸过去；
        // 处在片段中间时不给预览，而不是不管缩放到哪都直接弹到片段末尾。
        const qint64 snap = clickSnapDistance(pixelsPerSecond);
        qint64 best = start;
        qint64 bestDistance = snap + 1;
        for (const auto& clip : project.clips) {
            if (clip.track != row) {
                continue;
            }
            const qint64 after = std::abs(start - clip.end());
            if (after <= snap && after < bestDistance) {
                best = clip.end();
                bestDistance = after;
            }
            const qint64 beforeStart = clip.start - dragLength;
            if (beforeStart >= 0) {
                const qint64 before = std::abs(start - beforeStart);
                if (before <= snap && before < bestDistance) {
                    best = beforeStart;
                    bestDistance = before;
                }
            }
        }
        start = best;
        for (const auto& clip : project.clips) {
            if (clip.track == row && start < clip.end() && start + dragLength > clip.start) {
                dropPreview = next;
                return false;
            }
        }
        next.visible = true;
        next.effect = false;
        next.path = dragPath;
        next.start = start;
        next.length = dragLength;
        next.track = row;
        next.title = QFileInfo(dragPath).fileName() + QStringLiteral(" · 放置预览");
        dropPreview = next;
        return true;
    }
    bool updateDropPreview(const QPointF& point)
    {
        const bool wasVisible = dropPreview.visible;
        const qint64 oldEnd = previewEnd();
        const bool ok = computeDropPreview(point);
        const qint64 newEnd = previewEnd();
        if (wasVisible != dropPreview.visible || oldEnd != newEnd) {
            updateGeometryForDuration();
        }
        return ok;
    }

    void clearDropPreview()
    {
        const bool hadPreview = dropPreview.visible;
        dropPreview = DropPreview{};
        dragActive = false;
        dragEffect = false;
        dragKind = -1;
        dragPath.clear();
        dragLength = 0;
        if (edgeTimer) {
            edgeTimer->stop();
        }
        if (hadPreview) {
            updateGeometryForDuration();
        } else {
            update();
        }
    }
};


struct ExportRequest {
    Project project;
    qint64 start;
    qint64 end;
    QString path;
    QSize size;
};

QString engineErrorText(const std::string& error, const QString& fallback)
{
    const QString detail = QString::fromStdString(error).trimmed();
    return detail.isEmpty() ? fallback : detail;
}

QString exportProject(const ExportRequest& request, const std::atomic_bool& cancelled,
                      std::atomic_int& progress)
{
    qInfo().noquote() << "[editor] 导出线程开始 path=" << request.path
                      << "range=" << request.start << "-" << request.end
                      << "size=" << request.size << "clips=" << request.project.clips.size();
    const QFileInfo destination(request.path);
    QTemporaryDir temp(destination.absoluteDir().filePath(QStringLiteral(".hydrocap-export-XXXXXX")));
    if (!temp.isValid() || destination.exists()) {
        return QObject::tr("目标文件已存在或目录不可写。");
    }
    const QString output = temp.filePath(destination.fileName());
    QList<Hit> slices;
    std::vector<media::HydrocapAudioSlice> audioSlices;
    for (qint64 time = request.start; time < request.end;) {
        auto hit = request.project.at(time);
        if (hit.slice.length <= 0) {
            hit = {};
            hit.timelineStart = time;
            const qint64 next = std::max(time + 1, request.project.nextClipStart(time));
            hit.slice.length = std::min(next - time, request.end - time);
        } else {
            const qint64 offset = time - hit.timelineStart;
            hit.timelineStart = time;
            hit.slice.in += offset;
            hit.slice.length = std::min(hit.slice.length - offset, request.end - time);
        }
        if (hit.slice.length <= 0) {
            return QObject::tr("导出区间超出了素材。");
        }
        const qint64 framesBefore = ((time - request.start) * fps + 999) / 1000;
        const qint64 framesAfter = ((time + hit.slice.length - request.start) * fps + 999) / 1000;
        const qint64 sliceFrames = std::max<qint64>(1, framesAfter - framesBefore);
        media::HydrocapAudioSlice audio;
        if (hit.slice.asset.audio && !hit.slice.asset.path.isEmpty()) {
            audio.path = hit.slice.asset.path.toStdString();
        }
        audio.startSeconds = hit.slice.in / 1000.0;
        audio.durationSeconds = sliceFrames / double(fps);
        audioSlices.push_back(std::move(audio));
        time += hit.slice.length;
        slices.append(hit);
    }
    const QString suffix = destination.suffix().toLower();
    const media::HydrocapExportFormat format = suffix == QStringLiteral("webm")
        ? media::HydrocapExportFormat::WebM
        : suffix == QStringLiteral("mkv") ? media::HydrocapExportFormat::Mkv
                                          : media::HydrocapExportFormat::Mp4;
    media::HydrocapMediaExportSession session;
    std::string error;
    if (!session.open(output.toStdString(), format, request.size.width(), request.size.height(), fps,
                      audioSlices, &error)) {
        return engineErrorText(error, QObject::tr("无法启动视频编码器。"));
    }
    const auto fail = [&session, &output](const QString& message) {
        session.abort();
        QFile::remove(output);
        return message;
    };
    qint64 frame = 0;
    for (const auto& hit : slices) {
        if (cancelled.load()) {
            return fail(QObject::tr("已取消导出。"));
        }
        QImage image;
        const bool gap = hit.slice.asset.path.isEmpty();
        const bool imageAsset = !gap && hit.slice.asset.image;
        const bool videoAsset = !gap && !imageAsset;
        std::unique_ptr<media::HydrocapMediaDecoder> decoder;
        QSize decodeSize;
        if (videoAsset) {
            decodeSize = hit.slice.asset.videoSize.isValid()
                ? hit.slice.asset.videoSize.scaled(request.size, Qt::KeepAspectRatio)
                : request.size;
            decodeSize = QSize(std::max(2, decodeSize.width() & ~1),
                               std::max(2, decodeSize.height() & ~1));
            decoder = std::make_unique<media::HydrocapMediaDecoder>();
            if (!decoder->open(hit.slice.asset.path.toStdString(), decodeSize.width(),
                               decodeSize.height(), fps, hit.slice.in / 1000.0, &error)) {
                return fail(QObject::tr("素材解码失败：%1")
                                .arg(engineErrorText(error, QObject::tr("无法读取视频素材。"))));
            }
        } else if (gap) {
            image = QImage(request.size, QImage::Format_RGB32);
            image.fill(Qt::black);
        } else {
            QImageReader reader(hit.slice.asset.path);
            reader.setAutoTransform(true);
            image = reader.read();
            if (image.isNull()) {
                return fail(QObject::tr("无法读取图片素材。"));
            }
        }
        const qint64 endFrame =
            ((hit.timelineStart + hit.slice.length - request.start) * fps + 999) / 1000;
        while (frame < endFrame) {
            if (cancelled.load()) {
                return fail(QObject::tr("已取消导出。"));
            }
            if (videoAsset) {
                media::HydrocapBgraFrame decoded;
                const auto result = decoder->read(decoded, &error);
                if (result == media::HydrocapMediaDecoder::ReadResult::Error) {
                    return fail(QObject::tr("素材解码失败：%1")
                                    .arg(engineErrorText(error, QObject::tr("无法解码素材。"))));
                }
                if (result == media::HydrocapMediaDecoder::ReadResult::Frame && decoded.width > 0
                    && decoded.height > 0
                    && decoded.pixels.size() >= std::size_t(decoded.width) * decoded.height * 4) {
                    image = QImage(reinterpret_cast<const uchar*>(decoded.pixels.data()), decoded.width,
                                   decoded.height, decoded.width * 4, QImage::Format_ARGB32).copy();
                } else if (image.isNull()) {
                    return fail(QObject::tr("素材解码失败：素材帧不足。"));
                }
            }
            QImage rendered = renderFrame(image, request.project,
                                          request.start + frame * 1000 / fps, request.size);
            if (rendered.isNull()) {
                return fail(QObject::tr("无法渲染视频帧。"));
            }
            if (rendered.format() != QImage::Format_RGB32) {
                rendered = rendered.convertToFormat(QImage::Format_RGB32);
            }
            media::HydrocapBgraFrame bgra;
            bgra.width = rendered.width();
            bgra.height = rendered.height();
            bgra.pixels.resize(std::size_t(bgra.width) * bgra.height * 4);
            const qsizetype rowBytes = bgra.width * 4;
            for (int y = 0; y < bgra.height; ++y) {
                std::memcpy(bgra.pixels.data() + std::size_t(y) * rowBytes, rendered.constScanLine(y),
                            std::size_t(rowBytes));
            }
            if (!session.writeFrame(bgra, &error)) {
                return fail(QObject::tr("视频编码失败：%1")
                                .arg(engineErrorText(error, QObject::tr("无法写入视频帧。"))));
            }
            ++frame;
            const qint64 total = std::max<qint64>(1, (request.end - request.start) * fps);
            progress.store(int(std::min<qint64>(99, frame * 100000 / total)));
        }
    }
    if (cancelled.load()) {
        return fail(QObject::tr("已取消导出。"));
    }
    if (!session.finish(&error)) {
        return fail(QObject::tr("视频编码失败：%1")
                        .arg(engineErrorText(error, QObject::tr("无法完成导出。"))));
    }
    if (cancelled.load()) {
        QFile::remove(output);
        return QObject::tr("已取消导出。");
    }
    if (!QFile::rename(output, request.path)) {
        return QObject::tr("无法保存导出文件。");
    }
    qInfo().noquote() << "[editor] 导出线程完成 path=" << request.path << "frames=" << frame;
    return {};
}

} // namespace

namespace {

void setEditorButtonIcon(QPushButton* button, const QIcon& glyph, const QString& label)
{
    button->setIcon(glyph);
    button->setToolTip(label);
    button->setAccessibleName(label);
}

QPushButton* editorIconButton(QWidget* parent, const QIcon& glyph, const QString& label)
{
    auto* button = new HydrocapIconButton(parent);
    setEditorButtonIcon(button, glyph, label);
    return button;
}

constexpr qint64 previewSeekStep = 5000;

} // namespace

struct HydrocapEditorWindow::Workspace {
    explicit Workspace(HydrocapEditorWindow& window);
    ~Workspace();
    void open(const QString& path, const QString& directory);
    void addLibraryPath(const QString& path);
    void queueAssetInfo(const QString& path);
    void loadNextAsset();
    void finishAssetInfo();
    void refreshAssetItem(const QString& path, const Asset& asset, const QImage& thumbnail);
    void removeAssetFromLibrary(const QString& path);
    void applyAssetFilter();
    void appendAsset(const QString& path, qint64 position, int track);
    qint64 assetLength(const QString& path);
    void seek(qint64 position);
    void stop();
    void startPrime(qint64 target);
    void stopPrime(bool restorePosition);
    void update();
    void updatePlayhead();
    void relayout();
    void fitTimelineZoom(const QString& source);
    void consumePreviewFrame();
    void refreshPreview();
    void updatePreviewHandles();
    int activeSelectedEffect() const;
    void beginPreviewEdit(int kind, const QPointF& point);
    void movePreviewEdit(const QPointF& point);
    void endPreviewEdit();
    void adjustPreview(int steps);
    void recoverPreview(const QString& message);
    void finishProxy(bool success, const QString& detail);
    void cancelProxy();
    bool insertEffect(EffectKind kind, qint64 position, int track);
    bool insertDroppedEffects(const QVector<Effect>& planned);
    void editClip(int index);
    void fitEffectsToDuration();
    void editProperties(int index);
    void split();
    void cutAt(qint64 at, int row);
    void merge();
    void remove();
    void exportVideo();
    QPair<qint64, qint64> selection() const;
    QSize canvasSize() const;

    HydrocapEditorWindow& window;
    Project project;
    QString original;
    QHash<QString, Project> drafts;
    QString exportPath;
    QHash<QString, Asset> assetCache;
    QSet<QString> zoomFitted;
    Library* assets;
    QLineEdit* mediaSearch{nullptr};
    QComboBox* mediaFilter{nullptr};
    QFutureWatcher<AssetLoadResult>* assetWatcher{nullptr};
    QQueue<QString> assetQueue;
    QSet<QString> assetQueued;
    QSet<QString> assetLoaded;
    QSet<QString> assetFailed;
    Timeline* timeline;
    PreviewView* preview;
    int previewDragEffect{-1};
    int previewDragKind{0};
    QPointF previewPressPoint;
    QPointF previewDragOffset;
    double previewDragRadius{0};
    QLabel* status;
    QLabel* time;
    QPushButton* play;
    QPushButton* exportButton;
    QMediaPlayer* player;
    QVideoSink* sink;
    QAudioOutput* audioOutput;
    // A notification contains no decoder frame and can be updated from the renderer thread.
    std::shared_ptr<std::atomic_uint64_t> frameRevision{std::make_shared<std::atomic_uint64_t>(0)};
    std::uint64_t displayedRevision{0};
    QSize previewSize;
    qint64 renderedPosition{-1};
    QFutureWatcher<bool>* proxyWatcher{nullptr};
    std::shared_ptr<std::atomic_bool> proxyCancel;
    std::shared_ptr<std::string> proxyError;
    int proxyGeneration{0};
    QTemporaryDir proxyDirectory;
    QHash<QString, QString> proxyPaths;
    QSet<QString> failedPreviews;
    QString proxySource;
    QString proxyOutput;
    int proxySerial{0};
    QTimer* timer;
    QTimer* previewTimer;
    QTimer* exportTimer;
    QFutureWatcher<QString>* exportWatcher;
    QElapsedTimer clock;
    qint64 playBase{0};
    qint64 lastPlayerPosition{-1};
    bool playheadAnchored{true};
    qint64 pendingSeek{-1};
    qint64 paintedPosition{-1};
    bool priming{false};
    qint64 primeTarget{-1};
    int primeGeneration{0};
    Hit current;
    QImage lastFrame;
    std::atomic_bool cancelled{false};
    std::atomic_int exportProgress{0};
};

HydrocapEditorWindow::Workspace::Workspace(HydrocapEditorWindow& owner) : window(owner)
{
    window.setWindowTitle(tr("录制剪辑"));
    window.setWindowIcon(icon(HydrocapIcon::Scissors));
    window.resize(1320, 850);
    window.setMinimumSize(520, 480);
    auto* root = new QVBoxLayout(&window);
    // Let the window shrink before the resize handler recalculates the timeline height.
    root->setSizeConstraint(QLayout::SetNoConstraint);
    auto* workspace = new QSplitter(Qt::Vertical, &window);
    workspace->setChildrenCollapsible(false);
    root->addWidget(workspace, 1);
    auto* upper = new QSplitter(Qt::Horizontal, workspace);
    upper->setChildrenCollapsible(false);
    auto* tabs = new QTabWidget(upper);
    tabs->setMinimumWidth(300);
    auto* assetPage = new QWidget(tabs);
    auto* assetLayout = new QVBoxLayout(assetPage);
    auto* import = new HydrocapFlatButton(tr("导入素材…"), assetPage);
    import->setIcon(icon(HydrocapIcon::FolderOpen));
    import->setIconSize(QSize(18, 18));
    import->setToolTip(tr("导入本地视频或图片素材"));
    import->setAccessibleName(tr("导入素材…"));
    auto* filterRow = new QHBoxLayout;
    mediaSearch = new QLineEdit(assetPage);
    mediaSearch->setObjectName(QStringLiteral("editorMediaSearch"));
    mediaSearch->setPlaceholderText(tr("搜索素材名称…"));
    mediaSearch->setClearButtonEnabled(true);
    mediaFilter = new HydrocapComboBox(assetPage);
    mediaFilter->setObjectName(QStringLiteral("editorMediaFilter"));
    mediaFilter->addItems({tr("全部素材"), tr("视频"), tr("图片")});
    filterRow->addWidget(mediaSearch, 1);
    filterRow->addWidget(mediaFilter);
    assets = new Library(assetMime, assetPage);
    assets->setObjectName(QStringLiteral("editorMediaLibrary"));
    assets->setItemDelegate(new AssetDelegate(assets));
    assets->setMouseTracking(true);
    assets->setContextMenuPolicy(Qt::CustomContextMenu);
    assets->setSpacing(0);
    assetLayout->addWidget(import, 0, Qt::AlignLeft);
    assetLayout->addLayout(filterRow);
    assetLayout->addWidget(assets, 1);
    tabs->addTab(assetPage, tr("素材库"));
    auto* effects = new Library(effectMime, tabs);
    effects->setObjectName(QStringLiteral("editorEffectLibrary"));
    effects->setItemDelegate(new EffectDelegate(effects));
    effects->setMouseTracking(true);
    effects->setSpacing(0);
    for (auto kind : effectKinds) {
        auto* item = new QListWidgetItem(effectName(kind), effects);
        item->setData(Qt::UserRole, int(kind));
        item->setData(effectDescriptionRole, effectDescription(kind));
        item->setToolTip(effectDescription(kind) + QStringLiteral("\n")
                         + tr("拖到轨道，或双击添加到播放头"));
        item->setSizeHint(QSize(0, 72));
    }
    tabs->addTab(effects, tr("效果库"));
    upper->addWidget(tabs);

    auto* previewHost = new QWidget(upper);
    auto* previewLayout = new QVBoxLayout(previewHost);
    preview = new PreviewView(previewHost);
    preview->setObjectName(QStringLiteral("editorPreview"));
    preview->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    preview->setMinimumHeight(170);
    previewLayout->addWidget(preview, 1);
    auto* transport = new QHBoxLayout;
    auto* backward = editorIconButton(previewHost, icon(HydrocapIcon::Rewind),
                                      tr("后退 5 秒"));
    backward->setObjectName(QStringLiteral("editorSeekBackward"));
    play = editorIconButton(previewHost, icon(HydrocapIcon::Play), tr("播放"));
    play->setObjectName(QStringLiteral("editorPlay"));
    auto* forward = editorIconButton(previewHost, icon(HydrocapIcon::FastForward),
                                     tr("前进 5 秒"));
    forward->setObjectName(QStringLiteral("editorSeekForward"));
    time = new QLabel(previewHost);
    time->setObjectName(QStringLiteral("editorTime"));
    transport->addStretch();
    auto* playbackControls = new HydrocapSegmentedButtons(previewHost, {backward, play, forward});
    playbackControls->setObjectName(QStringLiteral("editorPlaybackControls"));
    transport->addWidget(playbackControls);
    transport->addWidget(time);
    transport->addStretch();
    previewLayout->addLayout(transport);
    upper->addWidget(previewHost);
    upper->setStretchFactor(1, 1);
    upper->setSizes({320, 960});
    workspace->addWidget(upper);

    auto* lower = new QWidget(workspace);
    lower->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    auto* lowerLayout = new QVBoxLayout(lower);
    auto* tools = new QHBoxLayout;
    lowerLayout->addLayout(tools);
    auto* selectTool = editorIconButton(lower, icon(HydrocapIcon::Cursor), tr("选择"));
    selectTool->setObjectName(QStringLiteral("editorSelectTool"));
    selectTool->setCheckable(true);
    selectTool->setChecked(true);
    selectTool->setToolTip(tr("选择素材或效果，拖动移动，拖动两端裁剪"));
    auto* scissorsTool = editorIconButton(lower, icon(HydrocapIcon::Scissors), tr("剪刀"));
    scissorsTool->setObjectName(QStringLiteral("editorScissorsTool"));
    scissorsTool->setCheckable(true);
    scissorsTool->setToolTip(tr("移动鼠标预览切割线，点击素材或效果即可剪开"));
    auto* toolGroup = new HydrocapSegmentedButtons(
        lower, {selectTool, scissorsTool}, HydrocapSegmentedButtons::Mode::Exclusive);
    toolGroup->setObjectName(QStringLiteral("editorToolGroup"));
    tools->addWidget(toolGroup);
    tools->addSpacing(10);
    auto* addVideoTrackButton = editorIconButton(lower, icon(HydrocapIcon::VideoTrackPlus), tr("添加视频轨道"));
    addVideoTrackButton->setObjectName(QStringLiteral("editorAddVideoTrack"));
    auto* addTrackButton = editorIconButton(lower, icon(HydrocapIcon::ListPlus), tr("添加效果轨道"));
    addTrackButton->setObjectName(QStringLiteral("editorAddTrack"));
    tools->addWidget(addVideoTrackButton);
    tools->addWidget(addTrackButton);
    tools->addSpacing(10);
    auto* cut = editorIconButton(lower, icon(HydrocapIcon::ScissorsDashed), tr("在播放头剪开"));
    cut->setObjectName(QStringLiteral("editorSplit"));
    auto* join = editorIconButton(lower, icon(HydrocapIcon::Merge), tr("合并相邻素材"));
    join->setObjectName(QStringLiteral("editorMerge"));
    auto* erase = editorIconButton(lower, icon(HydrocapIcon::Trash), tr("删除选中"));
    erase->setObjectName(QStringLiteral("editorDeleteSelection"));
    tools->addWidget(cut);
    tools->addWidget(join);
    tools->addWidget(erase);
    tools->addSpacing(10);
    auto* markIn = editorIconButton(lower, icon(HydrocapIcon::RangeStart), tr("设区间起点"));
    markIn->setObjectName(QStringLiteral("editorMarkIn"));
    auto* markOut = editorIconButton(lower, icon(HydrocapIcon::RangeEnd), tr("设区间终点"));
    markOut->setObjectName(QStringLiteral("editorMarkOut"));
    tools->addWidget(markIn);
    tools->addWidget(markOut);
    auto* zoom = new QSlider(Qt::Horizontal, lower);
    zoom->setObjectName(QStringLiteral("editorTimelineZoom"));
    zoom->setRange(12, 600);
    zoom->setValue(86);
    zoom->setMaximumWidth(140);
    zoom->setAccessibleName(tr("时间线缩放"));
    tools->addStretch();
    tools->addWidget(new QLabel(tr("时间线缩放"), lower));
    tools->addWidget(zoom);
    auto* scroll = new QScrollArea(lower);
    scroll->setWidgetResizable(true);
    scroll->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    timeline = new Timeline(project, scroll);
    timeline->setObjectName(QStringLiteral("editorTimeline"));
    timeline->scroll = scroll;
    timeline->zoomSlider = zoom;
    scroll->setObjectName(QStringLiteral("editorTimelineScroll"));
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
    scroll->setWidget(timeline);
    QObject::connect(scroll->horizontalScrollBar(), &QScrollBar::valueChanged,
                     timeline, [this](int value) {
        const QRect viewport = timeline->scroll ? timeline->scroll->viewport()->geometry()
                                                : timeline->rect();
        const int left = std::min(timeline->lastScroll, value);
        const int right = std::max(timeline->lastScroll, value) + viewport.width();
        timeline->lastScroll = value;
        timeline->update(QRect(left, 0, right - left, timeline->height()));
    });
    lowerLayout->addWidget(scroll, 1);
    workspace->addWidget(lower);
    workspace->setStretchFactor(0, 1);
    workspace->setStretchFactor(1, 0);
    workspace->setSizes({600, 190});

    auto* footer = new QHBoxLayout;
    status = new QLabel(&window);
    status->setObjectName(QStringLiteral("editorStatus"));
    status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    exportButton = new HydrocapFlatButton(tr("导出…"), &window);
    exportButton->setProperty("hydrocapPrimary", true);
    exportButton->setIcon(icon(HydrocapIcon::Download));
    exportButton->setIconSize(QSize(18, 18));
    setEditorButtonIcon(exportButton, icon(HydrocapIcon::Download), tr("导出…"));
    exportButton->setObjectName(QStringLiteral("editorExport"));
    footer->addWidget(status, 1);
    footer->addWidget(exportButton);
    root->addLayout(footer);

    player = new QMediaPlayer(&window);
    sink = new QVideoSink(&window);
    player->setVideoSink(sink);
    proxyCancel = std::make_shared<std::atomic_bool>(false);
    proxyError = std::make_shared<std::string>();
    proxyWatcher = new QFutureWatcher<bool>(&window);
    QObject::connect(proxyWatcher, &QFutureWatcher<bool>::finished, &window, [this] {
        if (proxyWatcher->property("proxyGeneration").toInt() != proxyGeneration) {
            return;
        }
        const bool success = proxyWatcher->result();
        const QString detail = proxyError ? QString::fromStdString(*proxyError).trimmed().right(600)
                                          : QString();
        qInfo().noquote() << "[editor] 兼容预览转码结束 success=" << success;
        finishProxy(success, detail);
    });
    audioOutput = new QAudioOutput(&window);
    player->setAudioOutput(audioOutput);
    timer = new QTimer(&window);
    timer->setInterval(25);
    previewTimer = new QTimer(&window);
    previewTimer->setInterval(33);
    QObject::connect(previewTimer, &QTimer::timeout, &window, [this] { consumePreviewFrame(); });
    previewTimer->start();
    assetWatcher = new QFutureWatcher<AssetLoadResult>(&window);
    QObject::connect(assetWatcher, &QFutureWatcher<AssetLoadResult>::finished, &window,
                     [this] { finishAssetInfo(); });
    exportWatcher = new QFutureWatcher<QString>(&window);
    exportTimer = new QTimer(&window);
    exportTimer->setInterval(250);
    const auto button = [this](QPushButton* control, auto action) {
        QObject::connect(control, &QPushButton::clicked, &window, action);
    };
    button(import, [this] {
        const auto paths = QFileDialog::getOpenFileNames(&window, tr("导入素材"), {},
            tr("视频和图片 (*.mp4 *.mkv *.mov *.avi *.webm *.flv *.png *.jpg *.jpeg *.bmp *.webp);;所有文件 (*)"));
        for (const auto& path : paths) {
            addLibraryPath(path);
        }
    });
    button(backward, [this] { seek(timeline->position - previewSeekStep); });
    button(forward, [this] { seek(timeline->position + previewSeekStep); });
    button(play, [this] {
        if (timer->isActive()) {
            stop();
            return;
        }
        if (project.duration() <= 0) {
            return;
        }
        if (timeline->position >= project.duration()) {
            seek(0);
        }
        stopPrime(false);
        playBase = timeline->position;
        clock.restart();
        lastPlayerPosition = -1;
        playheadAnchored = current.slice.asset.image || current.slice.asset.path.isEmpty();
        timer->start();
        if (!current.slice.asset.path.isEmpty() && !current.slice.asset.image && pendingSeek < 0) {
            player->play();
        }
        setEditorButtonIcon(play, icon(HydrocapIcon::Pause), tr("暂停"));
    });
    preview->onPressed = [this](int kind, const QPointF& point) { beginPreviewEdit(kind, point); };
    preview->onMoved = [this](const QPointF& point) { movePreviewEdit(point); };
    preview->onReleased = [this] { endPreviewEdit(); };
    preview->onWheel = [this](int steps) { adjustPreview(steps); };
    preview->onDoubleClicked = [this] {
        const int index = activeSelectedEffect();
        if (index >= 0) {
            editProperties(index);
        }
    };
    button(addVideoTrackButton, [this] { timeline->addVideoTrack(); });
    button(addTrackButton, [this] { timeline->addTrack(); });
    button(cut, [this] { split(); });
    button(join, [this] { merge(); });
    button(erase, [this] { remove(); });
    button(markIn, [this] { timeline->rangeBegin = timeline->position; timeline->update(); });
    button(markOut, [this] { timeline->rangeEnd = timeline->position; timeline->update(); });
    button(exportButton, [this] { exportVideo(); });
    QObject::connect(mediaSearch, &QLineEdit::textChanged, &window, [this] { applyAssetFilter(); });
    QObject::connect(mediaFilter, &QComboBox::currentIndexChanged, &window,
                     [this] { applyAssetFilter(); });
    QObject::connect(assets, &QListWidget::itemDoubleClicked, &window, [this](QListWidgetItem* item) {
        appendAsset(item->data(Qt::UserRole).toString(), project.duration(),
                    timeline->activeVideoTrack);
    });
    QObject::connect(assets, &QListWidget::customContextMenuRequested, &window,
                     [this](const QPoint& pos) {
        auto* item = assets->itemAt(pos);
        if (!item) {
            return;
        }
        const QString path = item->data(Qt::UserRole).toString();
        QMenu menu(&window);
        menu.setObjectName(QStringLiteral("editorAssetMenu"));
        auto* addAtPlayhead = menu.addAction(tr("添加到播放头"));
        addAtPlayhead->setObjectName(QStringLiteral("assetAddAtPlayhead"));
        auto* addAtEnd = menu.addAction(tr("添加到轨道末尾"));
        addAtEnd->setObjectName(QStringLiteral("assetAddAtEnd"));
        menu.addSeparator();
        auto* reload = menu.addAction(tr("重新读取素材信息"));
        reload->setObjectName(QStringLiteral("assetReloadInfo"));
        auto* removeItem = menu.addAction(tr("从素材库移除"));
        removeItem->setObjectName(QStringLiteral("assetRemove"));
        auto* chosen = menu.exec(assets->viewport()->mapToGlobal(pos));
        if (chosen == addAtPlayhead) {
            appendAsset(path, timeline->position, timeline->activeVideoTrack);
        } else if (chosen == addAtEnd) {
            appendAsset(path, project.duration(), timeline->activeVideoTrack);
        } else if (chosen == reload) {
            assetCache.remove(path);
            assetLoaded.remove(path);
            assetFailed.remove(path);
            assetQueued.remove(path);
            queueAssetInfo(path);
        } else if (chosen == removeItem) {
            removeAssetFromLibrary(path);
        }
    });
    QObject::connect(effects, &QListWidget::itemDoubleClicked, &window, [this](QListWidgetItem* item) {
        insertEffect(static_cast<EffectKind>(item->data(Qt::UserRole).toInt()), timeline->position,
                     timeline->activeTrack);
    });
    QObject::connect(zoom, &QSlider::valueChanged, &window, [this](int value) {
        if (timeline->pixelsPerSecond == value) {
            return;
        }
        double center = 0;
        if (timeline->scroll) {
            center = timeline->scroll->horizontalScrollBar()->value()
                + timeline->scroll->viewport()->width() / 2.0;
        }
        timeline->setZoom(value, center);
    });
    // Let the sink replace its current frame in place. A queued signal would retain
    // every hardware surface until the GUI thread gets around to consuming it.
    QObject::connect(sink, &QVideoSink::videoFrameChanged, &window, [revision = frameRevision] {
        revision->fetch_add(1, std::memory_order_relaxed);
    }, Qt::DirectConnection);
    QObject::connect(player, &QMediaPlayer::mediaStatusChanged, &window, [this](QMediaPlayer::MediaStatus state) {
        if (state == QMediaPlayer::InvalidMedia || state == QMediaPlayer::StalledMedia
            || state == QMediaPlayer::EndOfMedia) {
            qInfo().noquote() << "[editor] player 状态=" << int(state)
                              << "source=" << player->source();
        }
        if (state != QMediaPlayer::LoadedMedia && state != QMediaPlayer::BufferedMedia) {
            return;
        }
        const QUrl source = player->source();
        // Wait until Qt has returned from the load notification before seeking or starting.
        QMetaObject::invokeMethod(&window, [this, source] {
            if (source != player->source() || pendingSeek < 0 || !proxySource.isEmpty()) {
                return;
            }
            const auto target = std::exchange(pendingSeek, -1);
            if (player->position() != target) {
                player->setPosition(target);
            }
            if (timer->isActive()) {
                player->play();
            } else {
                startPrime(target);
            }
        }, Qt::QueuedConnection);
    });
    QObject::connect(player, &QMediaPlayer::errorOccurred, &window,
                     [this](QMediaPlayer::Error error, const QString& message) {
        qWarning().noquote() << "[editor] player 错误 code=" << int(error)
                             << "message=" << message << "source=" << player->source();
        if (error != QMediaPlayer::NoError) {
            recoverPreview(message);
        }
    });
    QObject::connect(timer, &QTimer::timeout, &window, [this] {
        if (pendingSeek >= 0) {
            clock.restart();
            return;
        }
        if (!current.slice.asset.image && !current.slice.asset.path.isEmpty()) {
            const auto media = player->mediaStatus();
            const bool loading = media == QMediaPlayer::LoadingMedia
                || media == QMediaPlayer::BufferingMedia || media == QMediaPlayer::StalledMedia;
            if (player->playbackState() == QMediaPlayer::PlayingState) {
                const qint64 mapped = std::clamp(
                    current.timelineStart + player->position() - current.slice.in,
                    current.timelineStart,
                    current.timelineStart + std::max<qint64>(0, current.slice.length));
                if (!playheadAnchored) {
                    if (lastPlayerPosition < 0) {
                        lastPlayerPosition = mapped;
                        clock.restart();
                        return;
                    }
                    if (mapped == lastPlayerPosition) {
                        // The player has not produced its first movement yet; hold the
                        // timeline at the start position instead of running ahead of it.
                        clock.restart();
                        return;
                    }
                    lastPlayerPosition = mapped;
                    playBase = mapped;
                    clock.restart();
                    playheadAnchored = true;
                } else {
                    // QMediaPlayer reports its position in coarse (and sometimes
                    // buffered) steps. If the timeline is rebased to every sample, the
                    // playhead jumps backwards/forwards by the reporting interval. Run
                    // from the monotonic clock and only correct really large drift.
                    const qint64 predicted = playBase + clock.elapsed();
                    if (mapped > predicted + 250 || mapped + 1000 < predicted) {
                        playBase = mapped;
                        clock.restart();
                    }
                }
            } else if (loading) {
                clock.restart();
                return;
            }
        }
        const auto position = playBase + clock.elapsed();
        if (position >= project.duration()) {
            stop();
            seek(project.duration());
        } else if (current.slice.length <= 0
                   || position >= current.timelineStart + current.slice.length) {
            const auto hit = project.at(position);
            if (hit.slice.length > 0) {
                seek(position);
            } else {
                timeline->position = position;
                if (!current.slice.asset.path.isEmpty() || !lastFrame.isNull()) {
                    current = {};
                    lastFrame = {};
                    pendingSeek = -1;
                    displayedRevision = frameRevision->load(std::memory_order_relaxed);
                    player->pause();
                    player->setSource({});
                    refreshPreview();
                }
                updatePlayhead();
            }
        } else {
            timeline->position = position;
            updatePlayhead();
        }
    });
    QObject::connect(exportTimer, &QTimer::timeout, &window, [this] {
        status->setText(tr("正在导出 %1%").arg(exportProgress.load()));
    });
    QObject::connect(exportWatcher, &QFutureWatcher<QString>::finished, &window, [this] {
        exportTimer->stop();
        setEditorButtonIcon(exportButton, icon(HydrocapIcon::Download), tr("导出…"));
        exportButton->setText(tr("导出…"));
        exportButton->setEnabled(true);
        const auto error = exportWatcher->result();
        qInfo().noquote() << "[editor] 导出线程结束 path=" << exportPath
                          << "error=" << error;
        if (error.isEmpty()) {
            status->setText(tr("已导出 %1").arg(QDir::toNativeSeparators(exportPath)));
        } else if (error == QObject::tr("已取消导出。")) {
            status->setText(error);
        } else {
            status->clear();
            showErrorNotice(&window, tr("导出未完成"), error);
        }
    });
    timeline->seek = [this](qint64 position) { seek(position); };
    timeline->stopPlayback = [this] { stop(); };
    timeline->addMedia = [this](const QString& path, qint64 position, int track) {
        appendAsset(path, position, track);
    };
    timeline->mediaLength = [this](const QString& path) { return assetLength(path); };
    timeline->addEffect = [this](EffectKind kind, qint64 position, int track) {
        return insertEffect(kind, position, track);
    };
    timeline->addEffects = [this](const QVector<Effect>& planned) {
        return insertDroppedEffects(planned);
    };
    timeline->removeSelection = [this] { remove(); };
    timeline->cutAt = [this](qint64 time, int row) { cutAt(time, row); };
    timeline->editClip = [this](int index) { editClip(index); };
    timeline->finishTrim = [this] { fitEffectsToDuration(); };
    timeline->editEffect = [this](int index) { editProperties(index); };
    timeline->changed = [this] { update(); };
    button(selectTool, [this] { timeline->setTool(Timeline::Tool::Select); });
    button(scissorsTool, [this] { timeline->setTool(Timeline::Tool::Scissors); });
    update();
}

HydrocapEditorWindow::Workspace::~Workspace()
{
    qInfo().noquote() << "[editor] Workspace 析构开始 exportRunning=" << exportWatcher->isRunning()
                      << "assetRunning=" << assetWatcher->isRunning()
                      << "proxyRunning=" << (proxyWatcher != nullptr && proxyWatcher->isRunning());
    cancelled.store(true);
    exportWatcher->waitForFinished();
    assetWatcher->waitForFinished();
    if (proxyCancel) {
        proxyCancel->store(true);
    }
    if (proxyWatcher != nullptr && proxyWatcher->isRunning()) {
        proxyWatcher->waitForFinished();
    }
    for (auto* sender : {static_cast<QObject*>(player), static_cast<QObject*>(sink),
                         static_cast<QObject*>(timer), static_cast<QObject*>(previewTimer),
                         static_cast<QObject*>(exportTimer),
                         static_cast<QObject*>(exportWatcher),
                         static_cast<QObject*>(assetWatcher),
                         static_cast<QObject*>(proxyWatcher)}) {
        QObject::disconnect(sender, nullptr, &window, nullptr);
    }
    player->stop();
    player->setSource({});
    qInfo().noquote() << "[editor] Workspace 析构完成";
}

void HydrocapEditorWindow::Workspace::addLibraryPath(const QString& path)
{
    if (path.isEmpty()) {
        return;
    }
    const QString normalized = normalizedAssetPath(path);
    if (assetCache.contains(normalized)) {
        return;
    }
    const QString suffix = QFileInfo(normalized).suffix().toLower();
    const bool image = QStringList{QStringLiteral("png"), QStringLiteral("jpg"),
                                   QStringLiteral("jpeg"), QStringLiteral("bmp"),
                                   QStringLiteral("webp")}.contains(suffix);
    auto* item = new QListWidgetItem(QFileInfo(normalized).fileName(), assets);
    item->setData(Qt::UserRole, normalized);
    item->setData(assetKindRole, image ? 2 : 1);
    item->setData(assetMetaRole, tr("正在读取…"));
    item->setSizeHint(QSize(0, 84));
    item->setToolTip(QDir::toNativeSeparators(normalized));
    assetCache.insert(normalized, {});
    assetLoaded.remove(normalized);
    assetFailed.remove(normalized);
    applyAssetFilter();
    queueAssetInfo(normalized);
}

void HydrocapEditorWindow::Workspace::queueAssetInfo(const QString& path)
{
    if (path.isEmpty() || !assetCache.contains(path) || assetLoaded.contains(path)
        || assetFailed.contains(path) || assetQueued.contains(path)) {
        return;
    }
    assetQueued.insert(path);
    assetQueue.enqueue(path);
    loadNextAsset();
}

void HydrocapEditorWindow::Workspace::loadNextAsset()
{
    if (!assetWatcher || assetWatcher->isRunning()) {
        return;
    }
    while (!assetQueue.isEmpty()) {
        const QString path = assetQueue.dequeue();
        if (!assetCache.contains(path)) {
            assetQueued.remove(path);
            continue;
        }
        assetWatcher->setFuture(QtConcurrent::run([path] {
            AssetLoadResult result;
            result.path = path;
            result.asset = inspectAsset(path, false);
            result.thumbnail = makeAssetThumbnail(path, result.asset.image);
            return result;
        }));
        return;
    }
}

void HydrocapEditorWindow::Workspace::finishAssetInfo()
{
    const AssetLoadResult result = assetWatcher->result();
    assetQueued.remove(result.path);
    if (assetCache.contains(result.path)) {
        Asset asset = result.asset;
        if (asset.length <= 0) {
            // 进程内探测失败或容器信息不完整；在 GUI 线程回退给播放器再探测一次时长。
            asset = inspectAsset(result.path, true);
        }
        if (asset.length > 0) {
            assetCache[result.path] = asset;
            assetLoaded.insert(result.path);
            assetFailed.remove(result.path);
            refreshAssetItem(result.path, asset, result.thumbnail);
        } else {
            assetFailed.insert(result.path);
            assetCache[result.path] = {};
            refreshAssetItem(result.path, {}, QImage());
            showErrorNotice(&window, tr("无法读取素材"), QDir::toNativeSeparators(result.path));
        }
    }
    loadNextAsset();
}

void HydrocapEditorWindow::Workspace::refreshAssetItem(const QString& path, const Asset& asset,
                                                     const QImage& thumbnail)
{
    for (int row = 0; row < assets->count(); ++row) {
        auto* item = assets->item(row);
        if (item->data(Qt::UserRole).toString() != path) {
            continue;
        }
        if (!thumbnail.isNull()) {
            item->setData(assetThumbRole, thumbnail);
        }
        if (asset.length > 0) {
            item->setData(assetMetaRole, assetMetaText(asset));
            item->setData(assetKindRole, asset.image ? 2 : 1);
            item->setToolTip(QDir::toNativeSeparators(path) + QLatin1Char('\n')
                             + assetMetaText(asset));
        } else {
            item->setData(assetMetaRole, tr("无法读取素材信息"));
            item->setToolTip(QDir::toNativeSeparators(path) + QLatin1Char('\n')
                             + tr("无法读取素材信息"));
        }
    }
    applyAssetFilter();
}

void HydrocapEditorWindow::Workspace::removeAssetFromLibrary(const QString& path)
{
    const QString normalized = normalizedAssetPath(path);
    assetCache.remove(normalized);
    assetLoaded.remove(normalized);
    assetFailed.remove(normalized);
    assetQueued.remove(normalized);
    for (int index = assetQueue.size() - 1; index >= 0; --index) {
        if (assetQueue[index] == normalized) {
            assetQueue.removeAt(index);
        }
    }
    for (int row = assets->count() - 1; row >= 0; --row) {
        if (assets->item(row)->data(Qt::UserRole).toString() == normalized) {
            delete assets->takeItem(row);
        }
    }
    applyAssetFilter();
}

void HydrocapEditorWindow::Workspace::applyAssetFilter()
{
    if (!assets || !mediaSearch || !mediaFilter) {
        return;
    }
    const QString query = mediaSearch->text().trimmed();
    const int filter = mediaFilter->currentIndex();
    for (int row = 0; row < assets->count(); ++row) {
        auto* item = assets->item(row);
        const int kind = item->data(assetKindRole).toInt();
        const bool kindOk = filter == 0 || (filter == 1 && kind != 2)
            || (filter == 2 && kind == 2);
        const bool textOk = query.isEmpty()
            || item->text().contains(query, Qt::CaseInsensitive);
        item->setHidden(!(kindOk && textOk));
    }
}

void HydrocapEditorWindow::Workspace::open(const QString& path, const QString& directory)
{
    qInfo().noquote() << "[editor] 打开录制 path=" << path << "directory=" << directory;
    const QString sourcePath = path.isEmpty() ? QString() : normalizedAssetPath(path);
    if (!directory.isEmpty()) {
        for (const auto& file : QDir(directory).entryInfoList(
                 {QStringLiteral("*.mp4"), QStringLiteral("*.mov"), QStringLiteral("*.mkv"),
                  QStringLiteral("*.avi"), QStringLiteral("*.webm"), QStringLiteral("*.flv"),
                  QStringLiteral("*.png"), QStringLiteral("*.jpg"), QStringLiteral("*.jpeg"),
                  QStringLiteral("*.bmp"), QStringLiteral("*.webp")},
                 QDir::Files, QDir::Time)) {
            addLibraryPath(file.absoluteFilePath());
        }
    }
    if (!sourcePath.isEmpty()) {
        addLibraryPath(sourcePath);
    }
    qInfo().noquote() << "[editor] 媒体库就绪 count=" << assetCache.size()
                      << "library=" << assets->count();
    if (original == sourcePath && !project.clips.isEmpty()) {
        return;
    }
    stop();
    if (!original.isEmpty()) {
        drafts.insert(original, project);
    }
    project = drafts.value(sourcePath);
    original = sourcePath;
    timeline->selectedClips.clear();
    timeline->selectedEffect = -1;
    timeline->activeTrack = 0;
    timeline->activeVideoTrack = 0;
    timeline->rangeBegin = timeline->rangeEnd = -1;
    if (!sourcePath.isEmpty() && project.clips.isEmpty()) {
        qInfo().noquote() << "[editor] 空项目自动追加素材";
        appendAsset(sourcePath, 0, 0);
        seek(0);
    } else if (!project.clips.isEmpty()) {
        seek(0);
    } else {
        // 空项目：不自动加入素材，清掉上一段项目留下的预览与播放源。
        timeline->position = 0;
        current = {};
        lastFrame = {};
        pendingSeek = -1;
        renderedPosition = -1;
        cancelProxy();
        player->setSource({});
        status->clear();
        if (timeline->scroll) {
            timeline->scroll->horizontalScrollBar()->setValue(0);
        }
        update();
    }
    fitTimelineZoom(sourcePath);
    qInfo().noquote() << "[editor] 打开录制完成 clips=" << project.clips.size()
                      << "duration=" << project.duration();
}

void HydrocapEditorWindow::Workspace::relayout()
{
    if (timeline) {
        timeline->updateGeometryForDuration();
    }
}

void HydrocapEditorWindow::Workspace::fitTimelineZoom(const QString& source)
{
    if (source.isEmpty() || zoomFitted.contains(source)) {
        return;
    }
    const int initialZoom = timeline->pixelsPerSecond;
    QTimer::singleShot(0, &window, [this, source, initialZoom] {
        if (original != source || zoomFitted.contains(source)) {
            return;
        }
        zoomFitted.insert(source);
        const qint64 duration = project.duration();
        if (duration <= 0 || !timeline->scroll) {
            return;
        }
        if (timeline->pixelsPerSecond != initialZoom) {
            return;
        }
        const int viewport = timeline->scroll->viewport()->width();
        const double room = std::max(100, viewport - Timeline::gutter - 80);
        const int fit = int(std::clamp<qint64>(
            qRound64(room * 1000.0 / duration), 12, 600));
        if (timeline->pixelsPerSecond != fit) {
            timeline->setZoom(fit, Timeline::gutter);
        }
    });
}

qint64 HydrocapEditorWindow::Workspace::assetLength(const QString& path)
{
    if (path.isEmpty()) {
        return 0;
    }
    const QString normalized = normalizedAssetPath(path);
    auto& asset = assetCache[normalized];
    if (asset.length <= 0) {
        const Asset inspected = inspectAsset(normalized);
        if (inspected.length > 0) {
            asset = inspected;
            refreshAssetItem(normalized, asset, QImage());
        }
    }
    return asset.length;
}

void HydrocapEditorWindow::Workspace::appendAsset(const QString& path, qint64 position, int track)
{
    qInfo().noquote() << "[editor] 追加素材 path=" << path << "position=" << position
                      << "track=" << track;
    const int targetTrack = std::clamp(track, 0, int(project.videoTracks.size()) - 1);
    const QString normalized = normalizedAssetPath(path);
    auto& asset = assetCache[normalized];
    if (asset.length <= 0) {
        const Asset inspected = inspectAsset(normalized);
        if (inspected.length > 0) {
            asset = inspected;
            refreshAssetItem(normalized, asset, QImage());
        }
    }
    if (asset.length <= 0) {
        qWarning().noquote() << "[editor] 无法读取素材 path=" << normalized;
        showErrorNotice(&window, tr("剪辑提示"), tr("无法读取该素材的画面或时长。"));
        return;
    }
    qint64 target = std::clamp<qint64>(
        position, 0, std::max<qint64>(0, qint64(24 * 3600000) - asset.length));
    const int covering = project.clipIndexAt(target, targetTrack);
    if (covering >= 0) {
        target = project.clips[covering].end();
    }
    qint64 nextStart = std::numeric_limits<qint64>::max();
    for (const auto& clip : project.clips) {
        if (clip.track == targetTrack && clip.start >= target) {
            nextStart = std::min(nextStart, clip.start);
        }
    }
    if (nextStart < target + asset.length) {
        const qint64 shift = target + asset.length - nextStart;
        for (auto& clip : project.clips) {
            if (clip.track == targetTrack && clip.start >= nextStart) {
                clip.start += shift;
            }
        }
    }
    Clip clip{{Slice{asset, 0, asset.length}}};
    clip.start = target;
    clip.track = targetTrack;
    project.clips.append(clip);
    timeline->activeVideoTrack = targetTrack;
    timeline->selectedClips = {int(project.clips.size()) - 1};
    timeline->selectedEffect = -1;
    status->clear();
    update();
    qInfo().noquote() << "[editor] 素材已追加 path=" << normalized
                      << "start=" << clip.start << "length=" << asset.length
                      << "clips=" << project.clips.size();
}

void HydrocapEditorWindow::Workspace::seek(qint64 position)
{
    stopPrime(false);
    timeline->position = std::clamp(position, qint64(0), project.duration());
    const auto hit = project.at(std::min(timeline->position, project.duration() - 1));
    const bool newMedia = hit.slice.asset.path != current.slice.asset.path;
    if (newMedia) {
        qInfo().noquote() << "[editor] 预览切换素材 path=" << hit.slice.asset.path
                          << "position=" << timeline->position
                          << "image=" << hit.slice.asset.image;
    }
    current = hit;
    playBase = timeline->position;
    clock.restart();
    lastPlayerPosition = -1;
    playheadAnchored = hit.slice.asset.image || hit.slice.asset.path.isEmpty();
    if (newMedia) {
        pendingSeek = -1;
        lastFrame = {};
        displayedRevision = frameRevision->load(std::memory_order_relaxed);
        cancelProxy();
        status->clear();
        player->setSource({});
    }
    if (hit.slice.asset.image && lastFrame.isNull()) {
        QImageReader reader(hit.slice.asset.path);
        reader.setAutoTransform(true);
        lastFrame = reader.read();
    } else if (!hit.slice.asset.image && !hit.slice.asset.path.isEmpty()) {
        const qint64 local = hit.slice.in + timeline->position - hit.timelineStart;
        if (player->source().isEmpty()) {
            pendingSeek = local;
            const QString path = proxyPaths.value(hit.slice.asset.path, hit.slice.asset.path);
            qInfo().noquote() << "[editor] 设置预览源 source=" << path << "seek=" << local;
            player->setSource(QUrl::fromLocalFile(path));
        } else if (pendingSeek >= 0) {
            pendingSeek = local;
        } else {
            player->setPosition(local);
        }
    }
    update();
}

void HydrocapEditorWindow::Workspace::recoverPreview(const QString& message)
{
    qWarning().noquote() << "[editor] 预览错误 path=" << current.slice.asset.path
                         << "message=" << message
                         << "playerSource=" << player->source().toString()
                         << "proxySource=" << proxySource;
    const QString path = current.slice.asset.path;
    if (path.isEmpty() || current.slice.asset.image || player->source().isEmpty()
        || !proxySource.isEmpty()) {
        return;
    }
    if (proxyPaths.contains(path) || failedPreviews.contains(path) || !proxyDirectory.isValid()) {
        pendingSeek = -1;
        stop();
        showErrorNotice(&window, tr("剪辑提示"), tr("预览失败：%1").arg(message));
        return;
    }

    proxySource = path;
    proxyOutput = proxyDirectory.filePath(QStringLiteral("preview-%1.mp4").arg(++proxySerial));
    const int generation = ++proxyGeneration;
    proxyWatcher->setProperty("proxyGeneration", generation);
    proxyCancel->store(false);
    proxyError->clear();
    qInfo().noquote() << "[editor] 启动兼容预览转码 path=" << path
                      << "output=" << proxyOutput;
    pendingSeek = current.slice.in + timeline->position - current.timelineStart;
    lastFrame = {};
    displayedRevision = frameRevision->load(std::memory_order_relaxed);
    status->setText(tr("正在生成兼容预览…"));
    preview->setText(tr("正在生成兼容预览…"));
    const QString destination = proxyOutput;
    const auto cancel = proxyCancel;
    const auto error = proxyError;
    proxyWatcher->setFuture(QtConcurrent::run([path, destination, cancel, error] {
        std::string message;
        const bool ok = media::HydrocapMediaEngine::makePreviewProxy(
            path.toStdString(), destination.toStdString(),
            [cancel] { return cancel->load(); }, &message);
        *error = message;
        return ok;
    }));
}

void HydrocapEditorWindow::Workspace::finishProxy(bool success, const QString& detail)
{
    qInfo().noquote() << "[editor] 兼容预览结果 success=" << success
                      << "source=" << proxySource << "detail=" << detail;
    const QString source = std::exchange(proxySource, {});
    const QString output = std::exchange(proxyOutput, {});
    if (source.isEmpty() || source != current.slice.asset.path) {
        if (!output.isEmpty()) {
            QFile::remove(output);
        }
        if (status->text().contains(tr("正在生成兼容预览"))) {
            status->clear();
        }
        return;
    }
    if (!success || QFileInfo(output).size() <= 0) {
        qWarning().noquote() << "[editor] 兼容预览失败 source=" << source
                             << "output=" << output << "detail=" << detail;
        failedPreviews.insert(source);
        QFile::remove(output);
        pendingSeek = -1;
        stop();
        const QString reason = detail.isEmpty() ? tr("媒体库无法解码该录制。") : detail;
        status->clear();
        showErrorNotice(&window, tr("剪辑提示"), tr("兼容预览失败：%1").arg(reason));
        preview->setText(tr("无法解码此素材"));
        return;
    }
    proxyPaths.insert(source, output);
    qInfo().noquote() << "[editor] 兼容预览就绪 source=" << source << "output=" << output;
    pendingSeek = current.slice.in + timeline->position - current.timelineStart;
    status->setText(tr("正在使用兼容预览"));
    player->setSource(QUrl::fromLocalFile(output));
}

void HydrocapEditorWindow::Workspace::cancelProxy()
{
    if (proxySource.isEmpty()) {
        return;
    }
    ++proxyGeneration;
    proxyCancel->store(true);
    if (proxyWatcher != nullptr && proxyWatcher->isRunning()) {
        proxyWatcher->waitForFinished();
    }
    proxySource.clear();
    proxyOutput.clear();
    proxyCancel->store(false);
    proxyError->clear();
    if (status->text().contains(tr("正在生成兼容预览"))) {
        status->clear();
    }
}

void HydrocapEditorWindow::Workspace::stop()
{
    qDebug().noquote() << "[editor] stop() playerState=" << int(player->playbackState());
    stopPrime(false);
    timer->stop();
    player->pause();
    setEditorButtonIcon(play, icon(HydrocapIcon::Play), tr("播放"));
}

void HydrocapEditorWindow::Workspace::startPrime(qint64 target)
{
    if (timer->isActive() || priming) {
        return;
    }
    priming = true;
    primeTarget = target;
    const int generation = ++primeGeneration;
    audioOutput->setMuted(true);
    player->play();
    QTimer::singleShot(4000, &window, [this, generation] {
        if (!priming || generation != primeGeneration) {
            return;
        }
        stopPrime(true);
    });
}

void HydrocapEditorWindow::Workspace::stopPrime(bool restorePosition)
{
    if (!priming) {
        return;
    }
    priming = false;
    ++primeGeneration;
    if (!timer->isActive()) {
        player->pause();
        if (restorePosition && primeTarget >= 0) {
            player->setPosition(primeTarget);
        }
    }
    audioOutput->setMuted(false);
}

void HydrocapEditorWindow::Workspace::update()
{
    timeline->updateGeometryForDuration();
    timeline->update();
    const qint64 probe = std::min(timeline->position, project.duration() - 1);
    const auto hit = project.at(probe);
    const bool interacting = timeline->isDragging() || timeline->isScrubbing();
    if (!interacting && (hit.slice.asset.path != current.slice.asset.path
                         || hit.slice.in != current.slice.in
                         || hit.timelineStart != current.timelineStart)) {
        seek(timeline->position);
        return;
    }
    paintedPosition = timeline->position;
    updatePlayhead();
    if (!interacting) {
        refreshPreview();
    } else {
        updatePreviewHandles();
    }
}

void HydrocapEditorWindow::Workspace::updatePlayhead()
{
    time->setText(clockText(timeline->position) + QStringLiteral(" / ") + clockText(project.duration()));
    const int newX = timeline->x(timeline->position);
    if (paintedPosition >= 0) {
        const int oldX = timeline->x(paintedPosition);
        const int left = std::min(oldX, newX) - 8;
        const int right = std::max(oldX, newX) + 9;
        timeline->update(QRect(left, 0, right - left, timeline->height()));
    } else {
        timeline->update(QRect(newX - 8, 0, 17, timeline->height()));
    }
    paintedPosition = timeline->position;
    if (timeline->scroll && (timer->isActive() || timeline->isScrubbing())) {
        auto* bar = timeline->scroll->horizontalScrollBar();
        const int contentLeft = bar->value() + Timeline::gutter;
        const int contentRight = bar->value() + timeline->scroll->viewport()->width() - 24;
        if (newX > contentRight) {
            bar->setValue(std::max(0, newX - timeline->scroll->viewport()->width() + 24));
        } else if (newX < contentLeft) {
            bar->setValue(std::max(0, newX - Timeline::gutter - 24));
        }
    }
}

void HydrocapEditorWindow::Workspace::consumePreviewFrame()
{
    if (!window.isVisible() || !proxySource.isEmpty()) {
        return;
    }

    bool newImage = false;
    const auto revision = frameRevision->load(std::memory_order_relaxed);
    if (revision != displayedRevision && !current.slice.asset.image && !current.slice.asset.path.isEmpty()) {
        displayedRevision = revision;
        // Only the current surface is borrowed, and it is released before rendering the effects.
        auto image = sink->videoFrame().toImage();
        if (!image.isNull()) {
            lastFrame = std::move(image);
            newImage = true;
            if (priming) {
                stopPrime(true);
            }
        }
    }

    const bool effectTimeChanged = !project.effects.isEmpty() && renderedPosition != timeline->position;
    const bool blankWithEffects = lastFrame.isNull() && current.slice.length <= 0
        && effectActiveAt(project, timeline->position);
    const bool gapTimeChanged = lastFrame.isNull() && current.slice.length <= 0
        && renderedPosition != timeline->position;
    if (newImage || gapTimeChanged || ((!lastFrame.isNull() || blankWithEffects)
                     && (previewSize != preview->size() || effectTimeChanged))) {
        refreshPreview();
    }
}

void HydrocapEditorWindow::Workspace::refreshPreview()
{
    if (!proxySource.isEmpty()) {
        preview->setHandles({});
        return;
    }
    if (lastFrame.isNull()) {
        preview->setHandles({});
        const qint64 probe = std::min(timeline->position, project.duration() - 1);
        if (project.clips.isEmpty()) {
            preview->setText(tr("将素材拖到轨道开始剪辑"));
        } else if (probe < 0 || project.at(probe).slice.length == 0) {
            if (!effectActiveAt(project, timeline->position)) {
                preview->setText(tr("空白区间"));
                return;
            }
            previewSize = preview->size();
            const QSize size = canvasSize().scaled(previewSize, Qt::KeepAspectRatio);
            if (size.isEmpty()) {
                return;
            }
            QImage black(size, QImage::Format_RGB32);
            black.fill(Qt::black);
            preview->setPixmap(QPixmap::fromImage(renderFrame(black, project, timeline->position, size)));
            renderedPosition = timeline->position;
            updatePreviewHandles();
            return;
        } else {
            preview->setText(tr("正在等待视频帧…"));
        }
        return;
    }
    preview->setHandles({});
    previewSize = preview->size();
    const QSize size = canvasSize().scaled(previewSize, Qt::KeepAspectRatio);
    if (!size.isEmpty()) {
        preview->setPixmap(QPixmap::fromImage(renderFrame(lastFrame, project, timeline->position, size)));
        renderedPosition = timeline->position;
        updatePreviewHandles();
    }
}

int HydrocapEditorWindow::Workspace::activeSelectedEffect() const
{
    const int index = timeline->selectedEffect;
    if (index < 0 || index >= project.effects.size()) {
        return -1;
    }
    const auto& effect = project.effects[index];
    if (timeline->position < effect.start || timeline->position >= effect.start + effect.length) {
        return -1;
    }
    return index;
}

void HydrocapEditorWindow::Workspace::updatePreviewHandles()
{
    QVector<PreviewHandle> handles;
    const int index = activeSelectedEffect();
    if (index >= 0 && !preview->pixmap().isNull()) {
        const auto& effect = project.effects[index];
        const int skipZoom = effect.kind == EffectKind::Zoom ? index : -1;
        const QPointF base = effectAnchor(project, effect, timeline->position);
        handles.append({applyZooms(project, timeline->position, base, skipZoom), 0});
        if (effect.kind == EffectKind::Circle || effect.kind == EffectKind::Mosaic
            || effect.kind == EffectKind::Flash) {
            const QSize canvas = canvasSize();
            const double aspect = canvas.height() > 0 ? double(canvas.width()) / canvas.height()
                                                       : 16.0 / 9.0;
            const QPointF edge(base.x() + effect.radius / aspect, base.y());
            handles.append({applyZooms(project, timeline->position, edge, skipZoom), 1});
        }
    }
    preview->setHandles(handles);
}

void HydrocapEditorWindow::Workspace::beginPreviewEdit(int kind, const QPointF& point)
{
    const int index = activeSelectedEffect();
    if (index < 0) {
        return;
    }
    if (timer->isActive()) {
        stop();
    }
    const auto& effect = project.effects[index];
    const int skipZoom = effect.kind == EffectKind::Zoom ? index : -1;
    previewDragEffect = index;
    previewDragKind = kind;
    previewPressPoint = unapplyZooms(project, timeline->position, point, skipZoom);
    previewDragOffset = effect.offset;
    previewDragRadius = effect.radius;
    status->setText(kind == 1 ? tr("拖动调整作用范围") : tr("在预览上拖动调整效果位置"));
}

void HydrocapEditorWindow::Workspace::movePreviewEdit(const QPointF& point)
{
    if (previewDragEffect < 0 || previewDragEffect >= project.effects.size()) {
        return;
    }
    auto& effect = project.effects[previewDragEffect];
    const int skipZoom = effect.kind == EffectKind::Zoom ? previewDragEffect : -1;
    const QPointF framePoint = unapplyZooms(project, timeline->position, point, skipZoom);
    if (previewDragKind == 1 && (effect.kind == EffectKind::Circle
                                || effect.kind == EffectKind::Mosaic
                                || effect.kind == EffectKind::Flash)) {
        const QPointF base = effectAnchor(project, effect, timeline->position);
        const QSize canvas = canvasSize();
        const double aspect = canvas.height() > 0 ? double(canvas.width()) / canvas.height()
                                                   : 16.0 / 9.0;
        const double radius = std::hypot((framePoint.x() - base.x()) * aspect,
                                         framePoint.y() - base.y());
        effect.radius = std::clamp(radius, 0.03, 0.45);
    } else {
        const QPointF delta = framePoint - previewPressPoint;
        effect.offset = QPointF(std::clamp(previewDragOffset.x() + delta.x(), -1.0, 1.0),
                                std::clamp(previewDragOffset.y() + delta.y(), -1.0, 1.0));
    }
    timeline->resetHover();
    update();
}

void HydrocapEditorWindow::Workspace::endPreviewEdit()
{
    if (previewDragEffect >= 0 && previewDragEffect < project.effects.size()) {
        timeline->resetHover();
        update();
    }
    previewDragEffect = -1;
    previewDragKind = 0;
    status->clear();
}

void HydrocapEditorWindow::Workspace::adjustPreview(int steps)
{
    const int index = activeSelectedEffect();
    if (index < 0) {
        return;
    }
    auto& effect = project.effects[index];
    bool changed = false;
    if (effect.kind == EffectKind::Zoom) {
        effect.zoom = std::clamp(effect.zoom + steps * 0.1, 1.0, 6.0);
        changed = true;
    } else if (effect.kind == EffectKind::Label) {
        effect.zoom = std::clamp(effect.zoom + steps * 0.1, 0.3, 5.0);
        changed = true;
    } else if (effect.kind == EffectKind::Circle || effect.kind == EffectKind::Mosaic
               || effect.kind == EffectKind::Flash) {
        effect.radius = std::clamp(effect.radius + steps * 0.01, 0.03, 0.45);
        changed = true;
    }
    if (changed) {
        timeline->resetHover();
        update();
    }
}

bool HydrocapEditorWindow::Workspace::insertEffect(EffectKind kind, qint64 position, int track)
{
    if (project.duration() < 100) {
        showErrorNotice(&window, tr("剪辑提示"), tr("请先添加视频素材。"));
        return false;
    }
    qint64 start = std::clamp(position, qint64(0), project.duration() - 100);
    if (kind != EffectKind::Key) {
        const auto hit = project.at(start);
        qint64 distance = clickSnapDistance(timeline->pixelsPerSecond);
        qint64 snapped = start;
        for (const auto& click : hit.slice.asset.clicks) {
            const qint64 candidate = hit.timelineStart + click.time - hit.slice.in;
            if (candidate >= hit.timelineStart && candidate < hit.timelineStart + hit.slice.length
                && std::abs(candidate - start) < distance) {
                distance = std::abs(candidate - start);
                snapped = candidate;
            }
        }
        start = std::min(snapped, project.duration() - 100);
    }
    Effect effect = makeEffect(kind, start, std::min<qint64>(1000, project.duration() - start));
    if (effect.length < 100) {
        showErrorNotice(&window, tr("剪辑提示"), tr("当前位置无法放置该效果。"));
        return false;
    }
    int chosen = -1;
    if (track >= 0 && track < project.tracks.size()) {
        effect.track = track;
        if (project.canPlace(effect)) {
            chosen = track;
        }
    }
    if (chosen < 0) {
        for (int t = 0; t < project.tracks.size(); ++t) {
            effect.track = t;
            if (project.canPlace(effect)) {
                chosen = t;
                break;
            }
        }
    }
    if (chosen < 0) {
        int number = int(project.tracks.size()) + 1;
        QString name;
        do {
            name = tr("效果 %1").arg(number++);
        } while (project.tracks.contains(name));
        project.tracks.append(name);
        chosen = int(project.tracks.size()) - 1;
        effect.track = chosen;
        if (!project.canPlace(effect)) {
            project.tracks.removeLast();
            showErrorNotice(&window, tr("剪辑提示"), tr("此位置与同轨道的效果重叠。请选择空位或另一条轨道。"));
            return false;
        }
    }
    effect.track = chosen;
    status->clear();
    timeline->activeTrack = chosen;
    project.effects.append(effect);
    timeline->selectedEffect = int(project.effects.size()) - 1;
    timeline->selectedClips.clear();
    timeline->resetHover();
    update();
    return true;
}

bool HydrocapEditorWindow::Workspace::insertDroppedEffects(const QVector<Effect>& planned)
{
    if (planned.isEmpty()) {
        return false;
    }
    int neededTracks = int(project.tracks.size());
    int chosenTrack = -1;
    QVector<Effect> accepted;
    accepted.reserve(planned.size());
    for (const auto& item : planned) {
        Effect effect = item;
        if (effect.kind < EffectKind::Zoom || effect.kind > EffectKind::Label
            || effect.track < 0 || effect.start < 0 || effect.length < 100
            || effect.start + effect.length > project.duration()) {
            showErrorNotice(&window, tr("剪辑提示"), tr("当前位置无法放置该效果。"));
            return false;
        }
        if (effect.track < project.tracks.size() && !project.canPlace(effect)) {
            showErrorNotice(&window, tr("剪辑提示"), tr("此位置与同轨道的效果重叠。请选择空位或另一条轨道。"));
            return false;
        }
        for (const auto& other : accepted) {
            if (other.track == effect.track
                && effect.start < other.start + other.length
                && other.start < effect.start + effect.length) {
                showErrorNotice(&window, tr("剪辑提示"), tr("放置位置冲突，请重试。"));
                return false;
            }
        }
        neededTracks = std::max(neededTracks, effect.track + 1);
        chosenTrack = effect.track;
        accepted.append(effect);
    }
    while (project.tracks.size() < neededTracks) {
        int number = int(project.tracks.size()) + 1;
        QString name;
        do {
            name = tr("效果 %1").arg(number++);
        } while (project.tracks.contains(name));
        project.tracks.append(name);
    }
    for (const auto& effect : accepted) {
        project.effects.append(effect);
    }
    status->clear();
    timeline->activeTrack = chosenTrack;
    timeline->selectedEffect = int(project.effects.size()) - 1;
    timeline->selectedClips.clear();
    timeline->resetHover();
    update();
    return true;
}

void HydrocapEditorWindow::Workspace::editProperties(int index)
{
    stop();
    const auto effect = project.effects[index];
    QDialog dialog(&window);
    dialog.setWindowTitle(effectName(effect.kind));
    auto* form = new QFormLayout(&dialog);
    const auto number = [&dialog, form](const QString& title, double min, double max, double value,
                                       const QString& suffix = QString()) {
        auto* field = new QDoubleSpinBox(&dialog);
        field->setDecimals(3);
        field->setRange(min, max);
        field->setValue(value);
        field->setSuffix(suffix);
        form->addRow(title, field);
        return field;
    };
    auto* begin = number(tr("开始位置"), 0, std::max(0.0, (project.duration()-100)/1000.0),
                         effect.start / 1000.0, tr(" 秒"));
    auto* length = number(tr("时长"), .1, project.duration() / 1000.0,
                          effect.length / 1000.0, tr(" 秒"));
    auto* track = new HydrocapComboBox(&dialog);
    track->addItems(project.tracks);
    track->setCurrentIndex(effect.track);
    form->addRow(tr("轨道"), track);
    QDoubleSpinBox* x = nullptr;
    QDoubleSpinBox* y = nullptr;
    QDoubleSpinBox* multiplier = nullptr;
    QDoubleSpinBox* radius = nullptr;
    QDoubleSpinBox* block = nullptr;
    QDoubleSpinBox* animation = nullptr;
    QComboBox* curve = nullptr;
    QLineEdit* label = nullptr;
    QCheckBox* follow = nullptr;
    QCheckBox* enterAnimation = nullptr;
    QCheckBox* exitAnimation = nullptr;
    if (followsMouse(effect.kind)) {
        follow = new QCheckBox(tr("跟随鼠标"), &dialog);
        follow->setObjectName(QStringLiteral("editorEffectFollow"));
        follow->setChecked(effect.follow);
        form->addRow(tr("位置跟踪"), follow);
    }
    const bool textEffect = effect.kind == EffectKind::Label;
    if (textEffect) {
        label = new QLineEdit(effect.text, &dialog);
        label->setObjectName(QStringLiteral("editorEffectText"));
        label->setMaxLength(120);
        form->addRow(tr("显示文字"), label);
    }
    if (effect.kind == EffectKind::Label) {
        x = number(tr("文字水平位置偏移"), -50, 50, effect.offset.x() * 100, QStringLiteral("%"));
        y = number(tr("文字垂直位置偏移"), -50, 50, effect.offset.y() * 100, QStringLiteral("%"));
    } else if (effect.kind == EffectKind::Key) {
        x = number(tr("按键水平位置偏移"), -100, 100, effect.offset.x() * 100, QStringLiteral("%"));
        y = number(tr("按键垂直位置偏移"), -100, 100, effect.offset.y() * 100, QStringLiteral("%"));
    } else {
        x = number(tr("点击中心水平偏移"), -100, 100, effect.offset.x() * 100, QStringLiteral("%"));
        y = number(tr("点击中心垂直偏移"), -100, 100, effect.offset.y() * 100, QStringLiteral("%"));
    }
    if (effect.kind == EffectKind::Zoom || effect.kind == EffectKind::Label) {
        multiplier = number(effect.kind == EffectKind::Label ? tr("字号倍率") : tr("放大倍数"),
                            effect.kind == EffectKind::Label ? 0.3 : 1,
                            effect.kind == EffectKind::Label ? 5 : 6, effect.zoom,
                            QStringLiteral("×"));
    }
    if (effect.kind == EffectKind::Circle || effect.kind == EffectKind::Mosaic
        || effect.kind == EffectKind::Flash) {
        radius = number(tr("作用区域半径"), 3, 45, effect.radius * 100, QStringLiteral("%"));
    }
    if (effect.kind == EffectKind::Mosaic) {
        block = number(tr("马赛克块大小"), 1, 12, effect.blockSize * 100, QStringLiteral("%"));
    }
    enterAnimation = new QCheckBox(tr("开始动画"), &dialog);
    enterAnimation->setObjectName(QStringLiteral("editorEffectEnterAnimation"));
    enterAnimation->setChecked(effect.enterAnimation);
    enterAnimation->setToolTip(tr("取消后效果会从片段开始就保持完整，不播放入场动画。"));
    form->addRow(tr("开始动画"), enterAnimation);
    exitAnimation = new QCheckBox(tr("退出动画"), &dialog);
    exitAnimation->setObjectName(QStringLiteral("editorEffectExitAnimation"));
    exitAnimation->setChecked(effect.exitAnimation);
    exitAnimation->setToolTip(tr("取消后效果会保持到最后时刻，不播放末尾的淡出动画。"));
    form->addRow(tr("退出动画"), exitAnimation);
    animation = number(tr("动画时长"), 0, 10000, effect.animation, tr(" 毫秒"));
    curve = new HydrocapComboBox(&dialog);
    curve->setObjectName(QStringLiteral("editorEffectCurve"));
    curve->addItems({tr("线性"), tr("缓入缓出"), tr("缓出")});
    curve->setCurrentIndex(effect.curve);
    form->addRow(tr("动画曲线"), curve);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    form->addRow(buttons);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    Effect candidate = effect;
    candidate.track = track->currentIndex();
    candidate.start = qRound64(begin->value() * 1000);
    candidate.length = std::min(qRound64(length->value() * 1000), project.duration() - candidate.start);
    if (!project.canPlace(candidate, index)) {
        showErrorNotice(&window, tr("剪辑提示"), tr("这项编辑会与同轨效果重叠。片段已保留原位置。"));
        return;
    }
    if (label) {
        candidate.text = label->text();
    }
    if (x && y) {
        candidate.offset = QPointF(x->value() / 100, y->value() / 100);
    }
    if (multiplier) {
        candidate.zoom = multiplier->value();
    }
    if (radius) {
        candidate.radius = radius->value() / 100;
    }
    if (block) {
        candidate.blockSize = block->value() / 100;
    }
    candidate.animation = qRound64(animation->value());
    candidate.curve = curve->currentIndex();
    candidate.enterAnimation = enterAnimation->isChecked();
    candidate.exitAnimation = exitAnimation->isChecked();
    if (follow) {
        candidate.follow = follow->isChecked();
    }
    project.effects[index] = candidate;
    status->clear();
    timeline->activeTrack = candidate.track;
    timeline->resetHover();
    seek(candidate.start);
}

void HydrocapEditorWindow::Workspace::editClip(int index)
{
    stop();
    const Clip clip = project.clips[index];
    QDialog dialog(&window);
    dialog.setWindowTitle(tr("编辑素材区间"));
    auto* form = new QFormLayout(&dialog);
    auto* start = new QDoubleSpinBox(&dialog);
    auto* end = new QDoubleSpinBox(&dialog);
    auto* track = new HydrocapComboBox(&dialog);
    track->addItems(project.videoTracks);
    track->setCurrentIndex(std::clamp(clip.track, 0, int(project.videoTracks.size()) - 1));
    for (auto* field : {start, end}) {
        field->setDecimals(3);
        field->setMaximum(clip.length() / 1000.0);
        field->setSuffix(tr(" 秒"));
    }
    end->setValue(end->maximum());
    form->addRow(tr("轨道"), track);
    form->addRow(tr("保留起点"), start);
    form->addRow(tr("保留终点"), end);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    form->addRow(buttons);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    const auto begin = qRound64(start->value() * 1000);
    const auto finish = qRound64(end->value() * 1000);
    if (finish - begin < std::min<qint64>(100, clip.length())) {
        showErrorNotice(&window, tr("剪辑提示"), tr("请选择有效的素材区间。"));
        return;
    }
    Clip candidate{section(clip, begin, finish), clip.start + begin};
    candidate.track = std::clamp(track->currentIndex(), 0, int(project.videoTracks.size()) - 1);
    if (!project.canPlaceClip(candidate, index)) {
        showErrorNotice(&window, tr("剪辑提示"), tr("此位置与同轨道的素材重叠。请选择其他轨道。"));
        return;
    }
    project.clips[index] = candidate;
    timeline->activeVideoTrack = candidate.track;
    fitEffectsToDuration();
    timeline->resetHover();
    seek(timeline->position);
}

void HydrocapEditorWindow::Workspace::fitEffectsToDuration()
{
    const auto duration = project.duration();
    const int originalSelection = timeline->selectedEffect;
    int selected = originalSelection;
    bool adjusted = false;
    const auto removeEffect = [this, &selected, &adjusted](int index) {
        project.effects.removeAt(index);
        adjusted = true;
        if (selected == index) {
            selected = -1;
        } else if (selected > index) {
            --selected;
        }
    };
    for (int index = project.effects.size() - 1; index >= 0; --index) {
        auto& effect = project.effects[index];
        if (effect.start >= duration) {
            removeEffect(index);
            continue;
        }
        if (effect.start + effect.length > duration) {
            effect.length = duration - effect.start;
            adjusted = true;
        }
        if (effect.length < 100) {
            removeEffect(index);
        }
    }
    timeline->selectedEffect = selected;
    if (timeline->rangeBegin >= 0) {
        timeline->rangeBegin = std::min(timeline->rangeBegin, duration);
    }
    if (timeline->rangeEnd >= 0) {
        timeline->rangeEnd = std::min(timeline->rangeEnd, duration);
    }
    if (adjusted) {
        status->setText(tr("效果已随素材时长自动调整。"));
        timeline->resetHover();
    }
}

void HydrocapEditorWindow::Workspace::split()
{
    if (timeline->selectedEffect >= 0 && timeline->selectedEffect < project.effects.size()) {
        cutAt(timeline->position,
              int(project.videoTracks.size()) + project.effects[timeline->selectedEffect].track);
    } else if (!timeline->selectedClips.isEmpty()) {
        cutAt(timeline->position, project.clips[*timeline->selectedClips.begin()].track);
    } else {
        cutAt(timeline->position, timeline->activeVideoTrack);
    }
}

void HydrocapEditorWindow::Workspace::cutAt(qint64 at, int row)
{
    stop();
    if (row < int(project.videoTracks.size())) {
        const int index = project.clipIndexAt(at, row);
        if (index < 0) {
            showErrorNotice(&window, tr("剪辑提示"), tr("当前位置没有素材可剪开。"));
            return;
        }
        const auto clip = project.clips[index];
        const qint64 point = at - clip.start;
        const qint64 minPiece = std::min<qint64>(100, clip.length() / 2);
        if (point < minPiece || clip.length() - point < minPiece) {
            showErrorNotice(&window, tr("剪辑提示"), tr("剪开位置离素材端点太近（至少需要 100 毫秒）。"));
            return;
        }
        Clip left{section(clip, 0, point), clip.start};
        Clip right{section(clip, point, clip.length()), clip.start + point};
        left.track = clip.track;
        right.track = clip.track;
        project.clips[index] = left;
        project.clips.insert(index + 1, right);
        timeline->selectedClips = {index, index + 1};
        timeline->selectedEffect = -1;
        timeline->resetHover();
        status->clear();
        update();
        return;
    }
    const int track = row - int(project.videoTracks.size());
    if (track < 0 || track >= project.tracks.size()) {
        showErrorNotice(&window, tr("剪辑提示"), tr("当前位置没有可剪开的效果。"));
        return;
    }
    for (int index = 0; index < project.effects.size(); ++index) {
        auto& effect = project.effects[index];
        if (effect.track != track || at <= effect.start
            || at >= effect.start + effect.length) {
            continue;
        }
        const qint64 point = at - effect.start;
        const qint64 originalLength = effect.length;
        if (point < 100 || originalLength - point < 100) {
            showErrorNotice(&window, tr("剪辑提示"), tr("剪开位置离效果端点太近（至少需要 100 毫秒）。"));
            return;
        }
        Effect right = effect;
        effect.length = point;
        right.start = at;
        right.length = originalLength - point;
        project.effects.append(right);
        timeline->selectedEffect = index;
        timeline->activeTrack = track;
        timeline->resetHover();
        status->clear();
        update();
        return;
    }
    showErrorNotice(&window, tr("剪辑提示"), tr("当前位置没有可剪开的效果。"));
}

void HydrocapEditorWindow::Workspace::merge()
{
    stop();
    auto selected = timeline->selectedClips.values();
    if (selected.size() < 2) {
        showErrorNotice(&window, tr("剪辑提示"), tr("按住 Ctrl 选择时间上首尾相接的两个或更多素材。"));
        return;
    }
    std::sort(selected.begin(), selected.end(), [this](int a, int b) {
        return project.clips[a].start < project.clips[b].start;
    });
    for (int i = 1; i < selected.size(); ++i) {
        if (project.clips[selected[i]].track != project.clips[selected.front()].track
            || project.clips[selected[i]].start != project.clips[selected[i - 1]].end()) {
            showErrorNotice(&window, tr("剪辑提示"), tr("只能合并同一轨道上时间首尾相接的素材。"));
            return;
        }
    }
    const int first = selected.front();
    Clip merged = project.clips[first];
    for (int i = 1; i < selected.size(); ++i) {
        merged.slices.append(project.clips[selected[i]].slices);
    }
    auto removed = selected;
    std::sort(removed.begin(), removed.end(), std::greater<int>());
    for (const int index : removed) {
        project.clips.removeAt(index);
    }
    int newIndex = first;
    for (const int index : removed) {
        if (index < first) {
            --newIndex;
        }
    }
    project.clips.insert(newIndex, merged);
    timeline->selectedClips = {newIndex};
    timeline->selectedEffect = -1;
    timeline->resetHover();
    status->clear();
    update();
}

void HydrocapEditorWindow::Workspace::remove()
{
    stop();
    if (timeline->selectedEffect < 0 && timeline->selectedClips.isEmpty()) {
        showErrorNotice(&window, tr("剪辑提示"), tr("请选择要删除的素材或效果。"));
        return;
    }
    if (timeline->selectedEffect >= 0) {
        project.effects.removeAt(timeline->selectedEffect);
        timeline->selectedEffect = -1;
    } else {
        auto selected = timeline->selectedClips.values();
        std::sort(selected.begin(), selected.end(), std::greater<int>());
        for (const auto index : selected) {
            project.clips.removeAt(index);
        }
        timeline->selectedClips.clear();
        fitEffectsToDuration();
    }
    timeline->resetHover();
    seek(timeline->position);
}

QPair<qint64, qint64> HydrocapEditorWindow::Workspace::selection() const
{
    if (timeline->selectedEffect >= 0) {
        const auto& effect = project.effects[timeline->selectedEffect];
        return {effect.start, effect.start + effect.length};
    }
    qint64 from = -1;
    qint64 to = 0;
    for (int index = 0; index < project.clips.size(); ++index) {
        if (!timeline->selectedClips.contains(index)) {
            continue;
        }
        const auto& clip = project.clips[index];
        from = from < 0 ? clip.start : std::min(from, clip.start);
        to = std::max(to, clip.end());
    }
    return from < 0 ? QPair<qint64, qint64>{0, 0} : QPair<qint64, qint64>{from, to};
}

QSize HydrocapEditorWindow::Workspace::canvasSize() const
{
    auto source = assetCache.value(original).videoSize;
    if (!source.isValid() && !project.clips.isEmpty()) {
        source = project.clips.first().slices.first().asset.videoSize;
    }
    if (!source.isValid()) {
        return renderSize;
    }
    return {std::max(2, source.width() & ~1), std::max(2, source.height() & ~1)};
}

void HydrocapEditorWindow::Workspace::exportVideo()
{
    qInfo().noquote() << "[editor] 导出按钮触发 running=" << exportWatcher->isRunning()
                      << "duration=" << project.duration();
    if (exportWatcher->isRunning()) {
        cancelled.store(true);
        exportButton->setEnabled(false);
        return;
    }
    if (project.duration() <= 0) {
        qWarning().noquote() << "[editor] 导出被忽略：项目时长为 0";
        showErrorNotice(&window, tr("剪辑提示"), tr("请先添加视频素材。"));
        return;
    }
    stop();
    QDialog dialog(&window);
    dialog.setWindowTitle(tr("导出选项"));
    auto* form = new QFormLayout(&dialog);
    auto* format = new HydrocapComboBox(&dialog);
    format->setObjectName(QStringLiteral("editorExportFormat"));
    format->addItems({QStringLiteral("MP4"), QStringLiteral("MKV"), QStringLiteral("WebM")});
    auto* scope = new HydrocapComboBox(&dialog);
    scope->setObjectName(QStringLiteral("editorExportScope"));
    scope->addItems({tr("完整导出"), tr("区间导出"), tr("选中范围导出")});
    auto* from = new QDoubleSpinBox(&dialog);
    auto* to = new QDoubleSpinBox(&dialog);
    for (auto* field : {from, to}) {
        field->setDecimals(3);
        field->setMaximum(project.duration() / 1000.0);
        field->setSuffix(tr(" 秒"));
    }
    const auto updateRange = [this, scope, from, to] {
        QPair<qint64, qint64> span{0, project.duration()};
        if (scope->currentIndex() == 1) {
            span.first = std::max(qint64(0), timeline->rangeBegin);
            span.second = timeline->rangeEnd < 0 ? span.second : timeline->rangeEnd;
        } else if (scope->currentIndex() == 2) {
            span = selection();
        }
        from->setValue(span.first / 1000.0);
        to->setValue(span.second / 1000.0);
        from->setEnabled(scope->currentIndex() == 1);
        to->setEnabled(scope->currentIndex() == 1);
    };
    QObject::connect(scope, &QComboBox::currentIndexChanged, &dialog, updateRange);
    updateRange();
    auto* resolution = new HydrocapComboBox(&dialog);
    const QSize native = canvasSize();
    resolution->addItem(tr("原始画布 (%1 × %2)").arg(native.width()).arg(native.height()), native);
    for (int height : {720, 1080}) {
        const QSize size(std::max(2, qRound(native.width() * double(height) / native.height()) & ~1),
                         height);
        if (size != native) {
            resolution->addItem(tr("%1 × %2").arg(size.width()).arg(size.height()), size);
        }
    }
    form->addRow(tr("格式"), format);
    form->addRow(tr("分辨率"), resolution);
    form->addRow(tr("范围"), scope);
    form->addRow(tr("起点"), from);
    form->addRow(tr("终点"), to);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    form->addRow(buttons);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    const qint64 start = qRound64(from->value() * 1000);
    const qint64 end = qRound64(to->value() * 1000);
    if (end <= start) {
        showErrorNotice(&window, tr("剪辑提示"), tr("请选中素材或效果，或设置有效的导出区间。"));
        return;
    }
    const auto suffix = format->currentText().toLower();
    qInfo().noquote() << "[editor] 导出参数 format=" << format->currentText()
                      << "scope=" << scope->currentText() << "range=" << start << "-" << end
                      << "resolution=" << resolution->currentData().toSize();
    const QFileInfo source(original);
    exportPath = QFileDialog::getSaveFileName(&window, tr("保存导出视频"),
        source.dir().filePath(source.completeBaseName() + QStringLiteral("_edit.") + suffix),
        tr("视频 (*.%1)").arg(suffix), nullptr, QFileDialog::DontUseNativeDialog);
    if (exportPath.isEmpty()) {
        return;
    }
    if (!exportPath.endsWith(QLatin1Char('.') + suffix, Qt::CaseInsensitive)) {
        exportPath += QLatin1Char('.') + suffix;
    }
    if (QFileInfo::exists(exportPath) && !QFile::remove(exportPath)) {
        showErrorNotice(&window, tr("剪辑提示"), tr("无法覆盖已有文件：%1").arg(QDir::toNativeSeparators(exportPath)));
        return;
    }
    cancelled.store(false);
    exportProgress.store(0);
    qInfo().noquote() << "[editor] 导出线程启动 path=" << exportPath;
    setEditorButtonIcon(exportButton, icon(HydrocapIcon::Stop), tr("取消导出"));
    exportButton->setText(tr("取消导出"));
    exportTimer->start();
    const ExportRequest request{project, start, end, exportPath, resolution->currentData().toSize()};
    exportWatcher->setFuture(QtConcurrent::run([this, request] {
        return exportProject(request, cancelled, exportProgress);
    }));
}

HydrocapEditorWindow::HydrocapEditorWindow(QWidget* parent)
    : QDialog(parent, Qt::Window | Qt::WindowMinMaxButtonsHint | Qt::WindowCloseButtonHint),
      m_workspace(std::make_unique<Workspace>(*this))
{
    connect(this, &QDialog::finished, this, [this] { m_workspace->stop(); });
}

void HydrocapEditorWindow::resizeEvent(QResizeEvent* event)
{
    QDialog::resizeEvent(event);
    if (m_workspace) {
        m_workspace->relayout();
    }
}

HydrocapEditorWindow::~HydrocapEditorWindow() = default;

void HydrocapEditorWindow::openRecording(const QString& path, const QString& directory)
{
    qInfo().noquote() << "[editor] 打开剪辑窗口 path=" << path << "directory=" << directory;
    m_workspace->open(path, directory);
    if (isMinimized()) {
        showNormal();
    } else {
        show();
    }
    raise();
    activateWindow();
}

} // namespace hydrocap::gui
