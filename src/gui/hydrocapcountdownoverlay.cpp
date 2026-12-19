#include "gui/hydrocapcountdownoverlay.h"

#include <QEasingCurve>
#include <QFont>
#include <QGuiApplication>
#include <QPainter>
#include <QPropertyAnimation>
#include <QScreen>
#include <QShowEvent>

#include <windows.h>

namespace hydrocap::gui {
namespace {

/** @brief 浮层边长（逻辑像素）。 */
constexpr int kOverlaySize = 200;

/**
 * @brief 把窗口排除出屏幕捕获。
 * @note 与悬浮条同一套逻辑：Win10 2004+ 才有 WDA_EXCLUDEFROMCAPTURE，失败不补偿。
 */
void excludeWindowFromCapture(QWidget* widget)
{
    const HWND handle = reinterpret_cast<HWND>(widget->winId());
    if (handle != nullptr) {
        (void)SetWindowDisplayAffinity(handle, WDA_EXCLUDEFROMCAPTURE);
    }
}

} // namespace

HydrocapCountdownOverlay::HydrocapCountdownOverlay(QWidget* parent)
    : QWidget(parent,
              Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                  | Qt::WindowTransparentForInput)
{
    setWindowTitle(tr("hydrocap 倒计时"));
    setObjectName(QStringLiteral("countdownOverlay"));
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setFixedSize(kOverlaySize, kOverlaySize);

    // 整窗淡入，而不是逐帧改画刷：窗口本身带透明通道，透明度动画由合成器做，
    // 比在 paintEvent 里重算几十层阴影便宜，也不会让数字边缘发虚。
    m_fadeAnimation = new QPropertyAnimation(this, "windowOpacity", this);
    m_fadeAnimation->setDuration(120);
    m_fadeAnimation->setEasingCurve(QEasingCurve::OutCubic);
}

void HydrocapCountdownOverlay::start(const QRect& targetRect, int seconds)
{
    m_targetRect = targetRect;
    m_seconds = seconds > 0 ? seconds : 0;
    m_startSeconds = m_seconds;
    if (m_seconds <= 0) {
        hide();
        return;
    }

    m_fadeAnimation->stop();
    setWindowOpacity(0.0);
    applyPosition();
    show();
    raise();
    m_fadeAnimation->setStartValue(0.0);
    m_fadeAnimation->setEndValue(1.0);
    m_fadeAnimation->start();
    update();
}

void HydrocapCountdownOverlay::setTargetRect(const QRect& targetRect)
{
    if (m_targetRect == targetRect) {
        return;
    }
    m_targetRect = targetRect;
    // 隐藏期间只记下来，等 start()/下一次显示再定位；否则会把一个不该出现的叠层挪来挪去。
    if (isVisible() && m_seconds > 0) {
        applyPosition();
    }
}

void HydrocapCountdownOverlay::applyPosition()
{
    QRect host = m_targetRect;
    if (host.isEmpty()) {
        if (QScreen* screen = QGuiApplication::primaryScreen()) {
            host = screen->geometry();
        }
    }
    if (host.isEmpty()) {
        return;
    }

    // 浮层中心对准目标中心；再夹到目标所在的屏幕里，避免贴边时一半在屏外。
    const QPoint center = host.center();
    // QRect::center() 对偶数边长取的是 left + (size-1)/2；这里必须用同一个基准，
    // 否则浮层会比目标中心偏右下 1px，拖动计时器时看起来在漂。
    QPoint topLeft(center.x() - (kOverlaySize - 1) / 2,
                   center.y() - (kOverlaySize - 1) / 2);
    if (QScreen* screen = QGuiApplication::screenAt(center)) {
        const QRect area = screen->geometry();
        topLeft.setX(qBound(area.left(), topLeft.x(), area.right() - kOverlaySize + 1));
        topLeft.setY(qBound(area.top(), topLeft.y(), area.bottom() - kOverlaySize + 1));
    }
    move(topLeft);
}

void HydrocapCountdownOverlay::setSeconds(int seconds)
{
    const int next = seconds > 0 ? seconds : 0;
    const bool ticked = next != m_seconds;
    m_seconds = next;
    if (m_seconds <= 0) {
        finish();
        return;
    }

    // 每秒重新淡入一次，让“跳秒”有反馈；透明度从 0.55 起，不会低到看不见。
    if (ticked && isVisible()) {
        m_fadeAnimation->stop();
        setWindowOpacity(0.55);
        m_fadeAnimation->setStartValue(0.55);
        m_fadeAnimation->setEndValue(1.0);
        m_fadeAnimation->start();
    }
    update();
}

void HydrocapCountdownOverlay::finish()
{
    m_seconds = 0;
    if (m_fadeAnimation != nullptr) {
        m_fadeAnimation->stop();
    }
    setWindowOpacity(1.0);
    hide();
}

void HydrocapCountdownOverlay::setBackgroundColor(const QColor& color)
{
    if (!color.isValid()) {
        return;
    }
    m_backgroundColor = color;
    m_backgroundColor.setAlpha(255);
    update();
}

void HydrocapCountdownOverlay::paintEvent(QPaintEvent*)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);

    const QRectF panel = rect().adjusted(14, 14, -14, -14);

    // 根据背景明暗选择文字与描边颜色：默认白底黑字，用户改选深色底时自动换回浅色字。
    const int luminance = (m_backgroundColor.red() * 299 + m_backgroundColor.green() * 587
                           + m_backgroundColor.blue() * 114)
                          / 1000;
    const bool lightBackground = luminance >= 160;

    // 手动画一层由外向内加深的椭圆阴影。用 QGraphicsDropShadowEffect 也能做，但它会
    // 在每一帧把整窗离屏渲染一遍；倒计时只有 1 个数字，没必要付这个代价。
    painter.setPen(Qt::NoPen);
    for (int layer = 7; layer >= 1; --layer) {
        painter.setBrush(QColor(0, 0, 0, lightBackground ? 3 + layer * 2 : 6 + layer * 3));
        const qreal spread = layer * 2.0;
        painter.drawEllipse(panel.adjusted(-spread, -spread, spread, spread));
    }

    QColor background = m_backgroundColor;
    background.setAlpha(lightBackground ? 244 : 232);
    painter.setPen(QPen(lightBackground ? QColor(0, 0, 0, 32) : QColor(255, 255, 255, 45), 1.5));
    painter.setBrush(background);
    painter.drawEllipse(panel);

    // 进度环已去掉：圆环缩小后，环与数字的间距太窄，视觉上比留白更吵。倒计时的进度
    // 由每秒一次的脉冲和数字本身表达，不再画环。

    // 数字和说明各占一块矩形，中间留 8px 空隙；以前数字居中、说明从固定 y=92 开始，
    // 64pt 的数字往下压到说明上，看起来就是两行字叠在一起。
    const QRectF numberRect(panel.left(), panel.top() + 18.0, panel.width(),
                            panel.height() - 58.0);
    QFont numberFont = font();
    numberFont.setPointSize(46);
    numberFont.setBold(true);
    painter.setFont(numberFont);
    painter.setPen(QColor(0, 0, 0, lightBackground ? 30 : 120));
    painter.drawText(numberRect.translated(1.0, 2.0), Qt::AlignCenter,
                     QString::number(m_seconds));
    painter.setPen(lightBackground ? QColor(20, 22, 26) : QColor(250, 250, 250));
    painter.drawText(numberRect, Qt::AlignCenter, QString::number(m_seconds));

    const QRectF captionRect(panel.left(), panel.bottom() - 50.0, panel.width(), 20.0);
    QFont captionFont = font();
    captionFont.setPointSize(9);
    painter.setFont(captionFont);
    painter.setPen(lightBackground ? QColor(90, 97, 110) : QColor(208, 212, 222));
    painter.drawText(captionRect, Qt::AlignCenter, tr("即将开始录制"));
}

void HydrocapCountdownOverlay::excludeFromCapture()
{
    excludeWindowFromCapture(this);
}

void HydrocapCountdownOverlay::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    // winId() 只有原生窗口建出来之后才有效；repeat show 时再设一次是幂等的。
    excludeFromCapture();
}

} // namespace hydrocap::gui
