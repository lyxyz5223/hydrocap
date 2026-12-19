#include "gui/hydrocapfloatingbar.h"
#include "hydrocapiconbutton.h"

#include "gui/hydrocapicons.h"
#include "gui/hydrocaptaskbar.h"

#include <QFont>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QScreen>
#include <QShowEvent>

#include <windows.h>

namespace hydrocap::gui {
namespace {

/** @brief 把窗口排除出屏幕捕获。
 * @param[in] widget 目标窗口，必须已经 `show()`（此前还没有有效的 HWND）。
 * @return true 表示系统接受了这次设置。
 * @note `WDA_EXCLUDEFROMCAPTURE` 是 Win10 2004（build 19041）才有的值；早于此的系统
 *       返回失败。失败时不做任何补偿动作：让悬浮条出现在画面里，比因为画不出它就不录
 *       要好得多。
 * @note 不用 `WDA_MONITOR`：那个会让窗口在捕获里变成一块黑，浮在画面中间更难看。
 */
bool excludeWindowFromCapture(QWidget* widget)
{
    const HWND handle = reinterpret_cast<HWND>(widget->winId());
    if (handle == nullptr) {
        return false;
    }
    return SetWindowDisplayAffinity(handle, WDA_EXCLUDEFROMCAPTURE) != FALSE;
}

} // namespace

QColor HydrocapFloatingSurface::iconColor()
{
    // 与应用主体一致：浅色底上使用深色线条。
    return QColor(0x26, 0x2a, 0x30);
}

HydrocapFloatingSurface::HydrocapFloatingSurface(QWidget* parent, Qt::WindowFlags flags)
    : QWidget(parent, flags)
{
    if (parent == nullptr) {
        setAttribute(Qt::WA_TranslucentBackground);
    }
    setFixedHeight(kHeight);
}

void HydrocapFloatingSurface::configureRow(QHBoxLayout* row)
{
    row->setContentsMargins(18, 8, 12, 8);
    row->setSpacing(10);
}

void HydrocapFloatingSurface::paintEvent(QPaintEvent*)
{
    // 半透明顶层窗口每次重绘都要重新合成；把圆角底缓存成一张小 pixmap，
    // 悬停/点击按钮时只做一次位图拷贝，不再跑抗锯齿路径。
    if (m_background.isNull() || m_background.size() != size()) {
        m_background = QPixmap(size());
        m_background.fill(Qt::transparent);
        QPainter painter(&m_background);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setPen(QPen(QColor(0, 0, 0, 28), 1));
        painter.setBrush(QColor(255, 255, 255, 242));
        painter.drawRoundedRect(m_background.rect().adjusted(1, 1, -1, -1), kRadius, kRadius);
    }
    QPainter painter(this);
    painter.drawPixmap(0, 0, m_background);
}

HydrocapFloatingBar::HydrocapFloatingBar(QWidget* parent)
    : HydrocapFloatingSurface(parent, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint)
{
    setWindowTitle(tr("hydrocap 录制中"));
    setObjectName(QStringLiteral("floatingBar"));
    setAttribute(Qt::WA_ShowWithoutActivating);

    auto* row = new QHBoxLayout(this);
    configureRow(row);

    m_dot = new QLabel(this);
    m_dot->setObjectName(QStringLiteral("floatingDot"));
    m_dot->setFixedSize(12, 12);

    m_stateLabel = new QLabel(tr("正在录制"), this);
    m_stateLabel->setObjectName(QStringLiteral("floatingStateLabel"));
    QFont stateFont = m_stateLabel->font();
    stateFont.setBold(true);
    m_stateLabel->setFont(stateFont);

    m_elapsedLabel = new QLabel(QStringLiteral("00:00:00"), this);
    m_elapsedLabel->setObjectName(QStringLiteral("floatingElapsedLabel"));
    QFont elapsedFont = m_elapsedLabel->font();
    elapsedFont.setFamily(QStringLiteral("Consolas"));
    elapsedFont.setStyleHint(QFont::Monospace);
    elapsedFont.setPointSize(16);
    elapsedFont.setBold(true);
    m_elapsedLabel->setFont(elapsedFont);

    // 截图放在暂停左边：录制中主窗口可能已经藏起来了，用户只能从这里截屏。
    auto* annotationButton =
        new HydrocapIconButton(this, HydrocapFloatingSurface::kButtonSize, HydrocapFloatingSurface::kGlyphSize);
    m_annotationButton = annotationButton;
    m_annotationButton->setObjectName(QStringLiteral("floatingAnnotationButton"));
    m_annotationButton->setIcon(icon(HydrocapIcon::Pen, iconColor()));
    m_annotationButton->setCheckable(true);
    m_annotationButton->setToolTip(tr("画笔标注"));

    auto* screenshotButton =
        new HydrocapIconButton(this, HydrocapFloatingSurface::kButtonSize, HydrocapFloatingSurface::kGlyphSize);
    m_screenshotButton = screenshotButton;
    m_screenshotButton->setObjectName(QStringLiteral("floatingScreenshotButton"));
    m_screenshotButton->setIcon(icon(HydrocapIcon::Camera, iconColor()));
    m_screenshotButton->setToolTip(tr("截图"));

    auto* pauseButton =
        new HydrocapIconButton(this, HydrocapFloatingSurface::kButtonSize, HydrocapFloatingSurface::kGlyphSize);
    m_pauseButton = pauseButton;
    m_pauseButton->setObjectName(QStringLiteral("floatingPauseButton"));
    m_pauseButton->setIcon(icon(HydrocapIcon::Pause, iconColor()));
    m_pauseButton->setToolTip(tr("暂停"));
    auto* stopButton =
        new HydrocapIconButton(this, HydrocapFloatingSurface::kButtonSize, HydrocapFloatingSurface::kGlyphSize);
    m_stopButton = stopButton;
    m_stopButton->setObjectName(QStringLiteral("floatingStopButton"));
    m_stopButton->setIcon(icon(HydrocapIcon::Stop, QColor(0xe5, 0x39, 0x35)));
    m_stopButton->setToolTip(tr("停止"));

    row->addWidget(m_dot);
    row->addWidget(m_stateLabel);
    row->addSpacing(6);
    row->addWidget(m_elapsedLabel);
    row->addSpacing(6);
    row->addWidget(m_annotationButton);
    row->addWidget(m_screenshotButton);
    row->addWidget(m_pauseButton);
    row->addWidget(m_stopButton);

    // 背景不写进样式表：paintEvent 已经画了圆角底，两边都画会叠出两层半透明。
    // 与主界面一致采用浅色卡片；按钮的扁平样式统一来自应用级样式表。
    setStyleSheet(QStringLiteral("QLabel{color:#262a30;}"));

    connect(m_annotationButton, &QPushButton::toggled, this,
            &HydrocapFloatingBar::annotationToggled);
    connect(m_screenshotButton, &QPushButton::clicked, this,
            &HydrocapFloatingBar::screenshotRequested);
    connect(m_pauseButton, &QPushButton::clicked, this, &HydrocapFloatingBar::pauseToggled);
    connect(m_stopButton, &QPushButton::clicked, this, &HydrocapFloatingBar::stopRequested);

    setState(QStringLiteral("#e53935"), tr("正在录制"));
}

void HydrocapFloatingBar::setElapsedText(const QString& text)
{
    m_elapsedLabel->setText(text);
}

void HydrocapFloatingBar::setPaused(bool paused)
{
    m_paused = paused;
    // 悬浮条只放图标：暂停时显示"播放"（继续），录制时显示"暂停"；文案放 tooltip，
    // 不占横向空间，也避免小字在狭长条上挤在一起。
    m_pauseButton->setIcon(icon(paused ? HydrocapIcon::Play : HydrocapIcon::Pause,
                                iconColor()));
    m_pauseButton->setToolTip(paused ? tr("继续") : tr("暂停"));
    setState(paused ? QStringLiteral("#fb8c00") : QStringLiteral("#e53935"),
             paused ? tr("已暂停") : tr("正在录制"));
}

void HydrocapFloatingBar::setState(const QString& color, const QString& text)
{
    // 状态点只在颜色真的变化时重设样式：重复 setStyleSheet 会让 Qt 重新解析并重绘整棵子树。
    const QString dotStyle = QStringLiteral("background:%1;border-radius:6px;").arg(color);
    if (m_dot->styleSheet() != dotStyle) {
        m_dot->setStyleSheet(dotStyle);
    }
    if (m_stateLabel->text() != text) {
        m_stateLabel->setText(text);
    }
}

void HydrocapFloatingBar::setAnnotationActive(bool active)
{
    const QSignalBlocker blocker(m_annotationButton);
    m_annotationButton->setChecked(active);
}

void HydrocapFloatingBar::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        m_dragging = true;
        m_pressGlobal = event->globalPosition().toPoint();
        m_dragOffset = m_pressGlobal - frameGeometry().topLeft();
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

QPoint HydrocapFloatingBar::clampDragPosition(const QPoint& desired,
                                            const QPoint& cursorGlobal) const
{
    QScreen* screen = QGuiApplication::screenAt(cursorGlobal);
    if (screen == nullptr) {
        screen = QGuiApplication::screenAt(frameGeometry().center());
    }
    if (screen == nullptr) {
        screen = QGuiApplication::primaryScreen();
    }
    if (screen == nullptr) {
        return desired;
    }

    const QRect area = floatingBarWorkArea(screen->availableGeometry(),
                                           queryTaskbar(screen));
    const QRect clamped = clampFloatingBar(QRect(desired, size()), area, HydrocapTaskbarInfo{});
    return clamped.isValid() ? clamped.topLeft() : desired;
}

void HydrocapFloatingBar::mouseMoveEvent(QMouseEvent* event)
{
    if (m_dragging) {
        const QPoint global = event->globalPosition().toPoint();
        // 超过阈值才进入拖动：单击、双击不会被误判成拖动。
        if ((global - m_pressGlobal).manhattanLength() >= 4) {
            // 手动 move 而不是 startSystemMove：系统原生拖动无法在移动过程中
            // 把窗口夹回工作区，用户能把悬浮条拖到任务栏下面。
            const QPoint target = clampDragPosition(global - m_dragOffset, global);
            if (target != pos()) {
                move(target);
                emit dragged();
            }
        }
        event->accept();
        return;
    }
    QWidget::mouseMoveEvent(event);
}

void HydrocapFloatingBar::mouseReleaseEvent(QMouseEvent* event)
{
    if (m_dragging) {
        // 拖动过程中监听的是鼠标全局坐标；松开时再夹一次，覆盖最后一次移动
        // 没有收到 mouseMove 的情况。
        const QPoint global = event->globalPosition().toPoint();
        const QPoint target = clampDragPosition(global - m_dragOffset, global);
        if (target != pos()) {
            move(target);
            emit dragged();
        }
    }
    m_dragging = false;
    QWidget::mouseReleaseEvent(event);
}

void HydrocapFloatingBar::mouseDoubleClickEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        emit restoreRequested();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

void HydrocapFloatingBar::excludeFromCapture()
{
    // 失败不做补偿：早于 Win10 2004 的系统没有 WDA_EXCLUDEFROMCAPTURE，那时悬浮条
    // 会出现在画面里，但录制本身照常。
    (void)excludeWindowFromCapture(this);
}

void HydrocapFloatingBar::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    // winId() 只有在原生窗口建出来之后才有效；放到 showEvent 里做，repeat show 时
    // 再设一次也没坏处（幂等）。
    excludeFromCapture();
}

} // namespace hydrocap::gui
