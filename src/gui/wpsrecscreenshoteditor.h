#pragma once

#include "wpsrecframegrabber.h"

#include <QDialog>
#include <QPainterPath>

#include <functional>

class QKeyEvent;
class QPushButton;
class QScreen;

namespace wpsrec::gui {

class WpsRecScreenshotEditor final : public QDialog
{
    Q_OBJECT

public:
    WpsRecScreenshotEditor(QScreen& screen, QImage desktop, QString directory,
                           std::function<WpsRecGrabbedFrame()> pickWindow,
                           std::function<QRect()> currentTarget = {},
                           std::function<WpsRecGrabbedFrame()> currentFrame = {});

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
    void copySelection();
    void saveSelection();
    void updateSelection();
    void drawMarks(QPainter& painter) const;
    [[nodiscard]] QImage editedImage() const;
    [[nodiscard]] Qt::Edges selectionEdges(QPoint position) const;

    QImage m_desktop;
    QImage m_image;
    QRect m_imageRect;
    QRect m_selection;
    QRect m_dragSelection;
    QPoint m_dragStart;
    Qt::Edges m_resizeEdges;
    bool m_dragging{false};
    bool m_moving{false};
    bool m_drawing{false};
    bool m_selecting{false};
    QList<QPainterPath> m_marks;
    QString m_directory;
    std::function<WpsRecGrabbedFrame()> m_pickWindow;
    std::function<QRect()> m_currentTarget;
    std::function<WpsRecGrabbedFrame()> m_currentFrame;
    QWidget* m_editBar{nullptr};
    QPushButton* m_pen{nullptr};
    QPushButton* m_undo{nullptr};
    QPushButton* m_regionMode{nullptr};
    QPushButton* m_fullMode{nullptr};
    QPushButton* m_windowMode{nullptr};
    QPushButton* m_currentConfigMode{nullptr};
    QPushButton* m_activeMode{nullptr};
};

} // namespace wpsrec::gui
