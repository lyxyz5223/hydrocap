#pragma once

/**
 * @file hydrocapeditormodel.h
 * @brief 剪辑器核心数据模型与素材探测工具（结构拆分自 hydrocapeditorwindow.cpp）。
 */

#include "gui/hydrocapeditoranimation.h"
#include "gui/hydrocapeditorcamera.h"

#include <QByteArray>
#include <QColor>
#include <QHash>
#include <QImage>
#include <QList>
#include <QObject>
#include <QPointF>
#include <QSize>
#include <QString>
#include <QStringList>

#include <array>
#include <memory>
#include <optional>

namespace hydrocap::gui::editor {

inline constexpr QSize renderSize(960, 540);
inline constexpr int fps = 30;
enum class EffectKind { Zoom, Circle, Key, Mosaic, Flash, Label, Camera };
inline constexpr int defaultZoomEnterMs = 450;
inline constexpr int defaultZoomExitMs = 550;
inline constexpr EffectKind effectKinds[] = {
    EffectKind::Zoom, EffectKind::Circle, EffectKind::Key,
    EffectKind::Mosaic, EffectKind::Flash, EffectKind::Label,
    EffectKind::Camera
};

inline constexpr int assetThumbRole = Qt::UserRole + 2;
inline constexpr int assetMetaRole = Qt::UserRole + 3;
inline constexpr int assetKindRole = Qt::UserRole + 4; // 1 = video, 2 = image
inline constexpr int effectDescriptionRole = Qt::UserRole + 1;

inline const QString effectMime = QStringLiteral("application/x-hydrocap-effect");
inline const QString assetMime = QStringLiteral("application/x-hydrocap-asset");
inline const QString configureDropMime = QStringLiteral("application/x-hydrocap-configure-drop");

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
    Channels channels;
    CameraSettings camera;
    int cameraExitMs{280};
    bool cameraGuides{true};
    quint64 settingsId{0};
};

struct PropertyUi {
    QString name;
    double min;
    double max;
    double units;
    QString suffix;
};

inline constexpr std::array<Property, 4> inspectorGroups{
    Property::X, Property::Scale, Property::Radius, Property::Opacity
};

struct Hit {
    Slice slice;
    qint64 timelineStart{0};
};

struct CameraCache {
    QList<Clip> clips;
    QList<Effect> effects;
    QHash<qsizetype, std::shared_ptr<const CameraPath>> paths;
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

    bool canPlace(const Effect& candidate, int ignored = -1) const;
    qint64 duration() const;
    int clipIndexAt(qint64 position, int track = -1) const;
    qint64 nextClipStart(qint64 position) const;
    bool canPlaceClip(const Clip& candidate, int ignored = -1) const;
    Hit at(qint64 position) const;
};

struct AssetLoadResult {
    QString path;
    Asset asset;
    QImage thumbnail;
};

bool isCameraEffect(EffectKind kind);
bool validEffectKind(int value);
QString effectName(EffectKind kind);
bool followsMouse(EffectKind kind);
QString effectDescription(EffectKind kind);
QColor effectColor(EffectKind kind);
QColor mixColor(const QColor& from, const QColor& to, double amount);
quint64 newSettingsId();
bool trackingEnabled(const Effect& effect);
void setTrackingEnabled(Effect& effect, bool enabled);
bool hasRadius(EffectKind kind);
PropertyUi propertyUi(EffectKind kind, Property property);
double baseProperty(const Effect& effect, Property property);
void setBaseProperty(Effect& effect, Property property, double value);
double propertyAt(const Effect& effect, Property property, qint64 time);
bool hasPropertyGroup(EffectKind kind, Property group);
QString propertyGroupName(EffectKind kind, Property group);
std::array<Property, 2> propertyGroup(Property group);
bool keyAt(const Channel& channel, qint64 time);
bool sameAnimation(const Channel& a, const Channel& b);
bool removePropertyKey(Effect& effect, Property property, qint64 local);
void setPositionAt(Effect& effect, qint64 time, QPointF position);
void setPropertyAt(Effect& effect, Property property, qint64 time, double value);
void rebaseEffectContent(Effect& effect, qint64 delta);
Effect makeEffect(EffectKind kind, qint64 start, qint64 length);
bool effectActiveAt(const Project& project, qint64 time);
QString seconds(qint64 time);
QString clockText(qint64 time);
void loadInputEvents(const QString& path, Asset& result);
Asset inspectAsset(const QString& path, bool allowPlayer = true);
QImage makeAssetThumbnail(const QString& path, bool image);
QList<Slice> section(const Clip& clip, qint64 begin, qint64 end);
QString normalizedAssetPath(const QString& path);
qint64 clickSnapDistance(double pixelsPerSecond);
double smoothStep(double t);
bool autoConnects(const Effect& first, const Effect& second);
QString assetMetaText(const Asset& asset);

/** @brief 序列化工程文件内容，供保存和判断工程是否修改使用。 */
[[nodiscard]] QByteArray serializeProjectJson(const Project& project, const QString& originalPath);

/** @brief 将剪辑工程原子保存为 `.hcap.json`（覆盖失败时保留原文件）。 */
[[nodiscard]] bool saveProjectJson(const Project& project, const QString& originalPath,
                                   const QString& filePath, QString* error = nullptr);

/** @brief 从 `.hcap.json` 加载剪辑工程并重新挂载关联素材的 `.input.json` 事件。 */
[[nodiscard]] bool loadProjectJson(const QString& filePath, Project& outProject,
                                   QString& outOriginalPath, QString* error = nullptr);

} // namespace hydrocap::gui::editor
