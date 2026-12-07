#pragma once

/**
 * @file wpsrecfloatingbar.h
 * @brief 录制期间的悬浮条：计时 + 暂停/继续 + 停止。
 *
 * 主窗口在录制期间会隐藏（否则它自己会出现在画面里），所以"停止"必须还有地方点。
 * 悬浮条本身用 `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)` 排除出捕获——
 * Win10 2004+ 才有这个值，更早的系统上调用会失败，那时它就会出现在录像里，
 * 这是有意的降级（不能因为画不出悬浮条就不让录）。
 */

#include <QPixmap>
#include <QWidget>

class QLabel;
class QPushButton;

namespace wpsrec::gui {

/**
 * @brief 悬浮的录制控制条。
 */
class WpsRecFloatingBar final : public QWidget {
    Q_OBJECT

public:
    /**
     * @brief 构造。
     * @param[in] parent Qt 父对象，可为空（它是独立的置顶窗口）。
     */
    explicit WpsRecFloatingBar(QWidget* parent = nullptr);

    /**
     * @brief 更新计时文本。
     * @param[in] text 形如 `00:01:23`。
     */
    void setElapsedText(const QString& text);

    /**
     * @brief 切换"已暂停"外观。
     * @param[in] paused true 表示已暂停，按钮文案变"继续"。
     */
    void setPaused(bool paused);

    /**
     * @brief 更新状态点颜色与提示。
     * @param[in] color 形如 `#e53935`。
     * @param[in] text  状态文案。
     */
    void setState(const QString& color, const QString& text);

    /** @brief 同步"标注"按钮的按下状态（不触发 toggled）。 */
    void setAnnotationActive(bool active);

signals:
    /** @brief 点了暂停/继续。 */
    void pauseToggled();

    /** @brief 点了停止。 */
    void stopRequested();

    /** @brief 点了截图。 */
    void screenshotRequested();

    /** @brief 切换画笔标注。 */
    void annotationToggled(bool enabled);

    /** @brief 双击了悬浮条（用于把主窗口叫回来）。 */
    void restoreRequested();

protected:
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    /** @brief 把自己排除出屏幕捕获；不支持时静默保留现状。 */
    void excludeFromCapture();

    /** @brief 重建圆角背景缓存；尺寸变化时才需要。 */
    void rebuildBackground();

    /**
     * @brief 把拖动目标位置夹进当前屏幕的工作区，避免压到任务栏。
     * @param desired 期望的窗口左上角（屏幕坐标）。
     * @param cursorGlobal 当前鼠标全局坐标，用来判断目标屏幕。
     */
    [[nodiscard]] QPoint clampDragPosition(const QPoint& desired,
                                           const QPoint& cursorGlobal) const;

    QLabel* m_dot{nullptr};        /**< 状态点。 */
    QLabel* m_stateLabel{nullptr}; /**< 状态文案。 */
    QLabel* m_elapsedLabel{nullptr}; /**< 计时。 */
    QPushButton* m_screenshotButton{nullptr}; /**< 截图。 */
    QPushButton* m_annotationButton{nullptr}; /**< 画笔标注开关。 */
    QPushButton* m_pauseButton{nullptr};      /**< 暂停 / 继续。 */
    QPushButton* m_stopButton{nullptr};       /**< 停止。 */

    bool m_paused{false};          /**< 当前是否暂停，决定暂停按钮的文案。 */
    bool m_dragging{false};        /**< 是否正在拖动窗口。 */
    QPoint m_dragOffset;           /**< 按下点相对窗口左上角的偏移。 */
    QPoint m_pressGlobal;          /**< 按下时的全局坐标，用于拖动阈值。 */
    QPixmap m_background;          /**< 圆角背景缓存，避免每次重绘都走抗锯齿路径。 */
};

} // namespace wpsrec::gui
