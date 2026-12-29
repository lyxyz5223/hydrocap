#pragma once

/**
 * @file hydrocapwindowpickeroverlay.h
 * @brief 全屏"点选窗口"浮层：鼠标移到哪个窗口，就用虚线框出来并显示标题和大小。
 *
 * 只用鼠标点选（不做拖拽框选）：浮层铺满虚拟桌面并压暗背景，鼠标经过的顶层窗口
 * 保持原样、画主题色虚线框；单击选它，Esc / 右键取消。本程序自己的窗口（主窗口、播放器）
 * 作为"遮挡区"传进来——鼠标停在它们上面时不选它后面的窗口，避免选错。
 */

#include <QDialog>
#include <QRect>
#include <QString>
#include <QVector>

class QByteArray;
class QKeyEvent;
class QMouseEvent;
class QPaintEvent;
class QShowEvent;

namespace hydrocap::gui {

/**
 * @brief 屏幕点选窗口浮层。
 */
class HydrocapWindowPickerOverlay final : public QDialog {
    Q_OBJECT

public:
    /**
     * @brief 构造并铺满虚拟桌面。
     * @param[in] blockedHandles 本程序自己的窗口句柄；鼠标落到这些窗口上时不选背后的窗口。
     * @param[in] parent         Qt 父对象。
     */
    explicit HydrocapWindowPickerOverlay(const QVector<quintptr>& blockedHandles = {},
                                       QWidget* parent = nullptr);

    /** @brief 选中的窗口句柄；取消时为 0。 */
    [[nodiscard]] quintptr selectedHandle() const noexcept { return m_selected; }

protected:
    void paintEvent(QPaintEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void showEvent(QShowEvent* event) override;
    bool nativeEvent(const QByteArray& eventType, void* message, qintptr* result) override;

private:
    /** @brief 一个可框选的窗口。 */
    struct Candidate {
        quintptr handle{0};
        QString title;
        QRect logicalRect; /**< 逻辑坐标下的可见边框。 */
        int width{0};      /**< 物理宽。 */
        int height{0};     /**< 物理高。 */
    };

    /** @brief 重新枚举候选与本程序遮挡区。 */
    void reload();

    /** @brief 按全局坐标更新高亮。 */
    void updateHover(const QPoint& globalPosition);

    QVector<quintptr> m_blockedHandles; /**< 本程序窗口句柄。 */
    QVector<Candidate> m_candidates;    /**< 候选窗口，Z 序。 */
    QVector<QRect> m_blockedRects;      /**< 遮挡区的逻辑矩形。 */
    quintptr m_hovered{0};              /**< 当前高亮的窗口。 */
    quintptr m_selected{0};             /**< 已选窗口。 */
    QRect m_highlight;                  /**< 高亮矩形（逻辑坐标）。 */
    QString m_label;                    /**< 标题 + 大小。 */
};

} // namespace hydrocap::gui
