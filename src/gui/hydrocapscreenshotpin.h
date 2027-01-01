#pragma once

/**
 * @file hydrocapscreenshotpin.h
 * @brief 截图桌面贴图窗口（无边框置顶、滚轮缩放、拖拽移动、右键菜单）。
 */

#include <QImage>
#include <QPoint>
#include <QRect>
#include <QString>
#include <QWidget>

class QCloseEvent;
class QContextMenuEvent;
class QKeyEvent;
class QMouseEvent;
class QPaintEvent;
class QShowEvent;
class QWheelEvent;

namespace hydrocap::gui {

/**
 * @brief 独立的悬浮贴图窗口，可在屏幕上置顶对比参考图。
 */
class HydrocapScreenshotPin final : public QWidget {
    Q_OBJECT

public:
    /**
     * @brief 构造贴图窗口。
     * @param[in] image      要展示的截图图像。
     * @param[in] screenRect 贴图初始逻辑位置与大小。
     * @param[in] directory  右键保存 PNG 时的默认目录。
     * @param[in] parent     可选父对象。
     */
    HydrocapScreenshotPin(QImage image, const QRect& screenRect, QString directory,
                          QWidget* parent = nullptr);

    /** @brief 取贴图原始图像。 */
    [[nodiscard]] const QImage& image() const noexcept { return m_image; }

    /** @brief 取当前缩放倍率（0.25 ~ 4.0）。 */
    [[nodiscard]] qreal zoomFactor() const noexcept { return m_zoomFactor; }

    /** @brief 设置缩放倍率并同步窗口尺寸。 */
    void setZoomFactor(qreal factor, const QPoint& globalAnchor = QPoint());

    /** @brief 是否在录屏/截屏时自动隐藏自身（WDA_EXCLUDEFROMCAPTURE）。 */
    [[nodiscard]] bool isExcludedFromCapture() const noexcept { return m_excludedFromCapture; }

    /** @brief 切换是否从捕获中排除贴图窗口。 */
    void setExcludedFromCapture(bool excluded);

    /** @brief 复制贴图图像到剪贴板。 */
    void copyImage();

    /** @brief 保存贴图图像为 PNG 文件。 */
    void saveImage();

signals:
    /** @brief 贴图窗口被关闭时发出。 */
    void closed(HydrocapScreenshotPin* pin);

protected:
    void showEvent(QShowEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;
    void closeEvent(QCloseEvent* event) override;

private:
    void applyCaptureAffinity();

    QImage m_image;
    QSize m_baseSize;
    QString m_directory;
    qreal m_zoomFactor{1.0};
    bool m_excludedFromCapture{false};
    bool m_dragging{false};
    QPoint m_dragOffset;
};

} // namespace hydrocap::gui
