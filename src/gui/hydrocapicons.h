#pragma once

/**
 * @file hydrocapicons.h
 * @brief 界面上用到的矢量图标。
 *
 * 图标是随工程分发的一组 24×24 SVG，包括 Lucide 及项目原有图标，运行时按颜色渲染成
 * 多尺寸 QIcon，不依赖系统主题、也不依赖网络。颜色参数化的原因：主窗口是浅色、
 * 悬浮条是深色，同一份图标要用两种颜色；录制键还要单独用红色。
 *
 * 资源由 `qt_add_resources` 编进 `hydrocap_gui`；静态库里的资源需要显式初始化，
 * 所以 `icon()` 里会 `Q_INIT_RESOURCE(hydrocapicons)` 一次。
 */

#include <QColor>
#include <QIcon>

namespace hydrocap::gui {

/** @brief 可用的图标。名字与 `icons/<name>.svg` 一一对应。 */
enum class HydrocapIcon {
    Play,
    Pause,
    Stop,
    Record,
    Settings,
    Video,
    Crop,
    Resolution,
    Timer,
    List,
    Folder,
    Camera,
    Pen,
    Highlighter,
    Rectangle,
    Arrow,
    Eraser,
    Undo,
    Grip,
    Refresh,
    Expand,
    Minimize,
    ChevronDown,
    ChevronUp,
    Eye,
    EyeOpen,
    EyeOff,
    Lock,
    Unlock,
    Close,
    Trash,
    Volume,
    VolumeMute,
    Scissors,
    Download,
    FolderOpen,
    Rewind,
    FastForward,
    Cursor,
    ListVideo,
    VideoTrackPlus,
    ListPlus,
    ScissorsDashed,
    Merge,
    RangeStart,
    RangeEnd,
    Warning,
    Monitor,
    AppWindow,
    RecordStop,
    Copy,
    Number,
    Text,
};

/**
 * @brief 取一个按指定颜色渲染的图标。
 * @param[in] which 图标。
 * @param[in] color 线条/填充颜色；默认主窗口的深灰。
 * @return 多尺寸 QIcon；资源缺失时返回空图标（按钮仍有文字，不会崩）。
 */
[[nodiscard]] QIcon icon(HydrocapIcon which, const QColor& color = QColor(0x3a, 0x3a, 0x3a));

/** @brief 图标的稳定名字（资源缺失时排障用）。 */
[[nodiscard]] const char* iconName(HydrocapIcon which) noexcept;

/**
 * @brief 程序图标的来源：窗口图标与任务栏、Alt-Tab、托盘菜单里的那一枚。
 * @return 256×256 的图标；资源缺失时返回空图标（系统退回默认图标，不会崩）。
 *
 * @note 这里的图标与会话状态无关（托盘那枚会按状态换色，见 `makeRecordingIcon`），
 *       只表示"这是 hydrocap"。
 * @note 底层是 `assets/hydrocapappicon.png`，和编进 exe 的 `hydrocapappicon.ico` 出自
 *       同一份脚本（`scripts/make_assets.py`）。给 Qt 的是 PNG 而不是 `.ico`：
 *       PNG 解码在 QtGui 里是内建的，`.ico` 要额外的 imageformats 插件（`qico.dll`），
 *       少部署一个插件就少一次"开发机上正常、干净机上图标是空"。
 */
[[nodiscard]] QIcon appIcon();

} // namespace hydrocap::gui
