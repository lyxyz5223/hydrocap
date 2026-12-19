#pragma once

/**
 * @file hydrocapresolutionrow.h
 * @brief "录制分辨率"一行：预设下拉 + 自定义宽高。
 *
 * 抽成独立控件的原因：主窗口（简洁/高级两种模式）和设置窗口都要这一行，而"原始 / 预设 /
 * 自定义"的取值规则只有一套——下拉选中预设时把宽高填进数字框并禁用，选"自定义"时才让
 * 用户改。如果两处各写一遍，最先漂移的一定是"原始"到底写 0 还是写当前屏幕尺寸。
 */

#include <QWidget>

class QComboBox;
class QLabel;
class QSpinBox;

namespace hydrocap::gui {

/**
 * @brief 分辨率选择行。
 */
class HydrocapResolutionRow final : public QWidget {
    Q_OBJECT

public:
    /**
     * @brief 构造。
     * @param[in] parent Qt 父对象。
     */
    explicit HydrocapResolutionRow(QWidget* parent = nullptr);

    /**
     * @brief 填入一份分辨率。
     * @param[in] width  宽；0 表示原始。
     * @param[in] height 高；0 表示原始。
     */
    void setResolution(int width, int height);

    /** @brief 取当前宽；0 表示原始。 */
    [[nodiscard]] int resolutionWidth() const;

    /** @brief 取当前高；0 表示原始。 */
    [[nodiscard]] int resolutionHeight() const;

signals:
    /** @brief 用户改了选择。 */
    void changed();

private:
    /** @brief 下拉选中变化：预设则回填并禁用数字框，"自定义"则启用。 */
    void onPresetChanged(int index);

    /** @brief 数字框变化：把下拉切到"自定义"。 */
    void onCustomEdited();

    QComboBox* m_presetCombo{nullptr}; /**< 预设下拉。 */
    QSpinBox* m_widthSpin{nullptr};    /**< 自定义宽。 */
    QSpinBox* m_heightSpin{nullptr};   /**< 自定义高。 */
    QLabel* m_timesLabel{nullptr};     /**< 自定义行里的 "×"。 */
    bool m_updating{false};            /**< 程序在写控件，别把信号当成用户操作。 */
};

} // namespace hydrocap::gui
