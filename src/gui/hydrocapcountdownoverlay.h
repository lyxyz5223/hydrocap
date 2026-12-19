#pragma once

/**
 * @file hydrocapcountdownoverlay.h
 * @brief 录制区域上的倒计时叠加层。
 *
 * 主窗口的倒计时只在一个小角落里显示，用户点完"开始"往往在看别处。这里在**要录的那块
 * 区域**中央浮一个大的倒计时，并把它用 `WDA_EXCLUDEFROMCAPTURE` 排除出捕获——否则
 * 倒计时自己的数字会出现在成片的前几帧里。
 *
 * 窗口性质：无边框、置顶、不抢焦点、鼠标穿透（WindowTransparentForInput），所以它既不会
 * 打断用户操作，也不会挡住框选/点击。
 */

#include <QColor>
#include <QRect>
#include <QWidget>

class QPaintEvent;
class QPropertyAnimation;
class QShowEvent;

namespace hydrocap::gui {

/**
 * @brief 大号倒计时浮层。
 */
class HydrocapCountdownOverlay final : public QWidget {
    Q_OBJECT

public:
    /**
     * @brief 构造。
     * @param[in] parent Qt 父对象，可为空（独立置顶窗口）。
     */
    explicit HydrocapCountdownOverlay(QWidget* parent = nullptr);

    /**
     * @brief 在目标区域中央开始显示倒计时。
     * @param[in] targetRect 目标区域（Qt 逻辑坐标）；空矩形时退回主屏中央。
     * @param[in] seconds    起始秒数；<=0 时直接隐藏。
     */
    void start(const QRect& targetRect, int seconds);

    /**
     * @brief 更新倒计时叠放的目标区域（不重置秒数）。
     * @param[in] targetRect 新的目标区域（Qt 逻辑坐标）；空矩形时退回主屏中央。
     * @note 倒计时期间目标窗口可能被拖动、缩放，区域也可能被重新框选；入口每 100ms
     *       调一次，叠层跟着录制区域走，而不是停在点"开始"那一刻的位置。
     */
    void setTargetRect(const QRect& targetRect);

    /**
     * @brief 更新剩余秒数并重绘。
     * @param[in] seconds 剩余秒数。
     */
    void setSeconds(int seconds);

    /** @brief 隐藏倒计时（开始录制或取消时调用）。 */
    void finish();

    /**
     * @brief 设置背景色。
     * @param[in] color 背景色；无效值被忽略。
     * @note 只使用 RGB，alpha 在绘制时统一加，保证数字始终有足够对比度。
     */
    void setBackgroundColor(const QColor& color);

    /** @brief 当前背景色。 */
    [[nodiscard]] QColor backgroundColor() const noexcept { return m_backgroundColor; }

    /** @brief 当前显示的剩余秒数；隐藏时为 0。 */
    [[nodiscard]] int seconds() const noexcept { return m_seconds; }

    /** @brief 最近一次 start() 传入的目标区域（逻辑坐标），供测试断言。 */
    [[nodiscard]] QRect targetRect() const noexcept { return m_targetRect; }

protected:
    void paintEvent(QPaintEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    /** @brief 把自己排除出屏幕捕获；不支持时静默保留现状。 */
    void excludeFromCapture();

    /** @brief 按 m_targetRect 把叠层中心对准目标，并夹在目标所在屏幕内。 */
    void applyPosition();

    int m_seconds{0};       /**< 剩余秒数。 */
    int m_startSeconds{0};  /**< 本次倒计时的起始秒数（进度环按它算）。 */
    QRect m_targetRect;     /**< 目标区域（逻辑坐标）。 */
    QColor m_backgroundColor{255, 255, 255}; /**< 背景色（默认白底；绘制时加半透明）。 */
    QPropertyAnimation* m_fadeAnimation{nullptr}; /**< 每秒一跳的淡入。 */
};

} // namespace hydrocap::gui
