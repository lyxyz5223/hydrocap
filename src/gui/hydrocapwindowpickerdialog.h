#pragma once

/**
 * @file hydrocapwindowpickerdialog.h
 * @brief 选择要录制的窗口。
 *
 * 这里列出的是**用户显式选择**的窗口，不是"点按钮那一刻的前台窗口"：旧实现一点按钮就
 * 隐藏主窗口、抓前台句柄，结果用户还没选就把鼠标下的窗口定下来了。现在主窗口不隐藏，
 * 弹一个列表，选谁就是谁；取消则保持"窗口（未选择）"。
 */

#include <QDialog>

class QCheckBox;
class QListWidget;
class QPushButton;

namespace hydrocap::gui {

/**
 * @brief 窗口选择弹窗。
 */
class HydrocapWindowPickerDialog final : public QDialog {
    Q_OBJECT

public:
    /**
     * @brief 构造并枚举当前可录窗口。
     * @param[in] parent Qt 父窗口。
     */
    explicit HydrocapWindowPickerDialog(QWidget* parent = nullptr);

    /** @brief 选中窗口的原生句柄；没选中返回 0。 */
    [[nodiscard]] quintptr selectedHandle() const;

    /** @brief 重新枚举窗口。 */
    void reload();

    /** @brief 设置"隐藏本程序窗口"的初值（不触发信号）。 */
    void setHideCurrentWindow(bool hide);

    /** @brief 当前是否勾选"隐藏本程序窗口"。 */
    [[nodiscard]] bool hideCurrentWindow() const;

signals:
    /** @brief 用户点了"点击选择…"：请主窗口藏起选择框并启动屏幕点选浮层。 */
    void clickPickRequested();

    /** @brief 用户勾选/取消"隐藏本程序窗口"。 */
    void hideCurrentChanged(bool hide);

private:
    QListWidget* m_list{nullptr}; /**< 窗口列表。 */
    QPushButton* m_ok{nullptr};   /**< "选择"按钮，没选中时禁用。 */
    QCheckBox* m_hideCurrentCheck{nullptr}; /**< 隐藏本程序窗口。 */
};

} // namespace hydrocap::gui
