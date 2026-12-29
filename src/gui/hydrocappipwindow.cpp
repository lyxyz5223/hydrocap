#include "gui/hydrocappipwindow.h"

#include <QContextMenuEvent>
#include <QHideEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QTimer>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <utility>

#ifdef _WIN32
#    include <windows.h>
#endif

namespace hydrocap::gui {
namespace {

/** 编辑状态下按下的区域离右下角多近算"缩放"而不是"拖动"。 */
constexpr int g_resizeHandle = 20;

/** 预览刷新节奏：与摄像头常见帧率一致，再高只是白画。 */
// 屏幕预览只是让用户确认构图，不是成片内容。20 fps 足够看清人脸和位置，
// 又能把 DWM 合成、QImage 缩放和事件循环的开销压下来——录制时整机鼠标的
// 跟手感对这些开销很敏感。
constexpr int g_refreshMs = 50;

/** 窗口宽度的上下限（逻辑像素），避免拖成一条线或盖住半屏。 */
constexpr int g_minWidth = 64;
constexpr int g_maxWidth = 1600;

} // namespace

HydrocapPipWindow::HydrocapPipWindow(QWidget* parent)
    : QWidget(parent, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                           | Qt::WindowDoesNotAcceptFocus)
{
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setMouseTracking(true);
    setWindowTitle(QStringLiteral("hydrocap-pip"));
    resize(320, 180);

    m_timer = new QTimer(this);
    m_timer->setInterval(g_refreshMs);
    connect(m_timer, &QTimer::timeout, this, [this] { updateFrame(); });
    // 不在构造里启动：窗口默认是隐藏的，showEvent() 再开、hideEvent() 里停，
    // 隐藏期间连一次 50 ms 的定时器回调都不要有。
}

HydrocapPipWindow::~HydrocapPipWindow() = default;

void HydrocapPipWindow::setImageProvider(std::function<QImage()> provider)
{
    m_provider = std::move(provider);
    // 第一次给 provider 时不管窗口是否可见都先取一帧：测试会直接 render() 一个
    // 还没 show() 的窗口，真实使用里也能保证 show() 后第一帧立即可用。
    if (m_provider) {
        m_frame = m_provider();
    }
    update();
}

void HydrocapPipWindow::updateFrame()
{
    // 预览窗口隐藏时不要继续拉整帧、触发 update()：定时器原来一直在跑，
    // 用户把“屏幕上显示画中画”关掉之后仍在白白消耗 UI 线程。
    if (!isVisible() || !m_provider) {
        return;
    }
    const QImage image = m_provider();
    if (image.isNull()) {
        return;
    }
    m_frame = image;
    update();
}

void HydrocapPipWindow::setClickThrough(bool enabled)
{
    if (m_clickThrough == enabled) {
        return;
    }
    m_clickThrough = enabled;
    applyClickThrough();
    emit clickThroughChanged(enabled);
}

void HydrocapPipWindow::applyClickThrough()
{
#ifdef _WIN32
    // Qt 的 Qt::WindowTransparentForInput 只能在创建窗口前生效，运行时切换只能走
    // Win32：WS_EX_TRANSPARENT 让命中测试跳过本窗口，WS_EX_LAYERED 是它生效的前提。
    HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(winId()));
    if (hwnd == nullptr) {
        return;
    }
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (m_clickThrough) {
        style |= WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
    } else {
        style &= ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT);
    }
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, style);
#endif
    setCursor(m_clickThrough ? Qt::ArrowCursor : Qt::OpenHandCursor);
}

QRectF HydrocapPipWindow::normalizedRect(const QRect& frameRect) const
{
    if (!frameRect.isValid() || frameRect.width() <= 0 || frameRect.height() <= 0) {
        return {};
    }
    const QRect box = frameGeometry();
    // 用浮点算：真实屏幕上窗口位置是整像素，除下来本来就有小数；这里四舍五入到
    // 0.001 更没有必要，保留原值，夹取交给 applyNormalizedRect 与摄像头参数那侧。
    return QRectF(static_cast<qreal>(box.x() - frameRect.x()) / frameRect.width(),
                  static_cast<qreal>(box.y() - frameRect.y()) / frameRect.height(),
                  static_cast<qreal>(box.width()) / frameRect.width(),
                  static_cast<qreal>(box.height()) / frameRect.height());
}

void HydrocapPipWindow::applyNormalizedRect(const QRect& frameRect, const QRectF& normalized)
{
    if (!frameRect.isValid() || frameRect.isEmpty()) {
        return;
    }
    const int width = std::clamp(static_cast<int>(std::lround(normalized.width() * frameRect.width())),
                                 g_minWidth, g_maxWidth);
    // 高度按窗口当前纵横比算：归一化矩形里的高度是"成片里的高度"，窗口显示的是摄像头
    // 原始比例，两者通常不一致，直接用前者会把预览拉变形。
    const qreal aspect = m_frame.isNull() || m_frame.width() <= 0
                             ? 9.0 / 16.0
                             : static_cast<qreal>(m_frame.height()) / m_frame.width();
    const int height = std::max(1, static_cast<int>(std::lround(width * aspect)));
    const int x = frameRect.x() + static_cast<int>(std::lround(normalized.x() * frameRect.width()));
    const int y = frameRect.y() + static_cast<int>(std::lround(normalized.y() * frameRect.height()));
    setGeometry(x, y, width, height);
}

void HydrocapPipWindow::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    // 只在可见期间拉帧；隐藏后 hideEvent() 会把它停掉，不再每 50 ms 空转。
    m_timer->start();
    // 定时器 50 ms 才到下一次，刚显示时先补一帧，避免先闪一下“等待摄像头画面…”。
    QTimer::singleShot(0, this, [this] { updateFrame(); });
#ifdef _WIN32
    // 预览窗口必须排除在录制之外：它显示的画面和成片里的画中画是同一幅，不排除的话
    // 录出来会多出"屏幕上的那一块"，位置还和成片里的那块对不上。
    // WDA_EXCLUDEFROMCAPTURE 要 Win10 2004+；更早的系统没有这个值，失败就退化成会被录进去，
    // 与不做这一步时一致，不会更糟。
    HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(winId()));
    if (hwnd != nullptr) {
        (void)SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
    }
#endif
}

void HydrocapPipWindow::hideEvent(QHideEvent* event)
{
    QWidget::hideEvent(event);
    // 隐藏后彻底停掉：即使槽函数里再判断 isVisible()，定时器本身每 50 ms 唤醒一次
    // 也是白耗 CPU，用户要的是"不显示就不工作"。
    m_timer->stop();
}

void HydrocapPipWindow::paintEvent(QPaintEvent* event)
{
    static_cast<void>(event);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);

    const QRectF box = QRectF(rect()).adjusted(1.0, 1.0, -1.0, -1.0);
    QPainterPath path;
    path.addRoundedRect(box, 10.0, 10.0);

    painter.fillPath(path, QColor(18, 18, 20));

    if (!m_frame.isNull()) {
        painter.save();
        painter.setClipPath(path);
        // KeepAspectRatioByExpanding + 居中：窗口比例和摄像头画面比例不一致时，
        // 宁可裁掉一点边也不要拉伸（人脸被拉扁比裁边难看得多）。
        const QSize target = m_frame.size().scaled(size(), Qt::KeepAspectRatioByExpanding);
        const QRect targetRect(QPoint((width() - target.width()) / 2, (height() - target.height()) / 2),
                               target);
        painter.drawImage(targetRect, m_frame);
        painter.restore();
    } else {
        painter.setPen(QColor(220, 220, 220));
        painter.drawText(rect(), Qt::AlignCenter, tr("等待摄像头画面…"));
    }

    auto accent = palette().highlight().color();
    accent.setAlpha(m_clickThrough ? 120 : 255);
    QPen border(accent);
    border.setWidthF(2.0);
    painter.setPen(border);
    painter.setBrush(Qt::NoBrush);
    painter.drawPath(path);

    if (!m_clickThrough) {
        // 右下角的缩放提示：不放这个抓手，没人知道这里能拖大小。
        painter.setPen(QPen(accent, 2.0));
        const int cx = width() - 6;
        const int cy = height() - 6;
        for (int i = 0; i < 3; ++i) {
            const int offset = 4 + i * 5;
            painter.drawLine(cx - offset, cy, cx, cy - offset);
        }
    }
}

void HydrocapPipWindow::mousePressEvent(QMouseEvent* event)
{
    if (m_clickThrough || event->button() != Qt::LeftButton) {
        QWidget::mousePressEvent(event);
        return;
    }
    m_pressGlobal = event->globalPosition().toPoint();
    m_pressGeometry = frameGeometry();
    const QPoint local = event->position().toPoint();
    const bool nearCorner = local.x() >= width() - g_resizeHandle && local.y() >= height() - g_resizeHandle;
    m_drag = nearCorner ? Drag::Resize : Drag::Move;
    setCursor(nearCorner ? Qt::SizeFDiagCursor : Qt::ClosedHandCursor);
    event->accept();
}

void HydrocapPipWindow::mouseMoveEvent(QMouseEvent* event)
{
    if (m_drag == Drag::None) {
        if (!m_clickThrough) {
            const QPoint local = event->position().toPoint();
            const bool nearCorner =
                local.x() >= width() - g_resizeHandle && local.y() >= height() - g_resizeHandle;
            setCursor(nearCorner ? Qt::SizeFDiagCursor : Qt::OpenHandCursor);
        }
        QWidget::mouseMoveEvent(event);
        return;
    }

    const QPoint delta = event->globalPosition().toPoint() - m_pressGlobal;
    if (m_drag == Drag::Move) {
        move(m_pressGeometry.topLeft() + delta);
    } else {
        const int width = std::clamp(m_pressGeometry.width() + delta.x(), g_minWidth, g_maxWidth);
        // 跟着鼠标缩放时保持纵横比，否则拖动会把预览拉变形，和成片里的比例对不上。
        const qreal aspect = m_frame.isNull() || m_frame.width() <= 0
                                 ? 9.0 / 16.0
                                 : static_cast<qreal>(m_frame.height()) / m_frame.width();
        const int height = std::max(1, static_cast<int>(std::lround(width * aspect)));
        setGeometry(m_pressGeometry.x(), m_pressGeometry.y(), width, height);
    }
    emit geometryEdited();
    event->accept();
}

void HydrocapPipWindow::mouseReleaseEvent(QMouseEvent* event)
{
    if (m_drag != Drag::None) {
        m_drag = Drag::None;
        setCursor(m_clickThrough ? Qt::ArrowCursor : Qt::OpenHandCursor);
        emit geometryEdited();
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

void HydrocapPipWindow::wheelEvent(QWheelEvent* event)
{
    if (m_clickThrough) {
        event->ignore();
        return;
    }
    const int steps = event->angleDelta().y() / 120;
    if (steps == 0) {
        return;
    }
    const int nextWidth = std::clamp(width() + steps * 24, g_minWidth, g_maxWidth);
    const qreal aspect = m_frame.isNull() || m_frame.width() <= 0
                             ? 9.0 / 16.0
                             : static_cast<qreal>(m_frame.height()) / m_frame.width();
    const int nextHeight = std::max(1, static_cast<int>(std::lround(nextWidth * aspect)));
    // 以中心为锚缩放：右下角为锚会让窗口往右下跑，用户还得再挪回来。
    const QPoint center = frameGeometry().center();
    setGeometry(center.x() - nextWidth / 2, center.y() - nextHeight / 2, nextWidth, nextHeight);
    emit geometryEdited();
    event->accept();
}

void HydrocapPipWindow::contextMenuEvent(QContextMenuEvent* event)
{
    if (m_clickThrough) {
        // 已经穿透了，菜单也弹不出来——这正是"想解除穿透"必须有个窗口外入口的原因。
        event->ignore();
        return;
    }
    QMenu menu(this);
    QAction* through = menu.addAction(tr("鼠标穿透（点不到它，也不挡下面的窗口）"));
    through->setCheckable(true);
    through->setChecked(m_clickThrough);
    menu.addSeparator();
    QAction* hide = menu.addAction(tr("隐藏画中画"));
    QAction* chosen = menu.exec(event->globalPos());
    if (chosen == through) {
        setClickThrough(!m_clickThrough);
    } else if (chosen == hide) {
        emit hideRequested();
    }
}

} // namespace hydrocap::gui
