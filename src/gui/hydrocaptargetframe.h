#pragma once

/**
 * @file hydrocaptargetframe.h
 * @brief 窗口点选和录制范围共用的主题色虚线框。
 */

#include <QColor>
#include <QRect>

class QPainter;

namespace hydrocap::gui {

/**
 * @brief 目标选区提示框的颜色。
 */
[[nodiscard]] QColor targetFrameColor() noexcept;

/**
 * @brief 在目标矩形内缘画一圈主题色虚线框。
 * @param[in,out] painter 已经设置好坐标系的画笔。
 * @param[in] target     目标矩形（画笔坐标）；空矩形时不绘制。
 */
void paintTargetFrame(QPainter& painter, const QRect& target);

} // namespace hydrocap::gui
