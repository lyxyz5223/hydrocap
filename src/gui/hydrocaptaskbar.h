/**
 * @file hydrocaptaskbar.h
 * @brief 任务栏位置探测与悬浮条可见区域计算。
 *
 * 悬浮条是 Topmost 窗口，但任务栏也是 Topmost；Windows 不保证应用窗口能
 * 一直压住任务栏。可靠做法是把它放进任务栏之外的工作区，自动隐藏任务栏
 * 还要额外留出滑出高度。
 */

#pragma once

#include <QRect>
#include <QSize>

class QScreen;

namespace hydrocap::gui {

enum class HydrocapTaskbarEdge {
    None,
    Left,
    Top,
    Right,
    Bottom,
};

struct HydrocapTaskbarInfo {
    bool valid{false};
    HydrocapTaskbarEdge edge{HydrocapTaskbarEdge::None};
    bool autoHide{false};
    QRect rect;
    int thickness{0};
};

/**
 * @brief 查询指定屏幕上的主任务栏。
 *
 * `SHAppBarMessage(ABM_GETTASKBARPOS)` 只返回主任务栏；它不在该屏幕时
 * 返回无效信息，调用方退回 `QScreen::availableGeometry()`。
 */
[[nodiscard]] HydrocapTaskbarInfo queryTaskbar(QScreen* screen);

/**
 * @brief 把工作区再按自动隐藏任务栏的滑出高度收窄。
 * @param available 屏幕工作区（已排除常驻任务栏）。
 * @param taskbar 任务栏信息，可为无效。
 */
[[nodiscard]] QRect floatingBarWorkArea(const QRect& available,
                                        const HydrocapTaskbarInfo& taskbar);

/**
 * @brief 把一个期望位置约束到工作区内，用于拖动悬浮条时防止压到任务栏。
 * @param desired 期望的窗口矩形。
 * @param available 目标屏幕工作区。
 * @param taskbar 任务栏信息，可为无效。
 * @return 保持原尺寸、左上角被夹到工作区内的矩形；尺寸放不下时贴左上角。
 */
[[nodiscard]] QRect clampFloatingBar(const QRect& desired, const QRect& available,
                                     const HydrocapTaskbarInfo& taskbar);

/**
 * @brief 计算悬浮条位置：优先留在录制目标内，同时避开任务栏/自动隐藏区域。
 * @param target 录制目标矩形（屏幕坐标）。
 * @param barSize 悬浮条尺寸。
 * @param available 目标屏幕的工作区（已排除任务栏）。
 * @param taskbar 任务栏信息，可为无效。
 */
[[nodiscard]] QRect placeFloatingBar(const QRect& target, const QSize& barSize,
                                     const QRect& available,
                                     const HydrocapTaskbarInfo& taskbar);

} // namespace hydrocap::gui
