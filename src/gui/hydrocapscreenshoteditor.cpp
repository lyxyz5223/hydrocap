#include "hydrocapscreenshoteditor.h"

#include "hydrocapannotation.h"
#include "hydrocaperrornotice.h"
#include "hydrocapfloatingbar.h"
#include "hydrocapiconbutton.h"
#include "hydrocapicons.h"
#include "hydrocapsegmentedbuttons.h"

#include <QApplication>
#include <QClipboard>
#include <QDir>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QKeySequence>
#include <QMouseEvent>
#include <QPainter>
#include <QScreen>
#include <QShowEvent>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

#include <algorithm>
#include <utility>

namespace hydrocap::gui {
namespace {

QPushButton* tool(QWidget* parent, HydrocapIcon glyph, const QString& label)
{
    auto* button = new HydrocapIconButton(
        parent, HydrocapFloatingSurface::kButtonSize, HydrocapFloatingSurface::kGlyphSize);
    button->setIcon(icon(glyph, HydrocapFloatingSurface::iconColor()));
    button->setToolTip(label);
    button->setAccessibleName(label);
    button->setAutoDefault(false);
    return button;
}

constexpr int handleSize = 8;
constexpr int minimumSelection = 8;

} // namespace

HydrocapScreenshotEditor::HydrocapScreenshotEditor(QScreen& screen, QImage desktop, QString directory,
                                               std::function<HydrocapGrabbedFrame()> pickWindow,
                                               std::function<QRect()> currentTarget,
                                               std::function<HydrocapGrabbedFrame()> currentFrame)
    : QDialog(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint)
    , m_desktop(std::move(desktop))
    , m_directory(std::move(directory))
    , m_pickWindow(std::move(pickWindow))
    , m_currentTarget(std::move(currentTarget))
    , m_currentFrame(std::move(currentFrame))
{
    setObjectName(QStringLiteral("independentScreenshotEditor"));
    setAccessibleName(tr("独立截图"));
    setAttribute(Qt::WA_QuitOnClose, false);
    setMouseTracking(true);
    setGeometry(screen.geometry());

    auto* modeBar = new HydrocapFloatingSurface(this);
    modeBar->setObjectName(QStringLiteral("screenshotModeBar"));
    auto* modes = new QHBoxLayout(modeBar);
    HydrocapFloatingSurface::configureRow(modes);
    m_fullMode = tool(modeBar, HydrocapIcon::Monitor, tr("全屏截图"));
    m_regionMode = tool(modeBar, HydrocapIcon::Crop, tr("区域截图"));
    m_windowMode = tool(modeBar, HydrocapIcon::AppWindow, tr("窗口截图"));
    m_currentConfigMode = tool(modeBar, HydrocapIcon::Settings, tr("使用当前配置截图"));
    m_fullMode->setObjectName(QStringLiteral("screenshotFullMode"));
    m_regionMode->setObjectName(QStringLiteral("screenshotRegionMode"));
    m_windowMode->setObjectName(QStringLiteral("screenshotWindowMode"));
    m_currentConfigMode->setObjectName(QStringLiteral("screenshotCurrentConfigMode"));
    modes->addWidget(new HydrocapSegmentedButtons(
        modeBar, {m_fullMode, m_regionMode, m_windowMode, m_currentConfigMode},
        HydrocapSegmentedButtons::Mode::Exclusive));
    auto* close = tool(modeBar, HydrocapIcon::Close, tr("关闭截图"));
    modes->addWidget(close);
    modeBar->adjustSize();
    modeBar->move((width() - modeBar->width()) / 2, 16);
    // A full-screen export uses the backing image, so controls are never part of the saved pixels.
    connect(m_fullMode, &QPushButton::clicked, this, [this] { selectMode(true); });
    connect(m_regionMode, &QPushButton::clicked, this, [this] { selectMode(false); });
    connect(m_windowMode, &QPushButton::clicked, this, [this] { selectWindow(); });
    connect(m_currentConfigMode, &QPushButton::clicked, this, [this] { selectCurrentConfig(); });
    connect(close, &QPushButton::clicked, this, &QDialog::reject);

    m_editBar = new HydrocapFloatingSurface(this);
    m_editBar->setObjectName(QStringLiteral("screenshotEditBar"));
    auto* edits = new QHBoxLayout(m_editBar);
    HydrocapFloatingSurface::configureRow(edits);
    m_drawButton = tool(m_editBar, HydrocapIcon::Pen, tr("绘图工具"));
    m_drawButton->setCheckable(true);
    auto* copy = tool(m_editBar, HydrocapIcon::Copy, tr("复制截图"));
    auto* save = tool(m_editBar, HydrocapIcon::Download, tr("保存为 PNG"));
    m_drawButton->setObjectName(QStringLiteral("screenshotPen"));
    copy->setObjectName(QStringLiteral("screenshotCopy"));
    save->setObjectName(QStringLiteral("screenshotSave"));
    edits->addWidget(new HydrocapSegmentedButtons(m_editBar, {m_drawButton, copy, save}));
    m_editBar->adjustSize();

    m_drawingCanvas = new HydrocapAnnotationOverlay(this);
    m_drawingCanvas->setObjectName(QStringLiteral("screenshotDrawingCanvas"));
    m_drawingCanvas->setColor(QColor(225, 45, 59));
    m_drawingCanvas->hide();
    m_drawingToolbar = new HydrocapAnnotationToolbar(this);
    m_drawingToolbar->setObjectName(QStringLiteral("screenshotDrawingToolbar"));
    m_drawingToolbar->bindCanvas(*m_drawingCanvas);
    connect(m_drawButton, &QPushButton::toggled, this, [this](bool enabled) {
        if (enabled) {
            m_drawingCanvas->begin();
        } else {
            m_drawingCanvas->end();
        }
        updateSelection();
    });
    connect(m_drawingToolbar, &HydrocapAnnotationToolbar::closeRequested, this,
            [this] { m_drawButton->setChecked(false); });
    connect(m_drawingCanvas, &HydrocapAnnotationOverlay::strokesChanged, this, [this] { update(m_selection); });
    connect(copy, &QPushButton::clicked, this, &HydrocapScreenshotEditor::copySelection);
    connect(save, &QPushButton::clicked, this, &HydrocapScreenshotEditor::saveSelection);

    m_regionMode->setChecked(true);
    selectMode(false);
}

void HydrocapScreenshotEditor::showEvent(QShowEvent* event)
{
    QDialog::showEvent(event);
#ifdef Q_OS_WIN
    // 这个界面会显示上一次的截屏并覆盖整个屏幕。"使用当前配置截图"要重新抓一次屏幕，
    // 若不把自身排除出捕获，抓到的就是带暗色遮罩和工具栏的截图界面本身。
    const HWND handle = reinterpret_cast<HWND>(winId());
    if (handle != nullptr) {
        (void)SetWindowDisplayAffinity(handle, WDA_EXCLUDEFROMCAPTURE);
    }
#endif
}

void HydrocapScreenshotEditor::copySelection()
{
    if (m_selecting || m_selection.width() < minimumSelection || m_selection.height() < minimumSelection) {
        return;
    }
    const QImage image = editedImage();
    if (image.isNull()) {
        return;
    }
    QApplication::clipboard()->setImage(image);
    accept();
}

void HydrocapScreenshotEditor::saveSelection()
{
    const QString error = QDir().mkpath(m_directory)
        ? saveFrameAsPng(editedImage(), defaultScreenshotPath(m_directory))
        : tr("无法创建保存目录：%1").arg(QDir::toNativeSeparators(m_directory));
    if (error.isEmpty()) {
        accept();
    } else {
        showErrorNotice(this, tr("截图保存失败"), error);
    }
}

void HydrocapScreenshotEditor::selectMode(bool fullScreen)
{
    auto* mode = fullScreen ? m_fullMode : m_regionMode;
    if (m_activeMode == mode) {
        return;
    }
    m_activeMode = mode;
    m_image = m_desktop;
    m_imageRect = rect();
    m_selection = fullScreen ? m_imageRect : QRect();
    resetDrawing();
    updateSelection();
}

void HydrocapScreenshotEditor::selectWindow()
{
    hide();
    auto grabbed = m_pickWindow();
    show();
    raise();
    activateWindow();
    if (grabbed.image.isNull()) {
        m_activeMode->setChecked(true);
        if (!grabbed.error.isEmpty()) {
            showErrorNotice(this, tr("窗口截图失败"), grabbed.error);
        }
        return;
    }
    m_activeMode = m_windowMode;
    m_image = std::move(grabbed.image);
    const QRect local = grabbed.screenRect.translated(-geometry().topLeft());
    if (!local.isEmpty() && local.width() >= minimumSelection
        && local.height() >= minimumSelection && rect().contains(local)) {
        // 窗口截图沿用被选窗口在屏幕上的真实位置，框选区域与窗口重合；只有拿不到
        // 窗口位置（或窗口在当前屏幕外/被裁切）时才退回居中适配显示。
        m_imageRect = local;
    } else {
        const QSize room = (size() - QSize(48, 134)).expandedTo(QSize(1, 1));
        const QSize display = m_image.size().scaled(room, Qt::KeepAspectRatio).boundedTo(m_image.size());
        m_imageRect = QRect(QPoint((width() - display.width()) / 2,
                                   (height() - display.height()) / 2),
                            display);
    }
    m_selection = m_imageRect;
    resetDrawing();
    updateSelection();
}

void HydrocapScreenshotEditor::selectCurrentConfig()
{
    if (m_activeMode == m_currentConfigMode) {
        return;
    }
    m_activeMode = m_currentConfigMode;
    m_image = m_desktop;
    m_imageRect = rect();
    m_selection = QRect();
    resetDrawing();
    if (m_currentTarget) {
        const QRect target = m_currentTarget();
        if (!target.isEmpty()) {
            const QRect local(target.topLeft() - geometry().topLeft(), target.size());
            const QRect clipped = local.intersected(rect());
            if (clipped.width() >= minimumSelection && clipped.height() >= minimumSelection) {
                if (m_currentFrame) {
                    // 用当前配置的合成画面（含图层）作为源图；抓取失败时保留桌面原图并提示。
                    auto grabbed = m_currentFrame();
                    if (!grabbed.image.isNull()) {
                        m_image = std::move(grabbed.image);
                        m_imageRect = clipped;
                        m_selection = clipped;
                        updateSelection();
                        return;
                    }
                    if (!grabbed.error.isEmpty()) {
                        showErrorNotice(this, tr("截图失败"), grabbed.error);
                    }
                }
                m_selection = clipped;
            }
        }
    }
    updateSelection();
}

void HydrocapScreenshotEditor::updateSelection()
{
    const bool valid = m_selection.width() >= minimumSelection && m_selection.height() >= minimumSelection;
    const bool showActions = valid && !m_selecting;
    const bool showDrawing = showActions && m_drawingCanvas->active();
    m_drawingCanvas->resize(m_imageRect.size());
    m_editBar->setVisible(showActions);
    m_drawingToolbar->setVisible(showDrawing);
    if (showActions) {
        constexpr int spacing = 6;
        const auto rightAligned = [&](const QWidget* toolbar) {
            return std::clamp(m_selection.right() - toolbar->width() + 1, 0,
                              std::max(0, width() - toolbar->width()));
        };
        const int below = m_selection.bottom() + 10;
        const int barsHeight = m_editBar->height() + (showDrawing ? m_drawingToolbar->height() + spacing : 0);
        const int y = below + barsHeight <= height() ? below : std::max(0, m_selection.bottom() - barsHeight - 8);
        m_editBar->move(rightAligned(m_editBar), y);
        m_editBar->raise();
        if (showDrawing) {
            m_drawingToolbar->move(rightAligned(m_drawingToolbar), y + m_editBar->height() + spacing);
            m_drawingToolbar->raise();
        }
    }
    update();
}

void HydrocapScreenshotEditor::resetDrawing()
{
    m_drawButton->setChecked(false);
    m_drawingCanvas->reset();
}

void HydrocapScreenshotEditor::paintEvent(QPaintEvent*)
{
    QPainter painter(this);
    painter.fillRect(rect(), Qt::black);
    painter.drawImage(rect(), m_desktop);
    if (m_windowMode->isChecked() || m_currentConfigMode->isChecked()) {
        painter.drawImage(m_imageRect, m_image);
    }
    painter.fillRect(rect(), QColor(0, 0, 0, 115));
    if (m_selection.isEmpty()) {
        return;
    }
    painter.save();
    painter.setClipRect(m_selection);
    painter.drawImage(m_imageRect, m_image);
    if (m_drawing || m_drawingCanvas->hasStrokes()) {
        painter.translate(m_imageRect.topLeft());
        m_drawingCanvas->paintDrawing(painter);
    }
    painter.restore();

    const auto accent = palette().highlight();
    painter.setPen(QPen(accent, 1));
    painter.drawRect(m_selection.adjusted(0, 0, -1, -1));
    if (!m_selecting) {
        const QPoint center = m_selection.center();
        const QList<QPoint> handles{m_selection.topLeft(), {center.x(), m_selection.top()},
            m_selection.topRight(), {m_selection.left(), center.y()}, {m_selection.right(), center.y()},
            m_selection.bottomLeft(), {center.x(), m_selection.bottom()}, m_selection.bottomRight()};
        for (const auto& point : handles) {
            painter.fillRect(QRect(point - QPoint(handleSize / 2, handleSize / 2),
                                   QSize(handleSize, handleSize)), accent);
        }
    }
}

QImage HydrocapScreenshotEditor::editedImage() const
{
    const qreal sx = qreal(m_image.width()) / m_imageRect.width();
    const qreal sy = qreal(m_image.height()) / m_imageRect.height();
    const QRect local = m_selection.translated(-m_imageRect.topLeft());
    const QRect pixels(qRound(local.x() * sx), qRound(local.y() * sy),
                       qRound((local.right() + 1) * sx) - qRound(local.x() * sx),
                       qRound((local.bottom() + 1) * sy) - qRound(local.y() * sy));
    QImage result = m_image.copy(pixels);
    result.setDevicePixelRatio(1);
    QPainter painter(&result);
    painter.translate(-pixels.x(), -pixels.y());
    painter.scale(sx, sy);
    paintAnnotationStrokes(painter, m_imageRect.size(), m_drawingCanvas->snapshot());
    painter.end();
    return result;
}

Qt::Edges HydrocapScreenshotEditor::selectionEdges(QPoint position) const
{
    const int margin = handleSize / 2 + 2;
    if (m_selection.isEmpty() || !m_selection.adjusted(-margin, -margin, margin, margin).contains(position)) {
        return {};
    }
    Qt::Edges edges;
    if (qAbs(position.x() - m_selection.left()) <= margin) edges |= Qt::LeftEdge;
    else if (qAbs(position.x() - m_selection.right()) <= margin) edges |= Qt::RightEdge;
    if (qAbs(position.y() - m_selection.top()) <= margin) edges |= Qt::TopEdge;
    else if (qAbs(position.y() - m_selection.bottom()) <= margin) edges |= Qt::BottomEdge;
    return edges;
}

void HydrocapScreenshotEditor::mousePressEvent(QMouseEvent* event)
{
    if (event->button() != Qt::LeftButton) {
        return;
    }
    m_dragStart = event->position().toPoint();
    m_resizeEdges = selectionEdges(m_dragStart);
    m_dragSelection = m_selection;
    m_drawing = !m_resizeEdges && m_drawingCanvas->active() && m_selection.contains(m_dragStart);
    m_moving = !m_resizeEdges && !m_drawing && m_selection.contains(m_dragStart);
    m_selecting = !m_resizeEdges && !m_selection.contains(m_dragStart) && m_imageRect.contains(m_dragStart);
    m_dragging = m_resizeEdges || m_moving || m_drawing || m_selecting;
    if (m_drawing) {
        m_drawingCanvas->startStroke(event->position() - m_imageRect.topLeft());
    } else if (m_selecting) {
        m_selection = QRect(m_dragStart, m_dragStart);
    }
    updateSelection();
}

void HydrocapScreenshotEditor::mouseMoveEvent(QMouseEvent* event)
{
    const QPoint position = event->position().toPoint();
    if (!m_dragging) {
        const auto edges = selectionEdges(position);
        const bool horizontal = edges.testFlag(Qt::LeftEdge) || edges.testFlag(Qt::RightEdge);
        const bool vertical = edges.testFlag(Qt::TopEdge) || edges.testFlag(Qt::BottomEdge);
        if (horizontal && vertical) {
            setCursor(edges.testFlag(Qt::LeftEdge) == edges.testFlag(Qt::TopEdge)
                          ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor);
        } else if (horizontal) {
            setCursor(Qt::SizeHorCursor);
        } else if (vertical) {
            setCursor(Qt::SizeVerCursor);
        } else if (m_selection.contains(position) && !m_drawingCanvas->active()) {
            setCursor(Qt::SizeAllCursor);
        } else if (m_selection.contains(position) && m_drawingCanvas->active()) {
            setCursor(m_drawingCanvas->cursor());
        } else {
            setCursor(Qt::CrossCursor);
        }
        return;
    }
    if (m_selecting) {
        m_selection = QRect(m_dragStart, position).normalized().intersected(m_imageRect);
    } else if (m_drawing) {
        m_drawingCanvas->extendStroke(event->position() - m_imageRect.topLeft());
        update(m_selection);
        return;
    } else if (m_moving) {
        QRect moved = m_dragSelection.translated(position - m_dragStart);
        if (moved.left() < m_imageRect.left()) moved.moveLeft(m_imageRect.left());
        if (moved.right() > m_imageRect.right()) moved.moveRight(m_imageRect.right());
        if (moved.top() < m_imageRect.top()) moved.moveTop(m_imageRect.top());
        if (moved.bottom() > m_imageRect.bottom()) moved.moveBottom(m_imageRect.bottom());
        m_selection = moved;
    } else {
        const QPoint delta = position - m_dragStart;
        const QRect original = m_dragSelection;
        if (m_resizeEdges.testFlag(Qt::LeftEdge)) {
            m_selection.setLeft(std::clamp(original.left() + delta.x(), m_imageRect.left(),
                                           original.right() - minimumSelection + 1));
        }
        if (m_resizeEdges.testFlag(Qt::RightEdge)) {
            m_selection.setRight(std::clamp(original.right() + delta.x(),
                                            original.left() + minimumSelection - 1, m_imageRect.right()));
        }
        if (m_resizeEdges.testFlag(Qt::TopEdge)) {
            m_selection.setTop(std::clamp(original.top() + delta.y(), m_imageRect.top(),
                                          original.bottom() - minimumSelection + 1));
        }
        if (m_resizeEdges.testFlag(Qt::BottomEdge)) {
            m_selection.setBottom(std::clamp(original.bottom() + delta.y(),
                                             original.top() + minimumSelection - 1, m_imageRect.bottom()));
        }
    }
    updateSelection();
}

void HydrocapScreenshotEditor::mouseReleaseEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton && m_dragging) {
        if (m_drawing) {
            m_drawingCanvas->finishStroke(event->position() - m_imageRect.topLeft());
        } else {
            mouseMoveEvent(event);
        }
        m_dragging = m_selecting = m_moving = m_drawing = false;
        if (m_selection.width() < minimumSelection || m_selection.height() < minimumSelection) {
            m_selection = {};
        }
        updateSelection();
    }
}

void HydrocapScreenshotEditor::keyPressEvent(QKeyEvent* event)
{
    const bool enter = (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter)
        && (event->modifiers() & ~Qt::KeypadModifier) == Qt::NoModifier;
    if (enter || event->matches(QKeySequence::Copy)) {
        event->accept();
        copySelection();
        return;
    }
    if (event->matches(QKeySequence::Save)) {
        saveSelection();
        return;
    }
    QDialog::keyPressEvent(event);
}

} // namespace hydrocap::gui
