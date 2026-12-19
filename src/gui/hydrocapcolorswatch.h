#pragma once

#include <QColor>
#include <QString>

class QPushButton;
class QWidget;

namespace hydrocap::gui {

/**
 * @brief 把一个按钮画成"当前颜色"的色块，并把色值写进提示与无障碍名。
 * @param[in,out] button 要更新的按钮（不能为空）。
 * @param[in]     role   这个颜色是干什么的，例如 `tr("倒计时背景")`。
 * @param[in]     color  当前颜色。
 * @note 样式表里带 `border: 1px solid`：纯色块在浅色主题里没有边框就与背景连成一片，
 *       用户看不出那儿有个按钮。色值同时写进 tooltip 与 accessibleName——
 *       只靠颜色传达信息时，读屏用户拿不到任何东西。
 */
void applyColorSwatch(QPushButton* button, const QString& role, const QColor& color);

/**
 * @brief 弹出取色对话框。
 * @param[in] initial 打开时的初始颜色。
 * @param[in] parent  父窗口，可空。
 * @param[in] title   对话框标题。
 * @return 选中的颜色；用户取消时返回**无效**的 `QColor`（`isValid()` 为 false）。
 * @note 取消要跟"选了黑色"区分开，所以这里不返回初始值兜底：拿初始值兜底的话，
 *       用户点取消会得到"颜色没变但被当成改过一次"，时序上会让人以为点了就生效了。
 */
QColor pickColor(const QColor& initial, QWidget* parent, const QString& title);

} // namespace hydrocap::gui
