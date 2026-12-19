#pragma once

/**
 * @file hydrocapregionselector.h
 * @brief 区域框选：全屏半透明遮罩 + 拖出一个矩形。
 *
 * 每块屏一个无边框置顶窗口，鼠标在哪个屏上拖就取哪块屏（跨屏的框会被裁到起点所在的屏）。
 * `Esc` 或右键取消。返回的是**物理像素**的区域，可以直接写进 `HydrocapVideoTrackConfig`。
 *
 * 为什么是模态阻塞：它就是一个"选完才继续"的交互，用嵌套事件循环比拆成信号-槽简单，
 * 也不会出现"窗口已经切到录制态、框选还浮在上面"这种顺序错乱。
 */

#include <QRect>

class QWidget;

namespace hydrocap::gui {

/**
 * @brief 打开区域框选。
 * @param[in] parent 父窗口，可为空；只用于让遮罩归属到主窗口的生命周期。
 * @return 物理像素的区域；用户取消或没框出有效尺寸时返回空矩形。
 */
[[nodiscard]] QRect selectCaptureRegion(QWidget* parent = nullptr);

} // namespace hydrocap::gui
