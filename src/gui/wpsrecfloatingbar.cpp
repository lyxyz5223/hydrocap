#include "gui/wpsrecfloatingbar.h"

#include "gui/wpsrecicons.h"

#include <QFont>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QShowEvent>

#include <windows.h>

namespace wpsrec::gui {
namespace {

/** @brief 悬浮条上的图标颜色：深色底上用浅色线条。 */
constexpr QColor kFloatingIconColor(0xee, 0xee, 0xee);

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

WpsRecFloatingBar::WpsRecFloatingBar(QWidget* parent)
    : QWidget(parent, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint)
{
    setWindowTitle(tr("wpsrecorder 录制中"));
    setObjectName(QStringLiteral("floatingBar"));
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setFixedHeight(52);

    auto* row = new QHBoxLayout(this);
    row->setContentsMargins(18, 8, 12, 8);
    row->setSpacing(10);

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

    m_pauseButton = new QPushButton(this);
    m_pauseButton->setObjectName(QStringLiteral("floatingPauseButton"));
    m_pauseButton->setIcon(icon(WpsRecIcon::Pause, kFloatingIconColor));
    m_pauseButton->setIconSize(QSize(18, 18));
    m_pauseButton->setFixedSize(34, 34);
    m_pauseButton->setToolTip(tr("暂停"));
    m_stopButton = new QPushButton(this);
    m_stopButton->setObjectName(QStringLiteral("floatingStopButton"));
    m_stopButton->setIcon(icon(WpsRecIcon::Stop, QColor(0xe5, 0x39, 0x35)));
    m_stopButton->setIconSize(QSize(18, 18));
    m_stopButton->setFixedSize(34, 34);
    m_stopButton->setToolTip(tr("停止"));

    row->addWidget(m_dot);
    row->addWidget(m_stateLabel);
    row->addSpacing(6);
    row->addWidget(m_elapsedLabel);
    row->addSpacing(6);
    row->addWidget(m_pauseButton);
    row->addWidget(m_stopButton);

    // 背景不写进样式表：paintEvent 已经画了圆角底，两边都画会叠出两层半透明。
    setStyleSheet(QStringLiteral(
        "QLabel{color:#eeeeee;}"
        "QPushButton{background:rgba(255,255,255,28);border:none;border-radius:8px;"
        "padding:0px;}"
        "QPushButton:hover{background:rgba(255,255,255,50);}"));

    connect(m_pauseButton, &QPushButton::clicked, this, &WpsRecFloatingBar::pauseToggled);
    connect(m_stopButton, &QPushButton::clicked, this, &WpsRecFloatingBar::stopRequested);

    setState(QStringLiteral("#e53935"), tr("正在录制"));
}

void WpsRecFloatingBar::setElapsedText(const QString& text)
{
    m_elapsedLabel->setText(text);
}

void WpsRecFloatingBar::setPaused(bool paused)
{
    m_paused = paused;
    // 悬浮条只放图标：暂停时显示"播放"（继续），录制时显示"暂停"；文案放 tooltip，
    // 不占横向空间，也避免深色底上小字看不清。
    m_pauseButton->setIcon(icon(paused ? WpsRecIcon::Play : WpsRecIcon::Pause,
                                kFloatingIconColor));
    m_pauseButton->setToolTip(paused ? tr("继续") : tr("暂停"));
    setState(paused ? QStringLiteral("#fb8c00") : QStringLiteral("#e53935"),
             paused ? tr("已暂停") : tr("正在录制"));
}

void WpsRecFloatingBar::setState(const QString& color, const QString& text)
{
    m_dot->setStyleSheet(QStringLiteral("background:%1;border-radius:6px;").arg(color));
    m_stateLabel->setText(text);
}

void WpsRecFloatingBar::paintEvent(QPaintEvent*)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(QPen(QColor(255, 255, 255, 40), 1));
    painter.setBrush(QColor(28, 28, 30, 235));
    painter.drawRoundedRect(rect().adjusted(1, 1, -1, -1), 12, 12);
}

void WpsRecFloatingBar::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        m_dragging = true;
        m_dragOffset = event->globalPosition().toPoint() - frameGeometry().topLeft();
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void WpsRecFloatingBar::mouseMoveEvent(QMouseEvent* event)
{
    if (m_dragging) {
        move(event->globalPosition().toPoint() - m_dragOffset);
        event->accept();
        return;
    }
    QWidget::mouseMoveEvent(event);
}

void WpsRecFloatingBar::mouseReleaseEvent(QMouseEvent* event)
{
    m_dragging = false;
    QWidget::mouseReleaseEvent(event);
}

void WpsRecFloatingBar::mouseDoubleClickEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        emit restoreRequested();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

void WpsRecFloatingBar::excludeFromCapture()
{
    // 失败不做补偿：早于 Win10 2004 的系统没有 WDA_EXCLUDEFROMCAPTURE，那时悬浮条
    // 会出现在画面里，但录制本身照常。
    (void)excludeWindowFromCapture(this);
}

void WpsRecFloatingBar::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    // winId() 只有在原生窗口建出来之后才有效；放到 showEvent 里做，repeat show 时
    // 再设一次也没坏处（幂等）。
    excludeFromCapture();
}

} // namespace wpsrec::gui
