#include "gui/hydrocapregionframeoverlay.h"

#include "gui/hydrocaptargetframe.h"
#include "gui/hydrocapwindowband.h"

#include <QPainter>
#include <QShowEvent>

#include <algorithm>

#include <windows.h>

namespace hydrocap::gui {
namespace {

/** @brief 边框条的逻辑厚度；两条像素的虚线画在这里面，留足抗锯齿/高 DPI 余量。 */
constexpr int kEdgeThickness = 6;

/**
 * @brief 把窗口排除出屏幕捕获。
 * @note 与悬浮条、倒计时同一套逻辑：Win10 2004+ 才有 WDA_EXCLUDEFROMCAPTURE，失败不补偿。
 */
void excludeWindowFromCapture(QWidget* widget)
{
    const HWND handle = reinterpret_cast<HWND>(widget->winId());
    if (handle != nullptr) {
        (void)SetWindowDisplayAffinity(handle, WDA_EXCLUDEFROMCAPTURE);
    }
}

constexpr Qt::WindowFlags edgeWindowFlags()
{
    return Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
        | Qt::WindowTransparentForInput | Qt::WindowDoesNotAcceptFocus;
}

void applyWindowAttributes(QWidget* widget)
{
    widget->setAttribute(Qt::WA_TranslucentBackground);
    widget->setAttribute(Qt::WA_ShowWithoutActivating);
    widget->setAttribute(Qt::WA_TransparentForMouseEvents);
    widget->setAttribute(Qt::WA_QuitOnClose, false);
}

/** @brief 下/左/右三条边框的窗口；上边由 HydrocapRegionFrameOverlay 自己兼任。 */
class EdgeWindow final : public QWidget {
public:
    EdgeWindow(QWidget* parent, const QRect* target)
        : QWidget(parent, edgeWindowFlags())
        , m_target(target)
    {
        applyWindowAttributes(this);
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        if (m_target == nullptr || m_target->isEmpty()) {
            return;
        }
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.translate(-geometry().topLeft());
        paintTargetFrame(painter, *m_target);
    }

    void showEvent(QShowEvent* event) override
    {
        QWidget::showEvent(event);
        excludeWindowFromCapture(this);
    }

private:
    const QRect* m_target; /**< 指向所属提示框的 m_targetRect，生命周期由父对象保证。 */
};

/** @brief 把目标矩形均分成上/下/左/右四条窄边。目标太小时退化为合理的非空矩形。 */
void edgeRects(const QRect& target, QRect rects[4])
{
    const int thickness = std::min(kEdgeThickness, std::min(target.width(), target.height()));
    rects[0] = QRect(target.left(), target.top(), target.width(), thickness);
    rects[1] = QRect(target.left(), target.bottom() - thickness + 1, target.width(), thickness);
    rects[2] = QRect(target.left(), target.top(), thickness, target.height());
    rects[3] = QRect(target.right() - thickness + 1, target.top(), thickness, target.height());
}

} // namespace

HydrocapRegionFrameOverlay::HydrocapRegionFrameOverlay(QWidget* parent)
    : QWidget(parent, edgeWindowFlags())
{
    setWindowTitle(tr("hydrocap 录制范围提示框"));
    setObjectName(QStringLiteral("regionFrameOverlay"));
    applyWindowAttributes(this);
    for (QWidget*& edge : m_edges) {
        edge = new EdgeWindow(this, &m_targetRect);
    }
    m_edges[0]->setObjectName(QStringLiteral("regionFrameOverlayBottom"));
    m_edges[1]->setObjectName(QStringLiteral("regionFrameOverlayLeft"));
    m_edges[2]->setObjectName(QStringLiteral("regionFrameOverlayRight"));
}

QColor HydrocapRegionFrameOverlay::frameColor() noexcept
{
    return targetFrameColor();
}

QRect HydrocapRegionFrameOverlay::frameBounds() const
{
    if (m_targetRect.isEmpty()) {
        return QRect();
    }
    QRect bounds = geometry();
    for (QWidget* edge : m_edges) {
        if (edge != nullptr) {
            bounds = bounds.united(edge->geometry());
        }
    }
    return bounds;
}

void HydrocapRegionFrameOverlay::showFor(const QRect& targetRect)
{
    if (targetRect.isEmpty()) {
        hideFrame();
        return;
    }
    const bool unchanged = isVisible() && m_targetRect == targetRect;
    if (unchanged) {
        return;
    }

    const QSize previousSize = m_targetRect.size();
    m_targetRect = targetRect;
    QRect rects[4];
    edgeRects(targetRect, rects);
    QWidget* const widgets[4] = {this, m_edges[0], m_edges[1], m_edges[2]};
    const bool sizeChanged = previousSize != targetRect.size();

    // 先摆位置再显示，避免窗口在旧位置闪一下。只改几何、不每帧 raise()/update()：
    // 移动时边框相对窗口的像素内容没有变，重绘是多余的；只有尺寸变化才需要重画。
    for (int i = 0; i < 4; ++i) {
        QWidget* widget = widgets[i];
        if (widget == nullptr) {
            continue;
        }
        if (widget->geometry() != rects[i]) {
            widget->setGeometry(rects[i]);
            if (sizeChanged && widget->isVisible()) {
                widget->update();
            }
        }
        if (!widget->isVisible()) {
            widget->show();
        }
    }
    applyHighBand();
}

void HydrocapRegionFrameOverlay::hideFrame()
{
    m_targetRect = QRect();
    if (isVisible()) {
        hide();
    }
    for (QWidget* edge : m_edges) {
        if (edge != nullptr && edge->isVisible()) {
            edge->hide();
        }
    }
}

void HydrocapRegionFrameOverlay::setHighBandEnabled(bool enabled)
{
    m_highBandEnabled = enabled;
    if (isVisible()) {
        applyHighBand();
    }
}

void HydrocapRegionFrameOverlay::applyHighBand()
{
    QWidget* const widgets[4] = {this, m_edges[0], m_edges[1], m_edges[2]};
    for (QWidget* widget : widgets) {
        if (widget != nullptr && widget->isVisible()) {
            applyWindowBand(widget, m_highBandEnabled);
        }
    }
}

void HydrocapRegionFrameOverlay::paintEvent(QPaintEvent*)
{
    if (m_targetRect.isEmpty()) {
        return;
    }
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.translate(-geometry().topLeft());
    paintTargetFrame(painter, m_targetRect);
}

void HydrocapRegionFrameOverlay::excludeFromCapture()
{
    excludeWindowFromCapture(this);
}

void HydrocapRegionFrameOverlay::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    // winId() 只有原生窗口建出来之后才有效；重复 show 时再设一次是幂等的。
    excludeFromCapture();
}

} // namespace hydrocap::gui
