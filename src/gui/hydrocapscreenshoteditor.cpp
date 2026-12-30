#include "hydrocapscreenshoteditor.h"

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
#include <QFont>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPixmap>
#include <QPolygonF>
#include <QScreen>
#include <QShowEvent>
#include <QToolButton>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

#include <algorithm>
#include <cmath>
#include <utility>

namespace hydrocap::gui {
namespace {

QPushButton* tool(QWidget* parent, const QIcon& glyphIcon, const QString& label)
{
    auto* button = new HydrocapIconButton(
        parent, HydrocapFloatingSurface::kButtonSize, HydrocapFloatingSurface::kGlyphSize);
    button->setIcon(glyphIcon);
    button->setToolTip(label);
    button->setAccessibleName(label);
    button->setAutoDefault(false);
    button->setDefault(false);
    return button;
}

QPushButton* tool(QWidget* parent, HydrocapIcon glyph, const QString& label)
{
    return tool(parent, icon(glyph, HydrocapFloatingSurface::iconColor()), label);
}

/** @brief 用矢量画笔动态生成工程未收录的紧凑图标（圆/马赛克/文字/重做/贴图）。 */
QIcon makeVectorGlyph(const std::function<void(QPainter&, const QColor&)>& draw)
{
    constexpr int size = 24;
    QPixmap pixmap(size * 2, size * 2);
    pixmap.setDevicePixelRatio(2.0);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing, true);
    draw(painter, HydrocapFloatingSurface::iconColor());
    painter.end();
    return QIcon(pixmap);
}

QIcon ellipseGlyph()
{
    return makeVectorGlyph([](QPainter& painter, const QColor& color) {
        painter.setPen(QPen(color, 2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.setBrush(Qt::NoBrush);
        painter.drawEllipse(QRectF(4.0, 5.5, 16.0, 13.0));
    });
}

QIcon mosaicGlyph()
{
    return makeVectorGlyph([](QPainter& painter, const QColor& color) {
        painter.setPen(Qt::NoPen);
        const int cell = 4;
        for (int row = 0; row < 4; ++row) {
            for (int col = 0; col < 4; ++col) {
                QColor fill = color;
                fill.setAlpha((row + col) % 2 == 0 ? 235 : 85);
                painter.setBrush(fill);
                painter.drawRect(4 + col * cell, 4 + row * cell, cell, cell);
            }
        }
    });
}

QIcon textGlyph()
{
    return makeVectorGlyph([](QPainter& painter, const QColor& color) {
        painter.setPen(QPen(color, 2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.drawLine(QPointF(5.5, 6.0), QPointF(18.5, 6.0));
        painter.drawLine(QPointF(12.0, 6.0), QPointF(12.0, 18.5));
        painter.drawLine(QPointF(9.0, 18.5), QPointF(15.0, 18.5));
    });
}

QIcon redoGlyph()
{
    return makeVectorGlyph([](QPainter& painter, const QColor& color) {
        painter.setPen(QPen(color, 2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.setBrush(Qt::NoBrush);
        QPainterPath arc;
        arc.moveTo(19.0, 9.5);
        arc.cubicTo(15.5, 5.5, 8.0, 6.0, 6.0, 11.5);
        arc.cubicTo(4.5, 15.5, 7.5, 18.5, 12.0, 18.5);
        painter.drawPath(arc);
        painter.drawLine(QPointF(19.0, 9.5), QPointF(14.0, 9.5));
        painter.drawLine(QPointF(19.0, 9.5), QPointF(18.5, 4.5));
    });
}

QIcon pinGlyph()
{
    return makeVectorGlyph([](QPainter& painter, const QColor& color) {
        painter.setPen(QPen(color, 2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.drawLine(QPointF(9.0, 5.0), QPointF(15.0, 5.0));
        painter.drawLine(QPointF(10.0, 5.0), QPointF(8.5, 12.5));
        painter.drawLine(QPointF(14.0, 5.0), QPointF(15.5, 12.5));
        painter.drawLine(QPointF(7.0, 12.5), QPointF(17.0, 12.5));
        painter.drawLine(QPointF(12.0, 12.5), QPointF(12.0, 19.5));
    });
}

void drawArrowShape(QPainter& painter, const QPointF& start, const QPointF& end,
                    const QColor& color, int width)
{
    const QPointF delta = end - start;
    const double length = std::hypot(delta.x(), delta.y());
    if (length < 1.0) {
        return;
    }
    const double headLength = std::max(10.0, width * 4.2);
    const double headWidth = headLength * 0.58;
    const QPointF unit(delta.x() / length, delta.y() / length);
    const QPointF normal(-unit.y(), unit.x());
    const QPointF shaftEnd = end - unit * (headLength * 0.72);

    painter.setPen(QPen(color, width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    painter.drawLine(start, shaftEnd);

    QPolygonF head;
    head << end
         << (end - unit * headLength + normal * (headWidth * 0.5))
         << (end - unit * headLength - normal * (headWidth * 0.5));
    painter.setPen(Qt::NoPen);
    painter.setBrush(color);
    painter.drawPolygon(head);
}

void drawMosaicStroke(QPainter& painter, const QPainterPath& path, int strokeWidth,
                      const QImage& backingImage, const QRect& backingRect)
{
    if (backingImage.isNull() || backingRect.width() <= 0 || backingRect.height() <= 0) {
        return;
    }
    const int brushWidth = std::max(10, strokeWidth * 5);
    QPainterPathStroker stroker;
    stroker.setWidth(brushWidth);
    stroker.setCapStyle(Qt::RoundCap);
    stroker.setJoinStyle(Qt::RoundJoin);
    const QPainterPath clipShape = stroker.createStroke(path);
    const QRectF boundsF = clipShape.boundingRect();
    const QRect bounds = boundsF.toAlignedRect().intersected(backingRect);
    if (bounds.isEmpty()) {
        return;
    }

    const int block = std::max(6, strokeWidth * 3);
    const qreal sx = qreal(backingImage.width()) / backingRect.width();
    const qreal sy = qreal(backingImage.height()) / backingRect.height();

    painter.save();
    painter.setClipPath(clipShape, Qt::IntersectClip);
    painter.setPen(Qt::NoPen);

    const int startX = backingRect.left() + ((bounds.left() - backingRect.left()) / block) * block;
    const int startY = backingRect.top() + ((bounds.top() - backingRect.top()) / block) * block;
    for (int y = startY; y <= bounds.bottom(); y += block) {
        for (int x = startX; x <= bounds.right(); x += block) {
            const int sampleX = std::clamp(qRound((x + block / 2 - backingRect.left()) * sx),
                                           0, backingImage.width() - 1);
            const int sampleY = std::clamp(qRound((y + block / 2 - backingRect.top()) * sy),
                                           0, backingImage.height() - 1);
            painter.setBrush(backingImage.pixelColor(sampleX, sampleY));
            painter.drawRect(x, y, block, block);
        }
    }
    painter.restore();
}

constexpr int g_handleSize = 8;
constexpr int g_minimumSelection = 8;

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
    connect(m_fullMode, &QPushButton::clicked, this, [this] { selectMode(true); });
    connect(m_regionMode, &QPushButton::clicked, this, [this] { selectMode(false); });
    connect(m_windowMode, &QPushButton::clicked, this, [this] { selectWindow(); });
    connect(m_currentConfigMode, &QPushButton::clicked, this, [this] { selectCurrentConfig(); });
    connect(close, &QPushButton::clicked, this, &QDialog::reject);

    m_editBar = new HydrocapFloatingSurface(this);
    m_editBar->setObjectName(QStringLiteral("screenshotEditBar"));
    auto* edits = new QHBoxLayout(m_editBar);
    HydrocapFloatingSurface::configureRow(edits);

    m_rectTool = tool(m_editBar, HydrocapIcon::Rectangle, tr("矩形标注"));
    m_ellipseTool = tool(m_editBar, ellipseGlyph(), tr("椭圆标注"));
    m_arrowTool = tool(m_editBar, HydrocapIcon::Arrow, tr("箭头标注"));
    m_pen = tool(m_editBar, HydrocapIcon::Pen, tr("画笔"));
    m_highlighterTool = tool(m_editBar, HydrocapIcon::Highlighter, tr("荧光笔"));
    m_mosaicTool = tool(m_editBar, mosaicGlyph(), tr("马赛克"));
    m_textTool = tool(m_editBar, textGlyph(), tr("文字标注"));
    m_undo = tool(m_editBar, HydrocapIcon::Undo, tr("撤销（Ctrl+Z）"));
    m_redo = tool(m_editBar, redoGlyph(), tr("重做（Ctrl+Y）"));
    m_pin = tool(m_editBar, pinGlyph(), tr("贴图置顶"));
    auto* copy = tool(m_editBar, HydrocapIcon::Copy, tr("复制截图（Ctrl+C）"));
    auto* save = tool(m_editBar, HydrocapIcon::Download, tr("保存为 PNG（Ctrl+S）"));

    m_rectTool->setObjectName(QStringLiteral("screenshotRect"));
    m_ellipseTool->setObjectName(QStringLiteral("screenshotEllipse"));
    m_arrowTool->setObjectName(QStringLiteral("screenshotArrow"));
    m_pen->setObjectName(QStringLiteral("screenshotPen"));
    m_highlighterTool->setObjectName(QStringLiteral("screenshotHighlighter"));
    m_mosaicTool->setObjectName(QStringLiteral("screenshotMosaic"));
    m_textTool->setObjectName(QStringLiteral("screenshotText"));
    m_undo->setObjectName(QStringLiteral("screenshotUndo"));
    m_redo->setObjectName(QStringLiteral("screenshotRedo"));
    m_pin->setObjectName(QStringLiteral("screenshotPin"));
    copy->setObjectName(QStringLiteral("screenshotCopy"));
    save->setObjectName(QStringLiteral("screenshotSave"));

    for (auto* drawBtn : {m_rectTool, m_ellipseTool, m_arrowTool, m_pen,
                          m_highlighterTool, m_mosaicTool, m_textTool}) {
        drawBtn->setCheckable(true);
    }

    edits->addWidget(new HydrocapSegmentedButtons(
        m_editBar,
        {m_rectTool, m_ellipseTool, m_arrowTool, m_pen, m_highlighterTool, m_mosaicTool, m_textTool,
         m_undo, m_redo, m_pin, copy, save}));
    m_editBar->adjustSize();

    connect(m_rectTool, &QPushButton::clicked, this, [this](bool on) {
        setTool(on ? HydrocapScreenshotTool::Rectangle : HydrocapScreenshotTool::None);
    });
    connect(m_ellipseTool, &QPushButton::clicked, this, [this](bool on) {
        setTool(on ? HydrocapScreenshotTool::Ellipse : HydrocapScreenshotTool::None);
    });
    connect(m_arrowTool, &QPushButton::clicked, this, [this](bool on) {
        setTool(on ? HydrocapScreenshotTool::Arrow : HydrocapScreenshotTool::None);
    });
    connect(m_pen, &QPushButton::clicked, this, [this](bool on) {
        setTool(on ? HydrocapScreenshotTool::Pen : HydrocapScreenshotTool::None);
    });
    connect(m_highlighterTool, &QPushButton::clicked, this, [this](bool on) {
        setTool(on ? HydrocapScreenshotTool::Highlighter : HydrocapScreenshotTool::None);
    });
    connect(m_mosaicTool, &QPushButton::clicked, this, [this](bool on) {
        setTool(on ? HydrocapScreenshotTool::Mosaic : HydrocapScreenshotTool::None);
    });
    connect(m_textTool, &QPushButton::clicked, this, [this](bool on) {
        setTool(on ? HydrocapScreenshotTool::Text : HydrocapScreenshotTool::None);
    });
    connect(m_undo, &QPushButton::clicked, this, &HydrocapScreenshotEditor::undoLast);
    connect(m_redo, &QPushButton::clicked, this, &HydrocapScreenshotEditor::redoLast);
    connect(m_pin, &QPushButton::clicked, this, &HydrocapScreenshotEditor::pinSelection);
    connect(copy, &QPushButton::clicked, this, &HydrocapScreenshotEditor::copySelection);
    connect(save, &QPushButton::clicked, this, &HydrocapScreenshotEditor::saveSelection);

    // 二级样式条：颜色预设与线宽预设（使用 QToolButton 保持主工具栏纯图标按钮口径不变）。
    m_styleBar = new HydrocapFloatingSurface(this);
    m_styleBar->setObjectName(QStringLiteral("screenshotStyleBar"));
    auto* styleRow = new QHBoxLayout(m_styleBar);
    styleRow->setContentsMargins(8, 4, 8, 4);
    styleRow->setSpacing(6);

    const QList<QColor> paletteColors{
        QColor(225, 45, 59), QColor(250, 204, 21), QColor(34, 197, 94),
        QColor(59, 130, 246), QColor(255, 255, 255), QColor(24, 24, 27),
    };
    for (int i = 0; i < paletteColors.size(); ++i) {
        const QColor swatch = paletteColors[i];
        auto* btn = new QToolButton(m_styleBar);
        btn->setObjectName(QStringLiteral("screenshotColor%1").arg(i));
        btn->setCheckable(true);
        btn->setAutoExclusive(false);
        btn->setFixedSize(20, 20);
        btn->setToolTip(swatch.name().toUpper());
        btn->setStyleSheet(QStringLiteral(
            "QToolButton{background:%1;border:2px solid rgba(255,255,255,0.35);border-radius:10px;}"
            "QToolButton:checked{border:2px solid #38bdf8;}")
                               .arg(swatch.name()));
        btn->setChecked(swatch == m_strokeColor);
        connect(btn, &QToolButton::clicked, this, [this, swatch, btn] {
            m_strokeColor = swatch;
            for (auto* other : m_colorButtons) {
                other->setChecked(other == btn);
            }
            if (m_textEdit && m_textEdit->isVisible()) {
                m_textEdit->setStyleSheet(QStringLiteral(
                    "QLineEdit{background:rgba(15,23,42,0.75);color:%1;"
                    "border:1px solid #38bdf8;border-radius:4px;padding:2px 6px;}")
                                              .arg(m_strokeColor.name()));
            }
        });
        m_colorButtons.append(btn);
        styleRow->addWidget(btn);
    }

    styleRow->addSpacing(6);
    const QList<int> widths{2, 3, 6};
    const QStringList widthNames{tr("细"), tr("中"), tr("粗")};
    for (int i = 0; i < widths.size(); ++i) {
        const int w = widths[i];
        auto* btn = new QToolButton(m_styleBar);
        btn->setObjectName(QStringLiteral("screenshotWidth%1").arg(w));
        btn->setCheckable(true);
        btn->setFixedSize(24, 22);
        btn->setText(widthNames[i]);
        btn->setToolTip(tr("线宽 %1 px").arg(w));
        btn->setStyleSheet(QStringLiteral(
            "QToolButton{color:#e2e8f0;background:transparent;border:1px solid rgba(255,255,255,0.2);"
            "border-radius:4px;font-size:11px;}"
            "QToolButton:checked{background:#2563eb;border-color:#60a5fa;color:#ffffff;}"));
        btn->setChecked(w == m_strokeWidth);
        connect(btn, &QToolButton::clicked, this, [this, w, btn] {
            m_strokeWidth = w;
            for (auto* other : m_widthButtons) {
                other->setChecked(other == btn);
            }
            if (m_textEdit && m_textEdit->isVisible()) {
                QFont font = m_textEdit->font();
                font.setPointSize(11 + m_strokeWidth * 2);
                m_textEdit->setFont(font);
                m_textEdit->setFixedHeight(font.pointSize() + 18);
            }
        });
        m_widthButtons.append(btn);
        styleRow->addWidget(btn);
    }
    m_styleBar->adjustSize();
    m_styleBar->hide();

    m_textEdit = new QLineEdit(this);
    m_textEdit->setObjectName(QStringLiteral("screenshotTextInput"));
    m_textEdit->setPlaceholderText(tr("输入文字，回车确认"));
    m_textEdit->hide();
    connect(m_textEdit, &QLineEdit::returnPressed, this, [this] { commitTextInput(true); });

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
    const HWND handle = reinterpret_cast<HWND>(winId());
    if (handle != nullptr) {
        (void)SetWindowDisplayAffinity(handle, WDA_EXCLUDEFROMCAPTURE);
    }
#endif
}

void HydrocapScreenshotEditor::setTool(HydrocapScreenshotTool toolType)
{
    commitTextInput(true);
    m_tool = toolType;
    m_rectTool->setChecked(toolType == HydrocapScreenshotTool::Rectangle);
    m_ellipseTool->setChecked(toolType == HydrocapScreenshotTool::Ellipse);
    m_arrowTool->setChecked(toolType == HydrocapScreenshotTool::Arrow);
    m_pen->setChecked(toolType == HydrocapScreenshotTool::Pen);
    m_highlighterTool->setChecked(toolType == HydrocapScreenshotTool::Highlighter);
    m_mosaicTool->setChecked(toolType == HydrocapScreenshotTool::Mosaic);
    m_textTool->setChecked(toolType == HydrocapScreenshotTool::Text);
    updateSelection();
}

void HydrocapScreenshotEditor::undoLast()
{
    commitTextInput(false);
    if (!m_items.isEmpty()) {
        m_redoItems.append(m_items.takeLast());
        updateSelection();
    }
}

void HydrocapScreenshotEditor::redoLast()
{
    commitTextInput(false);
    if (!m_redoItems.isEmpty()) {
        m_items.append(m_redoItems.takeLast());
        updateSelection();
    }
}

void HydrocapScreenshotEditor::pinSelection()
{
    commitTextInput(true);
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
    commitTextInput(true);
    const QImage image = editedImage();
    if (image.isNull()) {
        return;
    }
    QApplication::clipboard()->setImage(image);
    accept();
}

void HydrocapScreenshotEditor::saveSelection()
{
    commitTextInput(true);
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
    commitTextInput(false);
    m_activeMode = mode;
    m_image = m_desktop;
    m_imageRect = rect();
    m_selection = fullScreen ? m_imageRect : QRect();
    m_hoverRect = {};
    m_items.clear();
    m_redoItems.clear();
    setTool(HydrocapScreenshotTool::None);
    updateSelection();
}

void HydrocapScreenshotEditor::selectWindow()
{
    commitTextInput(false);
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
        m_imageRect = local;
    } else {
        const QSize room = (size() - QSize(48, 134)).expandedTo(QSize(1, 1));
        const QSize display =
            m_image.size().scaled(room, Qt::KeepAspectRatio).boundedTo(m_image.size());
        m_imageRect = QRect(QPoint((width() - display.width()) / 2,
                                   (height() - display.height()) / 2),
                            display);
    }
    m_selection = m_imageRect;
    m_hoverRect = {};
    m_items.clear();
    m_redoItems.clear();
    setTool(HydrocapScreenshotTool::None);
    updateSelection();
}

void HydrocapScreenshotEditor::selectCurrentConfig()
{
    if (m_activeMode == m_currentConfigMode) {
        return;
    }
    commitTextInput(false);
    m_activeMode = m_currentConfigMode;
    m_image = m_desktop;
    m_imageRect = rect();
    m_selection = QRect();
    m_hoverRect = {};
    m_items.clear();
    m_redoItems.clear();
    setTool(HydrocapScreenshotTool::None);
    if (m_currentTarget) {
        const QRect target = m_currentTarget();
        if (!target.isEmpty()) {
            const QRect local(target.topLeft() - geometry().topLeft(), target.size());
            const QRect clipped = local.intersected(rect());
            if (clipped.width() >= g_minimumSelection && clipped.height() >= g_minimumSelection) {
                if (m_currentFrame) {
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

void HydrocapScreenshotEditor::beginTextInput(QPoint position)
{
    commitTextInput(true);
    m_textOrigin = position;
    m_textEdit->clear();
    QFont font = m_textEdit->font();
    font.setPointSize(11 + m_strokeWidth * 2);
    font.setBold(true);
    m_textEdit->setFont(font);
    m_textEdit->setStyleSheet(QStringLiteral(
        "QLineEdit{background:rgba(15,23,42,0.8);color:%1;"
        "border:1px solid #38bdf8;border-radius:4px;padding:2px 6px;}")
                                  .arg(m_strokeColor.name()));
    const int editorWidth = std::clamp(m_selection.right() - position.x(), 120, 260);
    const int editorHeight = font.pointSize() + 18;
    const int clampedX = std::clamp(position.x(), m_selection.left(),
                                    std::max(m_selection.left(), m_selection.right() - editorWidth));
    const int clampedY = std::clamp(position.y(), m_selection.top(),
                                    std::max(m_selection.top(), m_selection.bottom() - editorHeight));
    m_textOrigin = QPoint(clampedX, clampedY);
    m_textEdit->setGeometry(clampedX, clampedY, editorWidth, editorHeight);
    m_textEdit->show();
    m_textEdit->raise();
    m_textEdit->setFocus();
}

void HydrocapScreenshotEditor::commitTextInput(bool acceptText)
{
    if (!m_textEdit || !m_textEdit->isVisible()) {
        return;
    }
    const QString text = m_textEdit->text().trimmed();
    m_textEdit->hide();
    if (acceptText && !text.isEmpty()) {
        HydrocapScreenshotItem item;
        item.tool = HydrocapScreenshotTool::Text;
        item.color = m_strokeColor;
        item.strokeWidth = m_strokeWidth;
        item.text = text;
        item.textPosition = m_textOrigin;
        m_items.append(std::move(item));
        m_redoItems.clear();
        updateSelection();
    }
}

void HydrocapScreenshotEditor::updateSelection()
{
    const bool valid =
        m_selection.width() >= g_minimumSelection && m_selection.height() >= g_minimumSelection;
    m_editBar->setVisible(valid && !m_selecting);
    m_undo->setEnabled(!m_items.isEmpty());
    m_redo->setEnabled(!m_redoItems.isEmpty());

    const bool showStyle = valid && !m_selecting && m_tool != HydrocapScreenshotTool::None;
    m_styleBar->setVisible(showStyle);

    if (valid) {
        const int x = std::clamp(m_selection.right() - m_editBar->width() + 1, 0,
                                 std::max(0, width() - m_editBar->width()));
        const int below = m_selection.bottom() + 10;
        const int y = below + m_editBar->height() <= height()
            ? below
            : std::max(0, m_selection.bottom() - m_editBar->height() - 8);
        m_editBar->move(x, y);
        m_editBar->raise();

        if (showStyle) {
            const int styleX = std::clamp(x, 0, std::max(0, width() - m_styleBar->width()));
            const int styleBelow = y + m_editBar->height() + 6;
            const int styleY = styleBelow + m_styleBar->height() <= height()
                ? styleBelow
                : std::max(0, y - m_styleBar->height() - 6);
            m_styleBar->move(styleX, styleY);
            m_styleBar->raise();
        }
    }
    update();
}

void HydrocapScreenshotEditor::drawMarks(QPainter& painter, const QImage& backingImage,
                                         const QRect& backingRect) const
{
    painter.setRenderHint(QPainter::Antialiasing, true);
    for (const auto& item : m_items) {
        switch (item.tool) {
        case HydrocapScreenshotTool::Pen:
            painter.setBrush(Qt::NoBrush);
            painter.setPen(
                QPen(item.color, item.strokeWidth, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            painter.drawPath(item.path);
            break;
        case HydrocapScreenshotTool::Highlighter: {
            QColor highlight = item.color;
            highlight.setAlpha(110);
            painter.setBrush(Qt::NoBrush);
            painter.setPen(QPen(highlight, std::max(10, item.strokeWidth * 4), Qt::SolidLine,
                                Qt::RoundCap, Qt::RoundJoin));
            painter.drawPath(item.path);
            break;
        }
        case HydrocapScreenshotTool::Rectangle:
            painter.setBrush(Qt::NoBrush);
            painter.setPen(
                QPen(item.color, item.strokeWidth, Qt::SolidLine, Qt::SquareCap, Qt::MiterJoin));
            painter.drawRect(item.rect);
            break;
        case HydrocapScreenshotTool::Ellipse:
            painter.setBrush(Qt::NoBrush);
            painter.setPen(
                QPen(item.color, item.strokeWidth, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            painter.drawEllipse(item.rect);
            break;
        case HydrocapScreenshotTool::Arrow:
            drawArrowShape(painter, item.start, item.end, item.color, item.strokeWidth);
            break;
        case HydrocapScreenshotTool::Mosaic:
            drawMosaicStroke(painter, item.path, item.strokeWidth, backingImage, backingRect);
            break;
        case HydrocapScreenshotTool::Text: {
            QFont font = painter.font();
            font.setPointSize(11 + item.strokeWidth * 2);
            font.setBold(true);
            painter.setFont(font);
            const QFontMetrics metrics(font);
            const QPoint baseline(item.textPosition.x(),
                                  item.textPosition.y() + metrics.ascent());
            painter.setPen(QColor(0, 0, 0, 140));
            painter.drawText(baseline + QPoint(1, 1), item.text);
            painter.setPen(item.color);
            painter.drawText(baseline, item.text);
            break;
        }
        case HydrocapScreenshotTool::None:
            break;
        }
    }
}

QSize HydrocapScreenshotEditor::selectionPhysicalSize(const QRect& box) const
{
    if (box.isEmpty() || m_image.isNull() || m_imageRect.width() <= 0 || m_imageRect.height() <= 0) {
        return {};
    }
    const qreal sx = qreal(m_image.width()) / m_imageRect.width();
    const qreal sy = qreal(m_image.height()) / m_imageRect.height();
    const QRect local = box.translated(-m_imageRect.topLeft());
    const int pw = std::max(1, qRound((local.right() + 1) * sx) - qRound(local.x() * sx));
    const int ph = std::max(1, qRound((local.bottom() + 1) * sy) - qRound(local.y() * sy));
    return QSize(pw, ph);
}

QPoint HydrocapScreenshotEditor::localToImagePixel(QPoint localPos) const
{
    if (m_image.isNull() || m_imageRect.width() <= 0 || m_imageRect.height() <= 0) {
        return {-1, -1};
    }
    const qreal sx = qreal(m_image.width()) / m_imageRect.width();
    const qreal sy = qreal(m_image.height()) / m_imageRect.height();
    const int px = std::clamp(qRound((localPos.x() - m_imageRect.left()) * sx),
                              0, m_image.width() - 1);
    const int py = std::clamp(qRound((localPos.y() - m_imageRect.top()) * sy),
                              0, m_image.height() - 1);
    return QPoint(px, py);
}

QColor HydrocapScreenshotEditor::hoveredPixelColor(QPoint localPos) const
{
    const QPoint px = localToImagePixel(localPos);
    if (px.x() < 0 || px.y() < 0) {
        return {};
    }
    return m_image.pixelColor(px);
}

QString HydrocapScreenshotEditor::hoveredColorHex() const
{
    const QColor color = hoveredPixelColor(m_cursorPos);
    return color.isValid() ? color.name().toUpper() : QString();
}

void HydrocapScreenshotEditor::drawSizeBadge(QPainter& painter, const QRect& box) const
{
    const QSize phys = selectionPhysicalSize(box);
    if (phys.isEmpty()) {
        return;
    }
    const QString text = QStringLiteral("%1 × %2").arg(phys.width()).arg(phys.height());
    QFont font = painter.font();
    font.setPointSize(9);
    font.setBold(true);
    painter.save();
    painter.setFont(font);
    const QFontMetrics metrics(font);
    const QSize pillSize(metrics.horizontalAdvance(text) + 16, metrics.height() + 8);
    const int x = std::clamp(box.left(), 4, std::max(4, width() - pillSize.width() - 4));
    const int above = box.top() - pillSize.height() - 6;
    const int y = above >= 4 ? above : std::min(height() - pillSize.height() - 4, box.top() + 6);
    const QRect pillRect(QPoint(x, y), pillSize);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(15, 23, 42, 215));
    painter.drawRoundedRect(pillRect, 5, 5);
    painter.setPen(Qt::white);
    painter.drawText(pillRect, Qt::AlignCenter, text);
    painter.restore();
}

void HydrocapScreenshotEditor::drawMagnifier(QPainter& painter) const
{
    if (m_image.isNull() || !rect().contains(m_cursorPos)) {
        return;
    }
    // 选区确定且未在拖拽/缩放时隐藏放大镜，避免遮挡标注。
    if (!m_selection.isEmpty() && !m_selecting && !m_resizeEdges) {
        return;
    }

    const QPoint px = localToImagePixel(m_cursorPos);
    if (px.x() < 0 || px.y() < 0) {
        return;
    }

    constexpr int gridCells = 11;
    constexpr int half = gridCells / 2;
    constexpr int cellPx = 10;
    constexpr int previewSize = gridCells * cellPx; // 110x110
    constexpr int infoHeight = 44;
    const int boxW = previewSize + 4;
    const int boxH = previewSize + infoHeight + 4;

    int bx = m_cursorPos.x() + 20;
    int by = m_cursorPos.y() + 20;
    if (bx + boxW > width() - 6) {
        bx = m_cursorPos.x() - boxW - 20;
    }
    if (by + boxH > height() - 6) {
        by = m_cursorPos.y() - boxH - 20;
    }
    bx = std::clamp(bx, 4, std::max(4, width() - boxW - 4));
    by = std::clamp(by, 4, std::max(4, height() - boxH - 4));

    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, false);
    painter.fillRect(QRect(bx, by, boxW, boxH), QColor(15, 23, 42, 232));

    const int gx = bx + 2;
    const int gy = by + 2;
    for (int dy = -half; dy <= half; ++dy) {
        for (int dx = -half; dx <= half; ++dx) {
            const int sx = px.x() + dx;
            const int sy = px.y() + dy;
            const QColor c = (sx >= 0 && sx < m_image.width() && sy >= 0 && sy < m_image.height())
                ? m_image.pixelColor(sx, sy)
                : QColor(0, 0, 0);
            painter.fillRect(gx + (dx + half) * cellPx, gy + (dy + half) * cellPx, cellPx, cellPx, c);
        }
    }

    // 十字瞄准线
    const int centerCellX = gx + half * cellPx;
    const int centerCellY = gy + half * cellPx;
    painter.setPen(QPen(QColor(56, 189, 248, 220), 1));
    painter.drawLine(gx, centerCellY + cellPx / 2, gx + previewSize, centerCellY + cellPx / 2);
    painter.drawLine(centerCellX + cellPx / 2, gy, centerCellX + cellPx / 2, gy + previewSize);
    painter.setPen(QPen(Qt::white, 1));
    painter.drawRect(centerCellX, centerCellY, cellPx - 1, cellPx - 1);

    const QColor centerColor = m_image.pixelColor(px);
    QFont font = painter.font();
    font.setPointSize(8);
    painter.setFont(font);
    painter.setPen(Qt::white);
    const QString line1 = QStringLiteral("RGB(%1,%2,%3)")
                              .arg(centerColor.red())
                              .arg(centerColor.green())
                              .arg(centerColor.blue());
    const QString line2 = m_colorCopiedFeedback
        ? tr("已复制 %1").arg(centerColor.name().toUpper())
        : tr("%1  按C复制").arg(centerColor.name().toUpper());
    painter.drawText(QRect(gx + 4, gy + previewSize + 3, previewSize - 8, 18),
                     Qt::AlignVCenter | Qt::AlignLeft, line1);
    painter.setPen(m_colorCopiedFeedback ? QColor(74, 222, 128) : QColor(148, 163, 184));
    painter.drawText(QRect(gx + 4, gy + previewSize + 21, previewSize - 8, 18),
                     Qt::AlignVCenter | Qt::AlignLeft, line2);

    painter.setPen(QPen(QColor(56, 189, 248, 180), 1));
    painter.drawRect(bx, by, boxW - 1, boxH - 1);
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

    if (m_selection.isEmpty()) {
        if (!m_hoverRect.isEmpty()) {
            painter.save();
            painter.setClipRect(m_hoverRect);
            painter.drawImage(m_imageRect, m_image);
            painter.restore();
            painter.setPen(QPen(QColor(56, 189, 248), 2));
            painter.drawRect(m_hoverRect.adjusted(1, 1, -1, -1));
            drawSizeBadge(painter, m_hoverRect);
        }
        drawMagnifier(painter);
        return;
    }

    painter.save();
    painter.setClipRect(m_selection);
    painter.drawImage(m_imageRect, m_image);
    drawMarks(painter, m_image, m_imageRect);
    painter.restore();

    const auto accent = palette().highlight();
    painter.setPen(QPen(accent, 1));
    painter.drawRect(m_selection.adjusted(0, 0, -1, -1));
    drawSizeBadge(painter, m_selection);

    if (!m_selecting) {
        const QPoint center = m_selection.center();
        const QList<QPoint> handles{
            m_selection.topLeft(),      {center.x(), m_selection.top()},
            m_selection.topRight(),     {m_selection.left(), center.y()},
            {m_selection.right(), center.y()}, m_selection.bottomLeft(),
            {center.x(), m_selection.bottom()}, m_selection.bottomRight()};
        for (const auto& point : handles) {
            painter.fillRect(QRect(point - QPoint(g_handleSize / 2, g_handleSize / 2),
                                   QSize(g_handleSize, g_handleSize)),
                             accent);
        }
    }
    drawMagnifier(painter);
}

QImage HydrocapScreenshotEditor::editedImage() const
{
    if (m_selection.isEmpty() || m_image.isNull() || m_imageRect.width() <= 0
        || m_imageRect.height() <= 0) {
        return {};
    }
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
    painter.translate(-m_imageRect.x(), -m_imageRect.y());
    drawMarks(painter, m_image, m_imageRect);
    painter.end();
    return result;
}

Qt::Edges HydrocapScreenshotEditor::selectionEdges(QPoint position) const
{
    const int margin = g_handleSize / 2 + 2;
    if (m_selection.isEmpty()
        || !m_selection.adjusted(-margin, -margin, margin, margin).contains(position)) {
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
    const QPoint pos = event->position().toPoint();
    m_cursorPos = pos;
    m_colorCopiedFeedback = false;

    if (m_textEdit && m_textEdit->isVisible()) {
        commitTextInput(true);
    }

    m_dragStart = pos;
    m_resizeEdges = selectionEdges(m_dragStart);
    m_dragSelection = m_selection;

    const bool toolActive = m_tool != HydrocapScreenshotTool::None;
    if (!m_resizeEdges && m_tool == HydrocapScreenshotTool::Text && m_selection.contains(pos)) {
        beginTextInput(pos);
        return;
    }

    m_drawing = !m_resizeEdges && toolActive && m_selection.contains(m_dragStart);
    m_moving = !m_resizeEdges && !m_drawing && m_selection.contains(m_dragStart);
    m_selecting =
        !m_resizeEdges && !m_selection.contains(m_dragStart) && m_imageRect.contains(m_dragStart);
    m_snapCandidate = m_selecting && !m_hoverRect.isEmpty();
    m_dragging = m_resizeEdges || m_moving || m_drawing || m_selecting;

    if (m_drawing) {
        HydrocapScreenshotItem item;
        item.tool = m_tool;
        item.color = m_strokeColor;
        item.strokeWidth = m_strokeWidth;
        if (m_tool == HydrocapScreenshotTool::Pen || m_tool == HydrocapScreenshotTool::Highlighter
            || m_tool == HydrocapScreenshotTool::Mosaic) {
            item.path = QPainterPath(m_dragStart);
            item.path.lineTo(QPointF(m_dragStart) + QPointF(0.1, 0));
        } else if (m_tool == HydrocapScreenshotTool::Rectangle
                   || m_tool == HydrocapScreenshotTool::Ellipse) {
            item.rect = QRect(m_dragStart, m_dragStart);
        } else if (m_tool == HydrocapScreenshotTool::Arrow) {
            item.start = m_dragStart;
            item.end = m_dragStart;
        }
        m_items.append(std::move(item));
        m_redoItems.clear();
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
                          ? Qt::SizeFDiagCursor
                          : Qt::SizeBDiagCursor);
        } else if (horizontal) {
            setCursor(Qt::SizeHorCursor);
        } else if (vertical) {
            setCursor(Qt::SizeVerCursor);
        } else if (m_selection.contains(position) && m_tool == HydrocapScreenshotTool::None) {
            setCursor(Qt::SizeAllCursor);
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
    } else if (m_drawing && !m_items.isEmpty()) {
        auto& active = m_items.last();
        if (active.tool == HydrocapScreenshotTool::Pen
            || active.tool == HydrocapScreenshotTool::Highlighter
            || active.tool == HydrocapScreenshotTool::Mosaic) {
            active.path.lineTo(position);
        } else if (active.tool == HydrocapScreenshotTool::Rectangle
                   || active.tool == HydrocapScreenshotTool::Ellipse) {
            active.rect = QRect(m_dragStart, position).normalized().intersected(m_selection);
        } else if (active.tool == HydrocapScreenshotTool::Arrow) {
            active.end = position;
        }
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
                                            original.left() + g_minimumSelection - 1,
                                            m_imageRect.right()));
        }
        if (m_resizeEdges.testFlag(Qt::TopEdge)) {
            m_selection.setTop(std::clamp(original.top() + delta.y(), m_imageRect.top(),
                                          original.bottom() - g_minimumSelection + 1));
        }
        if (m_resizeEdges.testFlag(Qt::BottomEdge)) {
            m_selection.setBottom(std::clamp(original.bottom() + delta.y(),
                                             original.top() + g_minimumSelection - 1,
                                             m_imageRect.bottom()));
        }
    }
    updateSelection();
}

void HydrocapScreenshotEditor::mouseReleaseEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton && m_dragging) {
        const bool wasDrawing = m_drawing;
        if (m_snapCandidate && !m_hoverRect.isEmpty()) {
            m_selection = m_hoverRect;
            m_hoverRect = {};
        } else {
            mouseMoveEvent(event);
        }
        if (wasDrawing && !m_items.isEmpty()) {
            const auto& last = m_items.last();
            const bool emptyShape =
                ((last.tool == HydrocapScreenshotTool::Rectangle
                  || last.tool == HydrocapScreenshotTool::Ellipse)
                 && last.rect.width() < 2 && last.rect.height() < 2)
                || (last.tool == HydrocapScreenshotTool::Arrow
                    && (last.end - last.start).manhattanLength() < 2);
            if (emptyShape) {
                m_items.removeLast();
            }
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
    if (m_textEdit && m_textEdit->isVisible()) {
        if (event->key() == Qt::Key_Escape) {
            commitTextInput(false);
            return;
        }
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            commitTextInput(true);
            return;
        }
        QDialog::keyPressEvent(event);
        return;
    }
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        event->accept();
        return;
    }

    if (event->matches(QKeySequence::Undo)) {
        undoLast();
        return;
    }
    if (event->matches(QKeySequence::Redo)
        || (event->modifiers() == Qt::ControlModifier && event->key() == Qt::Key_Y)) {
        redoLast();
        return;
    }
    if (event->matches(QKeySequence::Copy)) {
        copySelection();
        return;
    }
    if (event->matches(QKeySequence::Save)) {
        saveSelection();
        return;
    }
    if (event->modifiers() == Qt::NoModifier && event->key() == Qt::Key_C) {
        const QString hex = hoveredColorHex();
        if (!hex.isEmpty()) {
            QApplication::clipboard()->setText(hex);
            m_colorCopiedFeedback = true;
            update();
        }
        return;
    }
    QDialog::keyPressEvent(event);
}

} // namespace hydrocap::gui
