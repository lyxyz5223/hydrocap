#pragma once

/**
 * @file wpsrecicons.h
 * @brief 界面上用到的矢量图标。
 *
 * 图标是随工程分发的一组 24×24 SVG（iconoir 风格的线条/实心图形），运行时按颜色渲染成
 * 多尺寸 QIcon，不依赖系统主题、也不依赖网络。颜色参数化的原因：主窗口是浅色、
 * 悬浮条是深色，同一份图标要用两种颜色；录制键还要单独用红色。
 *
 * 资源由 `qt_add_resources` 编进 `wpsrec_gui`；静态库里的资源需要显式初始化，
 * 所以 `icon()` 里会 `Q_INIT_RESOURCE(wpsrecicons)` 一次。
 */

#include <QColor>
#include <QIcon>

namespace wpsrec::gui {

/** @brief 可用的图标。名字与 `icons/<name>.svg` 一一对应。 */
enum class WpsRecIcon {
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
    Eye,
    Close,
    Trash,
    Volume,
    VolumeMute,
};

/**
 * @brief 取一个按指定颜色渲染的图标。
 * @param[in] which 图标。
 * @param[in] color 线条/填充颜色；默认主窗口的深灰。
 * @return 多尺寸 QIcon；资源缺失时返回空图标（按钮仍有文字，不会崩）。
 */
[[nodiscard]] QIcon icon(WpsRecIcon which, const QColor& color = QColor(0x3a, 0x3a, 0x3a));

/** @brief 图标的稳定名字（资源缺失时排障用）。 */
[[nodiscard]] const char* iconName(WpsRecIcon which) noexcept;

} // namespace wpsrec::gui
