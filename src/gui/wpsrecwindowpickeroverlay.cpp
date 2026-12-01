#include "gui/wpsrecwindowpickeroverlay.h"

#include "gui/wpsrecscreengeometry.h"
#include "gui/wpsrecwindowcandidates.h"

#include <QByteArray>
#include <QCursor>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QScreen>
#include <QShowEvent>

#include <windows.h>

namespace wpsrec::gui {

WpsRecWindowPickerOverlay::WpsRecWindowPickerOverlay(const QVector<quintptr>& blockedHandles,
                                                     QWidget* parent)
    : QDialog(parent)
    , m_blockedHandles(blockedHandles)
{
    // 无边框、置顶、铺满虚拟桌面。不用 Qt::Tool：它不抢焦点，Esc 收不到；用普通窗口
    // 但保持无边框，exec() 会把它激活。
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                   | Qt::NoDropShadowWindowHint);
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_DeleteOnClose, false);
    setWindowModality(Qt::ApplicationModal);
    setMouseTracking(true);
    setCursor(Qt::CrossCursor);
    setFocusPolicy(Qt::StrongFocus);

    QRect virtualGeometry;
    for (QScreen* screen : QGuiApplication::screens()) {
        virtualGeometry = virtualGeometry.united(screen->geometry());
    }
    setGeometry(virtualGeometry);
    reload();
}

void WpsRecWindowPickerOverlay::showEvent(QShowEvent* event)
{
    reload();
    QDialog::showEvent(event);
    raise();
    activateWindow();
    setFocus();
    updateHover(QCursor::pos());
}

void WpsRecWindowPickerOverlay::reload()
{
    m_candidates.clear();
    m_blockedRects.clear();

    const QVector<WpsRecScreenMap> maps = screenMaps();
    for (const WpsRecWindowCandidate& candidate : enumerateWindowCandidates()) {
        if (candidate.minimized) {
            continue; // 屏幕上没有可框的矩形
        }
        const QRect logical = physicalToLogical(candidate.physicalRect, maps);
        if (logical.isEmpty()) {
            continue;
        }
        Candidate entry;
        entry.handle = candidate.handle;
        entry.title = candidate.title;
        entry.logicalRect = logical;
        entry.width = candidate.physicalRect.width();
        entry.height = candidate.physicalRect.height();
        m_candidates.push_back(entry);
    }

    for (const quintptr handle : m_blockedHandles) {
        const HWND window = reinterpret_cast<HWND>(handle);
        if (window == nullptr || IsWindow(window) == FALSE || IsWindowVisible(window) == FALSE) {
            continue;
        }
        RECT rect{};
        if (GetWindowRect(window, &rect) == FALSE) {
            continue;
        }
        const QRect logical = physicalToLogical(
            QRect(rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top), maps);
        if (!logical.isEmpty()) {
            m_blockedRects.push_back(logical);
        }
    }

    m_hovered = 0;
    m_highlight = QRect();
    m_label.clear();
}

void WpsRecWindowPickerOverlay::updateHover(const QPoint& globalPosition)
{
    // 自己的窗口在候选之上：鼠标停在自己的窗口上时不选它背后的窗口。
    for (const QRect& blocked : m_blockedRects) {
        if (blocked.contains(globalPosition)) {
            m_hovered = 0;
            m_highlight = QRect();
            m_label.clear();
            update();
            return;
        }
    }

    for (const Candidate& candidate : m_candidates) {
        if (!candidate.logicalRect.contains(globalPosition)) {
            continue;
        }
        m_hovered = candidate.handle;
        // 候选矩形是虚拟桌面的全局坐标；浮层窗口可能从非 (0,0) 的多屏原点开始，
        // 画之前要平移到浮层本地坐标。
        m_highlight = candidate.logicalRect.translated(-geometry().topLeft());
        m_label = tr("%1   %2 × %3").arg(candidate.title).arg(candidate.width).arg(
            candidate.height);
        update();
        return;
    }

    m_hovered = 0;
    m_highlight = QRect();
    m_label.clear();
    update();
}

void WpsRecWindowPickerOverlay::paintEvent(QPaintEvent*)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);

    // 压暗全屏，但把要高亮的那块挖空：用奇偶填充，高亮区保持原样。
    QPainterPath path;
    path.setFillRule(Qt::OddEvenFill);
    path.addRect(QRectF(rect()));
    if (!m_highlight.isEmpty()) {
        path.addRect(QRectF(m_highlight));
    }
    painter.fillPath(path, QColor(0, 0, 0, 80));

    if (!m_highlight.isEmpty()) {
        // 关键：分层窗口里 alpha=0 的像素会被 Windows 当成"点不到"，鼠标会穿透到下面的
        // 目标窗口，点选就永远选不上。给高亮区铺一层 1/255 的黑雾——肉眼几乎看不出，
        // 但整块浮层都能接住点击。
        painter.fillRect(m_highlight, QColor(0, 0, 0, 1));

        painter.setBrush(Qt::NoBrush);
        painter.setPen(QPen(QColor(255, 196, 0), 2, Qt::DashLine));
        painter.drawRect(m_highlight.adjusted(1, 1, -1, -1));

        // 标题 + 大小，贴着高亮区左上角；放不下就夹到屏幕内。
        QFont labelFont = font();
        labelFont.setPointSize(11);
        painter.setFont(labelFont);
        const QFontMetrics metrics(labelFont);
        const QString text = metrics.elidedText(m_label, Qt::ElideRight, 720);
        QRect labelRect = metrics.boundingRect(text).adjusted(-10, -5, 10, 5);
        int labelTop = m_highlight.top() - labelRect.height() - 6;
        if (labelTop < 6) {
            labelTop = m_highlight.top() + 6;
        }
        labelRect.moveTopLeft(QPoint(m_highlight.left() + 2, labelTop));
        if (labelRect.right() > rect().right() - 6) {
            labelRect.moveRight(rect().right() - 6);
        }
        if (labelRect.left() < 6) {
            labelRect.moveLeft(6);
        }
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(20, 20, 22, 225));
        painter.drawRoundedRect(labelRect, 6, 6);
        painter.setPen(QColor(245, 245, 245));
        painter.drawText(labelRect, Qt::AlignCenter, text);
    } else {
        // 没高亮时也提示怎么操作。
        QFont hintFont = font();
        hintFont.setPointSize(11);
        painter.setFont(hintFont);
        const QString hint = tr("把鼠标移到要录制的窗口上，点击选中；Esc / 右键取消");
        const QFontMetrics metrics(hintFont);
        QRect hintRect = metrics.boundingRect(hint).adjusted(-16, -8, 16, 8);
        hintRect.moveCenter(QPoint(rect().center().x(), 40));
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(20, 20, 22, 225));
        painter.drawRoundedRect(hintRect, 8, 8);
        painter.setPen(QColor(245, 245, 245));
        painter.drawText(hintRect, Qt::AlignCenter, hint);
    }
}

void WpsRecWindowPickerOverlay::mouseMoveEvent(QMouseEvent* event)
{
    updateHover(event->globalPosition().toPoint());
    event->accept();
}

void WpsRecWindowPickerOverlay::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        if (m_hovered != 0) {
            m_selected = m_hovered;
            accept();
        }
        event->accept();
        return;
    }
    if (event->button() == Qt::RightButton) {
        reject();
        event->accept();
        return;
    }
    QDialog::mousePressEvent(event);
}

void WpsRecWindowPickerOverlay::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Escape) {
        reject();
        event->accept();
        return;
    }
    QDialog::keyPressEvent(event);
}

bool WpsRecWindowPickerOverlay::nativeEvent(const QByteArray& eventType, void* message,
                                            qintptr* result)
{
    // 再兜一层：即使某个像素被判定为透明，也让窗口自己接住命中测试。
    if (eventType == QByteArrayLiteral("windows_generic_MSG") && message != nullptr
        && result != nullptr) {
        auto* msg = static_cast<MSG*>(message);
        if (msg->message == WM_NCHITTEST) {
            *result = HTCLIENT;
            return true;
        }
    }
    return QDialog::nativeEvent(eventType, message, result);
}

} // namespace wpsrec::gui
