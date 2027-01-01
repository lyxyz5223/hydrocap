#include "gui/hydrocapscreenshotpin.h"

#include "gui/hydrocaperrornotice.h"
#include "gui/hydrocapframegrabber.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QContextMenuEvent>
#include <QDir>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QKeySequence>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QShowEvent>
#include <QWheelEvent>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

#include <algorithm>
#include <cmath>
#include <utility>

namespace hydrocap::gui {
namespace {

constexpr qreal g_minPinZoom = 0.25;
constexpr qreal g_maxPinZoom = 4.0;
constexpr qreal g_pinZoomStep = 0.1;

} // namespace

HydrocapScreenshotPin::HydrocapScreenshotPin(QImage image, const QRect& screenRect,
                                             QString directory, QWidget* parent)
    : QWidget(parent, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint)
    , m_image(std::move(image))
    , m_directory(std::move(directory))
{
    setObjectName(QStringLiteral("screenshotPinWindow"));
    setAccessibleName(tr("截图贴图"));
    setAttribute(Qt::WA_QuitOnClose, false);
    setFocusPolicy(Qt::StrongFocus);
    setCursor(Qt::OpenHandCursor);

    const QSize fallbackSize = m_image.isNull() ? QSize(160, 120) : m_image.size();
    m_baseSize = screenRect.isValid() && !screenRect.isEmpty() ? screenRect.size() : fallbackSize;
    m_baseSize = m_baseSize.expandedTo(QSize(24, 24));

    const QPoint topLeft = screenRect.isValid() ? screenRect.topLeft() : QPoint(80, 80);
    setGeometry(QRect(topLeft, m_baseSize));
}

void HydrocapScreenshotPin::setZoomFactor(qreal factor, const QPoint& globalAnchor)
{
    const qreal clamped = std::clamp(factor, g_minPinZoom, g_maxPinZoom);
    if (std::abs(clamped - m_zoomFactor) < 1e-4) {
        return;
    }

    const QRect oldRect = geometry();
    const QSize nextSize(std::max(24, qRound(m_baseSize.width() * clamped)),
                         std::max(24, qRound(m_baseSize.height() * clamped)));

    QPoint nextTopLeft = oldRect.topLeft();
    if (!globalAnchor.isNull() && oldRect.width() > 0 && oldRect.height() > 0) {
        const qreal relX = qreal(globalAnchor.x() - oldRect.x()) / qreal(oldRect.width());
        const qreal relY = qreal(globalAnchor.y() - oldRect.y()) / qreal(oldRect.height());
        nextTopLeft = QPoint(qRound(globalAnchor.x() - relX * nextSize.width()),
                             qRound(globalAnchor.y() - relY * nextSize.height()));
    } else {
        const QPoint center = oldRect.center();
        nextTopLeft = QPoint(center.x() - nextSize.width() / 2,
                             center.y() - nextSize.height() / 2);
    }

    m_zoomFactor = clamped;
    setGeometry(QRect(nextTopLeft, nextSize));
    update();
}

void HydrocapScreenshotPin::setExcludedFromCapture(bool excluded)
{
    if (m_excludedFromCapture == excluded) {
        return;
    }
    m_excludedFromCapture = excluded;
    applyCaptureAffinity();
}

void HydrocapScreenshotPin::copyImage()
{
    if (!m_image.isNull()) {
        QApplication::clipboard()->setImage(m_image);
    }
}

void HydrocapScreenshotPin::saveImage()
{
    if (m_image.isNull()) {
        return;
    }
    const QString error = QDir().mkpath(m_directory)
        ? saveFrameAsPng(m_image, defaultScreenshotPath(m_directory))
        : tr("无法创建保存目录：%1").arg(QDir::toNativeSeparators(m_directory));
    if (!error.isEmpty()) {
        showErrorNotice(this, tr("贴图保存失败"), error);
    }
}

void HydrocapScreenshotPin::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    applyCaptureAffinity();
}

void HydrocapScreenshotPin::applyCaptureAffinity()
{
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() != QStringLiteral("windows")) {
        return;
    }
    if (!testAttribute(Qt::WA_WState_Created)) {
        return;
    }
    const HWND handle = reinterpret_cast<HWND>(winId());
    if (handle != nullptr) {
        (void)SetWindowDisplayAffinity(
            handle, m_excludedFromCapture ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
    }
#endif
}

void HydrocapScreenshotPin::paintEvent(QPaintEvent*)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    if (!m_image.isNull()) {
        painter.drawImage(rect(), m_image);
    } else {
        painter.fillRect(rect(), QColor(32, 34, 40));
    }
    QColor border = palette().highlight().color();
    border.setAlpha(210);
    painter.setPen(QPen(border, 1));
    painter.drawRect(rect().adjusted(0, 0, -1, -1));
}

void HydrocapScreenshotPin::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        m_dragging = true;
        m_dragOffset = event->globalPosition().toPoint() - frameGeometry().topLeft();
        setCursor(Qt::ClosedHandCursor);
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void HydrocapScreenshotPin::mouseMoveEvent(QMouseEvent* event)
{
    if (m_dragging && (event->buttons() & Qt::LeftButton) != 0) {
        move(event->globalPosition().toPoint() - m_dragOffset);
        event->accept();
        return;
    }
    QWidget::mouseMoveEvent(event);
}

void HydrocapScreenshotPin::mouseReleaseEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton && m_dragging) {
        m_dragging = false;
        setCursor(Qt::OpenHandCursor);
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

void HydrocapScreenshotPin::mouseDoubleClickEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        close();
        event->accept();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

void HydrocapScreenshotPin::wheelEvent(QWheelEvent* event)
{
    const int delta = event->angleDelta().y();
    if (delta == 0) {
        QWidget::wheelEvent(event);
        return;
    }
    const qreal step = delta > 0 ? g_pinZoomStep : -g_pinZoomStep;
    setZoomFactor(m_zoomFactor + step, event->globalPosition().toPoint());
    event->accept();
}

void HydrocapScreenshotPin::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Escape) {
        close();
        return;
    }
    if (event->matches(QKeySequence::Copy)) {
        copyImage();
        return;
    }
    if (event->matches(QKeySequence::Save)) {
        saveImage();
        return;
    }
    QWidget::keyPressEvent(event);
}

void HydrocapScreenshotPin::contextMenuEvent(QContextMenuEvent* event)
{
    QMenu menu(this);
    menu.setObjectName(QStringLiteral("screenshotPinMenu"));

    QAction* copyAction = menu.addAction(tr("复制图片"), this, &HydrocapScreenshotPin::copyImage);
    copyAction->setObjectName(QStringLiteral("pinCopyAction"));
    QAction* saveAction = menu.addAction(tr("保存为 PNG"), this, &HydrocapScreenshotPin::saveImage);
    saveAction->setObjectName(QStringLiteral("pinSaveAction"));
    menu.addSeparator();

    QAction* excludeAction = menu.addAction(tr("录制中隐藏贴图"));
    excludeAction->setObjectName(QStringLiteral("pinExcludeCaptureAction"));
    excludeAction->setCheckable(true);
    excludeAction->setChecked(m_excludedFromCapture);
    connect(excludeAction, &QAction::toggled, this,
            &HydrocapScreenshotPin::setExcludedFromCapture);

    QMenu* opacityMenu = menu.addMenu(tr("透明度"));
    for (const int percent : {100, 85, 65, 40}) {
        QAction* level = opacityMenu->addAction(tr("%1%").arg(percent));
        level->setCheckable(true);
        level->setChecked(qRound(windowOpacity() * 100.0) == percent);
        connect(level, &QAction::triggered, this,
                [this, percent] { setWindowOpacity(percent / 100.0); });
    }

    QAction* resetZoom = menu.addAction(tr("还原 100% 大小"), this,
                                        [this] { setZoomFactor(1.0); });
    resetZoom->setObjectName(QStringLiteral("pinResetZoomAction"));
    menu.addSeparator();
    QAction* closeAction = menu.addAction(tr("关闭贴图"), this, &QWidget::close);
    closeAction->setObjectName(QStringLiteral("pinCloseAction"));

    menu.exec(event->globalPos());
}

void HydrocapScreenshotPin::closeEvent(QCloseEvent* event)
{
    emit closed(this);
    QWidget::closeEvent(event);
}

} // namespace hydrocap::gui
