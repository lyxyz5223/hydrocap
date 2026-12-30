#include "gui/hydrocapeditorwindow.h"

#include "gui/hydrocapeditoranimation.h"
#include "gui/hydrocapeditorcamera.h"
#include "gui/hydrocapeditorkeyframelane.h"
#include "gui/hydrocaperrornotice.h"
#include "gui/hydrocapicons.h"
#include "media/hydrocapmediaengine.h"

#include <QAudioOutput>
#include <QApplication>
#include "hydrocapiconbutton.h"
#include "hydrocapsegmentedbuttons.h"
#include <QCheckBox>
#include <QCloseEvent>
#include <QContextMenuEvent>
#include <QDebug>
#include <QInputDialog>
#include <QMenu>
#include <QMessageBox>
#include <QScrollBar>
#include <QScopedValueRollback>
#include <QSignalBlocker>
#include <QWheelEvent>
#include "hydrocapcombobox.h"
#include <QDialogButtonBox>
#include <QDir>
#include <QDockWidget>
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
#include <QKeyEvent>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QMainWindow>
#include <QMediaPlayer>
#include <QMediaMetaData>
#include <QMimeData>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPolygonF>
#include <QPushButton>
#include <QPointer>
#include <QStyle>
#include <QResizeEvent>
#include <QScreen>
#include <QScrollArea>
#include <QSet>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QStandardPaths>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QVector>
#include <QVideoFrame>
#include <QVideoSink>
#include <QtConcurrentRun>

#include <algorithm>
#include <array>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <variant>

namespace hydrocap::gui {
namespace {

constexpr QSize renderSize(960, 540);
constexpr int fps = 30;
enum class EffectKind { Zoom, Circle, Key, Mosaic, Flash, Label, Camera };
constexpr int defaultZoomEnterMs = 450;
constexpr int defaultZoomExitMs = 550;
using editor::Property;
using editor::Curve;
using editor::Keyframe;
using editor::CameraMode;
using editor::CameraPose;
using editor::CameraSettings;
constexpr EffectKind effectKinds[] = {EffectKind::Zoom, EffectKind::Circle, EffectKind::Key,
                                      EffectKind::Mosaic, EffectKind::Flash, EffectKind::Label,
                                      EffectKind::Camera};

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
    QList<Click> pointer;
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
    quint64 settingsId{0};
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
    bool connectAuto{true};
    quint64 autoRun{0};
    std::optional<QPointF> autoTarget;
    std::optional<qint64> autoScene;
    std::optional<QPointF> manualFocus;
    qint64 triggerOffset{0};
    double opacity{1.0};
    editor::Channels channels;
    CameraSettings camera;
    int cameraExitMs{280};
    bool cameraGuides{true};
    quint64 settingsId{0};
};

quint64 newSettingsId()
{
    static quint64 next = 1;
    return next++;
}

using SettingsValue = std::variant<Effect, Clip>;

struct SettingsPane {
    QWidget* widget{};
    QLabel* validation{};
    QDialogButtonBox* buttons{};
    QPushButton* curves{};
    QDoubleSpinBox* trimStart{};
    QDoubleSpinBox* trimEnd{};
    QVector<QWidget*> controls;
    std::array<QDoubleSpinBox*, int(Property::Count)> animatedFields{};
    std::array<QToolButton*, int(Property::Count)> keyButtons{};
    std::function<std::optional<SettingsValue>(int)> read;
};

struct SettingsTarget {
    bool video{false};
    quint64 id{0};
    bool operator==(const SettingsTarget&) const = default;
};

struct AnimatedPropertyEdit {
    double base;
    editor::Channel keys;
};

struct AnimatedSettingsDraft {
    SettingsTarget target;
    std::array<std::optional<AnimatedPropertyEdit>, int(Property::Count)> properties;
};

QVariant settingsControlValue(const QWidget* field)
{
    if (const auto* number = qobject_cast<const QDoubleSpinBox*>(field)) return number->value();
    if (const auto* choice = qobject_cast<const QComboBox*>(field)) return choice->currentIndex();
    if (const auto* check = qobject_cast<const QCheckBox*>(field)) return check->isChecked();
    if (const auto* text = qobject_cast<const QLineEdit*>(field)) return text->text();
    return {};
}

QVariantList settingsValues(const SettingsPane& pane)
{
    QVariantList values;
    for (const auto* control : pane.controls) {
        values.append(settingsControlValue(control));
    }
    return values;
}

void writeSettingsValues(const SettingsPane& pane, const QVariantList& values)
{
    if (values.size() != pane.controls.size()) return;
    for (qsizetype i = 0; i < values.size(); ++i) {
        auto* field = pane.controls.at(i);
        const auto& value = values.at(i);
        if (settingsControlValue(field) == value) continue;
        const QSignalBlocker blocker(field);
        if (auto* number = qobject_cast<QDoubleSpinBox*>(field)) number->setValue(value.toDouble());
        else if (auto* choice = qobject_cast<QComboBox*>(field)) choice->setCurrentIndex(value.toInt());
        else if (auto* check = qobject_cast<QCheckBox*>(field)) check->setChecked(value.toBool());
        else if (auto* text = qobject_cast<QLineEdit*>(field)) text->setText(value.toString());
    }
}

class ModelessSettingsDialog final : public QDialog {
public:
    explicit ModelessSettingsDialog(QWidget* parent)
        : QDialog(parent, Qt::Tool | Qt::WindowCloseButtonHint)
    {
        setObjectName(QStringLiteral("editorSettingsWindow"));
        setWindowModality(Qt::NonModal);
    }
    std::function<bool()> mayClose;

protected:
    void closeEvent(QCloseEvent* event) override
    {
        if (mayClose && !mayClose()) {
            event->ignore();
            return;
        }
        QDialog::closeEvent(event);
    }
};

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

struct PropertyUi {
    QString name;
    double min;
    double max;
    double units;
    QString suffix;
};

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

constexpr std::array<Property, 4> inspectorGroups{Property::X, Property::Scale, Property::Radius, Property::Opacity};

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

struct Hit {
    Slice slice;
    qint64 timelineStart;
};

struct CameraCache {
    QList<Clip> clips;
    QList<Effect> effects;
    QHash<qsizetype, std::shared_ptr<const editor::CameraPath>> paths;
};

struct AutoZoomSettings {
    double zoom{1.8};
    int leadMs{defaultZoomEnterMs};
    int holdMs{660};
    int returnMs{defaultZoomExitMs};
    int mergeMs{420};
    double mergeRadius{.055};
    bool connect{true};
};

struct Project {
    QList<Clip> clips;
    QList<Effect> effects;
    QStringList videoTracks{QObject::tr("视频 1")};
    QStringList tracks{QObject::tr("效果 1")};
    quint64 nextAutoRun{1};
    AutoZoomSettings autoZoom;
    mutable CameraCache cameraCache;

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

const Effect* connectedEffect(const Project& project, const Effect& effect, bool previous)
{
    if (effect.autoRun == 0) {
        return nullptr;
    }
    for (const auto& other : project.effects) {
        if (previous ? autoConnects(other, effect) : autoConnects(effect, other)) {
            return &other;
        }
    }
    return nullptr;
}

double effectMix(const Effect& effect, qint64 time, const Effect* previous, const Effect* next)
{
    if (effect.animation <= 0) {
        return 1.0;
    }
    const qint64 elapsed = time - effect.start;
    const bool enter = effect.enterAnimation && !previous;
    const bool exit = effect.exitAnimation && !next;
    const qint64 duration = std::min<qint64>(effect.animation,
        std::max<qint64>(1, enter && exit ? effect.length / 2 : effect.length));
    double mix = std::clamp(std::min(enter ? elapsed : duration,
        exit ? effect.length - elapsed : duration) / double(duration), 0.0, 1.0);
    if (effect.curve == 1) {
        mix = smoothStep(mix);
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

QPointF rawCursorPoint(const Project& project, const Effect& effect, qint64 sampleTime)
{
    auto hit = project.at(sampleTime);
    if (hit.slice.length <= 0) {
        hit = project.at(effect.start);
    }
    if (hit.slice.length > 0) {
        const auto& pointer = hit.slice.asset.pointer;
        const qint64 sliceBegin = hit.slice.in;
        const qint64 sliceEnd = hit.slice.in + hit.slice.length;
        const auto compare = [](const Click& sample, qint64 value) { return sample.time < value; };
        const auto begin = std::lower_bound(pointer.cbegin(), pointer.cend(), sliceBegin, compare);
        const auto end = std::lower_bound(begin, pointer.cend(), sliceEnd, compare);
        if (begin != end) {
            const qint64 local = std::clamp(hit.slice.in + sampleTime - hit.timelineStart,
                                            sliceBegin, sliceEnd - 1);
            const auto next = std::upper_bound(begin, end, local,
                [](qint64 value, const Click& move) { return value < move.time; });
            QPointF point = begin->point;
            if (next != begin) {
                const auto& previous = *std::prev(next);
                point = previous.point;
                if (next != end) {
                    const auto span = next->time - previous.time;
                    // Hold steady across long gaps; interpolate normally for dense pointer samples.
                    const double mix = span <= 450 ? (local - previous.time) / double(span)
                                                 : smoothStep(1.0 - (next->time - local) / 220.0);
                    point = previous.point + (next->point - previous.point) * mix;
                }
            }
            point += effect.offset;
            return QPointF(std::clamp(point.x(), 0.0, 1.0),
                           std::clamp(point.y(), 0.0, 1.0));
        }
    }
    EffectClick click;
    return clickedPoint(project, effect, sampleTime, click);
}

QPointF cursorPoint(const Project& project, const Effect& effect, qint64 time)
{
    const auto target = [&]() {
        const auto point = *effect.autoTarget + effect.offset;
        return QPointF(std::clamp(point.x(), 0.0, 1.0), std::clamp(point.y(), 0.0, 1.0));
    };
    if (effect.autoTarget && (!effect.follow || time <= effect.start + effect.triggerOffset)) {
        return target();
    }
    if (!effect.follow || effect.kind == EffectKind::Mosaic || effect.kind == EffectKind::Flash) {
        return rawCursorPoint(project, effect, effect.follow ? time : effect.start);
    }
    // Time-domain filter: the result does not depend on playback or seek order.
    const auto hit = project.at(time);
    const qint64 begin = std::max(effect.start, hit.timelineStart);
    const qint64 end = std::min(effect.start + effect.length - 1,
                                hit.timelineStart + hit.slice.length - 1);
    if (begin > end) {
        return rawCursorPoint(project, effect, time);
    }
    const qint64 signalStart = effect.autoTarget ? std::max(begin, effect.start + effect.triggerOffset)
                                                : begin;
    if (signalStart > end) {
        return rawCursorPoint(project, effect, time);
    }
    const auto sample = [&](qint64 delta) {
        return rawCursorPoint(project, effect, std::clamp(time + delta, signalStart, end));
    };
    const auto smoothed = (sample(-90) + sample(-45) * 2 + sample(0) * 3
                         + sample(45) * 2 + sample(90)) / 9;
    if (effect.autoTarget) {
        const auto origin = target();
        return origin + (smoothed - origin) * smoothStep((time - signalStart) / 110.0);
    }
    return smoothed;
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

QPointF effectAnchor(const Project& project, const Effect& original, qint64 time)
{
    Effect effect = original;
    effect.offset = {propertyAt(original, Property::X, time), propertyAt(original, Property::Y, time)};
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

struct EffectPose {
    QPointF center;
    double zoom;
    double radius;
    double mix;
    double opacity;
    double inputWeight;
};

EffectPose effectPose(const Project& project, const Effect& effect, qint64 time)
{
    const auto* previous = connectedEffect(project, effect, true);
    const auto* next = connectedEffect(project, effect, false);
    const double mix = effectMix(effect, time, previous, next);
    auto center = effectAnchor(project, effect, time);
    double zoom = propertyAt(effect, Property::Scale, time);
    double radius = propertyAt(effect, Property::Radius, time);
    double opacity = propertyAt(effect, Property::Opacity, time);
    double weight = 1;
    if (previous) {
        const auto transition = std::clamp<qint64>(effect.animation, 1, effect.length);
        weight = smoothStep((time - effect.start) / double(transition));
        if (weight < 1) {
            const auto last = effect.start - 1;
            const auto from = effectAnchor(project, *previous, last);
            const auto blend = [weight](double before, double now) {
                return before + (now - before) * weight;
            };
            center = from + (center - from) * weight;
            zoom = blend(propertyAt(*previous, Property::Scale, last), zoom);
            radius = blend(propertyAt(*previous, Property::Radius, last), radius);
            opacity = blend(propertyAt(*previous, Property::Opacity, last), opacity);
        }
    }
    return {center, zoom, radius, mix, opacity, weight};
}

std::shared_ptr<const editor::CameraPath> cameraPath(const Project& project, const Effect& effect)
{
    // Retain the shared Qt list storage as the cache version. An edit detaches it;
    // seeks and playback don't. Each export snapshot owns a separate cache instance.
    auto& cache = project.cameraCache;
    if (cache.clips.constData() != project.clips.constData()
        || cache.effects.constData() != project.effects.constData()) {
        cache.clips = project.clips;
        cache.effects = project.effects;
        cache.paths.clear();
    }
    const auto indexOf = [&](const Effect& shot) { return &shot - project.effects.constData(); };
    const auto index = indexOf(effect);
    if (const auto existing = cache.paths.constFind(index); existing != cache.paths.cend()) {
        return *existing;
    }

    QVector<const Effect*> group{&effect};
    if (effect.autoRun != 0 && effect.connectAuto) {
        QVector<const Effect*> ordered;
        for (const auto& shot : project.effects) {
            if (shot.autoRun == effect.autoRun && shot.track == effect.track && shot.kind == effect.kind) {
                ordered.append(&shot);
            }
        }
        std::sort(ordered.begin(), ordered.end(), [](const Effect* a, const Effect* b) { return a->start < b->start; });
        const auto joins = [](const Effect* a, const Effect* b) {
            return autoConnects(*a, *b) && trackingEnabled(*a) && trackingEnabled(*b);
        };
        auto first = std::find(ordered.cbegin(), ordered.cend(), &effect);
        auto past = first + 1;
        while (first != ordered.cbegin() && joins(*(first - 1), *first)) {
            --first;
        }
        while (past != ordered.cend() && joins(*(past - 1), *past)) {
            ++past;
        }
        group = QVector<const Effect*>(first, past);
    }

    editor::CameraPath input;
    QVector<editor::CameraSettingsSpan> settings;
    const auto groupEnd = group.back()->start + group.back()->length;
    const auto step = std::max<qint64>(12, (groupEnd - group.front()->start) / 180000);
    QPointF last(.5, .5);
    for (const auto* shot : group) {
        settings.append(editor::CameraSettingsSpan{shot->start, shot->camera});
        const auto end = shot->start + shot->length;
        const auto trigger = std::clamp(shot->start + shot->triggerOffset, shot->start, end - 1);
        auto raw = *shot;
        raw.offset = {};
        raw.follow = true;
        const auto sample = [&](qint64 time, bool plannedFocus) {
            if (shot->autoTarget && time <= trigger) {
                last = *shot->autoTarget;
            } else {
                const auto hit = project.at(time);
                if (hit.slice.length > 0 && !hit.slice.asset.pointer.isEmpty()) {
                    last = rawCursorPoint(project, raw, time);
                }
            }
            input.append(editor::CameraSample{time, last, propertyAt(*shot, Property::Scale, time),
                plannedFocus, plannedFocus});
        };
        for (auto time = shot->start; time < end; time += step) {
            sample(time, time == shot->start && shot->autoTarget.has_value());
        }
        if (input.back().time != end - 1) {
            sample(end - 1, false);
        }
        // Preserve actual clicks even when they fall between timer samples; only the
        // visible slice supplies input. This also retains events in merged click clusters.
        for (const auto& clip : project.clips) {
            if (clip.start >= end || clip.end() <= shot->start) {
                continue;
            }
            auto start = clip.start;
            for (const auto& slice : clip.slices) {
                const auto lower = slice.in + std::max<qint64>(0, (shot->autoTarget ? trigger : shot->start) - start);
                const auto upper = slice.in + std::min(slice.length, end - start);
                if (lower < upper) {
                    const auto& clicks = slice.asset.clicks;
                    const auto first = std::lower_bound(clicks.cbegin(), clicks.cend(), lower,
                        [](const Click& click, qint64 t) { return click.time < t; });
                    for (auto click = first; click != clicks.cend() && click->time < upper; ++click) {
                        const auto t = start + click->time - slice.in;
                        const auto visible = project.at(t);
                        if (visible.timelineStart == start && visible.slice.asset.path == slice.asset.path
                            && visible.slice.in == slice.in) {
                            input.append(editor::CameraSample{t, click->point,
                                         propertyAt(*shot, Property::Scale, t), true});
                        }
                    }
                }
                start += slice.length;
            }
        }
    }
    const auto path = std::make_shared<const editor::CameraPath>(
        editor::buildCameraPath(input, group.front()->camera, settings));
    for (const auto* shot : group) {
        cache.paths.insert(indexOf(*shot), path);
    }
    return path;
}

QPointF cameraFocus(const Project& project, const Effect& effect, qint64 time)
{
    const auto fallback = effect.autoTarget.value_or(QPointF(.5, .5));
    if (trackingEnabled(effect)) {
        return editor::cameraSubjectAt(*cameraPath(project, effect), time, fallback);
    }
    return effect.manualFocus.value_or(fallback);
}

QPointF cameraSubject(const Project& project, const Effect& effect, qint64 time)
{
    const QPointF offset(propertyAt(effect, Property::X, time), propertyAt(effect, Property::Y, time));
    return cameraFocus(project, effect, time) + offset;
}

CameraPose blendCamera(CameraPose from, const CameraPose& to, double weight)
{
    from.center += (to.center - from.center) * weight;
    from.zoom += (to.zoom - from.zoom) * weight;
    return from;
}

double cameraEnvelope(const Effect& effect, qint64 time, bool previous, bool next)
{
    auto in = effect.enterAnimation && !previous ? effect.animation : 0;
    auto out = effect.exitAnimation && !next ? effect.cameraExitMs : 0;
    const auto interpolation = effect.curve == 0 ? Curve::Linear
        : effect.curve == 2 ? Curve::EaseOut : effect.curve == 3 ? Curve::EaseIn : Curve::Smooth;
    if (effect.kind == EffectKind::Zoom) {
        return editor::zoomEnvelope(time - effect.start, effect.length, in, out, interpolation,
            !previous && !next);
    }
    if (in + out > effect.length) {
        const auto total = in + out;
        in = int(qRound64(effect.length * in / double(total)));
        out = int(effect.length) - in;
    }
    const auto elapsed = time - effect.start;
    double t = 1;
    if (in > 0) {
        t = std::min(t, elapsed / double(in));
    }
    if (out > 0) {
        t = std::min(t, (effect.length - elapsed) / double(out));
    }
    return editor::progress(Keyframe{0, 0, interpolation}, t);
}

CameraPose cameraView(const Project& project, qint64 time)
{
    QList<const Effect*> shots;
    for (int index = 0; index < project.effects.size(); ++index) {
        const auto& effect = project.effects[index];
        if (isCameraEffect(effect.kind)
            && time >= effect.start && time < effect.start + effect.length) {
            shots.append(&effect);
        }
    }
    std::stable_sort(shots.begin(), shots.end(), [](const Effect* a, const Effect* b) {
        return a->track > b->track;
    });
    CameraPose result;
    for (const auto* effect : shots) {
        const auto* previous = connectedEffect(project, *effect, true);
        const auto* next = connectedEffect(project, *effect, false);
        auto goal = editor::cameraAt(cameraSubject(project, *effect, time),
                                     propertyAt(*effect, Property::Scale, time), effect->camera);
        if (previous) {
            const auto end = effect->start - 1;
            const auto transition = std::clamp<qint64>(effect->camera.settleMs, 1, effect->length);
            const auto t = editor::progress(Keyframe{0, 0, effect->camera.motionCurve},
                                             (time - effect->start) / double(transition));
            if (t < 1) {
                const auto source = trackingEnabled(*effect) && trackingEnabled(*previous)
                    ? cameraFocus(project, *effect, time) + QPointF(propertyAt(*previous, Property::X, end),
                                                                   propertyAt(*previous, Property::Y, end))
                    : cameraSubject(project, *previous, end);
                const auto from = editor::cameraAt(source,
                    propertyAt(*previous, Property::Scale, end), previous->camera);
                goal = blendCamera(from, goal, t);
            }
        }
        // Overlaps blend between views, never multiply independent zoom factors.
        const auto strength = cameraEnvelope(*effect, time, previous, next);
        if (strength > 0) {
            result = editor::clampCameraPose(blendCamera(result, goal, strength), effect->camera.limitToSource);
        }
    }
    return result;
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
    const auto view = cameraView(project, time);
    painter.setClipRect(frame);
    painter.translate(frame.center());
    painter.scale(view.zoom, view.zoom);
    painter.translate(-framePoint(view.center));
    painter.drawImage(frame, source);
    const QTransform zoomTransform = painter.transform();
    painter.restore();

    for (const auto* item : enabled) {
        const auto& effect = *item;
        if (isCameraEffect(effect.kind)) {
            continue;
        }
        const auto pose = effectPose(project, effect, time);
        const double presence = effect.kind == EffectKind::Mosaic ? 1.0 : pose.mix * pose.opacity;
        switch (effect.kind) {
        case EffectKind::Zoom:
        case EffectKind::Camera:
            break;
        case EffectKind::Circle: {
            const QPointF center = zoomTransform.map(framePoint(pose.center));
            const double radius = std::max(8.0, size.height() * pose.radius);
            QRadialGradient shade(center, radius * 1.22);
            shade.setColorAt(0.78, Qt::transparent);
            shade.setColorAt(1.0, QColor(0, 0, 0, qRound(150 * presence)));
            painter.fillRect(result.rect(), shade);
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
            const QPointF center = zoomTransform.map(framePoint(pose.center));
            double pop = 1.0;
            double alpha = presence;
            if (age >= 0) {
                pop = 0.86 + 0.14 * (1 - std::pow(1 - std::clamp(age / 115.0, 0.0, 1.0), 3));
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
            const QPointF center = zoomTransform.map(framePoint(pose.center));
            const double radius = std::max(8.0, size.height() * pose.radius);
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
            clickedPoint(project, effect, time, click);
            const QPointF center = zoomTransform.map(framePoint(pose.center));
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
            const double attack = effect.enterAnimation ? smoothStep(progress / 0.12) : 1.0;
            const double release = effect.exitAnimation ? std::pow(1.0 - progress, 1.7) : 1.0;
            const double alpha = attack * release * pose.opacity;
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
            const QPointF center = zoomTransform.map(framePoint(pose.center));
            QFont font;
            font.setPixelSize(std::max(16, int(size.height() * 0.055
                                                * std::max(0.3, pose.zoom))));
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
const QString configureDropMime = QStringLiteral("application/x-hydrocap-configure-drop");

class Timeline;

class Library final : public QListWidget {
public:
    explicit Library(QString type, QWidget* parent = nullptr)
        : QListWidget(parent), m_type(std::move(type))
    {
        setDragEnabled(true);
        setUniformItemSizes(true);
    }

    void setConfigureDropTarget(Timeline* target);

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

    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    bool updateConfigureDrag(const QPoint& global, Qt::KeyboardModifiers modifiers, bool drop);
    void clearConfigureDrag();

    QString m_type;
    QPointer<Timeline> m_timeline;
    std::unique_ptr<QMimeData> m_rightMime;
    QPoint m_rightPress;
    bool m_rightPressed{false};
    bool m_rightDragging{false};
    bool m_overTimeline{false};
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
        case EffectKind::Camera:
            painter->drawRoundedRect(QRectF(c.x() - 11, c.y() - 8, 22, 16), 3, 3);
            painter->drawEllipse(c, 4.5, 4.5);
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

    void setCameraGuides(const QRectF& view, const QRectF& tracking)
    {
        cameraFrame = view;
        cameraTracking = tracking;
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
        if (!cameraFrame.isEmpty()) {
            const auto drawGuide = [&](const QRectF& guide, Qt::PenStyle style) {
                if (!guide.isEmpty()) {
                    painter.setPen(QPen(accent, 1.5, style));
                    painter.setBrush(Qt::NoBrush);
                    painter.drawRect(QRectF(widgetPoint(guide.topLeft(), frame),
                                            widgetPoint(guide.bottomRight(), frame)).adjusted(1, 1, -1, -1));
                }
            };
            drawGuide(cameraFrame, Qt::SolidLine);
            drawGuide(cameraTracking, Qt::DashLine);
        }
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
    QRectF cameraFrame;
    QRectF cameraTracking;
    int activeHandle{-1};
    int dragKind{0};
};

class CurveView final : public QWidget {
public:
    explicit CurveView(QWidget* parent) : QWidget(parent)
    {
        setObjectName(QStringLiteral("editorAnimationCurve"));
        setAccessibleName(tr("关键帧数值曲线"));
        setMinimumHeight(112);
        setToolTip(tr("点击空白定位播放头；拖动菱形修改时间和值；选择自定义贝塞尔后拖动圆形手柄。"));
    }

    void setData(const editor::Channel& values, qint64 duration, qint64 position, double base,
                 const PropertyUi& property)
    {
        keys = values;
        length = duration;
        local = position;
        baseline = base;
        ui = property;
        update();
    }

    std::function<void(qint64)> scrub;
    std::function<void(qint64, const Keyframe&)> edit;

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        const auto colors = palette();
        const QColor accent = colors.color(QPalette::Highlight);
        const QRectF r = graph();
        if (r.isEmpty()) {
            return;
        }
        painter.fillRect(rect(), colors.color(QPalette::Base));
        painter.setPen(colors.color(QPalette::Mid));
        for (int i = 0; i <= 4; ++i) {
            const double x = r.left() + r.width() * i / 4;
            const double y = r.top() + r.height() * i / 4;
            painter.drawLine(QPointF(x, r.top()), QPointF(x, r.bottom()));
            painter.drawLine(QPointF(r.left(), y), QPointF(r.right(), y));
        }
        painter.setPen(colors.color(QPalette::Text));
        const auto axisValue = [this](double value) {
            return QString::number(value * ui.units, 'g', 4) + ui.suffix;
        };
        painter.drawText(QPointF(5, r.top() + 5), axisValue(ui.max));
        painter.drawText(QPointF(5, r.bottom()), axisValue(ui.min));
        if (length <= 0) {
            return;
        }
        painter.drawText(QRectF(r.left(), r.bottom() + 1, r.width(), 19), Qt::AlignLeft,
                         QStringLiteral("0.000 s"));
        painter.drawText(QRectF(r.left(), r.bottom() + 1, r.width(), 19), Qt::AlignRight,
                         QString::number(length / 1000.0, 'f', 3) + QStringLiteral(" s"));
        painter.setRenderHint(QPainter::Antialiasing);
        const auto at = [&](qint64 t) { return editor::valueAt(keys, t, baseline); };
        QPainterPath curve;
        curve.moveTo(point(0, at(0)));
        // Include exact key times so a Hold interval draws as a step even with a narrow graph.
        const int samples = std::clamp(int(r.width()), 2, 1200);
        auto key = editor::findKey(keys, 1);
        for (int i = 1; i <= samples; ++i) {
            const qint64 t = length * i / samples;
            while (key != keys.cend() && key->time <= t) {
                if (key != keys.cbegin() && (key - 1)->curve == Curve::Hold) {
                    curve.lineTo(point(key->time, (key - 1)->value));
                }
                curve.lineTo(point(key->time, key->value));
                ++key;
            }
            curve.lineTo(point(t, at(t)));
        }
        painter.setPen(QPen(accent, 2));
        painter.drawPath(curve);
        if (local >= 0 && local < length) {
            const double x = point(local, 0).x();
            painter.setPen(QPen(colors.color(QPalette::Text), 1, Qt::DashLine));
            painter.drawLine(QPointF(x, r.top()), QPointF(x, r.bottom()));
        }
        const auto i = keyIndex(local);
        if (const auto handles = bezierHandles(i)) {
            painter.setPen(QPen(colors.color(QPalette::Text), 1));
            painter.drawLine(point(keys[i].time, keys[i].value), handles->first);
            painter.drawLine(point(keys[i + 1].time, keys[i + 1].value), handles->second);
            painter.setBrush(colors.color(QPalette::Base));
            painter.drawEllipse(handles->first, 4, 4);
            painter.drawEllipse(handles->second, 4, 4);
        }
        for (const auto& marker : keys) {
            if (marker.time < 0 || marker.time >= length) {
                continue;
            }
            const auto p = point(marker.time, marker.value);
            painter.setPen(QPen(colors.color(QPalette::Text), 1));
            painter.setBrush(marker.time == local ? colors.color(QPalette::Text) : accent);
            painter.drawPolygon(QPolygonF{p + QPointF(0, -5), p + QPointF(5, 0),
                                           p + QPointF(0, 5), p + QPointF(-5, 0)});
        }
    }

    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() != Qt::LeftButton || length <= 0 || graph().isEmpty()) {
            return;
        }
        const auto p = event->position();
        const auto selected = keyIndex(local);
        if (const auto handles = bezierHandles(selected)) {
            if (near(p, handles->first) || near(p, handles->second)) {
                drag = near(p, handles->first) ? Drag::First : Drag::Second;
                draggedTime = local;
                return;
            }
        }
        for (const auto& key : keys) {
            if (key.time >= 0 && key.time < length && near(p, point(key.time, key.value))) {
                drag = Drag::Key;
                draggedTime = key.time;
                grabOffset = p - point(key.time, key.value);
                if (scrub) {
                    scrub(draggedTime);
                }
                return;
            }
        }
        drag = Drag::Playhead;
        if (scrub) {
            scrub(timeAt(p));
        }
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        if (!(event->buttons() & Qt::LeftButton) || drag == Drag::None || length <= 0) {
            return;
        }
        const QPointF p = event->position();
        if (drag == Drag::Playhead) {
            if (scrub) {
                scrub(timeAt(p));
            }
            return;
        }
        const auto i = keyIndex(draggedTime);
        if (i < 0 || !edit) {
            return;
        }
        auto key = keys[i];
        if (drag == Drag::Key) {
            const auto adjusted = p - grabOffset;
            const qint64 earliest = i > 0 ? std::max<qint64>(0, keys[i - 1].time + 1) : 0;
            const qint64 latest = i + 1 < keys.size()
                ? std::min(length - 1, keys[i + 1].time - 1) : length - 1;
            key.time = std::clamp(timeAt(adjusted), earliest, latest);
            key.value = valueAt(adjusted);
        } else if (i + 1 < keys.size()) {
            const auto& end = keys[i + 1];
            const auto from = point(key.time, key.value);
            const auto to = point(end.time, end.value);
            const double x = (p.x() - from.x()) / (to.x() - from.x());
            const double y = qFuzzyCompare(to.y(), from.y()) ? 0.5
                : std::clamp((p.y() - from.y()) / (to.y() - from.y()), 0.0, 1.0);
            if (drag == Drag::First) {
                key.first = {std::clamp(x, 0.0, key.second.x()), y};
            } else {
                key.second = {std::clamp(x, key.first.x(), 1.0), y};
            }
        }
        const auto old = std::exchange(draggedTime, key.time);
        edit(old, key);
    }

    void mouseReleaseEvent(QMouseEvent*) override { drag = Drag::None; }

private:
    enum class Drag { None, Playhead, Key, First, Second };
    Drag drag{Drag::None};
    qint64 draggedTime{0};
    QPointF grabOffset;
    editor::Channel keys;
    qint64 length{0};
    qint64 local{-1};
    double baseline{0};
    PropertyUi ui{{}, 0, 1, 1, {}};

    QRectF graph() const { return QRectF(rect()).adjusted(64, 11, -13, -22); }
    QPointF point(qint64 t, double value) const
    {
        const auto r = graph();
        return {r.left() + r.width() * t / std::max<qint64>(1, length),
                r.bottom() - r.height() * (value - ui.min) / (ui.max - ui.min)};
    }
    qint64 timeAt(const QPointF& p) const
    {
        const auto r = graph();
        return std::clamp(qRound64((p.x() - r.left()) * length / r.width()), qint64(0), length - 1);
    }
    double valueAt(const QPointF& p) const
    {
        const auto r = graph();
        return ui.min + (ui.max - ui.min) * std::clamp((r.bottom() - p.y()) / r.height(), 0.0, 1.0);
    }
    qsizetype keyIndex(qint64 t) const
    {
        const auto key = editor::findKey(keys, t);
        return key != keys.cend() && key->time == t ? key - keys.cbegin() : -1;
    }
    std::optional<std::pair<QPointF, QPointF>> bezierHandles(qsizetype i) const
    {
        if (i < 0 || i + 1 >= keys.size() || keys[i].curve != Curve::Bezier
            || keys[i].time < 0 || keys[i + 1].time >= length) {
            return std::nullopt;
        }
        const auto from = point(keys[i].time, keys[i].value);
        const auto delta = point(keys[i + 1].time, keys[i + 1].value) - from;
        const auto control = [&](const QPointF& p) {
            return from + QPointF(delta.x() * p.x(), delta.y() * p.y());
        };
        return std::pair{control(keys[i].first), control(keys[i].second)};
    }
    static bool near(const QPointF& a, const QPointF& b)
    {
        return std::hypot(a.x() - b.x(), a.y() - b.y()) <= 8;
    }
};

class Timeline final : public QWidget {
    friend class Library;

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
    int keyframeLaneHeight{0};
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
    std::function<void()> editAnimation;
    std::function<void()> showKeyframeLane;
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

    struct DropRequest {
        int kind{-1}; // -1 indicates a media drop
        QString path;
        qint64 time{0};
        qint64 mediaLength{0};
        int row{-1};
        int clipIndex{-1};
        quint64 clipId{0};
        int preferredTrack{-1};
    };

    struct DropOptions {
        int track{-1};
        qint64 mediaLength{-1};
        bool automatic{true};
        qint64 effectLength{1000};
        std::optional<AutoZoomSettings> zoom;
    };

    std::function<void(const DropRequest&)> configureDrop;

    void showConfigureDropPreview(DropPreview draft)
    {
        const bool wasVisible = dropPreview.visible;
        const qint64 oldEnd = previewEnd();
        dropPreview = std::move(draft);
        if (wasVisible != dropPreview.visible || oldEnd != previewEnd()) {
            updateGeometryForDuration();
        } else {
            update();
        }
    }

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
            const int available = std::max(keyframeLaneHeight ? 90 : 140,
                                           scroll->window()->height() - 340 - keyframeLaneHeight);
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
        const QColor videoBlock = mixColor(highlight, QColor(Qt::black), 0.36);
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
            const QColor outline = selected ? highlight
                : hovered ? mixColor(color, highlight, 0.65) : color.lighter(135);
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
                    p.setPen(active ? QPen(pal.highlightedText().color(), 1) : Qt::NoPen);
                    p.setBrush(active ? highlight : mixColor(highlight, pal.highlightedText().color(), 0.65));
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
            const auto& clip = project.clips.at(i);
            const QString title = clip.slices.size() == 1
                ? QFileInfo(clip.slices.front().asset.path).fileName()
                : tr("合并素材 · %1 段").arg(clip.slices.size());
            const bool hovered = hoverClip == i;
            const int clipRow = clip.track;
            block(blockRect(clip.start, clip.length(), clipRow),
                  title, videoBlock, selectedClips.contains(i), hovered,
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
            const auto& effect = project.effects.at(i);
            const int row = effectRow(effect.track);
            const bool hovered = hoverEffect == i;
            block(blockRect(effect.start, effect.length, row),
                  effectName(effect.kind), effectColor(effect.kind), selectedEffect == i, hovered,
                  hovered ? hoverEdge : 0);
            if (selectedEffect == i) {
                const auto bounds = blockRect(effect.start, effect.length, row);
                p.save();
                p.setClipRect(bounds, Qt::IntersectClip);
                p.setPen(QPen(effectColor(effect.kind), 1));
                p.setBrush(Qt::white);
                QSet<int> columns;
                for (const auto& channel : effect.channels) {
                    for (const auto& key : channel) {
                        if (key.time >= 0 && key.time < effect.length) {
                            columns.insert(x(effect.start + key.time));
                        }
                    }
                }
                for (const int column : columns) {
                    const QPointF mark(column, bounds.bottom() - 7);
                    p.drawPolygon(QPolygonF{mark + QPointF(0, -4), mark + QPointF(4, 0),
                                            mark + QPointF(0, 4), mark + QPointF(-4, 0)});
                }
                p.restore();
            }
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
                          dropPreview.title, videoBlock, false, false, 0);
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
            QColor glowColor = highlight;
            glowColor.setAlpha(55);
            const QPen glow(glowColor, 8);
            p.setPen(glow);
            p.drawLine(cutX, top, cutX, contentBottom);
            QPen cutPen(highlight, 2, Qt::DashLine);
            cutPen.setDashPattern({6, 4});
            p.setPen(cutPen);
            p.drawLine(cutX, top, cutX, contentBottom);
            p.setPen(Qt::NoPen);
            p.setBrush(highlight);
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
            const auto& clip = project.clips.at(draggedClip);
            rangeLabel(clip.start, clip.length(), top + clip.track * rowHeight + 2, highlight);
        }
        if (draggingEffect && selectedEffect >= 0 && selectedEffect < project.effects.size()) {
            const auto& effect = project.effects.at(selectedEffect);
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
        dragConfigure = mime->hasFormat(configureDropMime);
        if (mime->hasFormat(effectMime)) {
            bool parsed = false;
            dragKind = mime->data(effectMime).toInt(&parsed);
            dragEffect = true;
            dragActive = parsed && validEffectKind(dragKind);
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
        const auto request = dropRequestAt(event->position());
        if (!request || !computeDropPreview(event->position())) {
            clearDropPreview();
            event->ignore();
            return;
        }
        if (dragConfigure) {
            clearDropPreview();
            if (!configureDrop) {
                event->ignore();
                return;
            }
            event->acceptProposedAction();
            // Finish the gesture before entering a modal dialog.
            QTimer::singleShot(0, this, [this, request = *request] { configureDrop(request); });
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
            activeTrack = project.effects.at(index).track;
            resetHover();
            if (changed) {
                changed();
            }
            update();
            menu.addAction(tr("在此剪开"), this, [this, at, row] { cutAt(at, row); });
            menu.addAction(tr("编辑效果…"), this, [this, index] { editEffect(index); });
            menu.addAction(tr("展开关键帧行"), this, [this] { showKeyframeLane(); });
            menu.addAction(tr("曲线编辑器"), this, [this] { editAnimation(); });
            if (followsMouse(project.effects.at(index).kind)) {
                menu.addAction(trackingEnabled(project.effects.at(index)) ? tr("取消跟随鼠标") : tr("跟随鼠标"),
                               this, [this, index] {
                    if (index < 0 || index >= project.effects.size()) {
                        return;
                    }
                    const auto& source = project.effects.at(index);
                    auto effect = source;
                    if (isCameraEffect(effect.kind) && trackingEnabled(effect)) {
                        effect.manualFocus = cameraFocus(project, source,
                            std::clamp(position, effect.start, effect.start + effect.length - 1));
                    }
                    setTrackingEnabled(effect, !trackingEnabled(effect));
                    project.effects[index] = effect;
                    if (changed) {
                        changed();
                    }
                    update();
                });
            }
            if (index >= 0 && index < project.effects.size()) {
                auto* enterAction = menu.addAction(tr("开始动画"));
                enterAction->setCheckable(true);
                enterAction->setChecked(project.effects.at(index).enterAnimation);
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
                exitAction->setChecked(project.effects.at(index).exitAnimation);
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
            if (changed) {
                changed();
            }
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
                originalClip = project.clips.at(clip);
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
                original = project.effects.at(selectedEffect);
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
            const auto& clip = project.clips.at(i);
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
            const auto& effect = project.effects.at(i);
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
            const auto& item = project.effects.at(effect);
            edge = edgeAt(point.x(), item.start, item.length);
            setCursor(edge ? Qt::SizeHorCursor : Qt::ArrowCursor);
        } else if (isVideoRow(rowAt(point)) && point.x() >= headerOffset() + gutter) {
            clip = clipAtPoint(point);
            if (clip >= 0) {
                const auto& item = project.clips.at(clip);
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
            // 调整边界时把移动侧限制在相邻效果之间。直接拒绝越界候选会让快速拖到
            // 相邻效果上的指针变成禁止图标，并因像素取整留下无法贴紧的缝隙。
            qint64 maxEnd = project.duration();
            for (int i = 0; i < project.effects.size(); ++i) {
                const auto& other = project.effects.at(i);
                if (i != selectedEffect && other.track == original.track
                    && other.start >= end) {
                    maxEnd = std::min(maxEnd, other.start);
                }
            }
            const qint64 requestedEnd = std::clamp(
                end + delta, original.start + qint64(100),
                std::max(original.start + qint64(100), maxEnd));
            candidate.length = requestedEnd - original.start;
        } else if (resizeSide == -1) {
            qint64 minStart = 0;
            for (int i = 0; i < project.effects.size(); ++i) {
                const auto& other = project.effects.at(i);
                if (i != selectedEffect && other.track == original.track
                    && other.start + other.length <= original.start) {
                    minStart = std::max(minStart, other.start + other.length);
                }
            }
            candidate.start = std::clamp(original.start + delta, minStart, end - 100);
            candidate.length = end - candidate.start;
            rebaseEffectContent(candidate, candidate.start - original.start);
        } else {
            candidate.start = std::clamp(original.start + delta, qint64(0),
                                         project.duration() - original.length);
            candidate.track = effectTrackAtRow(rowAt(point));
        }
        const bool allowed = project.canPlace(candidate, selectedEffect);
        setCursor(resizeSide != 0 ? Qt::SizeHorCursor
                                  : allowed ? Qt::ArrowCursor : Qt::ForbiddenCursor);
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
    bool dragConfigure{false};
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
    std::optional<DropRequest> dropRequestAt(const QPointF& point) const
    {
        const int row = rowAt(point);
        if (!dragActive || point.x() < headerOffset() + gutter || row < 0 || row >= totalRows()) {
            return std::nullopt;
        }
        DropRequest request;
        request.row = row;
        request.time = timeAt(point.x());
        if (dragEffect) {
            request.kind = dragKind;
            request.preferredTrack = isEffectRow(row) ? effectTrackAtRow(row) : activeTrack;
            if (isVideoRow(row)) {
                request.clipIndex = clipAtPoint(point);
                if (request.clipIndex < 0) {
                    return std::nullopt;
                }
                request.clipId = project.clips.at(request.clipIndex).settingsId;
            }
        } else {
            request.path = dragPath;
            request.mediaLength = dragLength;
            request.preferredTrack = row;
        }
        return request;
    }

public:
    DropPreview planDrop(const DropRequest& request, const DropOptions& options) const
    {
        DropPreview next;
        const qint64 duration = project.duration();
        const int kind = request.kind;
        const int preferredTrack = options.track < 0 ? request.preferredTrack : options.track;
        if (kind >= 0) {
            if (!validEffectKind(kind) || duration < 100) {
                return next;
            }
            const auto& automatic = options.zoom ? *options.zoom : project.autoZoom;
            QVector<Effect> planned;
            int nextNewTrack = int(project.tracks.size());
            const auto place = [&](qint64 start) {
                const qint64 length = std::min(options.effectLength, duration - start);
                if (length < 100) {
                    return;
                }
                Effect candidate = makeEffect(static_cast<EffectKind>(kind), start, length);
                if (kind == int(EffectKind::Zoom) && options.zoom) {
                    candidate.zoom = automatic.zoom;
                    candidate.animation = automatic.leadMs;
                    candidate.cameraExitMs = automatic.returnMs;
                }
                candidate.track = placeEffectCandidate(candidate, preferredTrack, planned,
                                                       nextNewTrack);
                planned.append(candidate);
            };
            if (request.clipIndex >= 0) {
                if (request.clipIndex >= project.clips.size()) {
                    return next;
                }
                const auto& targetClip = project.clips.at(request.clipIndex);
                if (targetClip.length() < 100 || targetClip.settingsId != request.clipId
                    || targetClip.track != request.row) {
                    return next;
                }
                const qint64 minStart = targetClip.start;
                const qint64 maxStart = std::min<qint64>(duration - 100, targetClip.end() - 100);
                const bool clickBased = kind == int(EffectKind::Zoom)
                    || kind == int(EffectKind::Circle) || kind == int(EffectKind::Mosaic)
                    || kind == int(EffectKind::Flash);
                const bool keyBased = kind == int(EffectKind::Key);
                bool foundZoomClicks = false;
                if (options.automatic && (clickBased || keyBased)) {
                    struct Trigger { Click click; qint64 begin; qint64 end; };
                    QVector<Trigger> events;
                    const auto effectKind = static_cast<EffectKind>(kind);
                    const bool zoom = effectKind == EffectKind::Zoom;
                    const bool flows = effectKind == EffectKind::Zoom || effectKind == EffectKind::Circle;
                    const qint64 lead = zoom ? automatic.leadMs : flows ? 180 : 0;
                    const qint64 minimumZoom = std::clamp(qRound(.3 * (automatic.leadMs + automatic.returnMs)),
                        100, 300);
                    const qint64 tail = zoom ? automatic.holdMs + automatic.returnMs
                                           : flows ? 940 : effectKind == EffectKind::Flash ? 520
                                                : keyBased ? 720 : 1000;
                    qint64 sliceStart = targetClip.start;
                    for (const auto& slice : targetClip.slices) {
                        if (clickBased) {
                            for (const auto& click : slice.asset.clicks) {
                                if (click.time >= slice.in
                                    && click.time < slice.in + slice.length) {
                                    events.append(Trigger{{sliceStart + click.time - slice.in, click.point},
                                                          sliceStart, sliceStart + slice.length});
                                }
                            }
                        } else {
                            for (const auto& key : slice.asset.keys) {
                                if (key.time >= slice.in && key.time < slice.in + slice.length) {
                                    events.append(Trigger{{sliceStart + key.time - slice.in, {}},
                                                          sliceStart, sliceStart + slice.length});
                                }
                            }
                        }
                        sliceStart += slice.length;
                    }
                    std::stable_sort(events.begin(), events.end(),
                        [](const Trigger& a, const Trigger& b) { return a.click.time < b.click.time; });
                    foundZoomClicks = zoom && !events.isEmpty();
                    QVector<qint64> starts;
                    QVector<Trigger> triggers;
                    QVector<qint64> lastEvents;
                    for (const auto& event : events) {
                        if (zoom && event.end - event.begin < minimumZoom) {
                            continue;
                        }
                        const auto start = std::clamp(event.click.time - lead,
                            zoom ? event.begin : minStart, zoom ? event.end - 100 : maxStart);
                        if (!starts.isEmpty() && (!zoom || event.begin == triggers.last().begin)) {
                            const auto difference = event.click.point - triggers.last().click.point;
                            const bool close = zoom && event.click.time - lastEvents.last() <= automatic.mergeMs
                                && std::hypot(difference.x(), difference.y()) <= automatic.mergeRadius;
                            if (start - starts.last() < 100 || close) {
                                lastEvents.last() = event.click.time;
                                continue;
                            }
                        }
                        starts.append(start);
                        triggers.append(event);
                        lastEvents.append(event.click.time);
                    }
                    if (!starts.isEmpty()) {
                        QVector<Effect> candidates;
                        for (int i = 0; i < starts.size(); ++i) {
                            const auto cut = zoom ? triggers[i].end : targetClip.end();
                            qint64 end = std::min(cut, std::max(starts[i] + 100, lastEvents[i] + tail));
                            if (i + 1 < starts.size()) {
                                end = std::min(end, starts[i + 1]);
                            }
                            const auto length = end - starts[i];
                            if (length < 100) {
                                continue;
                            }
                            if (zoom && length < minimumZoom) {
                                const bool continues = automatic.connect && i + 1 < starts.size()
                                    && triggers[i].begin == triggers[i + 1].begin && end == starts[i + 1];
                                const bool connected = automatic.connect && !candidates.isEmpty()
                                    && candidates.back().autoScene == triggers[i].begin
                                    && candidates.back().start + candidates.back().length == starts[i];
                                if (!continues && !connected) {
                                    continue;
                                }
                            }
                            Effect candidate = makeEffect(effectKind, starts[i], length);
                            if (flows) {
                                candidate.autoTarget = triggers[i].click.point;
                                candidate.triggerOffset = std::min(triggers[i].click.time - starts[i], length - 1);
                            }
                            if (zoom) {
                                candidate.autoScene = triggers[i].begin;
                                candidate.zoom = automatic.zoom;
                                candidate.animation = automatic.leadMs;
                                candidate.cameraExitMs = automatic.returnMs;
                                candidate.connectAuto = automatic.connect;
                            } else if (keyBased) {
                                // Fast typing changes the cap immediately instead of repeatedly fading.
                                candidate.enterAnimation = candidates.isEmpty()
                                    || candidates.back().start + candidates.back().length != starts[i];
                                candidate.exitAnimation = i + 1 == starts.size() || end != starts[i + 1];
                            }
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
                if (planned.isEmpty() && !foundZoomClicks) {
                    // 没有录制点击（或不是点击放大）：仍在指针处放一个效果。
                    const qint64 start = std::clamp(request.time, minStart, maxStart);
                    const int kindValue = kind;
                    if (kindValue != int(EffectKind::Key) && kindValue != int(EffectKind::Camera)) {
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
                qint64 start = std::clamp<qint64>(request.time, 0, duration - 100);
                if (kind != int(EffectKind::Key) && kind != int(EffectKind::Camera)) {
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
                return next;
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
            return next;
        }
        const qint64 length = options.mediaLength < 0 ? request.mediaLength : options.mediaLength;
        const int row = preferredTrack;
        if (!isVideoRow(row) || length <= 0 || length > request.mediaLength) {
            return next;
        }
        // 第一个素材还没有任何项目时长可以限制，必须允许直接放到指针所在的时间位置。
        const qint64 latestStart = std::max<qint64>(0, qint64(24 * 3600000) - length);
        qint64 start = std::clamp<qint64>(request.time, 0, latestStart);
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
            const qint64 beforeStart = clip.start - length;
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
            if (clip.track == row && start < clip.end() && start + length > clip.start) {
                return next;
            }
        }
        next.visible = true;
        next.effect = false;
        next.path = request.path;
        next.start = start;
        next.length = length;
        next.track = row;
        next.title = QFileInfo(request.path).fileName() + QStringLiteral(" · 放置预览");
        return next;
    }

private:
    bool computeDropPreview(const QPointF& point)
    {
        const auto request = dropRequestAt(point);
        dropPreview = request ? planDrop(*request, {}) : DropPreview{};
        return dropPreview.visible;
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
        dragConfigure = false;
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


void Library::setConfigureDropTarget(Timeline* target)
{
    m_timeline = target;
}

void Library::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::RightButton && m_timeline) {
        if (auto* item = itemAt(event->position().toPoint())) {
            setCurrentItem(item);
            m_rightPressed = true;
            m_rightDragging = false;
            m_rightPress = event->globalPosition().toPoint();
            m_rightMime = std::make_unique<QMimeData>();
            m_rightMime->setData(m_type, item->data(Qt::UserRole).toString().toUtf8());
            m_rightMime->setData(configureDropMime, QByteArrayLiteral("1"));
            qApp->installEventFilter(this);
            event->accept();
            return;
        }
    }
    QListWidget::mousePressEvent(event);
}

void Library::mouseMoveEvent(QMouseEvent* event)
{
    if (!m_rightPressed || !(event->buttons() & Qt::RightButton)) {
        QListWidget::mouseMoveEvent(event);
        return;
    }
    const QPoint global = event->globalPosition().toPoint();
    if (!m_rightDragging
        && (global - m_rightPress).manhattanLength() >= QApplication::startDragDistance()) {
        m_rightDragging = true;
    }
    if (m_rightDragging && m_rightMime) {
        const bool valid = updateConfigureDrag(global, event->modifiers(), false);
        viewport()->setCursor(valid ? Qt::DragCopyCursor : Qt::ForbiddenCursor);
    }
    event->accept();
}

void Library::mouseReleaseEvent(QMouseEvent* event)
{
    if (!m_rightPressed || event->button() != Qt::RightButton) {
        QListWidget::mouseReleaseEvent(event);
        return;
    }
    m_rightPressed = false;
    const QPoint global = event->globalPosition().toPoint();
    const bool moved = m_rightDragging
        || (global - m_rightPress).manhattanLength() >= QApplication::startDragDistance();
    if (moved && m_rightMime) {
        updateConfigureDrag(global, event->modifiers(), true);
    } else if (!moved && m_rightMime && rect().contains(mapFromGlobal(global))) {
        // Context-menu timing differs across platforms (press/release). A non-drag
        // gesture emits the same existing list menu request exactly once on release.
        const QPoint point = viewport()->mapFromGlobal(global);
        QTimer::singleShot(0, this, [this, point] { emit customContextMenuRequested(point); });
    }
    clearConfigureDrag();
    event->accept();
}

bool Library::eventFilter(QObject* watched, QEvent* event)
{
    if (event->type() == QEvent::ContextMenu
        && static_cast<QContextMenuEvent*>(event)->reason() == QContextMenuEvent::Mouse) {
        const auto* widget = qobject_cast<QWidget*>(watched);
        if (widget && widget->window() == window()) {
            event->accept();
            return true;
        }
    } else if (m_rightPressed && m_rightDragging
               && (event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress)
               && static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
        if (event->type() == QEvent::KeyPress) {
            clearConfigureDrag();
        }
        event->accept();
        return true;
    } else if (event->type() == QEvent::MouseButtonPress
               || (event->type() == QEvent::WindowDeactivate && watched == window())) {
        if (m_rightPressed) {
            clearConfigureDrag();
            m_rightPressed = false;
        }
        // A native context menu may follow the right release; the next press
        // starts a new gesture and must never inherit this suppression.
        qApp->removeEventFilter(this);
    }
    return QListWidget::eventFilter(watched, event);
}

bool Library::updateConfigureDrag(const QPoint& global, Qt::KeyboardModifiers modifiers, bool drop)
{
    if (!m_timeline || !m_rightMime) {
        return false;
    }
    // Windows' native Qt QDrag synthesizes a left-button release even for a
    // right-initiated operation. This editor-local gesture instead uses the
    // viewport's captured press/move/release and the timeline's normal drop path.
    const auto* under = QApplication::widgetAt(global);
    if (!under || (under != m_timeline.data() && !m_timeline->isAncestorOf(under))) {
        if (m_overTimeline) {
            QDragLeaveEvent leave;
            m_timeline->dragLeaveEvent(&leave);
            m_overTimeline = false;
        }
        return false;
    }
    const QPoint point = m_timeline->mapFromGlobal(global);
    if (!m_overTimeline) {
        QDragEnterEvent enter(point, Qt::CopyAction, m_rightMime.get(), Qt::RightButton, modifiers);
        m_timeline->dragEnterEvent(&enter);
        m_overTimeline = enter.isAccepted();
        if (!m_overTimeline) {
            return false;
        }
    }
    if (drop) {
        QDropEvent event(point, Qt::CopyAction, m_rightMime.get(), Qt::NoButton, modifiers);
        m_timeline->dropEvent(&event);
        m_overTimeline = false;
        return event.isAccepted();
    }
    QDragMoveEvent move(point, Qt::CopyAction, m_rightMime.get(), Qt::RightButton, modifiers);
    m_timeline->dragMoveEvent(&move);
    return move.isAccepted();
}

void Library::clearConfigureDrag()
{
    if (m_timeline && m_overTimeline) {
        QDragLeaveEvent leave;
        m_timeline->dragLeaveEvent(&leave);
    }
    m_overTimeline = false;
    m_rightMime.reset();
    if (m_rightDragging) {
        viewport()->unsetCursor();
    }
}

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
    void releaseMedia();
    void addLibraryPath(const QString& path);
    void queueAssetInfo(const QString& path);
    void loadNextAsset();
    void finishAssetInfo();
    void refreshAssetItem(const QString& path, const Asset& asset, const QImage& thumbnail);
    void removeAssetFromLibrary(const QString& path);
    void applyAssetFilter();
    void appendAsset(const QString& path, qint64 position, int track,
                     std::optional<std::pair<qint64, qint64>> retained = std::nullopt);
    qint64 assetLength(const QString& path);
    void seek(qint64 position);
    void loadPreviewFrame(const Project& source, qint64 position);
    Hit previewHit(const Project& source, qint64 position) const;
    const Project& previewProject() const;
    qint64 previewPosition() const;
    void beginSettingsPreview();
    void placeSettingsWindow(QDialog& dialog);
    void showSettingsPreview(Project draft, qint64 position);
    void endSettingsPreview();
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
    QRectF previewSourceRect() const;
    void updateAnimationPanel();
    void updateEffectInspector(const Effect* effect);
    struct SettingsView;
    void refreshPropertyRows(SettingsView& view, bool floating);
    std::optional<Effect> effectForPropertyEdit(SettingsTarget target) const;
    void applyAnimatedSettings(Effect& effect, SettingsTarget target) const;
    bool putAnimatedProperty(Effect effect, Property group, bool floating);
    void editNativeProperty(SettingsTarget target, bool floating, Property property,
                            std::optional<double> value);
    void updateKeyframeLanes();
    bool moveLaneKey(int row, qint64 from, qint64 to);
    void removeLaneKey(int row, qint64 at);
    void showAnimationPanel();
    void jumpAnimationKey(bool next);
    void toggleAnimationKey();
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
    void configureDroppedItem(const Timeline::DropRequest& request);
    void editClip(int index);
    SettingsPane makeEffectSettings(int index, QWidget* parent);
    SettingsPane makeClipSettings(int index, QWidget* parent);
    SettingsTarget settingsTarget(bool video, int index) const;
    int settingsIndex(SettingsTarget target) const;
    void updateSettingsSidebar();
    void openSettings(SettingsTarget target);
    void attachSettingsPane(SettingsTarget target, bool floating);
    void settingsFieldChanged(bool floating, QWidget* pane, QWidget* field);
    void updateSettingsTrial(QWidget* field = nullptr);
    std::optional<SettingsValue> checkedSettings(SettingsView& view);
    bool saveSettings(bool floating);
    void resetSettings(bool floating);
    bool confirmUnsavedSettings();
    bool closeSettings();
    void fitEffectsToDuration();
    void editProperties(int index);
    void editAutoZoomDefaults();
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
    bool mediaSuspended{true};
    bool assetLoading{false};
    QQueue<QString> assetQueue;
    QSet<QString> assetQueued;
    QSet<QString> assetLoaded;
    QSet<QString> assetFailed;
    Timeline* timeline;
    PreviewView* preview;
    QWidget* effectInspector;
    QLabel* inspectorTitle;
    QLabel* inspectorHint;
    QVBoxLayout* sidebarSettingsLayout{};
    ModelessSettingsDialog* settingsWindow{};
    QVBoxLayout* popupSettingsLayout{};
    struct SettingsView {
        SettingsTarget target;
        SettingsPane pane;
        QVariantList original;
        qint64 start{};
        qint64 length{};
        int track{};
        QList<Effect> effectsVersion;
        QList<Clip> clipsVersion;
    };
    std::optional<SettingsView> sidebarSettings;
    std::optional<SettingsView> popupSettings;
    std::optional<bool> settingsOwner; // true: floating pane; false: sidebar pane.
    std::optional<AnimatedSettingsDraft> animatedSettings;
    bool updatingSettings{false};
    QPushButton* keyframeLaneToggle{};
    editor::KeyframeLane* keyframeLane{};
    QVector<Property> laneGroups;
    int laneEffect{-1};
    QPushButton* animationToggle;
    QWidget* animationPanel;
    QLabel* animationTitle;
    QComboBox* animationProperty;
    QComboBox* animationCurve;
    QDoubleSpinBox* animationValue;
    QPushButton* previousKey;
    QPushButton* nextKey;
    QPushButton* addKey;
    CurveView* curveView;
    int animationKind{-1};
    int previewDragEffect{-1};
    int previewDragKind{0};
    QPointF previewPressPoint;
    QPointF previewDragOffset;
    double previewDragRadius{0};
    double previewDragDistance{0};
    double previewDragWeight{1};
    double previewDragScale{1};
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
    struct SettingsPreview {
        std::optional<Project> draft;
        qint64 position;
        Hit originalHit;
        qint64 originalPosition;
        QImage originalFrame;
        QString originalStatus;
    };
    std::optional<SettingsPreview> settingsPreview;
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
    auto* upper = new QMainWindow(workspace);
    // QMainWindow defaults to a top-level window; only the upper pane hosts docks.
    upper->setWindowFlags(Qt::Widget);
    upper->setObjectName(QStringLiteral("editorDockWorkspace"));
    upper->setDockOptions(QMainWindow::AllowTabbedDocks | QMainWindow::ForceTabbedDocks);
    upper->setTabPosition(Qt::AllDockWidgetAreas, QTabWidget::North);
    const auto createDock = [upper](const QString& title, const QString& name) {
        auto* dock = new QDockWidget(title, upper);
        dock->setObjectName(name);
        // No closing or floating: every pane remains reachable in the workspace.
        dock->setFeatures(QDockWidget::DockWidgetMovable);
        return dock;
    };
    auto* mediaDock = createDock(tr("素材库"), QStringLiteral("editorMediaDock"));
    auto* effectsDock = createDock(tr("效果库"), QStringLiteral("editorEffectsDock"));
    auto* propertiesDock = createDock(tr("属性"), QStringLiteral("editorPropertiesDock"));

    auto* assetPage = new QWidget(mediaDock);
    assetPage->setMinimumWidth(220);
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
    mediaDock->setWidget(assetPage);
    auto* effects = new Library(effectMime, effectsDock);
    effects->setMinimumWidth(220);
    effects->setObjectName(QStringLiteral("editorEffectLibrary"));
    effects->setItemDelegate(new EffectDelegate(effects));
    effects->setMouseTracking(true);
    effects->setContextMenuPolicy(Qt::CustomContextMenu);
    effects->setSpacing(0);
    for (auto kind : effectKinds) {
        auto* item = new QListWidgetItem(effectName(kind), effects);
        item->setData(Qt::UserRole, int(kind));
        item->setData(effectDescriptionRole, effectDescription(kind));
        item->setToolTip(effectDescription(kind) + QStringLiteral("\n")
                         + tr("左键拖放或双击添加；右键拖放可先设置参数")
                         + (kind == EffectKind::Zoom ? QStringLiteral("\n") + tr("右键可设置自动生成规则")
                                                      : QString()));
        item->setSizeHint(QSize(0, 72));
    }
    effectsDock->setWidget(effects);
    QObject::connect(effects, &QListWidget::customContextMenuRequested, &window,
                     [this, effects](const QPoint& pos) {
        const auto* item = effects->itemAt(pos);
        if (!item || item->data(Qt::UserRole).toInt() != int(EffectKind::Zoom)) {
            return;
        }
        QMenu menu(effects);
        menu.addAction(tr("自动放大生成设置…"), &window, [this] { editAutoZoomDefaults(); });
        menu.exec(effects->viewport()->mapToGlobal(pos));
    });
    effectInspector = new QWidget(propertiesDock);
    effectInspector->setObjectName(QStringLiteral("editorEffectInspector"));
    effectInspector->setMinimumWidth(230);
    effectInspector->setMaximumWidth(440);
    auto* inspectorLayout = new QVBoxLayout(effectInspector);
    inspectorLayout->setContentsMargins(6, 4, 6, 4);
    inspectorLayout->setSpacing(3);
    inspectorTitle = new QLabel(tr("效果属性"), effectInspector);
    auto font = inspectorTitle->font();
    font.setBold(true);
    inspectorTitle->setFont(font);
    inspectorLayout->addWidget(inspectorTitle);
    inspectorHint = new QLabel(tr("选中时间线上的效果即可调整属性"), effectInspector);
    inspectorHint->setWordWrap(true);
    inspectorLayout->addWidget(inspectorHint);
    sidebarSettingsLayout = new QVBoxLayout;
    sidebarSettingsLayout->setContentsMargins(0, 0, 0, 0);
    inspectorLayout->addLayout(sidebarSettingsLayout, 1);
    propertiesDock->setWidget(effectInspector);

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
    animationToggle = new HydrocapFlatButton(tr("曲线编辑器"), previewHost);
    animationToggle->setObjectName(QStringLiteral("editorToggleAnimation"));
    animationToggle->setCheckable(true);
    animationToggle->setEnabled(false);
    animationToggle->setToolTip(tr("打开高级曲线编辑器；基本关键帧可直接在效果属性中设置"));
    transport->addWidget(animationToggle);
    transport->addStretch();
    previewLayout->addLayout(transport);
    animationPanel = new QWidget(previewHost);
    animationPanel->setObjectName(QStringLiteral("editorAnimationPanel"));
    auto* animationLayout = new QVBoxLayout(animationPanel);
    animationLayout->setContentsMargins(0, 2, 0, 0);
    auto* propertyRow = new QHBoxLayout;
    animationTitle = new QLabel(animationPanel);
    animationProperty = new HydrocapComboBox(animationPanel);
    animationProperty->setObjectName(QStringLiteral("editorAnimationProperty"));
    animationProperty->setAccessibleName(tr("动画属性"));
    animationValue = new QDoubleSpinBox(animationPanel);
    animationValue->setObjectName(QStringLiteral("editorAnimationValue"));
    animationValue->setAccessibleName(tr("当前帧的属性值"));
    animationValue->setDecimals(2);
    animationValue->setKeyboardTracking(false);
    propertyRow->addWidget(animationTitle, 1);
    propertyRow->addWidget(animationProperty);
    propertyRow->addWidget(animationValue);
    animationLayout->addLayout(propertyRow);
    auto* keyRow = new QHBoxLayout;
    previousKey = new HydrocapFlatButton(tr("上一关键帧"), animationPanel);
    previousKey->setObjectName(QStringLiteral("editorPreviousKey"));
    previousKey->setToolTip(tr("跳到上一个关键帧"));
    nextKey = new HydrocapFlatButton(tr("下一关键帧"), animationPanel);
    nextKey->setObjectName(QStringLiteral("editorNextKey"));
    nextKey->setToolTip(tr("跳到下一个关键帧"));
    addKey = new HydrocapFlatButton(tr("◇ 设关键帧"), animationPanel);
    addKey->setObjectName(QStringLiteral("editorAddKey"));
    animationCurve = new HydrocapComboBox(animationPanel);
    animationCurve->setObjectName(QStringLiteral("editorKeyframeInterpolation"));
    animationCurve->setAccessibleName(tr("到下一关键帧的插值"));
    animationCurve->setToolTip(tr("当前关键帧到下一关键帧的曲线"));
    animationCurve->addItems({tr("线性"), tr("缓入缓出"), tr("先慢后快"), tr("先快后慢"),
                              tr("保持"), tr("自定义贝塞尔")});
    keyRow->addWidget(previousKey);
    keyRow->addWidget(addKey);
    keyRow->addWidget(nextKey);
    keyRow->addStretch();
    keyRow->addWidget(animationCurve);
    animationLayout->addLayout(keyRow);
    curveView = new CurveView(animationPanel);
    animationLayout->addWidget(curveView);
    animationPanel->hide();
    previewLayout->addWidget(animationPanel);
    upper->setCentralWidget(previewHost);
    upper->addDockWidget(Qt::LeftDockWidgetArea, mediaDock);
    upper->addDockWidget(Qt::LeftDockWidgetArea, effectsDock);
    upper->addDockWidget(Qt::RightDockWidgetArea, propertiesDock);
    upper->tabifyDockWidget(mediaDock, effectsDock);
    mediaDock->raise();
    upper->resizeDocks({mediaDock, propertiesDock}, {260, 270}, Qt::Horizontal);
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
    keyframeLaneToggle = new HydrocapFlatButton(tr("关键帧行"), lower);
    keyframeLaneToggle->setObjectName(QStringLiteral("editorToggleKeyframeLanes"));
    keyframeLaneToggle->setCheckable(true);
    keyframeLaneToggle->setEnabled(false);
    keyframeLaneToggle->setToolTip(tr("展开所选效果的关键帧，直接在时间线移动、跳转和删除"));
    tools->addWidget(keyframeLaneToggle);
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
        updateKeyframeLanes();
    });
    lowerLayout->addWidget(scroll, 1);
    keyframeLane = new editor::KeyframeLane(lower);
    keyframeLane->hide();
    lowerLayout->addWidget(keyframeLane);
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
    assetWatcher = new QFutureWatcher<AssetLoadResult>(&window);
    QObject::connect(assetWatcher, &QFutureWatcher<AssetLoadResult>::finished, &window,
                     [this] { finishAssetInfo(); });
    exportWatcher = new QFutureWatcher<QString>(&window);
    exportTimer = new QTimer(&window);
    exportTimer->setInterval(250);
    const auto button = [this](QPushButton* control, auto action) {
        QObject::connect(control, &QPushButton::clicked, &window, action);
    };
    QObject::connect(keyframeLaneToggle, &QPushButton::toggled, &window, [this] { updateKeyframeLanes(); });
    keyframeLane->seek = [this](qint64 at) { stop(); seek(at); };
    keyframeLane->moveKey = [this](int row, qint64 from, qint64 to) { return moveLaneKey(row, from, to); };
    keyframeLane->removeKey = [this](int row, qint64 at) { removeLaneKey(row, at); };
    QObject::connect(animationToggle, &QPushButton::toggled, &window, [this](bool shown) {
        animationPanel->setVisible(shown);
        updateAnimationPanel();
    });
    QObject::connect(animationProperty, &QComboBox::currentIndexChanged, &window,
                     [this](int) { updateAnimationPanel(); });
    QObject::connect(animationValue, &QDoubleSpinBox::valueChanged, &window, [this](double value) {
        const int index = activeSelectedEffect();
        if (index < 0 || animationProperty->currentIndex() < 0 || timer->isActive()) {
            return;
        }
        auto& effect = project.effects[index];
        const auto property = static_cast<Property>(animationProperty->currentData().toInt());
        setPropertyAt(effect, property, timeline->position, value / propertyUi(effect.kind, property).units);
        update();
    });
    QObject::connect(animationCurve, &QComboBox::activated, &window, [this](int mode) {
        const int index = activeSelectedEffect();
        if (index < 0 || animationProperty->currentIndex() < 0 || timer->isActive()) {
            return;
        }
        auto& effect = project.effects[index];
        auto& keys = effect.channels[animationProperty->currentData().toInt()];
        const auto key = editor::findKey(keys, timeline->position - effect.start);
        if (key != keys.cend() && key->time == timeline->position - effect.start) {
            const auto slot = key - keys.cbegin();
            keys[slot].curve = static_cast<Curve>(mode);
            update();
        }
    });
    button(previousKey, [this] { jumpAnimationKey(false); });
    button(nextKey, [this] { jumpAnimationKey(true); });
    button(addKey, [this] { toggleAnimationKey(); });
    curveView->scrub = [this](qint64 local) {
        const int index = timeline->selectedEffect;
        if (index >= 0 && index < project.effects.size()) {
            stop();
            seek(project.effects.at(index).start + local);
        }
    };
    curveView->edit = [this](qint64 old, const Keyframe& key) {
        const int index = timeline->selectedEffect;
        if (index < 0 || index >= project.effects.size() || animationProperty->currentIndex() < 0) {
            return;
        }
        auto& effect = project.effects[index];
        auto& keys = effect.channels[animationProperty->currentData().toInt()];
        const auto found = editor::findKey(keys, old);
        if (found == keys.cend() || found->time != old) {
            return;
        }
        keys.removeAt(found - keys.cbegin());
        editor::putKey(keys, key);
        if (old != key.time) {
            seek(effect.start + key.time);
        } else {
            update();
        }
        timeline->update();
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
        } else if (settingsPreview) {
            seek(timeline->position);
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
            updateKeyframeLanes();
            return;
        }
        double center = 0;
        if (timeline->scroll) {
            center = timeline->scroll->horizontalScrollBar()->value()
                + timeline->scroll->viewport()->width() / 2.0;
        }
        timeline->setZoom(value, center);
        updateKeyframeLanes();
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
            const auto hit = previewHit(previewProject(), position);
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
        } else if (!mediaSuspended) {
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
    timeline->configureDrop = [this](const Timeline::DropRequest& request) {
        configureDroppedItem(request);
    };
    assets->setConfigureDropTarget(timeline);
    effects->setConfigureDropTarget(timeline);
    timeline->removeSelection = [this] { remove(); };
    timeline->cutAt = [this](qint64 time, int row) { cutAt(time, row); };
    timeline->editClip = [this](int index) { editClip(index); };
    timeline->finishTrim = [this] { fitEffectsToDuration(); };
    timeline->editEffect = [this](int index) { editProperties(index); };
    timeline->editAnimation = [this] { showAnimationPanel(); };
    timeline->showKeyframeLane = [this] { keyframeLaneToggle->setChecked(true); };
    timeline->changed = [this] { update(); };
    button(selectTool, [this] { timeline->setTool(Timeline::Tool::Select); });
    button(scissorsTool, [this] { timeline->setTool(Timeline::Tool::Scissors); });
    update();
}

HydrocapEditorWindow::Workspace::~Workspace()
{
    if (settingsWindow) {
        settingsWindow->mayClose = {};
        settingsWindow->hide();
        QObject::disconnect(settingsWindow, nullptr, &window, nullptr);
    }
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

void HydrocapEditorWindow::Workspace::releaseMedia()
{
    // 编辑器窗口会复用：保留时间线和草稿，但关窗不能只暂停播放，否则预览仍持有文件。
    mediaSuspended = true;
    pendingSeek = -1;
    stop();
    previewTimer->stop();
    player->stop();
    player->setSource({});
    sink->setVideoFrame({});
    lastFrame = {};
    current = {};
    cancelProxy();
    exportTimer->stop();
    cancelled.store(true);
    exportWatcher->waitForFinished();
    assetWatcher->waitForFinished();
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
    if (mediaSuspended || assetLoading) {
        return;
    }
    while (!assetQueue.isEmpty()) {
        const QString path = assetQueue.dequeue();
        if (!assetCache.contains(path)) {
            assetQueued.remove(path);
            continue;
        }
        assetLoading = true;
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
            if (mediaSuspended) {
                assetLoading = false;
                queueAssetInfo(result.path);
                return;
            }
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
    assetLoading = false;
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
                             + assetMetaText(asset) + QLatin1Char('\n')
                             + tr("右键拖放可先设置保留区间"));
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
    const bool reopening = std::exchange(mediaSuspended, false);
    previewTimer->start();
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
    loadNextAsset();
    if (original == sourcePath && !project.clips.isEmpty()) {
        if (reopening) {
            seek(timeline->position);
        }
        return;
    }
    if (!closeSettings()) {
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

void HydrocapEditorWindow::Workspace::appendAsset(
    const QString& path, qint64 position, int track,
    std::optional<std::pair<qint64, qint64>> retained)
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
    const qint64 in = retained ? retained->first : 0;
    const qint64 out = retained ? retained->second : asset.length;
    if (in < 0 || in >= out || out > asset.length) {
        return;
    }
    const qint64 length = out - in;
    const qint64 latestStart = std::max<qint64>(0, qint64(24 * 3600000) - length);
    qint64 target = std::clamp<qint64>(position, 0, latestStart);
    if (retained) {
        // A configured drop is committed at exactly the validated preview spot.
        // Do not ripple clips or choose another track if it is no longer free.
        if (track != targetTrack || position != target) {
            return;
        }
        for (const auto& clip : project.clips) {
            if (clip.track == targetTrack && target < clip.end() && target + length > clip.start) {
                return;
            }
        }
    } else {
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
        if (nextStart < target + length) {
            const qint64 shift = target + length - nextStart;
            for (auto& clip : project.clips) {
                if (clip.track == targetTrack && clip.start >= nextStart) {
                    clip.start += shift;
                }
            }
        }
    }
    Clip clip{{Slice{asset, in, length}}};
    clip.start = target;
    clip.track = targetTrack;
    clip.settingsId = newSettingsId();
    project.clips.append(clip);
    timeline->activeVideoTrack = targetTrack;
    timeline->selectedClips = {int(project.clips.size()) - 1};
    timeline->selectedEffect = -1;
    status->clear();
    update();
    qInfo().noquote() << "[editor] 素材已追加 path=" << normalized
                      << "start=" << clip.start << "length=" << length
                      << "clips=" << project.clips.size();
}

void HydrocapEditorWindow::Workspace::seek(qint64 position)
{
    timeline->position = std::clamp(position, qint64(0), project.duration());
    if (settingsPreview) settingsPreview->position = timeline->position;
    loadPreviewFrame(previewProject(), timeline->position);
    update();
}

Hit HydrocapEditorWindow::Workspace::previewHit(const Project& source, qint64 position) const
{
    const auto duration = source.duration();
    if (&source != &project && position >= duration && position < project.duration()) {
        return {};
    }
    return source.at(std::min(position, duration - 1));
}

void HydrocapEditorWindow::Workspace::loadPreviewFrame(const Project& source, qint64 position)
{
    stopPrime(false);
    const auto hit = previewHit(source, position);
    const bool newMedia = hit.slice.asset.path != current.slice.asset.path;
    if (newMedia) {
        qInfo().noquote() << "[editor] 预览切换素材 path=" << hit.slice.asset.path
                          << "position=" << position
                          << "image=" << hit.slice.asset.image;
    }
    current = hit;
    playBase = position;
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
        const qint64 local = hit.slice.in + position - hit.timelineStart;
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
}

const Project& HydrocapEditorWindow::Workspace::previewProject() const
{
    return settingsPreview && settingsPreview->draft ? *settingsPreview->draft : project;
}

qint64 HydrocapEditorWindow::Workspace::previewPosition() const
{
    return settingsPreview && settingsPreview->draft && !timer->isActive()
        ? settingsPreview->position : timeline->position;
}

void HydrocapEditorWindow::Workspace::beginSettingsPreview()
{
    if (settingsPreview) {
        return;
    }
    settingsPreview = SettingsPreview{std::nullopt, timeline->position, current,
                                      timeline->position, lastFrame, status->text()};
}

void HydrocapEditorWindow::Workspace::placeSettingsWindow(QDialog& dialog)
{
    // 不再居中挡住正在试调的画面。优先贴在主预览左边；空间不足时选择遮挡最少的一边。
    if (const auto* screen = window.screen()) {
        QRect picture(preview->mapToGlobal(QPoint()), preview->size());
        const QPixmap pixmap = preview->pixmap();
        if (!pixmap.isNull()) {
            const QSize size = pixmap.deviceIndependentSize().toSize().boundedTo(picture.size());
            picture = QRect(QPoint(), size);
            picture.moveCenter(preview->mapToGlobal(preview->rect().center()));
        }
        const auto available = screen->availableGeometry();
        constexpr int gap = 24;
        const QSize footprint = dialog.size() + QSize(gap, gap);
        const auto candidate = [&](int x, int y) {
            return QRect(QPoint(std::clamp(x, available.left(),
                                          std::max(available.left(), available.right() + 1 - footprint.width())),
                                std::clamp(y, available.top(),
                                          std::max(available.top(), available.bottom() + 1 - footprint.height()))),
                         footprint);
        };
        const std::array choices{
            candidate(picture.left() - footprint.width(), picture.top()),
            candidate(picture.right() + 1, picture.top()),
            candidate(picture.left(), picture.bottom() + 1),
            candidate(picture.left(), picture.top() - footprint.height()),
        };
        const auto overlap = [&](const QRect& rect) {
            const auto area = picture.intersected(rect);
            return area.width() * area.height();
        };
        const auto best = std::min_element(choices.cbegin(), choices.cend(), [&](const QRect& a, const QRect& b) {
            return overlap(a) < overlap(b);
        });
        dialog.move(best->topLeft());
    }
}

void HydrocapEditorWindow::Workspace::showSettingsPreview(Project draft, qint64 position)
{
    auto& trial = *settingsPreview;
    const auto previous = previewPosition();
    const auto next = draft.at(std::min(position, draft.duration() - 1));
    const bool sameFrame = next.slice.asset.path == current.slice.asset.path
        && next.slice.in + position - next.timelineStart == current.slice.in + previous - current.timelineStart;
    trial.position = position;
    trial.draft = std::move(draft);
    if (!sameFrame || lastFrame.isNull()) {
        loadPreviewFrame(*trial.draft, position);
    } else {
        current = next;
    }
    refreshPreview();
}

void HydrocapEditorWindow::Workspace::endSettingsPreview()
{
    auto trial = std::exchange(settingsPreview, std::nullopt);
    if (!trial) {
        return;
    }
    const qint64 position = std::clamp(timeline->position, qint64(0), project.duration());
    const auto target = project.at(std::min(position, project.duration() - 1));
    const bool restoreFrame = target.slice.asset.path == trial->originalHit.slice.asset.path
        && target.slice.in + position - target.timelineStart
            == trial->originalHit.slice.in + trial->originalPosition - trial->originalHit.timelineStart;
    seek(position);
    if (restoreFrame && !trial->originalFrame.isNull()) {
        lastFrame = std::move(trial->originalFrame);
        displayedRevision = frameRevision->load(std::memory_order_relaxed);
        refreshPreview();
    }
    status->setText(trial->originalStatus);
}

void HydrocapEditorWindow::Workspace::recoverPreview(const QString& message)
{
    qWarning().noquote() << "[editor] 预览错误 path=" << current.slice.asset.path
                         << "message=" << message
                         << "playerSource=" << player->source().toString()
                         << "proxySource=" << proxySource;
    const QString path = current.slice.asset.path;
    if (mediaSuspended || path.isEmpty() || current.slice.asset.image || player->source().isEmpty()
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
    pendingSeek = current.slice.in + previewPosition() - current.timelineStart;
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
    pendingSeek = current.slice.in + previewPosition() - current.timelineStart;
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
    if (settingsPreview && timer->isActive()) settingsPreview->position = timeline->position;
    timer->stop();
    player->pause();
    setEditorButtonIcon(play, icon(HydrocapIcon::Play), tr("播放"));
    updateAnimationPanel();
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
    const auto at = previewPosition();
    const auto& rendering = previewProject();
    const auto hit = previewHit(rendering, at);
    const bool interacting = timeline->isDragging() || timeline->isScrubbing();
    if (!interacting && (hit.slice.asset.path != current.slice.asset.path
                         || hit.slice.in != current.slice.in
                         || hit.timelineStart != current.timelineStart)) {
        loadPreviewFrame(rendering, at);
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
    updateAnimationPanel();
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

void HydrocapEditorWindow::Workspace::showAnimationPanel()
{
    animationToggle->setChecked(true);
    updateAnimationPanel();
}

void HydrocapEditorWindow::Workspace::updateEffectInspector(const Effect* effect)
{
    inspectorTitle->setText(effect ? tr("效果属性 · %1").arg(effectName(effect->kind)) : tr("效果属性"));
    inspectorHint->setText(!effect ? tr("选中时间线上的素材或效果查看属性")
        : activeSelectedEffect() < 0 ? tr("将播放头移到效果块内，即可打点")
        : tr("在属性旁点 ◇ 打首帧；移到别处改值会自动打点"));
}

void HydrocapEditorWindow::Workspace::applyAnimatedSettings(Effect& effect, SettingsTarget target) const
{
    if (!animatedSettings || animatedSettings->target != target) return;
    for (int i = 0; i < int(Property::Count); ++i) {
        if (const auto& edited = animatedSettings->properties[i]) {
            setBaseProperty(effect, static_cast<Property>(i), edited->base);
            effect.channels[i] = edited->keys;
        }
    }
}

std::optional<Effect> HydrocapEditorWindow::Workspace::effectForPropertyEdit(SettingsTarget target) const
{
    if (target.video) return std::nullopt;
    const int index = settingsIndex(target);
    if (index < 0) return std::nullopt;
    auto effect = project.effects.at(index);
    if (settingsOwner) {
        const auto& owner = *settingsOwner ? popupSettings : sidebarSettings;
        if (owner && owner->target == target) {
            if (const auto value = owner->pane.read(index)) effect = std::get<Effect>(*value);
        }
    }
    applyAnimatedSettings(effect, target);
    return effect;
}

void HydrocapEditorWindow::Workspace::refreshPropertyRows(SettingsView& view, bool floating)
{
    const auto effect = effectForPropertyEdit(view.target);
    const auto at = timeline->position;
    const auto local = effect ? at - effect->start : -1;
    const bool inside = effect && local >= 0 && local < effect->length;
    const auto* owner = settingsOwner ? (*settingsOwner ? &popupSettings : &sidebarSettings) : nullptr;
    const bool editable = effect && !timer->isActive() && (!owner || !*owner || (*owner)->target == view.target);
    for (const auto group : inspectorGroups) {
        auto* key = view.pane.keyButtons[int(group)];
        if (!key) continue;
        bool animated = false;
        bool exact = false;
        for (const auto property : propertyGroup(group)) {
            if (property != Property::Count && effect) {
                const auto& channel = effect->channels[int(property)];
                animated |= !channel.isEmpty();
                exact |= inside && keyAt(channel, local);
            }
        }
        for (const auto property : propertyGroup(group)) {
            if (property == Property::Count) continue;
            auto* field = view.pane.animatedFields[int(property)];
            const QSignalBlocker block(field);
            field->setEnabled(editable && (inside || (floating && !animated)));
            if (effect) {
                const auto ui = propertyUi(effect->kind, property);
                field->setValue(propertyAt(*effect, property, at) * ui.units);
            }
        }
        const auto name = effect ? propertyGroupName(effect->kind, group) : QString();
        const auto action = exact ? tr("删除当前帧的%1关键帧").arg(name)
            : animated ? tr("在当前帧添加%1关键帧").arg(name)
                       : tr("为%1设置第一个关键帧").arg(name);
        key->setEnabled(editable && inside);
        key->setChecked(animated);
        key->setText(exact ? QStringLiteral("◆") : QStringLiteral("◇"));
        key->setAccessibleName(action);
        key->setToolTip(action);
    }
}

bool HydrocapEditorWindow::Workspace::putAnimatedProperty(Effect effect, Property group, bool floating)
{
    const SettingsTarget target{false, effect.settingsId};
    const auto index = settingsIndex(target);
    if (index < 0) return false;
    if (!floating && !settingsOwner) {
        project.effects[index] = std::move(effect);
        for (auto* view : {&sidebarSettings, &popupSettings}) {
            if (*view && (*view)->target == target) (*view)->effectsVersion = project.effects;
        }
        update();
        return true;
    }
    const bool where = settingsOwner.value_or(floating);
    const auto& owner = where ? popupSettings : sidebarSettings;
    if (!owner || owner->target != target) return false;
    settingsOwner = where;
    if (!animatedSettings) animatedSettings = AnimatedSettingsDraft{target, {}};
    const auto& committed = project.effects.at(index);
    for (const auto property : propertyGroup(group)) {
        if (property != Property::Count) {
            auto& edited = animatedSettings->properties[int(property)];
            if (baseProperty(effect, property) == baseProperty(committed, property)
                && sameAnimation(effect.channels[int(property)], committed.channels[int(property)])) {
                edited.reset();
            } else {
                edited = AnimatedPropertyEdit{baseProperty(effect, property), std::move(effect.channels[int(property)])};
            }
        }
    }
    if (std::none_of(animatedSettings->properties.begin(), animatedSettings->properties.end(),
                     [](const auto& edit) { return edit.has_value(); })) {
        animatedSettings.reset();
        if (settingsValues(owner->pane) == owner->original) {
            resetSettings(where);
            return true;
        }
    }
    updateSettingsTrial();
    updateAnimationPanel();
    return true;
}

void HydrocapEditorWindow::Workspace::editNativeProperty(SettingsTarget target, bool floating,
                                                         Property property, std::optional<double> value)
{
    if (updatingSettings || timer->isActive()) return;
    auto effect = effectForPropertyEdit(target);
    if (!effect) return;
    const auto at = timeline->position;
    const auto local = at - effect->start;
    const auto group = property == Property::Y ? Property::X : property;
    const auto properties = propertyGroup(group);
    const bool animated = std::any_of(properties.begin(), properties.end(), [&](Property p) {
        return p != Property::Count && !effect->channels[int(p)].isEmpty();
    });
    if ((local < 0 || local >= effect->length) && (!floating || animated || !value)) return;
    if (value) {
        setPropertyAt(*effect, property, at, *value / propertyUi(effect->kind, property).units);
    } else {
        const bool remove = std::any_of(properties.begin(), properties.end(), [&](Property p) {
            return p != Property::Count && keyAt(effect->channels[int(p)], local);
        });
        for (const auto p : properties) {
            if (p != Property::Count) {
                if (remove) removePropertyKey(*effect, p, local);
                else editor::setValue(effect->channels[int(p)], local, propertyAt(*effect, p, at));
            }
        }
    }
    const bool usePopup = floating || (settingsWindow && settingsWindow->isVisible() && popupSettings
                                        && popupSettings->target == target);
    putAnimatedProperty(std::move(*effect), group, usePopup);
}

void HydrocapEditorWindow::Workspace::updateKeyframeLanes()
{
    if (!keyframeLane || !timeline->scroll) {
        return;
    }
    const auto index = timeline->selectedEffect;
    const bool hasEffect = index >= 0 && index < project.effects.size();
    const bool shown = hasEffect && keyframeLaneToggle->isChecked();
    keyframeLaneToggle->setEnabled(hasEffect || keyframeLaneToggle->isChecked());
    const auto gutter = Timeline::gutter + timeline->scroll->viewport()->geometry().left();
    const auto offset = timeline->scroll->horizontalScrollBar()->value();
    const auto at = timeline->position;
    QVector<editor::KeyframeLane::Row> rows;
    laneGroups.clear();
    qint64 start = 0;
    qint64 end = 0;
    const int displayed = shown ? index : -1;
    if (displayed != laneEffect) {
        laneEffect = displayed;
        keyframeLane->setData({}, 0, 0, at, timeline->pixelsPerSecond, offset, gutter);
    }
    if (shown) {
        const auto& effect = project.effects.at(index);
        start = effect.start;
        end = start + effect.length;
        for (const auto group : inspectorGroups) {
            if (!hasPropertyGroup(effect.kind, group)) {
                continue;
            }
            QVector<qint64> markers;
            for (const auto property : propertyGroup(group)) {
                if (property == Property::Count) {
                    continue;
                }
                for (const auto& key : effect.channels[int(property)]) {
                    if (key.time >= 0 && key.time < effect.length) {
                        markers.append(start + key.time);
                    }
                }
            }
            std::sort(markers.begin(), markers.end());
            markers.erase(std::unique(markers.begin(), markers.end()), markers.end());
            laneGroups.append(group);
            rows.append(editor::KeyframeLane::Row{propertyGroupName(effect.kind, group), std::move(markers)});
        }
    }
    keyframeLane->setData(std::move(rows), start, end, at, timeline->pixelsPerSecond, offset, gutter);
    keyframeLane->setVisible(shown);
    const int height = shown ? keyframeLane->height() : 0;
    if (timeline->keyframeLaneHeight != height) {
        timeline->keyframeLaneHeight = height;
        timeline->updateGeometryForDuration();
    }
}

bool HydrocapEditorWindow::Workspace::moveLaneKey(int row, qint64 from, qint64 to)
{
    if (laneEffect < 0 || laneEffect != timeline->selectedEffect || laneEffect >= project.effects.size()
        || row < 0 || row >= laneGroups.size() || settingsPreview) {
        return false;
    }
    auto effect = project.effects.at(laneEffect);
    const auto old = from - effect.start;
    const auto target = to - effect.start;
    if (old == target || target < 0 || target >= effect.length) {
        return false;
    }
    const auto properties = propertyGroup(laneGroups.at(row));
    for (const auto property : properties) {
        if (property != Property::Count && keyAt(effect.channels[int(property)], target)) {
            status->setText(tr("该位置已有同属性的关键帧"));
            return false;
        }
    }
    bool moved = false;
    for (const auto property : properties) {
        if (property == Property::Count) {
            continue;
        }
        auto& keys = effect.channels[int(property)];
        const auto found = editor::findKey(keys, old);
        if (found != keys.cend() && found->time == old) {
            auto key = *found;
            keys.removeAt(found - keys.cbegin());
            key.time = target;
            editor::putKey(keys, key);
            moved = true;
        }
    }
    if (moved) {
        project.effects[laneEffect] = std::move(effect);
        status->clear();
        update();
    }
    return moved;
}

void HydrocapEditorWindow::Workspace::removeLaneKey(int row, qint64 at)
{
    if (laneEffect < 0 || laneEffect != timeline->selectedEffect || laneEffect >= project.effects.size()
        || row < 0 || row >= laneGroups.size() || settingsPreview) {
        return;
    }
    auto& effect = project.effects[laneEffect];
    for (const auto property : propertyGroup(laneGroups.at(row))) {
        if (property != Property::Count) {
            removePropertyKey(effect, property, at - effect.start);
        }
    }
    update();
}

void HydrocapEditorWindow::Workspace::updateAnimationPanel()
{
    const int index = timeline->selectedEffect;
    const Effect* effect = index >= 0 && index < project.effects.size() ? &project.effects.at(index) : nullptr;
    updateEffectInspector(effect);
    updateSettingsSidebar();
    if (sidebarSettings) refreshPropertyRows(*sidebarSettings, false);
    if (popupSettings) refreshPropertyRows(*popupSettings, true);
    updateKeyframeLanes();
    const bool shown = animationToggle->isChecked();
    animationToggle->setEnabled(effect || shown);
    if (!shown) {
        return;
    }
    if (!effect) {
        animationTitle->setText(tr("请选中一个效果块"));
        animationPanel->setEnabled(false);
        curveView->setData({}, 0, -1, 0, propertyUi(EffectKind::Zoom, Property::X));
        return;
    }
    animationPanel->setEnabled(true);
    const auto local = timeline->position - effect->start;
    const bool inside = local >= 0 && local < effect->length;
    animationTitle->setText(inside ? effectName(effect->kind) : tr("将播放头移入效果块"));
    if (animationKind != int(effect->kind)) {
        const QSignalBlocker block(animationProperty);
        const auto last = animationProperty->currentData();
        animationProperty->clear();
        const auto add = [&](Property p) {
            animationProperty->addItem(propertyUi(effect->kind, p).name, int(p));
        };
        if (isCameraEffect(effect->kind) || effect->kind == EffectKind::Label) {
            add(Property::Scale);
        }
        add(Property::X);
        add(Property::Y);
        if (hasRadius(effect->kind)) {
            add(Property::Radius);
        }
        if (!isCameraEffect(effect->kind) && effect->kind != EffectKind::Mosaic) {
            add(Property::Opacity);
        }
        const auto choice = last.isValid() ? animationProperty->findData(last) : -1;
        animationProperty->setCurrentIndex(std::max(0, choice));
        animationKind = int(effect->kind);
    }
    const auto property = static_cast<Property>(animationProperty->currentData().toInt());
    const auto ui = propertyUi(effect->kind, property);
    const auto& keys = effect->channels[int(property)];
    const auto key = editor::findKey(keys, local);
    const bool exact = inside && key != keys.cend() && key->time == local;
    const bool editable = inside && !timer->isActive();
    const bool outgoing = exact && key + 1 != keys.cend() && (key + 1)->time < effect->length;
    {
        const QSignalBlocker block(animationValue);
        animationValue->setRange(ui.min * ui.units, ui.max * ui.units);
        animationValue->setSuffix(ui.suffix);
        animationValue->setSingleStep(ui.units == 1 ? 0.1 : 1);
        animationValue->setValue(propertyAt(*effect, property, timeline->position) * ui.units);
        animationValue->setEnabled(editable);
    }
    animationCurve->setEnabled(editable && outgoing);
    animationCurve->setCurrentIndex(outgoing ? int(key->curve) : -1);
    addKey->setText(exact ? tr("◆ 删关键帧") : tr("◇ 设关键帧"));
    addKey->setEnabled(editable);
    const auto before = editor::findKey(keys, std::min(effect->length, local));
    previousKey->setEnabled(before != keys.cbegin() && (before - 1)->time >= 0);
    const auto after = editor::findKey(keys, std::max<qint64>(0, local + 1));
    nextKey->setEnabled(after != keys.cend() && after->time >= 0 && after->time < effect->length);
    curveView->setData(keys, effect->length, local, baseProperty(*effect, property), ui);
}

void HydrocapEditorWindow::Workspace::jumpAnimationKey(bool next)
{
    const int index = timeline->selectedEffect;
    if (index < 0 || index >= project.effects.size() || animationProperty->currentIndex() < 0) {
        return;
    }
    const auto& effect = project.effects.at(index);
    const auto& keys = effect.channels[animationProperty->currentData().toInt()];
    const auto local = timeline->position - effect.start;
    auto key = editor::findKey(keys, next ? std::max<qint64>(0, local + 1)
                                         : std::min(effect.length, local));
    if (!next) {
        if (key == keys.cbegin()) {
            return;
        }
        --key;
    }
    if (key != keys.cend() && key->time >= 0 && key->time < effect.length) {
        stop();
        seek(effect.start + key->time);
    }
}

void HydrocapEditorWindow::Workspace::toggleAnimationKey()
{
    const int index = activeSelectedEffect();
    if (index < 0 || animationProperty->currentIndex() < 0 || timer->isActive()) {
        return;
    }
    auto& effect = project.effects[index];
    const auto p = static_cast<Property>(animationProperty->currentData().toInt());
    auto& keys = effect.channels[int(p)];
    const auto local = timeline->position - effect.start;
    const auto key = editor::findKey(keys, local);
    if (key != keys.cend() && key->time == local) {
        const auto slot = key - keys.cbegin();
        const auto value = key->value;
        keys.removeAt(slot);
        if (keys.isEmpty()) {
            setBaseProperty(effect, p, value);
        }
    } else {
        editor::setValue(keys, local, propertyAt(effect, p, timeline->position));
    }
    update();
}

void HydrocapEditorWindow::Workspace::consumePreviewFrame()
{
    if ((!window.isVisible() && !settingsPreview) || !proxySource.isEmpty()) {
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

    const auto& rendering = previewProject();
    const auto position = previewPosition();
    const bool effectTimeChanged = !rendering.effects.isEmpty() && renderedPosition != position;
    const bool blankWithEffects = lastFrame.isNull() && current.slice.length <= 0
        && effectActiveAt(rendering, position);
    const bool gapTimeChanged = lastFrame.isNull() && current.slice.length <= 0
        && renderedPosition != position;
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
    const auto& rendering = previewProject();
    const auto position = previewPosition();
    const auto showFrame = [&](const QImage& frame, const QSize& size) {
        const auto pixmap = QPixmap::fromImage(renderFrame(frame, rendering, position, size));
        preview->setPixmap(pixmap);
        renderedPosition = position;
        updatePreviewHandles();
    };
    if (lastFrame.isNull()) {
        preview->setHandles({});
        const qint64 probe = std::min(position, rendering.duration() - 1);
        if (rendering.clips.isEmpty()) {
            preview->setText(tr("将素材拖到轨道开始剪辑"));
        } else if (probe < 0 || previewHit(rendering, position).slice.length == 0) {
            if (!effectActiveAt(rendering, position)) {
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
            showFrame(black, size);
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
        showFrame(lastFrame, size);
    }
}

int HydrocapEditorWindow::Workspace::activeSelectedEffect() const
{
    const int index = timeline->selectedEffect;
    if (index < 0 || index >= project.effects.size()) {
        return -1;
    }
    const auto& effect = project.effects.at(index);
    if (timeline->position < effect.start || timeline->position >= effect.start + effect.length) {
        return -1;
    }
    return index;
}

QRectF HydrocapEditorWindow::Workspace::previewSourceRect() const
{
    const auto size = preview->pixmap().size();
    if (lastFrame.isNull() || size.isEmpty()) {
        return QRectF(0, 0, 1, 1);
    }
    const auto fitted = lastFrame.size().scaled(size, Qt::KeepAspectRatio);
    const double width = fitted.width() / double(size.width());
    const double height = fitted.height() / double(size.height());
    return QRectF((1 - width) / 2, (1 - height) / 2, width, height);
}

void HydrocapEditorWindow::Workspace::updatePreviewHandles()
{
    QVector<PreviewHandle> handles;
    QRectF frameGuide;
    QRectF trackingGuide;
    const int index = activeSelectedEffect();
    const auto target = settingsTarget(false, index);
    const auto* owner = settingsOwner ? (*settingsOwner ? &popupSettings : &sidebarSettings) : nullptr;
    const bool blocked = (owner && *owner && (*owner)->target != target) || previewPosition() != timeline->position;
    const auto candidate = !blocked && target.id ? effectForPropertyEdit(target) : std::nullopt;
    if (candidate && timeline->position >= candidate->start && timeline->position < candidate->start + candidate->length
        && !preview->pixmap().isNull()) {
        const auto& effect = *candidate;
        const auto rect = previewSourceRect();
        const auto& rendering = previewProject();
        const auto view = cameraView(rendering, timeline->position);
        const bool camera = isCameraEffect(effect.kind);
        const auto pose = camera ? EffectPose{} : effectPose(rendering, effect, timeline->position);
        const auto point = camera ? QPointF(0.5, 0.5) : view.map(pose.center);
        const QPointF center(rect.left() + point.x() * rect.width(), rect.top() + point.y() * rect.height());
        handles.append({center, 0});
        if (camera && effect.cameraGuides) {
            frameGuide = rect;
            if (trackingEnabled(effect)) {
                const auto framing = effect.camera.framing;
                const auto radius = effect.camera.sensitivity;
                trackingGuide = QRectF(rect.left() + (framing.x() - radius) * rect.width(),
                                       rect.top() + (framing.y() - radius) * rect.height(),
                                       2 * radius * rect.width(), 2 * radius * rect.height()).intersected(rect);
            }
        }
        if (hasRadius(effect.kind)) {
            const QSize canvas = preview->pixmap().size();
            const double aspect = canvas.height() > 0 ? double(canvas.width()) / canvas.height()
                                                        : 16.0 / 9.0;
            const double radius = std::max(8.0 / std::max(1, canvas.height()), pose.radius);
            const double side = center.x() + radius / aspect <= 1.0 ? 1.0 : -1.0;
            handles.append({center + QPointF(side * radius / aspect, 0), 1});
        }
    }
    preview->setHandles(handles);
    preview->setCameraGuides(frameGuide, trackingGuide);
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
    const auto target = settingsTarget(false, index);
    const auto candidate = effectForPropertyEdit(target);
    if (!candidate || previewPosition() != timeline->position) return;
    const auto& effect = *candidate;
    previewDragEffect = index;
    previewDragKind = kind;
    const auto at = timeline->position;
    const bool camera = isCameraEffect(effect.kind);
    const auto& rendering = previewProject();
    const auto pose = camera ? EffectPose{} : effectPose(rendering, effect, at);
    const auto rect = previewSourceRect();
    const QPointF normalized((point.x() - rect.left()) / std::max(0.001, rect.width()),
                             (point.y() - rect.top()) / std::max(0.001, rect.height()));
    const auto view = cameraView(rendering, at);
    previewPressPoint = camera ? normalized : view.unmap(normalized);
    previewDragScale = view.zoom;
    previewDragOffset = {propertyAt(effect, Property::X, at), propertyAt(effect, Property::Y, at)};
    previewDragRadius = propertyAt(effect, Property::Radius, at);
    previewDragWeight = camera ? 1 : std::max(0.05, pose.inputWeight);
    if (kind == 1) {
        const auto center = view.map(pose.center);
        const auto size = preview->pixmap().size();
        previewDragDistance = std::hypot((normalized.x() - center.x()) * rect.width()
                                           * size.width() / std::max(1, size.height()),
                                         (normalized.y() - center.y()) * rect.height());
    }
    status->setText(camera ? tr("拖动画面调整摄像机取景")
                           : kind == 1 ? tr("拖动调整作用范围") : tr("在预览上拖动调整效果位置"));
}

void HydrocapEditorWindow::Workspace::movePreviewEdit(const QPointF& point)
{
    if (previewDragEffect < 0 || previewDragEffect >= project.effects.size()) {
        return;
    }
    const auto target = settingsTarget(false, previewDragEffect);
    auto candidate = effectForPropertyEdit(target);
    if (!candidate) return;
    auto& effect = *candidate;
    const auto at = timeline->position;
    const auto rect = previewSourceRect();
    const QPointF normalized((point.x() - rect.left()) / std::max(0.001, rect.width()),
                             (point.y() - rect.top()) / std::max(0.001, rect.height()));
    const bool camera = isCameraEffect(effect.kind);
    const auto& rendering = previewProject();
    const auto view = cameraView(rendering, at);
    if (previewDragKind == 1 && hasRadius(effect.kind)) {
        const auto center = view.map(effectPose(rendering, effect, at).center);
        const auto size = preview->pixmap().size();
        const double distance = std::hypot((normalized.x() - center.x()) * rect.width()
                                              * size.width() / std::max(1, size.height()),
                                            (normalized.y() - center.y()) * rect.height());
        setPropertyAt(effect, Property::Radius, at,
                      previewDragRadius + (distance - previewDragDistance) / previewDragWeight);
    } else {
        const QPointF delta = camera ? (previewPressPoint - normalized) / std::max(.01, previewDragScale)
            : (view.unmap(normalized) - previewPressPoint) / previewDragWeight;
        setPositionAt(effect, at, previewDragOffset + delta);
    }
    const bool floating = settingsWindow && settingsWindow->isVisible() && popupSettings
        && popupSettings->target == target;
    putAnimatedProperty(std::move(effect), previewDragKind == 1 ? Property::Radius : Property::X, floating);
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
    if (timer->isActive()) {
        stop();
    }
    const auto target = settingsTarget(false, index);
    auto candidate = effectForPropertyEdit(target);
    if (!candidate || previewPosition() != timeline->position) return;
    auto& effect = *candidate;
    Property changed = Property::Count;
    const auto at = timeline->position;
    if (isCameraEffect(effect.kind) || effect.kind == EffectKind::Label) {
        setPropertyAt(effect, Property::Scale, at, propertyAt(effect, Property::Scale, at) + steps * 0.1);
        changed = Property::Scale;
    } else if (hasRadius(effect.kind)) {
        setPropertyAt(effect, Property::Radius, at, propertyAt(effect, Property::Radius, at) + steps * 0.01);
        changed = Property::Radius;
    }
    if (changed != Property::Count) {
        const bool floating = settingsWindow && settingsWindow->isVisible() && popupSettings
            && popupSettings->target == target;
        putAnimatedProperty(std::move(effect), changed, floating);
    }
}

bool HydrocapEditorWindow::Workspace::insertEffect(EffectKind kind, qint64 position, int track)
{
    if (project.duration() < 100) {
        showErrorNotice(&window, tr("剪辑提示"), tr("请先添加视频素材。"));
        return false;
    }
    qint64 start = std::clamp(position, qint64(0), project.duration() - 100);
    if (kind != EffectKind::Key && kind != EffectKind::Camera) {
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
    effect.settingsId = newSettingsId();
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
        if (!validEffectKind(int(effect.kind))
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
    const auto autoRun = project.nextAutoRun++;
    for (auto& effect : accepted) {
        if (effect.autoTarget) {
            effect.autoRun = autoRun;
        }
        effect.settingsId = newSettingsId();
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

void HydrocapEditorWindow::Workspace::configureDroppedItem(const Timeline::DropRequest& request)
{
    const QString dialogName = QStringLiteral("editorConfigureDrop");
    if (window.findChild<QDialog*>(dialogName) || !timeline->planDrop(request, {}).visible) {
        return;
    }
    if (!closeSettings() || !timeline->planDrop(request, {}).visible) return;
    stop();
    const bool media = request.kind < 0;
    const auto kind = static_cast<EffectKind>(request.kind);
    const bool autoAvailable = request.clipIndex >= 0
        && (kind == EffectKind::Zoom || kind == EffectKind::Circle || kind == EffectKind::Mosaic
            || kind == EffectKind::Flash || kind == EffectKind::Key);
    QDialog dialog(&window);
    dialog.setObjectName(dialogName);
    dialog.setWindowTitle(media ? tr("放置素材") : tr("放置效果"));
    auto* form = new QFormLayout(&dialog);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    auto* title = new QLabel(media ? QFileInfo(request.path).fileName() : effectName(kind), &dialog);
    title->setTextFormat(Qt::PlainText);
    title->setWordWrap(true);
    form->addRow(title);
    auto* track = new QComboBox(&dialog);
    track->setObjectName(QStringLiteral("editorDropTrack"));
    const auto& tracks = media ? project.videoTracks : project.tracks;
    for (int i = 0; i < tracks.size(); ++i) {
        track->addItem(tracks.at(i), i);
    }
    track->setCurrentIndex(std::clamp(request.preferredTrack, 0, int(tracks.size()) - 1));
    form->addRow(media ? tr("视频轨道") : tr("首选效果轨道"), track);

    QList<QDoubleSpinBox*> numbers;
    QList<QSpinBox*> integers;
    const auto number = [&](const char* name, const QString& label, double lower, double upper,
                            double value, const QString& suffix, int decimals = 3) {
        auto* field = new QDoubleSpinBox(&dialog);
        field->setObjectName(QString::fromLatin1(name));
        field->setDecimals(decimals);
        field->setRange(lower, upper);
        field->setValue(value);
        field->setSuffix(suffix);
        field->setSingleStep(.1);
        form->addRow(label, field);
        numbers.append(field);
        return field;
    };
    const auto milliseconds = [&](const char* name, const QString& label, int value, int maximum) {
        auto* field = new QSpinBox(&dialog);
        field->setObjectName(QString::fromLatin1(name));
        field->setRange(0, maximum);
        field->setSuffix(tr(" 毫秒"));
        field->setValue(value);
        form->addRow(label, field);
        integers.append(field);
        return field;
    };
    QDoubleSpinBox* sourceStart = nullptr;
    QDoubleSpinBox* sourceEnd = nullptr;
    QDoubleSpinBox* length = nullptr;
    QComboBox* generation = nullptr;
    QDoubleSpinBox* scale = nullptr;
    QSpinBox* lead = nullptr;
    QSpinBox* hold = nullptr;
    QSpinBox* release = nullptr;
    QSpinBox* gap = nullptr;
    QDoubleSpinBox* radius = nullptr;
    QCheckBox* connect = nullptr;
    if (media) {
        const double duration = request.mediaLength / 1000.0;
        sourceStart = number("editorDropSourceStart", tr("保留素材起点"), 0, duration, 0, tr(" 秒"));
        sourceEnd = number("editorDropSourceEnd", tr("保留素材终点"), 0, duration, duration, tr(" 秒"));
    } else {
        if (autoAvailable) {
            generation = new QComboBox(&dialog);
            generation->setObjectName(QStringLiteral("editorDropGeneration"));
            generation->addItem(tr("按录制事件自动生成"));
            generation->addItem(tr("在放置位置生成单个效果"));
            form->addRow(tr("生成方式"), generation);
        }
        const double maxDuration = project.duration() / 1000.0;
        length = number("editorDropEffectDuration", tr("单个效果时长"), .1, maxDuration,
                        std::min(1.0, maxDuration), tr(" 秒"));
        if (kind == EffectKind::Zoom) {
            const auto& defaults = project.autoZoom;
            scale = number("editorDropZoomScale", tr("放大倍率"), 1, 10, defaults.zoom,
                           QStringLiteral(" ×"), 2);
            lead = milliseconds("editorDropZoomLead", tr("推近用时"), defaults.leadMs, 1800);
            release = milliseconds("editorDropZoomReturn", tr("退回全景用时"), defaults.returnMs, 1800);
            if (autoAvailable) {
                hold = milliseconds("editorDropZoomHold", tr("点击后保留取景"), defaults.holdMs, 4000);
                gap = milliseconds("editorDropZoomMergeInterval", tr("同一区域合并间隔"), defaults.mergeMs, 1800);
                radius = number("editorDropZoomMergeDistance", tr("同一区域合并距离"), 0, 40,
                                defaults.mergeRadius * 100, QStringLiteral(" %"), 1);
                connect = new QCheckBox(tr("相邻放大保持同一条运镜轨迹"), &dialog);
                connect->setObjectName(QStringLiteral("editorDropZoomConnect"));
                connect->setChecked(defaults.connect);
                form->addRow(tr("镜头衔接"), connect);
            }
        }
    }
    auto* summary = new QLabel(&dialog);
    summary->setObjectName(QStringLiteral("editorDropPreview"));
    summary->setTextFormat(Qt::PlainText);
    summary->setWordWrap(true);
    form->addRow(tr("放置预览"), summary);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    form->addRow(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    const auto retained = [&] {
        return std::pair{qRound64(sourceStart->value() * 1000), qRound64(sourceEnd->value() * 1000)};
    };
    const auto plan = [&] {
        Timeline::DropOptions options;
        options.track = track->currentData().toInt();
        if (media) {
            const auto [in, out] = retained();
            if (out <= in) {
                return Timeline::DropPreview{};
            }
            options.mediaLength = out - in;
        } else {
            options.automatic = generation && generation->currentIndex() == 0;
            if (!options.automatic) {
                options.effectLength = qRound64(length->value() * 1000);
            }
            if (scale) {
                auto settings = project.autoZoom;
                settings.zoom = scale->value();
                settings.leadMs = lead->value();
                settings.returnMs = release->value();
                if (hold) {
                    settings.holdMs = hold->value();
                    settings.mergeMs = gap->value();
                    settings.mergeRadius = radius->value() / 100;
                    settings.connect = connect->isChecked();
                }
                options.zoom = settings;
            }
        }
        return timeline->planDrop(request, options);
    };
    const auto refresh = [&] {
        const bool automatic = generation && generation->currentIndex() == 0;
        if (length) {
            length->setEnabled(!automatic);
        }
        if (hold) {
            hold->setEnabled(automatic);
            gap->setEnabled(automatic);
            radius->setEnabled(automatic);
            connect->setEnabled(automatic);
        }
        auto planned = plan();
        buttons->button(QDialogButtonBox::Ok)->setEnabled(planned.visible);
        if (planned.visible) {
            qint64 end = planned.start + planned.length;
            for (const auto& effect : planned.effects) {
                end = std::max(end, effect.start + effect.length);
            }
            const QString trackName = planned.track < tracks.size()
                ? tracks.at(planned.track) : tr("新建效果轨道");
            summary->setText(tr("%1 个片段 · %2 · %3–%4 秒")
                .arg(media ? 1 : planned.effects.size()).arg(trackName)
                .arg(seconds(planned.start)).arg(seconds(end)));
        } else {
            summary->setText(media && retained().second <= retained().first
                ? tr("保留终点必须晚于起点。") : tr("此位置无法放置，请调整参数或轨道。"));
        }
        timeline->showConfigureDropPreview(std::move(planned));
    };
    QObject::connect(track, &QComboBox::currentIndexChanged, &dialog, refresh);
    if (generation) QObject::connect(generation, &QComboBox::currentIndexChanged, &dialog, refresh);
    if (connect) QObject::connect(connect, &QCheckBox::toggled, &dialog, refresh);
    for (auto* field : numbers) QObject::connect(field, &QDoubleSpinBox::valueChanged, &dialog, refresh);
    for (auto* field : integers) QObject::connect(field, &QSpinBox::valueChanged, &dialog, refresh);
    refresh();
    const bool accepted = dialog.exec() == QDialog::Accepted;
    timeline->showConfigureDropPreview({});
    if (!accepted) {
        return;
    }
    const auto planned = plan();
    if (!planned.visible) {
        return;
    }
    if (media) {
        appendAsset(request.path, planned.start, planned.track, retained());
    } else {
        insertDroppedEffects(planned.effects);
    }
}

void HydrocapEditorWindow::Workspace::editAutoZoomDefaults()
{
    stop();
    QDialog dialog(&window);
    dialog.setWindowTitle(tr("自动放大生成设置"));
    auto* form = new QFormLayout(&dialog);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    auto* note = new QLabel(tr("仅影响本草稿中接下来拖到视频上的放大，不会改动已生成的效果块。"), &dialog);
    note->setWordWrap(true);
    form->addRow(note);
    const auto& currentOptions = project.autoZoom;
    const auto ms = [&](const QString& name, int value, int maximum) {
        auto* field = new QSpinBox(&dialog);
        field->setRange(0, maximum);
        field->setSuffix(tr(" 毫秒"));
        field->setValue(value);
        form->addRow(name, field);
        return field;
    };
    auto* scale = new QDoubleSpinBox(&dialog);
    scale->setRange(1, 10);
    scale->setDecimals(2);
    scale->setSingleStep(.1);
    scale->setSuffix(QStringLiteral(" ×"));
    scale->setValue(currentOptions.zoom);
    form->addRow(tr("默认倍率"), scale);
    auto* lead = ms(tr("点击前提前推近"), currentOptions.leadMs, 1800);
    auto* hold = ms(tr("点击后保留取景"), currentOptions.holdMs, 4000);
    auto* release = ms(tr("退回全景用时"), currentOptions.returnMs, 1800);
    auto* gap = ms(tr("同一区域合并间隔"), currentOptions.mergeMs, 1800);
    auto* radius = new QDoubleSpinBox(&dialog);
    radius->setRange(0, 40);
    radius->setDecimals(1);
    radius->setSuffix(QStringLiteral(" %"));
    radius->setValue(currentOptions.mergeRadius * 100);
    radius->setToolTip(tr("按原素材的宽高比例衡量两个点击点的距离。设为 0 时不按距离合并不同位置。"));
    form->addRow(tr("同一区域合并距离"), radius);
    auto* connect = new QCheckBox(tr("相邻放大保持同一条运镜轨迹"), &dialog);
    connect->setChecked(currentOptions.connect);
    form->addRow(tr("镜头衔接"), connect);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    form->addRow(buttons);
    if (dialog.exec() == QDialog::Accepted) {
        project.autoZoom = {scale->value(), lead->value(), hold->value(), release->value(),
                           gap->value(), radius->value() / 100, connect->isChecked()};
    }
}

SettingsPane HydrocapEditorWindow::Workspace::makeEffectSettings(int index, QWidget* parent)
{
    const auto& effect = project.effects.at(index);
    SettingsPane pane;
    auto* root = pane.widget = new QWidget(parent);
    auto* layout = new QVBoxLayout(root);
    auto* scroll = new QScrollArea(root);
    scroll->setObjectName(QStringLiteral("editorEffectSettingsScroll"));
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* body = new QWidget(scroll);
    auto* main = new QFormLayout(body);
    main->setRowWrapPolicy(QFormLayout::WrapLongRows);
    main->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    scroll->setWidget(body);
    layout->addWidget(scroll, 1);
    auto* form = main;
    const auto number = [root, &form, &pane](const QString& title, double min, double max, double value,
                                             const QString& suffix = QString()) {
        auto* field = new QDoubleSpinBox(root);
        field->setDecimals(3);
        field->setRange(min, max);
        field->setValue(value);
        field->setSuffix(suffix);
        form->addRow(title, field);
        pane.controls.append(field);
        return field;
    };
    const auto animatedRow = [&, root](Property group) {
        const std::array<const char*, int(Property::Count)> names{
            "editorEffectPositionX", "editorEffectPositionY", "editorEffectScale",
            "editorEffectRadius", "editorEffectOpacity"};
        const std::array<const char*, int(Property::Count)> keys{
            "editorEffectPositionKey", "", "editorEffectScaleKey", "editorEffectRadiusKey", "editorEffectOpacityKey"};
        auto* row = new QWidget(root);
        auto* fields = new QHBoxLayout(row);
        fields->setContentsMargins(0, 0, 0, 0);
        fields->setSpacing(4);
        for (const auto property : propertyGroup(group)) {
            if (property == Property::Count) continue;
            const auto ui = propertyUi(effect.kind, property);
            auto* field = new QDoubleSpinBox(row);
            field->setObjectName(group == Property::Scale && isCameraEffect(effect.kind)
                ? QStringLiteral("editorCameraZoom") : QString::fromLatin1(names[int(property)]));
            field->setAccessibleName(ui.name);
            field->setDecimals(2);
            field->setRange(ui.min * ui.units, ui.max * ui.units);
            field->setSingleStep(ui.units == 1 ? .1 : 1);
            field->setPrefix(property == Property::X ? QStringLiteral("X ")
                             : property == Property::Y ? QStringLiteral("Y ") : QString());
            field->setSuffix(ui.suffix);
            field->setValue(propertyAt(effect, property, timeline->position) * ui.units);
            field->setKeyboardTracking(false);
            field->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
            pane.animatedFields[int(property)] = field;
            fields->addWidget(field, 1);
        }
        auto* key = new QToolButton(row);
        key->setObjectName(QString::fromLatin1(keys[int(group)]));
        key->setText(QStringLiteral("◇"));
        key->setCheckable(true);
        key->setFixedWidth(27);
        pane.keyButtons[int(group)] = key;
        fields->addWidget(key);
        form->addRow(propertyGroupName(effect.kind, group), row);
    };
    auto* begin = number(tr("开始位置"), 0, std::max(0.0, (project.duration()-100)/1000.0),
                         effect.start / 1000.0, tr(" 秒"));
    auto* length = number(tr("时长"), .1, project.duration() / 1000.0,
                          effect.length / 1000.0, tr(" 秒"));
    auto* track = new HydrocapComboBox(root);
    track->addItems(project.tracks);
    track->setCurrentIndex(effect.track);
    form->addRow(tr("轨道"), track);
    pane.controls.append(track);
    QDoubleSpinBox* block = nullptr;
    QDoubleSpinBox* animation = nullptr;
    QComboBox* curve = nullptr;
    QLineEdit* label = nullptr;
    QCheckBox* follow = nullptr;
    QCheckBox* enterAnimation = nullptr;
    QCheckBox* exitAnimation = nullptr;
    QCheckBox* connectAuto = nullptr;
    QCheckBox* constrain = nullptr;
    QCheckBox* guides = nullptr;
    QDoubleSpinBox* panDuration = nullptr;
    QDoubleSpinBox* sensitivity = nullptr;
    QDoubleSpinBox* edge = nullptr;
    QDoubleSpinBox* edgeResponse = nullptr;
    QDoubleSpinBox* confirm = nullptr;
    QDoubleSpinBox* framingX = nullptr;
    QDoubleSpinBox* framingY = nullptr;
    QDoubleSpinBox* exitDuration = nullptr;
    QComboBox* motionCurve = nullptr;
    const bool camera = isCameraEffect(effect.kind);
    const auto fold = [root](QFormLayout* outer, const QString& title, const QString& name) {
        auto* toggle = new QToolButton(root);
        toggle->setObjectName(name);
        toggle->setText(title);
        toggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        toggle->setArrowType(Qt::RightArrow);
        toggle->setCheckable(true);
        auto* contents = new QWidget(root);
        auto* nested = new QFormLayout(contents);
        nested->setContentsMargins(12, 0, 0, 0);
        nested->setRowWrapPolicy(QFormLayout::WrapLongRows);
        nested->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        outer->addRow(toggle);
        outer->addRow(contents);
        contents->hide();
        QObject::connect(toggle, &QToolButton::toggled, contents, [toggle, contents](bool expanded) {
            toggle->setArrowType(expanded ? Qt::DownArrow : Qt::RightArrow);
            contents->setVisible(expanded);
        });
        return nested;
    };
    if (camera) {
        animatedRow(Property::Scale);
    }
    if (effect.kind == EffectKind::Zoom) {
        form = fold(main, tr("继承选项 · 摄像机"), QStringLiteral("editorCameraInheritance"));
    }
    if (followsMouse(effect.kind)) {
        follow = new QCheckBox(tr("跟随鼠标"), root);
        follow->setObjectName(QStringLiteral("editorEffectFollow"));
        follow->setChecked(trackingEnabled(effect));
        if (camera) {
            follow->setToolTip(tr("关闭后可用取景偏移和关键帧手动构图。"));
        }
        form->addRow(tr("位置跟踪"), follow);
        pane.controls.append(follow);
    }
    if (effect.autoRun != 0) {
        connectAuto = new QCheckBox(tr("平滑衔接相邻的自动效果"), root);
        connectAuto->setObjectName(QStringLiteral("editorEffectConnectAuto"));
        connectAuto->setChecked(effect.connectAuto);
        connectAuto->setToolTip(tr("相接的自动效果不重复入场和退场；关闭后恢复独立的入退场。"));
        form->addRow(tr("连续动画"), connectAuto);
        pane.controls.append(connectAuto);
    }
    const bool textEffect = effect.kind == EffectKind::Label;
    if (textEffect) {
        label = new QLineEdit(effect.text, root);
        label->setObjectName(QStringLiteral("editorEffectText"));
        label->setMaxLength(120);
        form->addRow(tr("显示文字"), label);
        pane.controls.append(label);
    }
    animatedRow(Property::X);
    if (camera) {
        if (effect.kind == EffectKind::Camera) {
            form = fold(main, tr("高级选项"), QStringLiteral("editorCameraAdvanced"));
        }
        panDuration = number(tr("运镜稳定时间"), 60, 2400, effect.camera.settleMs, tr(" 毫秒"));
        panDuration->setObjectName(QStringLiteral("editorCameraSettleMs"));
        sensitivity = number(effect.camera.holdSafeArea ? tr("跟随安全区半宽") : tr("启动位移阈值"),
            1, 45, effect.camera.sensitivity * 100, QStringLiteral(" %"));
        sensitivity->setObjectName(QStringLiteral("editorCameraThreshold"));
        sensitivity->setToolTip(effect.camera.holdSafeArea
            ? tr("指针在安全区内移动或点击时保持取景。35% 对应画面中央 70% 的区域。")
            : tr("按当前画面尺寸计算净位移。数值越小，镜头越早跟进。"));
        edge = number(tr("边缘缓冲"), 0, 45, effect.camera.edgeMargin * 100, QStringLiteral(" %"));
        edge->setObjectName(QStringLiteral("editorCameraEdgeMargin"));
        edge->setToolTip(effect.camera.holdSafeArea ? tr("越过安全区且接近画面边缘时缩短等待时间。")
            : tr("进入画面边缘缓冲区时，镜头更快响应。设为 0 时关闭边缘加速。"));
        edgeResponse = number(tr("边缘跟进强度"), 0, 100, effect.camera.edgeResponse * 100, QStringLiteral(" %"));
        edgeResponse->setObjectName(QStringLiteral("editorCameraEdgeResponse"));
        edgeResponse->setToolTip(effect.camera.holdSafeArea ? tr("控制边缘缓冲区内缩短等待的幅度。")
            : tr("强度越低，接近画面边缘时越能保持正常的等待时间和运镜速度。"));
        confirm = number(tr("移动确认时间"), 0, 500, effect.camera.confirmMs, tr(" 毫秒"));
        confirm->setObjectName(QStringLiteral("editorCameraConfirmMs"));
        motionCurve = new HydrocapComboBox(root);
        motionCurve->setObjectName(QStringLiteral("editorCameraMotionCurve"));
        motionCurve->addItems({tr("直接跟进"), tr("慢起慢停"), tr("慢起"), tr("慢停")});
        motionCurve->setCurrentIndex(std::clamp(int(effect.camera.motionCurve), 0, 3));
        form->addRow(tr("跟随运镜曲线"), motionCurve);
        pane.controls.append(motionCurve);
        framingX = number(tr("目标在画面中的水平位置"), 10, 90, effect.camera.framing.x() * 100, QStringLiteral(" %"));
        framingY = number(tr("目标在画面中的垂直位置"), 10, 90, effect.camera.framing.y() * 100, QStringLiteral(" %"));
        constrain = new QCheckBox(tr("限制取景不超出素材边缘"), root);
        constrain->setObjectName(QStringLiteral("editorCameraLimit"));
        constrain->setChecked(effect.camera.limitToSource);
        form->addRow(tr("边界"), constrain);
        pane.controls.append(constrain);
        guides = new QCheckBox(tr("在预览中显示取景和跟随辅助线"), root);
        guides->setObjectName(QStringLiteral("editorCameraGuides"));
        guides->setChecked(effect.cameraGuides);
        form->addRow(tr("辅助线"), guides);
        pane.controls.append(guides);
    }
    if (effect.kind == EffectKind::Label) {
        animatedRow(Property::Scale);
    }
    if (hasRadius(effect.kind)) {
        animatedRow(Property::Radius);
    }
    if (effect.kind == EffectKind::Mosaic) {
        block = number(tr("马赛克块大小"), 1, 12, effect.blockSize * 100, QStringLiteral("%"));
    }
    if (hasPropertyGroup(effect.kind, Property::Opacity)) {
        animatedRow(Property::Opacity);
    }
    enterAnimation = new QCheckBox(tr("开始动画"), root);
    enterAnimation->setObjectName(QStringLiteral("editorEffectEnterAnimation"));
    enterAnimation->setChecked(effect.enterAnimation);
    enterAnimation->setToolTip(tr("取消后效果会从片段开始就保持完整，不播放入场动画。"));
    form->addRow(tr("开始动画"), enterAnimation);
    pane.controls.append(enterAnimation);
    exitAnimation = new QCheckBox(tr("退出动画"), root);
    exitAnimation->setObjectName(QStringLiteral("editorEffectExitAnimation"));
    exitAnimation->setChecked(effect.exitAnimation);
    exitAnimation->setToolTip(tr("取消后效果会保持到最后时刻，不播放末尾的淡出动画。"));
    form->addRow(tr("退出动画"), exitAnimation);
    pane.controls.append(exitAnimation);
    animation = number(camera ? tr("入场时长") : tr("动画时长"), 0, 10000, effect.animation, tr(" 毫秒"));
    if (camera) {
        exitDuration = number(tr("退场时长"), 0, 10000, effect.cameraExitMs, tr(" 毫秒"));
    }
    curve = new HydrocapComboBox(root);
    curve->setObjectName(QStringLiteral("editorEffectCurve"));
    curve->addItems({tr("线性"), tr("缓入缓出"), tr("缓出")});
    if (camera) {
        curve->addItem(tr("缓入"));
    }
    curve->setCurrentIndex(effect.curve);
    form->addRow(tr("入退场缓动"), curve);
    pane.controls.append(curve);
    if (effect.kind == EffectKind::Mosaic) {
        for (auto* field : {static_cast<QWidget*>(enterAnimation), static_cast<QWidget*>(exitAnimation),
                            static_cast<QWidget*>(animation), static_cast<QWidget*>(curve)}) {
            field->setEnabled(false);
            field->setToolTip(tr("马赛克遮挡默认全程不透明，避免入场和退场时露出内容。"));
        }
    }
    auto* buttons = pane.buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, root);
    auto* keyframes = pane.curves = buttons->addButton(tr("打开关键帧与曲线"), QDialogButtonBox::ActionRole);
    keyframes->setToolTip(tr("退出试调并打开关键帧面板；未确认的设置不会应用。"));
    auto* validation = pane.validation = new QLabel(root);
    validation->setWordWrap(true);
    validation->hide();
    layout->addWidget(validation);
    layout->addWidget(buttons);
    const auto controlValue = [](QWidget* field) -> QVariant {
        if (const auto* spin = qobject_cast<QDoubleSpinBox*>(field)) return spin->value();
        if (const auto* combo = qobject_cast<QComboBox*>(field)) return combo->currentIndex();
        if (const auto* check = qobject_cast<QCheckBox*>(field)) return check->isChecked();
        return static_cast<QLineEdit*>(field)->text();
    };
    // Compare against the displayed values, not the model values: spin boxes may round
    // or clamp on initialization, and the live target may change after the pane opens.
    QHash<QWidget*, QVariant> displayed;
    for (auto* field : pane.controls) {
        displayed.insert(field, controlValue(field));
    }
    pane.read = [this, displayed = std::move(displayed), controlValue, camera, track, begin, length,
                 label, block, animation, curve, enterAnimation,
                 exitAnimation, connectAuto, follow, exitDuration, panDuration, sensitivity, edge,
                 edgeResponse, confirm, motionCurve, framingX, framingY, constrain, guides]
                (int resolvedIndex) -> std::optional<SettingsValue> {
        if (resolvedIndex < 0 || resolvedIndex >= project.effects.size()) {
            return std::nullopt;
        }
        const auto& live = project.effects.at(resolvedIndex);
        Effect candidate = live;
        const auto changed = [&](QWidget* field) {
            return field && displayed.value(field) != controlValue(field);
        };
        if (changed(track)) candidate.track = track->currentIndex();
        if (changed(begin)) candidate.start = qRound64(begin->value() * 1000);
        if (changed(length)) candidate.length = qRound64(length->value() * 1000);
        if (changed(label)) candidate.text = label->text();
        if (changed(block)) candidate.blockSize = block->value() / 100;
        if (changed(animation)) candidate.animation = qRound(animation->value());
        if (changed(curve)) candidate.curve = curve->currentIndex();
        if (changed(enterAnimation)) candidate.enterAnimation = enterAnimation->isChecked();
        if (changed(exitAnimation)) candidate.exitAnimation = exitAnimation->isChecked();
        if (changed(connectAuto)) candidate.connectAuto = connectAuto->isChecked();
        if (changed(follow)) {
            if (camera && trackingEnabled(live) && !follow->isChecked()) {
                candidate.manualFocus = cameraFocus(project, live,
                    std::clamp(timeline->position, live.start, live.start + live.length - 1));
            }
            setTrackingEnabled(candidate, follow->isChecked());
        }
        if (camera) {
            if (changed(exitDuration)) candidate.cameraExitMs = qRound(exitDuration->value());
            if (changed(panDuration)) candidate.camera.settleMs = qRound(panDuration->value());
            if (changed(sensitivity)) candidate.camera.sensitivity = sensitivity->value() / 100;
            if (changed(edge)) candidate.camera.edgeMargin = edge->value() / 100;
            if (changed(edgeResponse)) candidate.camera.edgeResponse = edgeResponse->value() / 100;
            if (changed(confirm)) candidate.camera.confirmMs = qRound(confirm->value());
            if (changed(motionCurve)) candidate.camera.motionCurve = static_cast<Curve>(motionCurve->currentIndex());
            if (changed(framingX)) candidate.camera.framing.setX(framingX->value() / 100);
            if (changed(framingY)) candidate.camera.framing.setY(framingY->value() / 100);
            if (changed(constrain)) candidate.camera.limitToSource = constrain->isChecked();
            if (changed(guides)) candidate.cameraGuides = guides->isChecked();
        }
        return SettingsValue{std::move(candidate)};
    };
    return pane;
}

SettingsPane HydrocapEditorWindow::Workspace::makeClipSettings(int index, QWidget* parent)
{
    const auto& clip = project.clips.at(index);
    SettingsPane pane;
    auto* root = pane.widget = new QWidget(parent);
    auto* layout = new QVBoxLayout(root);
    auto* form = new QFormLayout;
    layout->addLayout(form);
    auto* start = pane.trimStart = new QDoubleSpinBox(root);
    auto* end = pane.trimEnd = new QDoubleSpinBox(root);
    start->setObjectName(QStringLiteral("editorClipTrimStart"));
    end->setObjectName(QStringLiteral("editorClipTrimEnd"));
    auto* track = new HydrocapComboBox(root);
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
    pane.controls = {track, start, end};
    auto* validation = pane.validation = new QLabel(root);
    validation->setWordWrap(true);
    validation->hide();
    layout->addWidget(validation);
    auto* buttons = pane.buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, root);
    layout->addWidget(buttons);
    pane.read = [this, start, end, track, initialEnd = end->value(), initialTrack = track->currentIndex()]
                (int resolvedIndex) -> std::optional<SettingsValue> {
        if (resolvedIndex < 0 || resolvedIndex >= project.clips.size()) {
            return std::nullopt;
        }
        const auto& live = project.clips.at(resolvedIndex);
        const auto liveLength = live.length();
        const auto begin = qRound64(start->value() * 1000);
        const auto finish = end->value() == initialEnd ? liveLength
            : std::min(qRound64(end->value() * 1000), liveLength);
        if (finish - begin < std::min<qint64>(100, liveLength)) {
            return std::nullopt;
        }
        Clip candidate = live;
        if (begin != 0 || finish != liveLength) {
            candidate.slices = section(live, begin, finish);
            candidate.start += begin;
        }
        if (track->currentIndex() != initialTrack) {
            candidate.track = track->currentIndex();
        }
        return SettingsValue{std::move(candidate)};
    };
    return pane;
}

SettingsTarget HydrocapEditorWindow::Workspace::settingsTarget(bool video, int index) const
{
    return {video, index < 0 ? 0 : video
        ? (index < project.clips.size() ? project.clips.at(index).settingsId : 0)
        : (index < project.effects.size() ? project.effects.at(index).settingsId : 0)};
}

int HydrocapEditorWindow::Workspace::settingsIndex(SettingsTarget target) const
{
    if (!target.id) return -1;
    const auto size = target.video ? project.clips.size() : project.effects.size();
    for (int index = 0; index < size; ++index) {
        if (settingsTarget(target.video, index) == target) return index;
    }
    return -1;
}

void HydrocapEditorWindow::Workspace::editProperties(int index)
{
    openSettings(settingsTarget(false, index));
}

void HydrocapEditorWindow::Workspace::editClip(int index)
{
    openSettings(settingsTarget(true, index));
}

void HydrocapEditorWindow::Workspace::attachSettingsPane(SettingsTarget target, bool floating)
{
    const QScopedValueRollback<bool> guard(updatingSettings, true);
    auto& view = floating ? popupSettings : sidebarSettings;
    auto& other = floating ? sidebarSettings : popupSettings;
    auto* layout = floating ? popupSettingsLayout : sidebarSettingsLayout;
    if (view) {
        auto* old = view->pane.widget;
        view.reset();
        layout->removeWidget(old);
        old->hide();
        old->setParent(nullptr);
        old->deleteLater();
    }
    const auto index = settingsIndex(target);
    if (index < 0) return;
    QWidget* parent = floating ? static_cast<QWidget*>(settingsWindow) : effectInspector;
    auto pane = target.video ? makeClipSettings(index, parent) : makeEffectSettings(index, parent);
    pane.widget->setObjectName(QStringLiteral("editorSettingsPane"));
    const auto baseline = settingsValues(pane);
    view.emplace(SettingsView{target, std::move(pane), baseline});
    if (target.video) {
        const auto& clip = project.clips.at(index);
        view->start = clip.start;
        view->length = clip.length();
        view->track = clip.track;
        view->clipsVersion = project.clips;
    } else {
        const auto& effect = project.effects.at(index);
        view->start = effect.start;
        view->length = effect.length;
        view->track = effect.track;
        view->effectsVersion = project.effects;
    }
    auto* panel = view->pane.widget;
    auto* buttons = view->pane.buttons;
    if (!floating) {
        buttons->button(QDialogButtonBox::Ok)->setText(tr("应用"));
        buttons->button(QDialogButtonBox::Cancel)->setText(tr("还原"));
    }
    for (auto* field : view->pane.controls) {
        const auto edit = [this, floating, panel, field] { settingsFieldChanged(floating, panel, field); };
        if (auto* number = qobject_cast<QDoubleSpinBox*>(field)) {
            QObject::connect(number, &QDoubleSpinBox::valueChanged, panel, edit);
        } else if (auto* choice = qobject_cast<QComboBox*>(field)) {
            QObject::connect(choice, &QComboBox::currentIndexChanged, panel, edit);
        } else if (auto* check = qobject_cast<QCheckBox*>(field)) {
            QObject::connect(check, &QCheckBox::toggled, panel, edit);
        } else if (auto* text = qobject_cast<QLineEdit*>(field)) {
            QObject::connect(text, &QLineEdit::textChanged, panel, edit);
        }
    }
    for (int i = 0; i < int(Property::Count); ++i) {
        const auto property = static_cast<Property>(i);
        if (auto* field = view->pane.animatedFields[i]) {
            QObject::connect(field, &QDoubleSpinBox::valueChanged, panel,
                             [this, target, floating, property](double value) {
                editNativeProperty(target, floating, property, value);
            });
        }
        if (auto* key = view->pane.keyButtons[i]) {
            QObject::connect(key, &QToolButton::clicked, panel, [this, target, floating, property] {
                editNativeProperty(target, floating, property, std::nullopt);
            });
        }
    }
    QObject::connect(buttons, &QDialogButtonBox::accepted, panel, [this, floating] {
        if (saveSettings(floating) && floating) settingsWindow->hide();
    });
    QObject::connect(buttons, &QDialogButtonBox::rejected, panel, [this, floating] {
        if (floating) settingsWindow->hide();
        resetSettings(floating);
    });
    if (view->pane.curves) {
        QObject::connect(view->pane.curves, &QPushButton::clicked, panel, [this, target] {
            if (!confirmUnsavedSettings()) return;
            const int selected = settingsIndex(target);
            if (selected < 0) return;
            timeline->selectedEffect = selected;
            timeline->selectedClips.clear();
            if (settingsWindow) settingsWindow->hide();
            showAnimationPanel();
            update();
        });
    }
    if (settingsOwner && *settingsOwner != floating && other && other->target == target) {
        writeSettingsValues(view->pane, settingsValues(other->pane));
    }
    layout->addWidget(panel);
    panel->show();
    refreshPropertyRows(*view, floating);
}

void HydrocapEditorWindow::Workspace::updateSettingsSidebar()
{
    if (updatingSettings || !sidebarSettingsLayout) return;
    const auto selection = timeline->selectedEffect >= 0 ? settingsTarget(false, timeline->selectedEffect)
        : timeline->selectedClips.size() == 1 ? settingsTarget(true, *timeline->selectedClips.begin())
                                             : SettingsTarget{};
    const bool pinned = settingsOwner && !*settingsOwner && sidebarSettings;
    const auto target = pinned ? sidebarSettings->target : selection;
    const auto* focus = QApplication::focusWidget();
    const bool editingSidebar = sidebarSettings && focus && sidebarSettings->pane.widget->isAncestorOf(focus);
    const bool stale = sidebarSettings && !editingSidebar && !settingsOwner
        && (target.video ? sidebarSettings->clipsVersion.constData() != project.clips.constData()
                         : sidebarSettings->effectsVersion.constData() != project.effects.constData());
    if ((!sidebarSettings && target.id) || (sidebarSettings && (sidebarSettings->target != target || stale))) {
        attachSettingsPane(target, false);
    }
    if (!sidebarSettings) return;
    const bool anotherDraft = settingsOwner && *settingsOwner && popupSettings
        && popupSettings->target != sidebarSettings->target;
    sidebarSettings->pane.widget->setEnabled(!anotherDraft);
    if (pinned && selection != target) {
        inspectorHint->setText(tr("下方仍是未应用的设置；应用或还原后切换。"));
    } else if (anotherDraft) {
        inspectorHint->setText(tr("请先处理独立设置窗口里的未保存修改。"));
    }
    if (target.video && !anotherDraft && (!pinned || selection == target)) {
        inspectorTitle->setText(tr("视频属性"));
        inspectorHint->clear();
    }
}

void HydrocapEditorWindow::Workspace::openSettings(SettingsTarget target)
{
    if (settingsIndex(target) < 0) return;
    if (settingsWindow && settingsWindow->isVisible() && popupSettings && popupSettings->target == target) {
        settingsWindow->raise();
        settingsWindow->activateWindow();
        return;
    }
    if (settingsOwner) {
        const auto& owner = *settingsOwner ? popupSettings : sidebarSettings;
        if (owner && owner->target != target && !confirmUnsavedSettings()) return;
    }
    const auto index = settingsIndex(target);
    if (index < 0) return;
    stop();
    if (!settingsWindow) {
        settingsWindow = new ModelessSettingsDialog(&window);
        popupSettingsLayout = new QVBoxLayout(settingsWindow);
        settingsWindow->mayClose = [this] {
            if (!settingsOwner) return true;
            const auto& owner = *settingsOwner ? popupSettings : sidebarSettings;
            return !owner || !popupSettings || owner->target != popupSettings->target || confirmUnsavedSettings();
        };
        QObject::connect(settingsWindow, &QDialog::rejected, &window, [this] { resetSettings(true); });
    }
    timeline->selectedEffect = target.video ? -1 : index;
    timeline->selectedClips.clear();
    if (target.video) {
        timeline->selectedClips.insert(index);
        timeline->activeVideoTrack = project.clips.at(index).track;
    } else {
        timeline->activeTrack = project.effects.at(index).track;
    }
    attachSettingsPane(target, true);
    settingsWindow->setWindowTitle(target.video ? tr("编辑素材区间") : effectName(project.effects.at(index).kind));
    if (!settingsWindow->isVisible()) {
        settingsWindow->setMinimumSize(290, target.video ? 160 : 280);
        settingsWindow->resize(380, target.video ? 220 : 490);
        placeSettingsWindow(*settingsWindow);
    }
    settingsWindow->show();
    settingsWindow->raise();
    settingsWindow->activateWindow();
    update();
}

std::optional<SettingsValue> HydrocapEditorWindow::Workspace::checkedSettings(SettingsView& view)
{
    const auto index = settingsIndex(view.target);
    QString message;
    std::optional<SettingsValue> candidate;
    if (index < 0) {
        message = tr("此片段已不存在，不能应用这些设置。");
    } else {
        const auto start = view.target.video ? project.clips.at(index).start : project.effects.at(index).start;
        const auto length = view.target.video ? project.clips.at(index).length() : project.effects.at(index).length;
        const auto track = view.target.video ? project.clips.at(index).track : project.effects.at(index).track;
        if (start != view.start || length != view.length || track != view.track) {
            message = tr("片段已在时间线上移动或裁剪，请还原试调后重新编辑。");
        } else {
            candidate = view.pane.read(index);
            if (!candidate) {
                message = tr("请选择有效的素材区间。");
            } else {
                if (!view.target.video) applyAnimatedSettings(std::get<Effect>(*candidate), view.target);
                if (view.target.video ? !project.canPlaceClip(std::get<Clip>(*candidate), index)
                                      : !project.canPlace(std::get<Effect>(*candidate), index)) {
                    message = tr("新位置与同轨片段重叠，或超出了有效范围。");
                }
            }
        }
    }
    for (auto* other : {&sidebarSettings, &popupSettings}) {
        if (*other && (*other)->target == view.target) {
            (*other)->pane.validation->setText(message);
            (*other)->pane.validation->setVisible(!message.isEmpty());
            (*other)->pane.buttons->button(QDialogButtonBox::Ok)->setEnabled(message.isEmpty());
        }
    }
    return message.isEmpty() ? candidate : std::nullopt;
}

void HydrocapEditorWindow::Workspace::settingsFieldChanged(bool floating, QWidget* pane, QWidget* field)
{
    auto& view = floating ? popupSettings : sidebarSettings;
    auto& other = floating ? sidebarSettings : popupSettings;
    if (updatingSettings || !view || view->pane.widget != pane) return;
    const auto values = settingsValues(view->pane);
    if (settingsOwner && *settingsOwner != floating && other && other->target != view->target) {
        writeSettingsValues(view->pane, view->original);
        return;
    }
    if (other && other->target == view->target) {
        writeSettingsValues(other->pane, values);
    }
    if (values == view->original && (!animatedSettings || animatedSettings->target != view->target)) {
        resetSettings(floating);
        return;
    }
    if (timer->isActive()) stop();
    settingsOwner = floating;
    updateSettingsTrial(field);
    updateAnimationPanel();
}

void HydrocapEditorWindow::Workspace::updateSettingsTrial(QWidget* field)
{
    if (!settingsOwner) return;
    auto& view = *settingsOwner ? popupSettings : sidebarSettings;
    if (!view) return;
    auto candidate = checkedSettings(*view);
    if (!candidate) return;
    beginSettingsPreview();
    Project draft = project;
    const auto index = settingsIndex(view->target);
    const auto playhead = timeline->position;
    qint64 at;
    if (view->target.video) {
        auto clip = std::get<Clip>(std::move(*candidate));
        const auto first = clip.start;
        const auto last = clip.end() - 1;
        at = field == view->pane.trimStart ? first : field == view->pane.trimEnd ? last
            : std::clamp(playhead, first, last);
        draft.clips[index] = std::move(clip);
        const auto duration = draft.duration();
        for (auto& effect : draft.effects) {
            effect.length = std::min(effect.length, duration - effect.start);
        }
        draft.effects.removeIf([](const Effect& effect) { return effect.length < 100; });
    } else {
        auto effect = std::get<Effect>(std::move(*candidate));
        at = playhead > effect.start && playhead < effect.start + effect.length
            ? playhead : effect.start + effect.length / 2;
        draft.effects[index] = std::move(effect);
    }
    showSettingsPreview(std::move(draft), at);
}

bool HydrocapEditorWindow::Workspace::saveSettings(bool floating)
{
    auto& view = floating ? popupSettings : sidebarSettings;
    if (!view) return false;
    if (!settingsOwner) return true;
    auto& owner = *settingsOwner ? popupSettings : sidebarSettings;
    if (!owner || owner->target != view->target) return false;
    auto value = checkedSettings(*owner);
    if (!value) return false;
    const auto target = owner->target;
    const auto index = settingsIndex(target);
    stop();
    if (target.video) {
        auto candidate = std::get<Clip>(std::move(*value));
        timeline->activeVideoTrack = candidate.track;
        project.clips[index] = std::move(candidate);
        fitEffectsToDuration();
    } else {
        auto candidate = std::get<Effect>(std::move(*value));
        timeline->activeTrack = candidate.track;
        project.effects[index] = std::move(candidate);
    }
    timeline->resetHover();
    resetSettings(floating);
    return true;
}

void HydrocapEditorWindow::Workspace::resetSettings(bool floating)
{
    auto& view = floating ? popupSettings : sidebarSettings;
    if (!view) return;
    const auto target = view->target;
    if (settingsOwner) {
        const auto& owner = *settingsOwner ? popupSettings : sidebarSettings;
        if (!owner || owner->target != target) return;
        settingsOwner.reset();
    }
    if (animatedSettings && animatedSettings->target == target) animatedSettings.reset();
    const bool hadPreview = settingsPreview.has_value();
    if (hadPreview) stop();
    const bool hadInline = sidebarSettings && sidebarSettings->target == target;
    const bool hadPopup = popupSettings && popupSettings->target == target;
    if (hadInline) attachSettingsPane(target, false);
    if (hadPopup) attachSettingsPane(target, true);
    if (hadPreview) endSettingsPreview();
    else update();
}

bool HydrocapEditorWindow::Workspace::confirmUnsavedSettings()
{
    if (!settingsOwner) return true;
    const bool floating = *settingsOwner;
    QWidget* parent = settingsWindow && settingsWindow->isVisible() ? static_cast<QWidget*>(settingsWindow) : &window;
    QMessageBox prompt(QMessageBox::Question, tr("未保存的设置"), tr("当前设置有未保存的修改。要先保存吗？"),
                       QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, parent);
    prompt.setObjectName(QStringLiteral("editorUnsavedSettingsPrompt"));
    prompt.button(QMessageBox::Save)->setText(tr("保存"));
    prompt.button(QMessageBox::Discard)->setText(tr("放弃修改"));
    prompt.button(QMessageBox::Cancel)->setText(tr("取消"));
    prompt.setDefaultButton(QMessageBox::Save);
    prompt.setEscapeButton(QMessageBox::Cancel);
    switch (prompt.exec()) {
    case QMessageBox::Save: return saveSettings(floating);
    case QMessageBox::Discard: resetSettings(floating); return true;
    default: return false;
    }
}

bool HydrocapEditorWindow::Workspace::closeSettings()
{
    if (!confirmUnsavedSettings()) return false;
    if (settingsWindow) settingsWindow->hide();
    if (popupSettings) attachSettingsPane({}, true);
    return true;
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
        left.settingsId = clip.settingsId;
        right.settingsId = newSettingsId();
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
        right.settingsId = newSettingsId();
        effect.length = point;
        right.start = at;
        right.length = originalLength - point;
        rebaseEffectContent(right, point);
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
    connect(this, &QDialog::finished, this, [this] { m_workspace->releaseMedia(); });
}

void HydrocapEditorWindow::resizeEvent(QResizeEvent* event)
{
    QDialog::resizeEvent(event);
    if (m_workspace) {
        m_workspace->relayout();
    }
}

void HydrocapEditorWindow::done(int result)
{
    if (!m_workspace || m_workspace->closeSettings()) QDialog::done(result);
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
