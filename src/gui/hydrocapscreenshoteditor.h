#pragma once

#include "hydrocapframegrabber.h"

#include <QColor>
#include <QDialog>
#include <QList>
#include <QPainterPath>
#include <QPoint>
#include <QPointF>
#include <QRect>
#include <QString>

#include <functional>

class QKeyEvent;
class QLineEdit;
class QPushButton;
class QScreen;
class QToolButton;

namespace hydrocap::gui {

/** @brief 截图编辑器支持的标注工具。 */
enum class HydrocapScreenshotTool {
    None = 0,
    Rectangle,
    Ellipse,
    Arrow,
    Pen,
    Highlighter,
    Mosaic,
    Text,
};

/** @brief 单条截图矢量/马赛克/文字标注记录（用于撤销与重做）。 */
struct HydrocapScreenshotItem {
    HydrocapScreenshotTool tool{HydrocapScreenshotTool::Pen};
    QColor color{225, 45, 59};
    int strokeWidth{3};
    QPainterPath path;
    QRect rect;
    QPointF start;
    QPointF end;
    QString text;
    QPoint textPosition;
};

class HydrocapScreenshotEditor final : public QDialog
{
    Q_OBJECT

public:
    HydrocapScreenshotEditor(QScreen& screen, QImage desktop, QString directory,
                           std::function<HydrocapGrabbedFrame()> pickWindow,
                           std::function<QRect()> currentTarget = {},
                           std::function<HydrocapGrabbedFrame()> currentFrame = {});

    /** @brief 设置窗口吸附候选矩形（本地逻辑坐标，供测试或外部覆盖）。 */
    void setWindowSnapRects(QList<QRect> rects);

    /** @brief 当前激活的标注工具。 */
    [[nodiscard]] HydrocapScreenshotTool activeTool() const noexcept { return m_tool; }

    /** @brief 当前已提交的标注条目数量。 */
    [[nodiscard]] int annotationCount() const noexcept { return static_cast<int>(m_items.size()); }

    /** @brief 是否可撤销 / 重做。 */
    [[nodiscard]] bool canUndo() const noexcept { return !m_items.isEmpty(); }
    [[nodiscard]] bool canRedo() const noexcept { return !m_redoItems.isEmpty(); }

    /** @brief 读取当前界面坐标对应的底层像素颜色。 */
    [[nodiscard]] QColor hoveredPixelColor(QPoint localPos) const;

    /** @brief 读取当前鼠标位置像素的十六进制色值（#RRGGBB）。 */
    [[nodiscard]] QString hoveredColorHex() const;

    /** @brief 导出当前选区叠加标注后的最终像素图。 */
    [[nodiscard]] QImage editedImage() const;

signals:
    /** @brief 点击贴图按钮时发出，携带裁切标注后的成品图与屏幕逻辑矩形。 */
    void pinRequested(QImage image, QRect screenGeometry);

protected:
    void showEvent(QShowEvent* event) override;
    void paintEvent(QPaintEvent*) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    void selectMode(bool fullScreen);
    void selectWindow();
    void selectCurrentConfig();
    void setTool(HydrocapScreenshotTool tool);
    void undoLast();
    void redoLast();
    void pinSelection();
    void copySelection();
    void saveSelection();
    void updateSelection();
    void refreshWindowSnapRects();
    void updateHoverSnap(QPoint position);
    void beginTextInput(QPoint position);
    void commitTextInput(bool acceptText);
    void drawMarks(QPainter& painter, const QImage& backingImage, const QRect& backingRect) const;
    void drawSizeBadge(QPainter& painter, const QRect& box) const;
    void drawMagnifier(QPainter& painter) const;
    [[nodiscard]] QSize selectionPhysicalSize(const QRect& box) const;
    [[nodiscard]] QPoint localToImagePixel(QPoint localPos) const;
    [[nodiscard]] Qt::Edges selectionEdges(QPoint position) const;

    QImage m_desktop;
    QImage m_image;
    QRect m_imageRect;
    QRect m_selection;
    QRect m_hoverRect;
    QRect m_dragSelection;
    QPoint m_dragStart;
    QPoint m_cursorPos{-1, -1};
    QList<QRect> m_windowSnapRects;
    Qt::Edges m_resizeEdges;
    bool m_dragging{false};
    bool m_moving{false};
    bool m_drawing{false};
    bool m_selecting{false};
    bool m_snapCandidate{false};
    bool m_colorCopiedFeedback{false};
    HydrocapScreenshotTool m_tool{HydrocapScreenshotTool::None};
    QColor m_strokeColor{225, 45, 59};
    int m_strokeWidth{3};
    QList<HydrocapScreenshotItem> m_items;
    QList<HydrocapScreenshotItem> m_redoItems;
    QString m_directory;
    std::function<HydrocapGrabbedFrame()> m_pickWindow;
    std::function<QRect()> m_currentTarget;
    std::function<HydrocapGrabbedFrame()> m_currentFrame;
    QWidget* m_editBar{nullptr};
    QWidget* m_styleBar{nullptr};
    QLineEdit* m_textEdit{nullptr};
    QPoint m_textOrigin;
    QPushButton* m_rectTool{nullptr};
    QPushButton* m_ellipseTool{nullptr};
    QPushButton* m_arrowTool{nullptr};
    QPushButton* m_pen{nullptr};
    QPushButton* m_highlighterTool{nullptr};
    QPushButton* m_mosaicTool{nullptr};
    QPushButton* m_textTool{nullptr};
    QPushButton* m_undo{nullptr};
    QPushButton* m_redo{nullptr};
    QPushButton* m_pin{nullptr};
    QPushButton* m_regionMode{nullptr};
    QPushButton* m_fullMode{nullptr};
    QPushButton* m_windowMode{nullptr};
    QPushButton* m_currentConfigMode{nullptr};
    QPushButton* m_activeMode{nullptr};
    QList<QToolButton*> m_colorButtons;
    QList<QToolButton*> m_widthButtons;
};

} // namespace hydrocap::gui
