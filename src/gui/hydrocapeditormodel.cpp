#include "gui/hydrocapeditormodel.h"

#include "media/hydrocapmediaengine.h"

#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMediaMetaData>
#include <QMediaPlayer>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

#include <algorithm>
#include <cmath>

namespace hydrocap::gui::editor {
namespace {

bool sameAsset(const Asset& a, const Asset& b)
{
    return a.path == b.path && a.length == b.length && a.image == b.image && a.audio == b.audio
        && a.videoSize == b.videoSize && a.fps == b.fps;
}

bool sameSlice(const Slice& a, const Slice& b)
{
    return a.in == b.in && a.length == b.length && sameAsset(a.asset, b.asset);
}

bool sameClip(const Clip& a, const Clip& b)
{
    if (a.start != b.start || a.track != b.track || a.slices.size() != b.slices.size()) {
        return false;
    }
    for (qsizetype i = 0; i < a.slices.size(); ++i) {
        if (!sameSlice(a.slices[i], b.slices[i])) {
            return false;
        }
    }
    return true;
}

bool sameCamera(const CameraSettings& a, const CameraSettings& b)
{
    return a.mode == b.mode && a.sensitivity == b.sensitivity && a.edgeMargin == b.edgeMargin
        && a.settleMs == b.settleMs && a.confirmMs == b.confirmMs
        && a.motionCurve == b.motionCurve && a.framing == b.framing
        && a.limitToSource == b.limitToSource && a.edgeResponse == b.edgeResponse;
}

bool sameEffect(const Effect& a, const Effect& b)
{
    if (a.kind != b.kind || a.start != b.start || a.length != b.length || a.offset != b.offset
        || a.zoom != b.zoom || a.radius != b.radius || a.blockSize != b.blockSize
        || a.animation != b.animation || a.curve != b.curve || a.text != b.text
        || a.track != b.track || a.follow != b.follow || a.enterAnimation != b.enterAnimation
        || a.exitAnimation != b.exitAnimation || a.connectAuto != b.connectAuto
        || a.autoRun != b.autoRun || a.autoTarget != b.autoTarget || a.autoScene != b.autoScene
        || a.manualFocus != b.manualFocus || a.triggerOffset != b.triggerOffset
        || a.opacity != b.opacity || a.cameraExitMs != b.cameraExitMs
        || a.cameraGuides != b.cameraGuides || !sameCamera(a.camera, b.camera)) {
        return false;
    }
    for (std::size_t i = 0; i < a.channels.size(); ++i) {
        if (!sameAnimation(a.channels[i], b.channels[i])) {
            return false;
        }
    }
    return true;
}

bool sameAutoZoom(const AutoZoomSettings& a, const AutoZoomSettings& b)
{
    return a.zoom == b.zoom && a.leadMs == b.leadMs && a.holdMs == b.holdMs
        && a.returnMs == b.returnMs && a.mergeMs == b.mergeMs
        && a.mergeRadius == b.mergeRadius && a.connect == b.connect;
}

QJsonObject pointToJson(const QPointF& pt)
{
    return QJsonObject{{QStringLiteral("x"), pt.x()}, {QStringLiteral("y"), pt.y()}};
}

QPointF pointFromJson(const QJsonObject& obj, const QPointF& fallback = {})
{
    return QPointF(obj.value(QStringLiteral("x")).toDouble(fallback.x()),
                   obj.value(QStringLiteral("y")).toDouble(fallback.y()));
}

} // namespace

bool Project::canPlace(const Effect& candidate, int ignored) const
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

qint64 Project::duration() const
{
    qint64 result = 0;
    for (const auto& clip : clips) {
        result = std::max(result, clip.end());
    }
    return result;
}

int Project::clipIndexAt(qint64 position, int track) const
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

qint64 Project::nextClipStart(qint64 position) const
{
    qint64 next = duration();
    for (const auto& clip : clips) {
        if (clip.start > position) {
            next = std::min(next, clip.start);
        }
    }
    return next;
}

bool Project::canPlaceClip(const Clip& candidate, int ignored) const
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

Hit Project::at(qint64 position) const
{
    if (position < 0) {
        return {};
    }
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

bool isCameraEffect(EffectKind kind)
{
    return kind == EffectKind::Camera || kind == EffectKind::Zoom;
}

bool validEffectKind(int value)
{
    return value >= int(EffectKind::Zoom) && value <= int(EffectKind::Camera);
}

QString effectName(EffectKind kind)
{
    switch (kind) {
    case EffectKind::Zoom: return QObject::tr("放大");
    case EffectKind::Circle: return QObject::tr("圆圈聚焦");
    case EffectKind::Key: return QObject::tr("按键显示");
    case EffectKind::Mosaic: return QObject::tr("区域马赛克");
    case EffectKind::Flash: return QObject::tr("点击闪光");
    case EffectKind::Label: return QObject::tr("文字标注");
    case EffectKind::Camera: return QObject::tr("摄像机");
    }
    return {};
}

bool followsMouse(EffectKind kind)
{
    return isCameraEffect(kind) || kind == EffectKind::Circle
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
    case EffectKind::Camera: return QObject::tr("用取景框和关键帧编排推拉、平移，也可平稳跟随鼠标");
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
    case EffectKind::Camera: return QColor("#326b7a");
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

quint64 newSettingsId()
{
    static quint64 s_next = 1;
    return s_next++;
}

bool trackingEnabled(const Effect& effect)
{
    return isCameraEffect(effect.kind) ? effect.camera.mode == CameraMode::Follow : effect.follow;
}

void setTrackingEnabled(Effect& effect, bool enabled)
{
    if (isCameraEffect(effect.kind)) {
        effect.camera.mode = enabled ? CameraMode::Follow : CameraMode::Manual;
    } else {
        effect.follow = enabled;
    }
}

bool hasRadius(EffectKind kind)
{
    return kind == EffectKind::Circle || kind == EffectKind::Mosaic || kind == EffectKind::Flash;
}

PropertyUi propertyUi(EffectKind kind, Property property)
{
    switch (property) {
    case Property::X: return {isCameraEffect(kind) ? QObject::tr("取景水平偏移")
                                                   : QObject::tr("水平偏移"), -1, 1, 100, QStringLiteral(" %")};
    case Property::Y: return {isCameraEffect(kind) ? QObject::tr("取景垂直偏移")
                                                   : QObject::tr("垂直偏移"), -1, 1, 100, QStringLiteral(" %")};
    case Property::Scale:
        if (kind == EffectKind::Label) {
            return {QObject::tr("字号倍率"), 0.3, 5, 1, QStringLiteral(" ×")};
        }
        return {kind == EffectKind::Camera ? QObject::tr("镜头倍率") : QObject::tr("放大倍数"),
                1, 10, 1, QStringLiteral(" ×")};
    case Property::Radius: return {QObject::tr("区域半径"), 0.03, 0.45, 100, QStringLiteral(" %")};
    case Property::Opacity: return {QObject::tr("不透明度"), 0, 1, 100, QStringLiteral(" %")};
    case Property::Count: break;
    }
    return {{}, 0, 1, 1, {}};
}

double baseProperty(const Effect& effect, Property property)
{
    switch (property) {
    case Property::X: return effect.offset.x();
    case Property::Y: return effect.offset.y();
    case Property::Scale: return effect.zoom;
    case Property::Radius: return effect.radius;
    case Property::Opacity: return effect.opacity;
    case Property::Count: break;
    }
    return 0;
}

void setBaseProperty(Effect& effect, Property property, double value)
{
    switch (property) {
    case Property::X: effect.offset.setX(value); break;
    case Property::Y: effect.offset.setY(value); break;
    case Property::Scale: effect.zoom = value; break;
    case Property::Radius: effect.radius = value; break;
    case Property::Opacity: effect.opacity = value; break;
    case Property::Count: break;
    }
}

double propertyAt(const Effect& effect, Property property, qint64 time)
{
    return valueAt(effect.channels[int(property)], time - effect.start,
                   baseProperty(effect, property));
}

bool hasPropertyGroup(EffectKind kind, Property group)
{
    switch (group) {
    case Property::X: return true;
    case Property::Scale: return isCameraEffect(kind) || kind == EffectKind::Label;
    case Property::Radius: return hasRadius(kind);
    case Property::Opacity: return !isCameraEffect(kind) && kind != EffectKind::Mosaic;
    default: return false;
    }
}

QString propertyGroupName(EffectKind kind, Property group)
{
    if (group == Property::X) {
        return isCameraEffect(kind) ? QObject::tr("取景位置") : QObject::tr("位置");
    }
    return propertyUi(kind, group).name;
}

std::array<Property, 2> propertyGroup(Property group)
{
    return group == Property::X ? std::array{Property::X, Property::Y}
                                : std::array{group, Property::Count};
}

bool keyAt(const Channel& channel, qint64 time)
{
    const auto found = findKey(channel, time);
    return found != channel.cend() && found->time == time;
}

bool sameAnimation(const Channel& a, const Channel& b)
{
    return std::equal(a.cbegin(), a.cend(), b.cbegin(), b.cend(), [](const Keyframe& x, const Keyframe& y) {
        return x.time == y.time && x.value == y.value && x.curve == y.curve
            && x.first == y.first && x.second == y.second;
    });
}

bool removePropertyKey(Effect& effect, Property property, qint64 local)
{
    auto& channel = effect.channels[int(property)];
    const auto found = findKey(channel, local);
    if (found == channel.cend() || found->time != local) {
        return false;
    }
    const auto value = found->value;
    channel.removeAt(found - channel.cbegin());
    if (channel.isEmpty()) {
        setBaseProperty(effect, property, value);
    }
    return true;
}

void setPositionAt(Effect& effect, qint64 time, QPointF position)
{
    position = {std::clamp(position.x(), -1.0, 1.0), std::clamp(position.y(), -1.0, 1.0)};
    auto& x = effect.channels[int(Property::X)];
    auto& y = effect.channels[int(Property::Y)];
    if (x.isEmpty() && y.isEmpty()) {
        effect.offset = position;
    } else {
        setValue(x, time - effect.start, position.x());
        setValue(y, time - effect.start, position.y());
    }
}

void setPropertyAt(Effect& effect, Property property, qint64 time, double value)
{
    if (property == Property::X || property == Property::Y) {
        setPositionAt(effect, time, {property == Property::X ? value : propertyAt(effect, Property::X, time),
                                     property == Property::Y ? value : propertyAt(effect, Property::Y, time)});
        return;
    }
    const auto ui = propertyUi(effect.kind, property);
    value = std::clamp(value, ui.min, ui.max);
    auto& channel = effect.channels[int(property)];
    if (channel.isEmpty()) {
        setBaseProperty(effect, property, value);
    } else {
        setValue(channel, time - effect.start, value);
    }
}

void rebaseEffectContent(Effect& effect, qint64 delta)
{
    rebase(effect.channels, delta);
    effect.triggerOffset -= delta;
}

Effect makeEffect(EffectKind kind, qint64 start, qint64 length)
{
    Effect effect{kind, start, length};
    switch (kind) {
    case EffectKind::Zoom:
        effect.zoom = 1.8;
        effect.animation = 280;
        effect.camera = zoomFollowDefaults();
        break;
    case EffectKind::Camera:
        effect.zoom = 1.5;
        effect.animation = 300;
        effect.cameraExitMs = 300;
        break;
    case EffectKind::Circle:
        effect.radius = 0.14;
        effect.animation = 220;
        break;
    case EffectKind::Key:
        effect.animation = 130;
        break;
    case EffectKind::Mosaic:
        effect.radius = 0.16;
        effect.blockSize = 0.04;
        effect.animation = 0;
        effect.enterAnimation = false;
        effect.exitAnimation = false;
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
            result.pointer.append({time, {event.value(QStringLiteral("x")).toDouble(.5),
                                           event.value(QStringLiteral("y")).toDouble(.5)}});
        }
    }
    std::sort(result.keys.begin(), result.keys.end(), [](const KeyEvent& a, const KeyEvent& b) {
        return a.time < b.time;
    });
    std::sort(result.clicks.begin(), result.clicks.end(), [](const Click& a, const Click& b) {
        return a.time < b.time;
    });
    auto samples = result.clicks;
    samples.append(result.pointer);
    std::stable_sort(samples.begin(), samples.end(), [](const Click& a, const Click& b) {
        return a.time < b.time;
    });
    auto write = samples.begin();
    for (auto read = samples.begin(); read != samples.end(); ++read) {
        if (write != samples.begin() && (write - 1)->time == read->time) {
            *(write - 1) = *read;
        } else {
            *write++ = *read;
        }
    }
    samples.erase(write, samples.end());
    result.pointer = std::move(samples);
}

Asset inspectAsset(const QString& path, bool allowPlayer)
{
    QImageReader reader(path);
    if (reader.canRead()) {
        Asset image{path, 4000, true, false, reader.size(), 30};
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
        if (info.fps > 0 && info.fps <= 240) {
            result.fps = info.fps;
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
    constexpr double snapPixels = 8.0;
    return std::max<qint64>(1, qRound64(snapPixels * 1000.0 / std::max(1.0, pixelsPerSecond)));
}

double smoothStep(double t)
{
    t = std::clamp(t, 0.0, 1.0);
    return t * t * (3 - 2 * t);
}

bool autoConnects(const Effect& first, const Effect& second)
{
    return first.autoRun != 0 && first.autoRun == second.autoRun
        && first.autoScene == second.autoScene
        && first.track == second.track && first.kind == second.kind
        && (first.kind == EffectKind::Zoom || first.kind == EffectKind::Circle)
        && first.start + first.length == second.start
        && first.connectAuto && second.connectAuto;
}

ProjectSnapshot captureSnapshot(const Project& project)
{
    return ProjectSnapshot{project.clips, project.effects, project.videoTracks,
                           project.tracks, project.nextAutoRun, project.autoZoom};
}

void applySnapshot(Project& project, const ProjectSnapshot& snapshot)
{
    project.clips = snapshot.clips;
    project.effects = snapshot.effects;
    project.videoTracks = snapshot.videoTracks;
    project.tracks = snapshot.tracks;
    project.nextAutoRun = snapshot.nextAutoRun;
    project.autoZoom = snapshot.autoZoom;
    project.cameraCache = {};
}

bool sameProjectSnapshot(const ProjectSnapshot& a, const ProjectSnapshot& b)
{
    if (a.videoTracks != b.videoTracks || a.tracks != b.tracks
        || a.nextAutoRun != b.nextAutoRun || !sameAutoZoom(a.autoZoom, b.autoZoom)
        || a.clips.size() != b.clips.size() || a.effects.size() != b.effects.size()) {
        return false;
    }
    for (qsizetype i = 0; i < a.clips.size(); ++i) {
        if (!sameClip(a.clips[i], b.clips[i])) {
            return false;
        }
    }
    for (qsizetype i = 0; i < a.effects.size(); ++i) {
        if (!sameEffect(a.effects[i], b.effects[i])) {
            return false;
        }
    }
    return true;
}

HydrocapEditorHistory::HydrocapEditorHistory(int maxEntries) noexcept
    : m_maxEntries(std::max(2, maxEntries))
{
}

void HydrocapEditorHistory::reset(const ProjectSnapshot& initial)
{
    m_states.clear();
    m_states.append(initial);
    m_cursor = 0;
}

bool HydrocapEditorHistory::commit(const ProjectSnapshot& next)
{
    if (m_cursor >= 0 && m_cursor < static_cast<int>(m_states.size())
        && sameProjectSnapshot(m_states[m_cursor], next)) {
        return false;
    }
    if (m_cursor + 1 < static_cast<int>(m_states.size())) {
        m_states.resize(m_cursor + 1);
    }
    m_states.append(next);
    if (static_cast<int>(m_states.size()) > m_maxEntries) {
        m_states.removeFirst();
    }
    m_cursor = static_cast<int>(m_states.size()) - 1;
    return true;
}

bool HydrocapEditorHistory::undo(ProjectSnapshot& out)
{
    if (!canUndo()) {
        return false;
    }
    --m_cursor;
    out = m_states[m_cursor];
    return true;
}

bool HydrocapEditorHistory::redo(ProjectSnapshot& out)
{
    if (!canRedo()) {
        return false;
    }
    ++m_cursor;
    out = m_states[m_cursor];
    return true;
}

void HydrocapEditorHistory::clear()
{
    m_states.clear();
    m_cursor = -1;
}

bool saveProjectJson(const Project& project, const QString& originalPath,
                     const QString& filePath, QString* error)
{
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("original"), originalPath);
    root.insert(QStringLiteral("nextAutoRun"), qint64(project.nextAutoRun));

    QJsonArray videoTracks;
    for (const auto& name : project.videoTracks) {
        videoTracks.append(name);
    }
    root.insert(QStringLiteral("videoTracks"), videoTracks);

    QJsonArray effectTracks;
    for (const auto& name : project.tracks) {
        effectTracks.append(name);
    }
    root.insert(QStringLiteral("effectTracks"), effectTracks);

    QJsonObject autoZoom;
    autoZoom.insert(QStringLiteral("zoom"), project.autoZoom.zoom);
    autoZoom.insert(QStringLiteral("leadMs"), project.autoZoom.leadMs);
    autoZoom.insert(QStringLiteral("holdMs"), project.autoZoom.holdMs);
    autoZoom.insert(QStringLiteral("returnMs"), project.autoZoom.returnMs);
    autoZoom.insert(QStringLiteral("mergeMs"), project.autoZoom.mergeMs);
    autoZoom.insert(QStringLiteral("mergeRadius"), project.autoZoom.mergeRadius);
    autoZoom.insert(QStringLiteral("connect"), project.autoZoom.connect);
    root.insert(QStringLiteral("autoZoom"), autoZoom);

    QJsonArray clipsArray;
    for (const auto& clip : project.clips) {
        QJsonObject clipObj;
        clipObj.insert(QStringLiteral("start"), clip.start);
        clipObj.insert(QStringLiteral("track"), clip.track);
        QJsonArray slicesArray;
        for (const auto& slice : clip.slices) {
            QJsonObject sliceObj;
            sliceObj.insert(QStringLiteral("path"), slice.asset.path);
            sliceObj.insert(QStringLiteral("assetLength"), slice.asset.length);
            sliceObj.insert(QStringLiteral("image"), slice.asset.image);
            sliceObj.insert(QStringLiteral("audio"), slice.asset.audio);
            sliceObj.insert(QStringLiteral("width"), slice.asset.videoSize.width());
            sliceObj.insert(QStringLiteral("height"), slice.asset.videoSize.height());
            sliceObj.insert(QStringLiteral("fps"), slice.asset.fps);
            sliceObj.insert(QStringLiteral("in"), slice.in);
            sliceObj.insert(QStringLiteral("length"), slice.length);
            slicesArray.append(sliceObj);
        }
        clipObj.insert(QStringLiteral("slices"), slicesArray);
        clipsArray.append(clipObj);
    }
    root.insert(QStringLiteral("clips"), clipsArray);

    QJsonArray effectsArray;
    for (const auto& effect : project.effects) {
        QJsonObject obj;
        obj.insert(QStringLiteral("kind"), int(effect.kind));
        obj.insert(QStringLiteral("start"), effect.start);
        obj.insert(QStringLiteral("length"), effect.length);
        obj.insert(QStringLiteral("offset"), pointToJson(effect.offset));
        obj.insert(QStringLiteral("zoom"), effect.zoom);
        obj.insert(QStringLiteral("radius"), effect.radius);
        obj.insert(QStringLiteral("blockSize"), effect.blockSize);
        obj.insert(QStringLiteral("animation"), effect.animation);
        obj.insert(QStringLiteral("curve"), effect.curve);
        obj.insert(QStringLiteral("text"), effect.text);
        obj.insert(QStringLiteral("track"), effect.track);
        obj.insert(QStringLiteral("follow"), effect.follow);
        obj.insert(QStringLiteral("enterAnimation"), effect.enterAnimation);
        obj.insert(QStringLiteral("exitAnimation"), effect.exitAnimation);
        obj.insert(QStringLiteral("connectAuto"), effect.connectAuto);
        obj.insert(QStringLiteral("autoRun"), qint64(effect.autoRun));
        if (effect.autoTarget.has_value()) {
            obj.insert(QStringLiteral("autoTarget"), pointToJson(*effect.autoTarget));
        }
        if (effect.autoScene.has_value()) {
            obj.insert(QStringLiteral("autoScene"), *effect.autoScene);
        }
        if (effect.manualFocus.has_value()) {
            obj.insert(QStringLiteral("manualFocus"), pointToJson(*effect.manualFocus));
        }
        obj.insert(QStringLiteral("triggerOffset"), effect.triggerOffset);
        obj.insert(QStringLiteral("opacity"), effect.opacity);
        obj.insert(QStringLiteral("cameraExitMs"), effect.cameraExitMs);
        obj.insert(QStringLiteral("cameraGuides"), effect.cameraGuides);

        QJsonObject cam;
        cam.insert(QStringLiteral("mode"), int(effect.camera.mode));
        cam.insert(QStringLiteral("sensitivity"), effect.camera.sensitivity);
        cam.insert(QStringLiteral("edgeMargin"), effect.camera.edgeMargin);
        cam.insert(QStringLiteral("settleMs"), effect.camera.settleMs);
        cam.insert(QStringLiteral("confirmMs"), effect.camera.confirmMs);
        cam.insert(QStringLiteral("motionCurve"), int(effect.camera.motionCurve));
        cam.insert(QStringLiteral("framing"), pointToJson(effect.camera.framing));
        cam.insert(QStringLiteral("limitToSource"), effect.camera.limitToSource);
        cam.insert(QStringLiteral("edgeResponse"), effect.camera.edgeResponse);
        obj.insert(QStringLiteral("camera"), cam);

        QJsonArray channelsArray;
        for (const auto& channel : effect.channels) {
            QJsonArray keysArray;
            for (const auto& key : channel) {
                QJsonObject keyObj;
                keyObj.insert(QStringLiteral("time"), key.time);
                keyObj.insert(QStringLiteral("value"), key.value);
                keyObj.insert(QStringLiteral("curve"), int(key.curve));
                keyObj.insert(QStringLiteral("first"), pointToJson(key.first));
                keyObj.insert(QStringLiteral("second"), pointToJson(key.second));
                keysArray.append(keyObj);
            }
            channelsArray.append(keysArray);
        }
        obj.insert(QStringLiteral("channels"), channelsArray);
        effectsArray.append(obj);
    }
    root.insert(QStringLiteral("effects"), effectsArray);

    const QFileInfo info(filePath);
    if (!QDir().mkpath(info.absolutePath())) {
        if (error != nullptr) {
            *error = QObject::tr("无法创建工程目录：%1").arg(QDir::toNativeSeparators(info.absolutePath()));
        }
        return false;
    }

    QFile file(filePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (error != nullptr) {
            *error = QObject::tr("无法写入工程文件：%1").arg(file.errorString());
        }
        return false;
    }
    const QByteArray bytes = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (file.write(bytes) != bytes.size()) {
        if (error != nullptr) {
            *error = QObject::tr("写入工程文件不完整：%1").arg(file.errorString());
        }
        return false;
    }
    return true;
}

bool loadProjectJson(const QString& filePath, Project& outProject,
                     QString& outOriginalPath, QString* error)
{
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error != nullptr) {
            *error = QObject::tr("无法打开工程文件：%1").arg(file.errorString());
        }
        return false;
    }
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        if (error != nullptr) {
            *error = QObject::tr("工程文件格式无效：%1").arg(parseError.errorString());
        }
        return false;
    }
    const QJsonObject root = doc.object();
    if (root.value(QStringLiteral("version")).toInt() != 1) {
        if (error != nullptr) {
            *error = QObject::tr("不支持的工程文件版本。");
        }
        return false;
    }

    Project loaded;
    loaded.videoTracks.clear();
    for (const auto& value : root.value(QStringLiteral("videoTracks")).toArray()) {
        loaded.videoTracks.append(value.toString());
    }
    if (loaded.videoTracks.isEmpty()) {
        loaded.videoTracks.append(QObject::tr("视频 1"));
    }

    loaded.tracks.clear();
    for (const auto& value : root.value(QStringLiteral("effectTracks")).toArray()) {
        loaded.tracks.append(value.toString());
    }
    if (loaded.tracks.isEmpty()) {
        loaded.tracks.append(QObject::tr("效果 1"));
    }

    loaded.nextAutoRun = static_cast<quint64>(
        std::max<qint64>(1, root.value(QStringLiteral("nextAutoRun")).toInteger(1)));

    const QDir projectDir = QFileInfo(filePath).absoluteDir();
    const auto resolveProjectPath = [&](const QString& raw) -> QString {
        if (raw.isEmpty()) {
            return {};
        }
        const QFileInfo info(raw);
        return info.isRelative() ? QDir::cleanPath(projectDir.filePath(raw)) : raw;
    };
    const auto finiteDouble = [](const QJsonObject& obj, const QString& key, double fallback,
                                 double minVal, double maxVal) -> double {
        const double value = obj.value(key).toDouble(fallback);
        if (!std::isfinite(value)) {
            return fallback;
        }
        return std::clamp(value, minVal, maxVal);
    };

    if (root.contains(QStringLiteral("autoZoom"))) {
        const auto az = root.value(QStringLiteral("autoZoom")).toObject();
        loaded.autoZoom.zoom = finiteDouble(az, QStringLiteral("zoom"), 1.8, 1.0, 8.0);
        loaded.autoZoom.leadMs = std::clamp(az.value(QStringLiteral("leadMs")).toInt(180), 0, 5000);
        loaded.autoZoom.holdMs = std::clamp(az.value(QStringLiteral("holdMs")).toInt(660), 0, 10000);
        loaded.autoZoom.returnMs = std::clamp(az.value(QStringLiteral("returnMs")).toInt(280), 0, 5000);
        loaded.autoZoom.mergeMs = std::clamp(az.value(QStringLiteral("mergeMs")).toInt(420), 0, 10000);
        loaded.autoZoom.mergeRadius = finiteDouble(az, QStringLiteral("mergeRadius"), 0.055, 0.0, 1.0);
        loaded.autoZoom.connect = az.value(QStringLiteral("connect")).toBool(true);
    }

    QHash<QString, Asset> sidecarCache;
    for (const auto& clipValue : root.value(QStringLiteral("clips")).toArray()) {
        const auto clipObj = clipValue.toObject();
        Clip clip;
        clip.start = std::max<qint64>(0, clipObj.value(QStringLiteral("start")).toInteger(0));
        clip.track = std::clamp(clipObj.value(QStringLiteral("track")).toInt(0),
                                0, int(loaded.videoTracks.size()) - 1);
        clip.settingsId = newSettingsId();
        for (const auto& sliceValue : clipObj.value(QStringLiteral("slices")).toArray()) {
            const auto sliceObj = sliceValue.toObject();
            Slice slice;
            slice.in = std::max<qint64>(0, sliceObj.value(QStringLiteral("in")).toInteger(0));
            slice.length = std::max<qint64>(0, sliceObj.value(QStringLiteral("length")).toInteger(0));
            if (slice.length <= 0) {
                continue;
            }
            const QString assetPath =
                resolveProjectPath(sliceObj.value(QStringLiteral("path")).toString());
            Asset asset;
            asset.path = assetPath;
            asset.length = std::max<qint64>(
                slice.in + slice.length,
                sliceObj.value(QStringLiteral("assetLength")).toInteger(slice.length));
            asset.image = sliceObj.value(QStringLiteral("image")).toBool(false);
            asset.audio = sliceObj.value(QStringLiteral("audio")).toBool(false);
            const int w = sliceObj.value(QStringLiteral("width")).toInt(0);
            const int h = sliceObj.value(QStringLiteral("height")).toInt(0);
            if (w > 0 && h > 0) {
                asset.videoSize = QSize(w, h);
            }
            asset.fps = std::clamp(sliceObj.value(QStringLiteral("fps")).toInt(30), 1, 240);
            if (!assetPath.isEmpty()) {
                auto cached = sidecarCache.constFind(assetPath);
                if (cached == sidecarCache.cend()) {
                    loadInputEvents(assetPath, asset);
                    sidecarCache.insert(assetPath, asset);
                } else {
                    asset.clicks = cached->clicks;
                    asset.pointer = cached->pointer;
                    asset.keys = cached->keys;
                }
            }
            slice.asset = std::move(asset);
            clip.slices.append(std::move(slice));
        }
        if (!clip.slices.isEmpty()) {
            loaded.clips.append(std::move(clip));
        }
    }

    for (const auto& effectValue : root.value(QStringLiteral("effects")).toArray()) {
        const auto obj = effectValue.toObject();
        const int kindInt = obj.value(QStringLiteral("kind")).toInt(-1);
        if (!validEffectKind(kindInt)) {
            continue;
        }
        Effect effect = makeEffect(static_cast<EffectKind>(kindInt),
                                   std::max<qint64>(0, obj.value(QStringLiteral("start")).toInteger(0)),
                                   std::max<qint64>(100, obj.value(QStringLiteral("length")).toInteger(1000)));
        effect.offset = pointFromJson(obj.value(QStringLiteral("offset")).toObject());
        effect.zoom = finiteDouble(obj, QStringLiteral("zoom"), effect.zoom, 1.0, 8.0);
        effect.radius = finiteDouble(obj, QStringLiteral("radius"), effect.radius, 0.01, 1.0);
        effect.blockSize = finiteDouble(obj, QStringLiteral("blockSize"), effect.blockSize, 0.005, 1.0);
        effect.animation = std::clamp(obj.value(QStringLiteral("animation")).toInt(effect.animation), 0, 10000);
        effect.curve = std::clamp(obj.value(QStringLiteral("curve")).toInt(effect.curve), 0, 16);
        effect.text = obj.value(QStringLiteral("text")).toString(effect.text);
        effect.track = std::clamp(obj.value(QStringLiteral("track")).toInt(0),
                                  0, int(loaded.tracks.size()) - 1);
        effect.follow = obj.value(QStringLiteral("follow")).toBool(effect.follow);
        effect.enterAnimation = obj.value(QStringLiteral("enterAnimation")).toBool(effect.enterAnimation);
        effect.exitAnimation = obj.value(QStringLiteral("exitAnimation")).toBool(effect.exitAnimation);
        effect.connectAuto = obj.value(QStringLiteral("connectAuto")).toBool(effect.connectAuto);
        effect.autoRun = static_cast<quint64>(obj.value(QStringLiteral("autoRun")).toInteger(0));
        if (obj.contains(QStringLiteral("autoTarget"))) {
            effect.autoTarget = pointFromJson(obj.value(QStringLiteral("autoTarget")).toObject());
        }
        if (obj.contains(QStringLiteral("autoScene"))) {
            effect.autoScene = obj.value(QStringLiteral("autoScene")).toInteger(0);
        }
        if (obj.contains(QStringLiteral("manualFocus"))) {
            effect.manualFocus = pointFromJson(obj.value(QStringLiteral("manualFocus")).toObject());
        }
        effect.triggerOffset = obj.value(QStringLiteral("triggerOffset")).toInteger(0);
        effect.opacity = finiteDouble(obj, QStringLiteral("opacity"), 1.0, 0.0, 1.0);
        effect.cameraExitMs =
            std::clamp(obj.value(QStringLiteral("cameraExitMs")).toInt(effect.cameraExitMs), 0, 10000);
        effect.cameraGuides = obj.value(QStringLiteral("cameraGuides")).toBool(true);
        effect.settingsId = newSettingsId();

        if (obj.contains(QStringLiteral("camera"))) {
            const auto cam = obj.value(QStringLiteral("camera")).toObject();
            const int modeInt = cam.value(QStringLiteral("mode")).toInt(int(effect.camera.mode));
            effect.camera.mode = modeInt == int(CameraMode::Follow) ? CameraMode::Follow : CameraMode::Manual;
            effect.camera.sensitivity =
                finiteDouble(cam, QStringLiteral("sensitivity"), effect.camera.sensitivity, 0.0, 5.0);
            effect.camera.edgeMargin =
                finiteDouble(cam, QStringLiteral("edgeMargin"), effect.camera.edgeMargin, 0.0, 0.5);
            effect.camera.settleMs =
                std::clamp(cam.value(QStringLiteral("settleMs")).toInt(effect.camera.settleMs), 0, 10000);
            effect.camera.confirmMs =
                std::clamp(cam.value(QStringLiteral("confirmMs")).toInt(effect.camera.confirmMs), 0, 10000);
            const int curveInt = std::clamp(
                cam.value(QStringLiteral("motionCurve")).toInt(int(effect.camera.motionCurve)),
                int(Curve::Linear), int(Curve::Bezier));
            effect.camera.motionCurve = static_cast<Curve>(curveInt);
            effect.camera.framing = pointFromJson(cam.value(QStringLiteral("framing")).toObject(),
                                                  QPointF(0.5, 0.5));
            effect.camera.limitToSource = cam.value(QStringLiteral("limitToSource")).toBool(true);
            effect.camera.edgeResponse =
                finiteDouble(cam, QStringLiteral("edgeResponse"), effect.camera.edgeResponse, 0.0, 5.0);
        }

        const auto channelsArray = obj.value(QStringLiteral("channels")).toArray();
        for (int c = 0; c < int(effect.channels.size()) && c < channelsArray.size(); ++c) {
            const auto keysArray = channelsArray.at(c).toArray();
            for (const auto& keyVal : keysArray) {
                const auto keyObj = keyVal.toObject();
                Keyframe key;
                key.time = std::max<qint64>(0, keyObj.value(QStringLiteral("time")).toInteger(0));
                const double rawKeyValue = keyObj.value(QStringLiteral("value")).toDouble(0.0);
                key.value = std::isfinite(rawKeyValue) ? rawKeyValue : 0.0;
                const int curveInt = std::clamp(keyObj.value(QStringLiteral("curve")).toInt(int(Curve::Smooth)),
                                                int(Curve::Linear), int(Curve::Bezier));
                key.curve = static_cast<Curve>(curveInt);
                key.first = pointFromJson(keyObj.value(QStringLiteral("first")).toObject(), QPointF(0.33, 0.0));
                key.second = pointFromJson(keyObj.value(QStringLiteral("second")).toObject(), QPointF(0.67, 1.0));
                putKey(effect.channels[c], key);
            }
        }
        loaded.effects.append(std::move(effect));
    }

    outProject = std::move(loaded);
    outOriginalPath = resolveProjectPath(root.value(QStringLiteral("original")).toString());
    return true;
}

QString draftPathForRecording(const QString& originalPath)
{
    if (originalPath.isEmpty()) {
        return {};
    }
    const QString base = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    const QString root = base.isEmpty() ? QDir::tempPath() : base;
    const QByteArray hash = QCryptographicHash::hash(
        normalizedAssetPath(originalPath).toUtf8(), QCryptographicHash::Sha256).toHex().left(16);
    return QDir(root).filePath(QStringLiteral("drafts/%1.hcap.json").arg(QString::fromLatin1(hash)));
}

} // namespace hydrocap::gui::editor
