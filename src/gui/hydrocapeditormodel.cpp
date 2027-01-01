#include "gui/hydrocapeditormodel.h"

#include "media/hydrocapmediaengine.h"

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
#include <QTimer>
#include <QUrl>

#include <algorithm>
#include <cmath>

namespace hydrocap::gui::editor {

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
    case EffectKind::Zoom: return QObject::tr("平滑推近点击区域，指针在安全区内移动时保持取景");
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
    static quint64 next = 1;
    return next++;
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
    return editor::valueAt(effect.channels[int(property)], time - effect.start,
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

bool keyAt(const editor::Channel& channel, qint64 time)
{
    const auto found = editor::findKey(channel, time);
    return found != channel.cend() && found->time == time;
}

bool sameAnimation(const editor::Channel& a, const editor::Channel& b)
{
    return std::equal(a.cbegin(), a.cend(), b.cbegin(), b.cend(), [](const Keyframe& x, const Keyframe& y) {
        return x.time == y.time && x.value == y.value && x.curve == y.curve
            && x.first == y.first && x.second == y.second;
    });
}

bool removePropertyKey(Effect& effect, Property property, qint64 local)
{
    auto& channel = effect.channels[int(property)];
    const auto found = editor::findKey(channel, local);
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
    position = {std::clamp(position.x(), -1., 1.), std::clamp(position.y(), -1., 1.)};
    auto& x = effect.channels[int(Property::X)];
    auto& y = effect.channels[int(Property::Y)];
    if (x.isEmpty() && y.isEmpty()) {
        effect.offset = position;
    } else {
        editor::setValue(x, time - effect.start, position.x());
        editor::setValue(y, time - effect.start, position.y());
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
        editor::setValue(channel, time - effect.start, value);
    }
}

void rebaseEffectContent(Effect& effect, qint64 delta)
{
    editor::rebase(effect.channels, delta);
    effect.triggerOffset -= delta;
}

Effect makeEffect(EffectKind kind, qint64 start, qint64 length)
{
    Effect effect{kind, start, length};
    switch (kind) {
    case EffectKind::Zoom:
        effect.zoom = 1.8;
        effect.animation = defaultZoomEnterMs;
        effect.cameraExitMs = defaultZoomExitMs;
        effect.camera = editor::zoomFollowDefaults();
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
    // A click can fill gaps in the motion samples. At the same timestamp, the move
    // describes the pointer trajectory; the click position remains the trigger target.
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


} // namespace hydrocap::gui::editor
