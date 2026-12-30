#pragma once

/**
 * @file hydrocapeditormodel.h
 * @brief 视频剪辑器核心数据模型、撤销/重做历史栈与 `.hcap.json` 工程持久化。
 */

#include "gui/hydrocapeditoranimation.h"
#include "gui/hydrocapeditorcamera.h"

#include <QColor>
#include <QHash>
#include <QImage>
#include <QList>
#include <QObject>
#include <QPointF>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QVector>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

namespace hydrocap::gui::editor {

inline constexpr QSize renderSize(960, 540);
inline constexpr int assetThumbRole = Qt::UserRole + 2;
inline constexpr int assetMetaRole = Qt::UserRole + 3;
inline constexpr int assetKindRole = Qt::UserRole + 4; // 1 = video, 2 = image
inline constexpr int effectDescriptionRole = Qt::UserRole + 1;

inline const QString effectMime = QStringLiteral("application/x-hydrocap-effect");
inline const QString assetMime = QStringLiteral("application/x-hydrocap-asset");
inline const QString configureDropMime = QStringLiteral("application/x-hydrocap-configure-drop");

enum class EffectKind { Zoom, Circle, Key, Mosaic, Flash, Label, Camera };

inline constexpr EffectKind effectKinds[] = {
    EffectKind::Zoom,  EffectKind::Circle, EffectKind::Key,    EffectKind::Mosaic,
    EffectKind::Flash, EffectKind::Label,  EffectKind::Camera,
};

struct Click {
    qint64 time{0};
    QPointF point;
    bool operator==(const Click& other) const = default;
};

struct KeyEvent {
    qint64 time{0};
    QString label;
    bool operator==(const KeyEvent& other) const = default;
};

struct Asset {
    QString path;
    qint64 length{0};
    bool image{false};
    bool audio{false};
    QSize videoSize;
    int fps{30};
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

    [[nodiscard]] qint64 length() const
    {
        qint64 total = 0;
        for (const auto& slice : slices) {
            total += slice.length;
        }
        return total;
    }

    [[nodiscard]] qint64 end() const { return start + length(); }
};

struct Effect {
    EffectKind kind{EffectKind::Zoom};
    qint64 start{0};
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
    int leadMs{180};
    int holdMs{660};
    int returnMs{280};
    int mergeMs{420};
    double mergeRadius{0.055};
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

    [[nodiscard]] bool canPlace(const Effect& candidate, int ignored = -1) const;
    [[nodiscard]] qint64 duration() const;
    [[nodiscard]] int clipIndexAt(qint64 position, int track = -1) const;
    [[nodiscard]] qint64 nextClipStart(qint64 position) const;
    [[nodiscard]] bool canPlaceClip(const Clip& candidate, int ignored = -1) const;
    [[nodiscard]] Hit at(qint64 position) const;
};

struct AssetLoadResult {
    QString path;
    Asset asset;
    QImage thumbnail;
};

struct PropertyUi {
    QString name;
    double min{0};
    double max{1};
    double units{1};
    QString suffix;
};

inline constexpr std::array<Property, 4> inspectorGroups{
    Property::X, Property::Scale, Property::Radius, Property::Opacity};

[[nodiscard]] bool isCameraEffect(EffectKind kind);
[[nodiscard]] bool validEffectKind(int value);
[[nodiscard]] QString effectName(EffectKind kind);
[[nodiscard]] bool followsMouse(EffectKind kind);
[[nodiscard]] QString effectDescription(EffectKind kind);
[[nodiscard]] QColor effectColor(EffectKind kind);
[[nodiscard]] QColor mixColor(const QColor& from, const QColor& to, double amount);
[[nodiscard]] quint64 newSettingsId();
[[nodiscard]] bool trackingEnabled(const Effect& effect);
void setTrackingEnabled(Effect& effect, bool enabled);
[[nodiscard]] bool hasRadius(EffectKind kind);
[[nodiscard]] PropertyUi propertyUi(EffectKind kind, Property property);
[[nodiscard]] double baseProperty(const Effect& effect, Property property);
void setBaseProperty(Effect& effect, Property property, double value);
[[nodiscard]] double propertyAt(const Effect& effect, Property property, qint64 time);
[[nodiscard]] bool hasPropertyGroup(EffectKind kind, Property group);
[[nodiscard]] QString propertyGroupName(EffectKind kind, Property group);
[[nodiscard]] std::array<Property, 2> propertyGroup(Property group);
[[nodiscard]] bool keyAt(const Channel& channel, qint64 time);
[[nodiscard]] bool sameAnimation(const Channel& a, const Channel& b);
bool removePropertyKey(Effect& effect, Property property, qint64 local);
void setPositionAt(Effect& effect, qint64 time, QPointF position);
void setPropertyAt(Effect& effect, Property property, qint64 time, double value);
void rebaseEffectContent(Effect& effect, qint64 delta);
[[nodiscard]] Effect makeEffect(EffectKind kind, qint64 start, qint64 length);
[[nodiscard]] bool effectActiveAt(const Project& project, qint64 time);
[[nodiscard]] QString seconds(qint64 time);
[[nodiscard]] QString clockText(qint64 time);
void loadInputEvents(const QString& path, Asset& result);
[[nodiscard]] Asset inspectAsset(const QString& path, bool allowPlayer = true);
[[nodiscard]] QImage makeAssetThumbnail(const QString& path, bool image);
[[nodiscard]] QString assetMetaText(const Asset& asset);
[[nodiscard]] QList<Slice> section(const Clip& clip, qint64 begin, qint64 end);
[[nodiscard]] QString normalizedAssetPath(const QString& path);
[[nodiscard]] qint64 clickSnapDistance(double pixelsPerSecond);
[[nodiscard]] double smoothStep(double t);
[[nodiscard]] bool autoConnects(const Effect& first, const Effect& second);

/** @brief 用于撤销/重做的工程状态快照（不含可重建的 cameraCache）。 */
struct ProjectSnapshot {
    QList<Clip> clips;
    QList<Effect> effects;
    QStringList videoTracks;
    QStringList tracks;
    quint64 nextAutoRun{1};
    AutoZoomSettings autoZoom;
};

[[nodiscard]] ProjectSnapshot captureSnapshot(const Project& project);
void applySnapshot(Project& project, const ProjectSnapshot& snapshot);
[[nodiscard]] bool sameProjectSnapshot(const ProjectSnapshot& a, const ProjectSnapshot& b);

/**
 * @brief 剪辑工程撤销/重做历史栈（基于状态快照，最多保留 100 步）。
 */
class HydrocapEditorHistory final {
public:
    explicit HydrocapEditorHistory(int maxEntries = 100) noexcept;

    /** @brief 用初始状态重置历史栈（清空撤销与重做分支）。 */
    void reset(const ProjectSnapshot& initial);

    /** @brief 提交一次新状态；与当前状态完全一致时忽略。返回是否新增了历史节点。 */
    bool commit(const ProjectSnapshot& next);

    /** @brief 撤销一步并输出目标状态。 */
    [[nodiscard]] bool undo(ProjectSnapshot& out);

    /** @brief 重做一步并输出目标状态。 */
    [[nodiscard]] bool redo(ProjectSnapshot& out);

    [[nodiscard]] bool canUndo() const noexcept { return m_cursor > 0; }
    [[nodiscard]] bool canRedo() const noexcept
    {
        return m_cursor >= 0 && m_cursor + 1 < static_cast<int>(m_states.size());
    }
    [[nodiscard]] int undoCount() const noexcept { return m_cursor > 0 ? m_cursor : 0; }
    [[nodiscard]] int redoCount() const noexcept
    {
        return canRedo() ? static_cast<int>(m_states.size()) - 1 - m_cursor : 0;
    }
    void clear();

private:
    int m_maxEntries{100};
    QVector<ProjectSnapshot> m_states;
    int m_cursor{-1};
};

/** @brief 把当前剪辑工程序列化保存为 `.hcap.json` 文件。 */
[[nodiscard]] bool saveProjectJson(const Project& project, const QString& originalPath,
                                   const QString& filePath, QString* error = nullptr);

/** @brief 从 `.hcap.json` 文件读取并还原剪辑工程。 */
[[nodiscard]] bool loadProjectJson(const QString& filePath, Project& outProject,
                                   QString& outOriginalPath, QString* error = nullptr);

/** @brief 计算某条录制文件对应的本地自动草稿路径（存于 AppData，不污染输出目录）。 */
[[nodiscard]] QString draftPathForRecording(const QString& originalPath);

} // namespace hydrocap::gui::editor
