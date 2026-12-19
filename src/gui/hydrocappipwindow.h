// hydrocap —— 录制时浮在屏幕上的画中画预览窗口。
//
// 它显示的就是"成片里那一块"：拖动/缩放这个窗口，录制进去的画中画位置与大小跟着变。
// 之所以单独做成一个无边框置顶窗口而不是嵌在主窗口里：录整屏时主窗口是收起的
// （或最小化到托盘），用户拖着它调整时看的必须是屏幕上真实的那一块，而不是主窗口
// 里的一个替身。
//
// 鼠标穿透是录制时的刚需：录制过程中经常要在这个位置上操作被录的内容，画中画挡着
// 就点不到。穿透打开后窗口不再接收鼠标，解除的办法是右键菜单（穿透前）或主窗口
// 设置里的开关（穿透后已经点不到它了）。

#pragma once

#include <QImage>
#include <QRectF>
#include <QWidget>

#include <functional>

class QHideEvent;
class QTimer;

namespace hydrocap::gui {

/**
 * @brief 录制时浮在屏幕上的画中画窗口。
 */
class HydrocapPipWindow final : public QWidget {
    Q_OBJECT

public:
    explicit HydrocapPipWindow(QWidget* parent = nullptr);
    ~HydrocapPipWindow() override;

    HydrocapPipWindow(const HydrocapPipWindow&) = delete;
    HydrocapPipWindow& operator=(const HydrocapPipWindow&) = delete;

    /**
     * @brief 设置画面来源。
     *
     * 传进来的是"取一张摄像头当前画面"的回调，而不是画面本身：窗口自己按 20 Hz 拉，
     * 主窗口不用关心刷新节奏；拿不到新帧时继续显示上一张，不会闪黑。窗口隐藏时
     * 定时器会停掉，不占用 UI 线程。
     */
    void setImageProvider(std::function<QImage()> provider);

    /** @brief 开关鼠标穿透（穿透后窗口不再接收任何鼠标事件）。 */
    void setClickThrough(bool enabled);

    /** @brief 当前是否鼠标穿透。 */
    [[nodiscard]] bool clickThrough() const noexcept { return m_clickThrough; }

    /**
     * @brief 把当前窗口位置换算成相对 @p frameRect 的归一化矩形。
     *
     * @param[in] frameRect 录制目标在逻辑像素下的矩形（与窗口同一坐标系）。
     * @return 归一化矩形（0~1，可能越界，由调用方夹取）；@p frameRect 为空时返回空矩形。
     */
    [[nodiscard]] QRectF normalizedRect(const QRect& frameRect) const;

    /** @brief 按归一化矩形摆放窗口（恢复上次位置、或跟随成片尺寸变化）。 */
    void applyNormalizedRect(const QRect& frameRect, const QRectF& normalized);

signals:
    /** @brief 用户拖动或缩放了窗口，成片里的画中画需要跟着更新。 */
    void geometryEdited();

    /** @brief 用户从右键菜单切换了穿透状态。 */
    void clickThroughChanged(bool enabled);

    /** @brief 用户从右键菜单要求隐藏窗口。 */
    void hideRequested();

protected:
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    /** 拖动状态。 */
    enum class Drag {
        None,
        Move,
        Resize,
    };

    void applyClickThrough();
    void updateFrame();

    std::function<QImage()> m_provider;
    QTimer* m_timer{nullptr};
    QImage m_frame;
    bool m_clickThrough{false};
    Drag m_drag{Drag::None};
    QPoint m_pressGlobal;
    QRect m_pressGeometry;
};

} // namespace hydrocap::gui
