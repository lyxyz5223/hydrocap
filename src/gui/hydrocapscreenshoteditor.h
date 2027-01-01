#pragma once

#include "hydrocapframegrabber.h"

#include <QDialog>
#include <QList>

#include <functional>

class QKeyEvent;
class QPainter;
class QPushButton;
class QScreen;

namespace hydrocap::gui {

class HydrocapAnnotationOverlay;
class HydrocapAnnotationToolbar;

class HydrocapScreenshotEditor final : public QDialog
{
    Q_OBJECT

public:
    HydrocapScreenshotEditor(QScreen& screen, QImage desktop, QString directory,
                           std::function<HydrocapGrabbedFrame()> pickWindow,
                           std::function<QRect()> currentTarget = {},
                           std::function<HydrocapGrabbedFrame()> currentFrame = {});

    /** @brief 注入可用于悬停自动吸边的窗口逻辑矩形列表（局部坐标，按 Z 序从顶到底）。 */
    void setWindowSnapRects(QList<QRect> rects);

    /** @brief 取当前选区矩形（编辑窗口局部逻辑坐标）。 */
    [[nodiscard]] QRect selectionRect() const noexcept { return m_selection; }

    /** @brief 取当前光标下像素的十六进制色值（如 "#RRGGBB"），越界时为空。 */
    [[nodiscard]] QString hoveredColorHex() const;

signals:
    /** @brief 请求将当前标注后的截图以独立置顶窗口贴在屏幕上。 */
    void pinRequested(const QImage& image, const QRect& screenRect);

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
    void pinSelection();
    void copySelection();
    void saveSelection();
    void updateSelection();
    void resetDrawing();
    void refreshWindowSnapRects();
    void updateHoverSnap(QPoint position);
    void drawSizeBadge(QPainter& painter) const;
    void drawMagnifier(QPainter& painter) const;
    [[nodiscard]] QPoint imagePixelAt(QPoint position) const;
    [[nodiscard]] QImage editedImage() const;
    [[nodiscard]] Qt::Edges selectionEdges(QPoint position) const;

    QImage m_desktop;
    QImage m_image;
    QRect m_imageRect;
    QRect m_selection;
    QRect m_dragSelection;
    QRect m_hoverRect;
    QList<QRect> m_windowSnapRects;
    QPoint m_dragStart;
    QPoint m_cursorPos{-1, -1};
    Qt::Edges m_resizeEdges;
    bool m_dragging{false};
    bool m_moving{false};
    bool m_drawing{false};
    bool m_selecting{false};
    bool m_snapCandidate{false};
    bool m_colorCopiedFeedback{false};
    QString m_directory;
    std::function<HydrocapGrabbedFrame()> m_pickWindow;
    std::function<QRect()> m_currentTarget;
    std::function<HydrocapGrabbedFrame()> m_currentFrame;
    QWidget* m_editBar{nullptr};
    QPushButton* m_drawButton{nullptr};
    QPushButton* m_pinButton{nullptr};
    HydrocapAnnotationOverlay* m_drawingCanvas{nullptr};
    HydrocapAnnotationToolbar* m_drawingToolbar{nullptr};
    QPushButton* m_regionMode{nullptr};
    QPushButton* m_fullMode{nullptr};
    QPushButton* m_windowMode{nullptr};
    QPushButton* m_currentConfigMode{nullptr};
    QPushButton* m_activeMode{nullptr};
};

} // namespace hydrocap::gui
