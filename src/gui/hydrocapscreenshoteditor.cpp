#include "hydrocapscreenshoteditor.h"

#include "hydrocapannotation.h"
#include "hydrocaperrornotice.h"
#include "hydrocapfloatingbar.h"
#include "hydrocapiconbutton.h"
#include "hydrocapicons.h"
#include "hydrocapscreengeometry.h"
#include "hydrocapsegmentedbuttons.h"
#include "hydrocapwindowcandidates.h"

#include <QApplication>
#include <QClipboard>
#include <QDir>
#include <QFontMetrics>
#include <QGuiApplication>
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
    button->setDefault(false);
    return button;
}

constexpr int g_handleSize = 8;
constexpr int g_minimumSelection = 8;
constexpr int g_magnifierRadius = 5;
constexpr int g_magnifierZoom = 12;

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
    m_pinButton = tool(m_editBar, HydrocapIcon::Expand, tr("置顶贴图"));
    auto* copy = tool(m_editBar, HydrocapIcon::Copy, tr("复制截图"));
    auto* save = tool(m_editBar, HydrocapIcon::Download, tr("保存为 PNG"));
    m_drawButton->setObjectName(QStringLiteral("screenshotPen"));
    m_pinButton->setObjectName(QStringLiteral("screenshotPin"));
    copy->setObjectName(QStringLiteral("screenshotCopy"));
    save->setObjectName(QStringLiteral("screenshotSave"));
    edits->addWidget(new HydrocapSegmentedButtons(m_editBar, {m_drawButton, m_pinButton, copy, save}));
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
    connect(m_pinButton, &QPushButton::clicked, this, &HydrocapScreenshotEditor::pinSelection);
    connect(copy, &QPushButton::clicked, this, &HydrocapScreenshotEditor::copySelection);
    connect(save, &QPushButton::clicked, this, &HydrocapScreenshotEditor::saveSelection);

    refreshWindowSnapRects();
    m_regionMode->setChecked(true);
    selectMode(false);
}

void HydrocapScreenshotEditor::setWindowSnapRects(QList<QRect> rects)
{
    m_windowSnapRects = std::move(rects);
    updateHoverSnap(m_cursorPos);
    update();
}

void HydrocapScreenshotEditor::refreshWindowSnapRects()
{
    m_windowSnapRects.clear();
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() != QStringLiteral("windows")) {
        return;
    }
    const auto maps = screenMaps();
    const auto candidates = enumerateWindowCandidates();
    for (const auto& candidate : candidates) {
        if (candidate.minimized || candidate.physicalRect.isEmpty()) {
            continue;
        }
        const QRect logical = physicalToLogical(candidate.physicalRect, maps);
        const QRect local = logical.translated(-geometry().topLeft()).intersected(rect());
        if (local.width() >= g_minimumSelection && local.height() >= g_minimumSelection) {
            m_windowSnapRects.append(local);
        }
    }
#endif
}

void HydrocapScreenshotEditor::updateHoverSnap(QPoint position)
{
    m_hoverRect = {};
    if (m_activeMode != m_regionMode || !m_selection.isEmpty() || m_dragging
        || !rect().contains(position)) {
        return;
    }
    for (const QRect& candidate : m_windowSnapRects) {
        if (candidate.contains(position)) {
            m_hoverRect = candidate;
            return;
        }
    }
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

void HydrocapScreenshotEditor::pinSelection()
{
    if (m_selecting || m_selection.width() < g_minimumSelection
        || m_selection.height() < g_minimumSelection) {
        return;
    }
    const QImage image = editedImage();
    if (image.isNull()) {
        return;
    }
    const QRect globalRect(geometry().topLeft() + m_selection.topLeft(), m_selection.size());
    emit pinRequested(image, globalRect);
    accept();
}

void HydrocapScreenshotEditor::copySelection()
{
    if (m_selecting || m_selection.width() < g_minimumSelection
        || m_selection.height() < g_minimumSelection) {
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
    if (m_selecting || m_selection.width() < g_minimumSelection
        || m_selection.height() < g_minimumSelection) {
        return;
    }
    const QImage image = editedImage();
    if (image.isNull()) {
        return;
    }
    const QString error = QDir().mkpath(m_directory)
        ? saveFrameAsPng(image, defaultScreenshotPath(m_directory))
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
    m_hoverRect = {};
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
    if (!local.isEmpty() && local.width() >= g_minimumSelection
        && local.height() >= g_minimumSelection && rect().contains(local)) {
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
    m_hoverRect = {};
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
    m_hoverRect = {};
    resetDrawing();
    if (m_currentTarget) {
        const QRect target = m_currentTarget();
        if (!target.isEmpty()) {
            const QRect local(target.topLeft() - geometry().topLeft(), target.size());
            const QRect clipped = local.intersected(rect());
            if (clipped.width() >= g_minimumSelection && clipped.height() >= g_minimumSelection) {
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
    const bool valid =
        m_selection.width() >= g_minimumSelection && m_selection.height() >= g_minimumSelection;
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

QPoint HydrocapScreenshotEditor::imagePixelAt(QPoint position) const
{
    if (m_image.isNull() || m_imageRect.isEmpty()) {
        return QPoint(-1, -1);
    }
    const qreal sx = qreal(m_image.width()) / qreal(m_imageRect.width());
    const qreal sy = qreal(m_image.height()) / qreal(m_imageRect.height());
    const int px = std::clamp(qRound((position.x() - m_imageRect.x()) * sx), 0, m_image.width() - 1);
    const int py = std::clamp(qRound((position.y() - m_imageRect.y()) * sy), 0, m_image.height() - 1);
    return QPoint(px, py);
}

QString HydrocapScreenshotEditor::hoveredColorHex() const
{
    if (!rect().contains(m_cursorPos) || m_image.isNull()) {
        return {};
    }
    const QPoint pixel = imagePixelAt(m_cursorPos);
    if (pixel.x() < 0 || pixel.y() < 0) {
        return {};
    }
    return m_image.pixelColor(pixel).name(QColor::HexRgb).toUpper();
}

void HydrocapScreenshotEditor::drawSizeBadge(QPainter& painter) const
{
    if (m_selection.isEmpty() || m_imageRect.isEmpty() || m_image.isNull()) {
        return;
    }
    const qreal sx = qreal(m_image.width()) / qreal(m_imageRect.width());
    const qreal sy = qreal(m_image.height()) / qreal(m_imageRect.height());
    const int physW = std::max(1, qRound(m_selection.width() * sx));
    const int physH = std::max(1, qRound(m_selection.height() * sy));
    const QString label = QStringLiteral("%1 × %2").arg(physW).arg(physH);

    QFont badgeFont = painter.font();
    badgeFont.setPixelSize(12);
    badgeFont.setBold(true);
    painter.save();
    painter.setFont(badgeFont);
    const QFontMetrics fm(badgeFont);
    const QSize textSize = fm.size(Qt::TextSingleLine, label);
    const QSize pillSize(textSize.width() + 14, textSize.height() + 8);
    int bx = std::clamp(m_selection.left(), 4, std::max(4, width() - pillSize.width() - 4));
    int by = m_selection.top() - pillSize.height() - 6;
    if (by < 4) {
        by = m_selection.top() + 6;
    }
    const QRect pill(bx, by, pillSize.width(), pillSize.height());
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(15, 23, 42, 220));
    painter.drawRoundedRect(pill, 4, 4);
    painter.setPen(QColor(248, 250, 252));
    painter.drawText(pill, Qt::AlignCenter, label);
    painter.restore();
}

void HydrocapScreenshotEditor::drawMagnifier(QPainter& painter) const
{
    if (!rect().contains(m_cursorPos) || m_image.isNull()) {
        return;
    }
    if (!m_selection.isEmpty() && !m_selecting && !m_resizeEdges) {
        return;
    }
    const QPoint centerPx = imagePixelAt(m_cursorPos);
    if (centerPx.x() < 0 || centerPx.y() < 0) {
        return;
    }
    constexpr int gridCells = g_magnifierRadius * 2 + 1;
    constexpr int gridPixels = gridCells * g_magnifierZoom;
    constexpr int infoHeight = 46;
    const QSize boxSize(gridPixels + 2, gridPixels + infoHeight + 2);

    int mx = m_cursorPos.x() + 20;
    int my = m_cursorPos.y() + 20;
    if (mx + boxSize.width() > width() - 6) {
        mx = m_cursorPos.x() - boxSize.width() - 20;
    }
    if (my + boxSize.height() > height() - 6) {
        my = m_cursorPos.y() - boxSize.height() - 20;
    }
    mx = std::clamp(mx, 6, std::max(6, width() - boxSize.width() - 6));
    my = std::clamp(my, 6, std::max(6, height() - boxSize.height() - 6));

    const QRect boxRect(mx, my, boxSize.width(), boxSize.height());
    const QRect gridRect(mx + 1, my + 1, gridPixels, gridPixels);
    const QColor accent = palette().highlight().color();

    painter.save();
    painter.setPen(QPen(QColor(255, 255, 255, 190), 1));
    painter.setBrush(QColor(15, 23, 42, 235));
    painter.drawRect(boxRect);

    for (int dy = -g_magnifierRadius; dy <= g_magnifierRadius; ++dy) {
        for (int dx = -g_magnifierRadius; dx <= g_magnifierRadius; ++dx) {
            const int sx = centerPx.x() + dx;
            const int sy = centerPx.y() + dy;
            const QColor c = (sx >= 0 && sx < m_image.width() && sy >= 0 && sy < m_image.height())
                ? m_image.pixelColor(sx, sy)
                : QColor(0, 0, 0);
            const QRect cell(gridRect.left() + (dx + g_magnifierRadius) * g_magnifierZoom,
                             gridRect.top() + (dy + g_magnifierRadius) * g_magnifierZoom,
                             g_magnifierZoom, g_magnifierZoom);
            painter.fillRect(cell, c);
        }
    }

    painter.setPen(QPen(QColor(255, 255, 255, 45), 1));
    for (int i = 1; i < gridCells; ++i) {
        const int gx = gridRect.left() + i * g_magnifierZoom;
        const int gy = gridRect.top() + i * g_magnifierZoom;
        painter.drawLine(gx, gridRect.top(), gx, gridRect.bottom());
        painter.drawLine(gridRect.left(), gy, gridRect.right(), gy);
    }

    const QRect centerCell(gridRect.left() + g_magnifierRadius * g_magnifierZoom,
                           gridRect.top() + g_magnifierRadius * g_magnifierZoom,
                           g_magnifierZoom, g_magnifierZoom);
    painter.setPen(QPen(accent, 2));
    painter.setBrush(Qt::NoBrush);
    painter.drawRect(centerCell);

    const QColor picked = m_image.pixelColor(centerPx);
    const QString rgbLine = QStringLiteral("RGB(%1,%2,%3)")
                                .arg(picked.red())
                                .arg(picked.green())
                                .arg(picked.blue());
    const QString hexLine = m_colorCopiedFeedback
        ? tr("已复制 %1").arg(picked.name(QColor::HexRgb).toUpper())
        : tr("%1  按 C 复制").arg(picked.name(QColor::HexRgb).toUpper());

    QFont infoFont = painter.font();
    infoFont.setPixelSize(11);
    painter.setFont(infoFont);
    const QRect infoRect(mx + 6, gridRect.bottom() + 4, gridPixels - 10, infoHeight - 6);
    painter.setPen(QColor(226, 232, 240));
    painter.drawText(QRect(infoRect.left(), infoRect.top(), infoRect.width(), 18),
                     Qt::AlignLeft | Qt::AlignVCenter, rgbLine);
    painter.setPen(m_colorCopiedFeedback ? accent : QColor(148, 163, 184));
    painter.drawText(QRect(infoRect.left(), infoRect.top() + 18, infoRect.width(), 18),
                     Qt::AlignLeft | Qt::AlignVCenter, hexLine);
    painter.restore();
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

    const QColor accent = palette().highlight().color();
    if (m_selection.isEmpty()) {
        if (!m_hoverRect.isEmpty()) {
            painter.save();
            painter.setClipRect(m_hoverRect);
            painter.drawImage(m_imageRect, m_image);
            painter.restore();
            painter.setPen(QPen(accent, 2, Qt::DashLine));
            painter.drawRect(m_hoverRect.adjusted(1, 1, -1, -1));
        }
        drawMagnifier(painter);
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

    painter.setPen(QPen(accent, 1));
    painter.drawRect(m_selection.adjusted(0, 0, -1, -1));
    if (!m_selecting) {
        const QPoint center = m_selection.center();
        const QList<QPoint> handles{m_selection.topLeft(), {center.x(), m_selection.top()},
            m_selection.topRight(), {m_selection.left(), center.y()}, {m_selection.right(), center.y()},
            m_selection.bottomLeft(), {center.x(), m_selection.bottom()}, m_selection.bottomRight()};
        for (const auto& point : handles) {
            painter.fillRect(QRect(point - QPoint(g_handleSize / 2, g_handleSize / 2),
                                   QSize(g_handleSize, g_handleSize)), accent);
        }
    }
    drawSizeBadge(painter);
    drawMagnifier(painter);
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
    const int margin = g_handleSize / 2 + 2;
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
    m_cursorPos = m_dragStart;
    m_colorCopiedFeedback = false;
    m_resizeEdges = selectionEdges(m_dragStart);
    m_dragSelection = m_selection;
    m_drawing = !m_resizeEdges && m_drawingCanvas->active() && m_selection.contains(m_dragStart);
    m_moving = !m_resizeEdges && !m_drawing && m_selection.contains(m_dragStart);
    m_selecting = !m_resizeEdges && !m_selection.contains(m_dragStart) && m_imageRect.contains(m_dragStart);
    m_snapCandidate = m_selecting && !m_hoverRect.isEmpty();
    m_dragging = m_resizeEdges || m_moving || m_drawing || m_selecting;
    if (m_drawing) {
        m_drawingCanvas->startStroke(event->position() - m_imageRect.topLeft());
    } else if (m_selecting && !m_snapCandidate) {
        m_selection = QRect(m_dragStart, m_dragStart);
    }
    updateSelection();
}

void HydrocapScreenshotEditor::mouseMoveEvent(QMouseEvent* event)
{
    const QPoint position = event->position().toPoint();
    m_cursorPos = position;
    m_colorCopiedFeedback = false;
    if (!m_dragging) {
        updateHoverSnap(position);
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
        update();
        return;
    }
    if (m_selecting) {
        if (m_snapCandidate && (position - m_dragStart).manhattanLength() >= 4) {
            m_snapCandidate = false;
        }
        if (!m_snapCandidate) {
            m_selection = QRect(m_dragStart, position).normalized().intersected(m_imageRect);
        }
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
                                           original.right() - g_minimumSelection + 1));
        }
        if (m_resizeEdges.testFlag(Qt::RightEdge)) {
            m_selection.setRight(std::clamp(original.right() + delta.x(),
                                            original.left() + g_minimumSelection - 1, m_imageRect.right()));
        }
        if (m_resizeEdges.testFlag(Qt::TopEdge)) {
            m_selection.setTop(std::clamp(original.top() + delta.y(), m_imageRect.top(),
                                          original.bottom() - g_minimumSelection + 1));
        }
        if (m_resizeEdges.testFlag(Qt::BottomEdge)) {
            m_selection.setBottom(std::clamp(original.bottom() + delta.y(),
                                             original.top() + g_minimumSelection - 1, m_imageRect.bottom()));
        }
    }
    updateSelection();
}

void HydrocapScreenshotEditor::mouseReleaseEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton && m_dragging) {
        if (m_drawing) {
            m_drawingCanvas->finishStroke(event->position() - m_imageRect.topLeft());
        } else if (m_snapCandidate && !m_hoverRect.isEmpty()) {
            m_selection = m_hoverRect;
            m_hoverRect = {};
        } else {
            mouseMoveEvent(event);
        }
        m_dragging = m_selecting = m_moving = m_drawing = m_snapCandidate = false;
        m_resizeEdges = {};
        if (m_selection.width() < g_minimumSelection || m_selection.height() < g_minimumSelection) {
            m_selection = {};
        }
        updateSelection();
    }
}

void HydrocapScreenshotEditor::keyPressEvent(QKeyEvent* event)
{
    if (QApplication::activeModalWidget() != nullptr && QApplication::activeModalWidget() != this) {
        QDialog::keyPressEvent(event);
        return;
    }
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
    if (event->matches(QKeySequence::Undo)) {
        if (m_drawingCanvas->hasStrokes()) {
            m_drawingCanvas->undo();
            update(m_selection);
        }
        return;
    }
    if (event->modifiers() == Qt::NoModifier && event->key() == Qt::Key_C) {
        const QString hex = hoveredColorHex();
        if (!hex.isEmpty()) {
            QApplication::clipboard()->setText(hex);
            m_colorCopiedFeedback = true;
            update();
            return;
        }
    }
    QDialog::keyPressEvent(event);
}

} // namespace hydrocap::gui
