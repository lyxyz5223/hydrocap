#pragma once

/**
 * @file hydrocapregionframeoverlay.h
 * @brief 录制范围提示框。
 *
 * 整屏、区域、窗口录制时在最上层沿录制范围画一圈主题色虚线框（与窗口点选浮层的框共用
 * 同一套绘制），告诉用户哪块画面正在被录制。为了拖动时不拖垮 DWM，边框拆成四条
 * 很窄的顶层窗口，只移动/合成边框条所占的小区域，而不是移动整个目标大小的透明窗口。
 * 每个窗口都用 `WDA_EXCLUDEFROMCAPTURE` 排除出捕获，所以既不会出现在预览里，也不会
 * 被录进成片。
 *
 * 窗口性质：无边框、置顶、不抢焦点、鼠标穿透（WindowTransparentForInput），不打断用户操作。
 */

#include <QColor>
#include <QRect>
#include <QWidget>

class QPaintEvent;
class QShowEvent;

namespace hydrocap::gui {

/**
 * @brief 录制范围提示框浮层。
 */
class HydrocapRegionFrameOverlay final : public QWidget {
    Q_OBJECT

public:
    /**
     * @brief 构造。
     * @param[in] parent Qt 父对象，可为空（独立置顶窗口）。
     */
    explicit HydrocapRegionFrameOverlay(QWidget* parent = nullptr);

    /**
     * @brief 显示提示框，沿目标范围边缘绘制。
     * @param[in] targetRect 要被提示的目标范围（Qt 逻辑坐标）；空矩形时隐藏。
     */
    void showFor(const QRect& targetRect);

    /** @brief 隐藏提示框并清空目标。 */
    void hideFrame();

    /** @brief 让四条边框与录制工具条使用同一 window band 设置。 */
    void setHighBandEnabled(bool enabled);

    /** @brief 最近一次 showFor() 的目标区域（逻辑坐标）；隐藏时为空。 */
    [[nodiscard]] QRect targetRect() const noexcept { return m_targetRect; }

    /** @brief 四条边框窗口实际占用的外接矩形；应与 targetRect() 重合。 */
    [[nodiscard]] QRect frameBounds() const;

    /** @brief 提示框颜色（与窗口点选浮层共用）。 */
    [[nodiscard]] static QColor frameColor() noexcept;

protected:
    void paintEvent(QPaintEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    /** @brief 把自己排除出屏幕捕获；不支持时静默保留现状。 */
    void excludeFromCapture();

    /** @brief 把当前高 band 设置同步到四条独立的原生边框窗口。 */
    void applyHighBand();

    QRect m_targetRect; /**< 目标区域（逻辑坐标）。 */
    QWidget* m_edges[3]{nullptr, nullptr, nullptr}; /**< 下、左、右三条边；本对象自己就是上边。 */
    bool m_highBandEnabled{false}; /**< 是否允许边框显示在任务栏之上。 */
};

} // namespace hydrocap::gui
