#pragma once

class QString;
class QWidget;

namespace hydrocap::gui {

void showErrorNotice(QWidget* parent, const QString& title, const QString& message);

/**
 * @brief 显示一条可展开的消息条。
 * @param[in] parent  宿主窗口。
 * @param[in] summary 收起时显示的一行摘要；展开后仍是第一行。
 * @param[in] details 展开后追加的完整内容（保留原有换行）。
 * @note 与 showErrorNotice 的区别：即使摘要本身放得下，也一定提供展开按钮，
 *       以便把详细统计收在展开内容里。
 */
void showExpandableErrorNotice(QWidget* parent, const QString& summary, const QString& details);
void showBlockingErrorNotice(QWidget* parent, const QString& title, const QString& message);

} // namespace hydrocap::gui
