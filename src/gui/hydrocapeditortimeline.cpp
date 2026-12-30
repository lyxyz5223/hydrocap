#include "gui/hydrocapeditortimeline.h"

namespace hydrocap::gui::editor {

void Library::setConfigureDropTarget(Timeline* target)
{
    m_timeline = target;
}

void Library::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::RightButton && m_timeline) {
        if (auto* item = itemAt(event->position().toPoint())) {
            setCurrentItem(item);
            m_rightPressed = true;
            m_rightDragging = false;
            m_rightPress = event->globalPosition().toPoint();
            m_rightMime = std::make_unique<QMimeData>();
            m_rightMime->setData(m_type, item->data(Qt::UserRole).toString().toUtf8());
            m_rightMime->setData(configureDropMime, QByteArrayLiteral("1"));
            qApp->installEventFilter(this);
            event->accept();
            return;
        }
    }
    QListWidget::mousePressEvent(event);
}

void Library::mouseMoveEvent(QMouseEvent* event)
{
    if (!m_rightPressed || !(event->buttons() & Qt::RightButton)) {
        QListWidget::mouseMoveEvent(event);
        return;
    }
    const QPoint global = event->globalPosition().toPoint();
    if (!m_rightDragging
        && (global - m_rightPress).manhattanLength() >= QApplication::startDragDistance()) {
        m_rightDragging = true;
    }
    if (m_rightDragging && m_rightMime) {
        const bool valid = updateConfigureDrag(global, event->modifiers(), false);
        viewport()->setCursor(valid ? Qt::DragCopyCursor : Qt::ForbiddenCursor);
    }
    event->accept();
}

void Library::mouseReleaseEvent(QMouseEvent* event)
{
    if (!m_rightPressed || event->button() != Qt::RightButton) {
        QListWidget::mouseReleaseEvent(event);
        return;
    }
    m_rightPressed = false;
    const QPoint global = event->globalPosition().toPoint();
    const bool moved = m_rightDragging
        || (global - m_rightPress).manhattanLength() >= QApplication::startDragDistance();
    if (moved && m_rightMime) {
        updateConfigureDrag(global, event->modifiers(), true);
    } else if (!moved && m_rightMime && rect().contains(mapFromGlobal(global))) {
        // Context-menu timing differs across platforms (press/release). A non-drag
        // gesture emits the same existing list menu request exactly once on release.
        const QPoint point = viewport()->mapFromGlobal(global);
        QTimer::singleShot(0, this, [this, point] { emit customContextMenuRequested(point); });
    }
    clearConfigureDrag();
    event->accept();
}

bool Library::eventFilter(QObject* watched, QEvent* event)
{
    if (event->type() == QEvent::ContextMenu
        && static_cast<QContextMenuEvent*>(event)->reason() == QContextMenuEvent::Mouse) {
        const auto* widget = qobject_cast<QWidget*>(watched);
        if (widget && widget->window() == window()) {
            event->accept();
            return true;
        }
    } else if (m_rightPressed && m_rightDragging
               && (event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress)
               && static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
        if (event->type() == QEvent::KeyPress) {
            clearConfigureDrag();
        }
        event->accept();
        return true;
    } else if (event->type() == QEvent::MouseButtonPress
               || (event->type() == QEvent::WindowDeactivate && watched == window())) {
        if (m_rightPressed) {
            clearConfigureDrag();
            m_rightPressed = false;
        }
        // A native context menu may follow the right release; the next press
        // starts a new gesture and must never inherit this suppression.
        qApp->removeEventFilter(this);
    }
    return QListWidget::eventFilter(watched, event);
}

bool Library::updateConfigureDrag(const QPoint& global, Qt::KeyboardModifiers modifiers, bool drop)
{
    if (!m_timeline || !m_rightMime) {
        return false;
    }
    // Windows' native Qt QDrag synthesizes a left-button release even for a
    // right-initiated operation. This editor-local gesture instead uses the
    // viewport's captured press/move/release and the timeline's normal drop path.
    const auto* under = QApplication::widgetAt(global);
    if (!under || (under != m_timeline.data() && !m_timeline->isAncestorOf(under))) {
        if (m_overTimeline) {
            QDragLeaveEvent leave;
            m_timeline->dragLeaveEvent(&leave);
            m_overTimeline = false;
        }
        return false;
    }
    const QPoint point = m_timeline->mapFromGlobal(global);
    if (!m_overTimeline) {
        QDragEnterEvent enter(point, Qt::CopyAction, m_rightMime.get(), Qt::RightButton, modifiers);
        m_timeline->dragEnterEvent(&enter);
        m_overTimeline = enter.isAccepted();
        if (!m_overTimeline) {
            return false;
        }
    }
    if (drop) {
        QDropEvent event(point, Qt::CopyAction, m_rightMime.get(), Qt::NoButton, modifiers);
        m_timeline->dropEvent(&event);
        m_overTimeline = false;
        return event.isAccepted();
    }
    QDragMoveEvent move(point, Qt::CopyAction, m_rightMime.get(), Qt::RightButton, modifiers);
    m_timeline->dragMoveEvent(&move);
    return move.isAccepted();
}

void Library::clearConfigureDrag()
{
    if (m_timeline && m_overTimeline) {
        QDragLeaveEvent leave;
        m_timeline->dragLeaveEvent(&leave);
    }
    m_overTimeline = false;
    m_rightMime.reset();
    if (m_rightDragging) {
        viewport()->unsetCursor();
    }
}


} // namespace hydrocap::gui::editor
