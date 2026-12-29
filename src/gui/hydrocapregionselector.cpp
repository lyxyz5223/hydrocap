#include "gui/hydrocapregionselector.h"

#include "gui/hydrocapscreengeometry.h"

#include <QEventLoop>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QScreen>
#include <QVector>
#include <QWidget>

#include <algorithm>

namespace hydrocap::gui {

/**
 * @brief 所有遮罩共享的选择状态。
 * @note 放在文件作用域而不是匿名命名空间：`HydrocapRegionOverlay` 带 `Q_OBJECT`，
 *       moc 处理匿名命名空间里的类会出问题；名字本身已经带了 hydrocap 前缀，不会撞。
 */
struct HydrocapSelectionState {
    QVector<HydrocapScreenMap> maps; /**< 换算表，开框选时算一次（枚举显示器不便宜）。 */
    QVector<QWidget*> overlays;    /**< 所有屏上的遮罩，重画时一起刷。 */
    QRect logical;                 /**< 当前选择（Qt 全局逻辑坐标）。 */
    QPoint origin;                 /**< 按下点（逻辑坐标）。 */
    bool dragging{false};          /**< 是否正在拖。 */
    bool done{false};              /**< 是否已结束。 */
    bool cancelled{false};         /**< 是否被取消。 */
    QEventLoop* loop{nullptr};     /**< 结束时要退出的循环。 */
};

/**
 * @brief 一块屏上的遮罩窗口。
 */
class HydrocapRegionOverlay final : public QWidget {
    Q_OBJECT

public:
    HydrocapRegionOverlay(HydrocapSelectionState& state, QScreen* screen, QWidget* parent)
        : QWidget(parent, Qt::Window | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint)
        , m_state(state)
        , m_screen(screen)
    {
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_DeleteOnClose);
        setCursor(Qt::CrossCursor);
        setMouseTracking(true);
        setFocusPolicy(Qt::StrongFocus);
        setGeometry(screen->geometry());
        setWindowTitle(tr("选择录制区域"));
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, false);

        const QRect localRect = m_state.logical.translated(-geometry().topLeft());
        const QRect selected = localRect.intersected(rect());

        // 整块屏压暗，选区挖空（用 CompositionMode_Clear 挖出真实的洞，
        // 这样用户能看清选区下面的内容，而不是看一层更浅的灰）。
        painter.fillRect(rect(), QColor(0, 0, 0, 110));
        if (!selected.isEmpty()) {
            painter.setCompositionMode(QPainter::CompositionMode_Clear);
            painter.fillRect(selected, Qt::transparent);
            painter.setCompositionMode(QPainter::CompositionMode_SourceOver);

            QPen pen(palette().highlight(), 2);
            painter.setPen(pen);
            painter.drawRect(selected.adjusted(0, 0, -1, -1));

            // 尺寸按物理像素显示：录出来是多少，这里就写多少。
            const QRect physical =
                logicalToPhysical(m_state.logical, m_state.maps);
            const QString text = physical.isEmpty()
                                     ? tr("区域无效")
                                     : tr("%1 × %2").arg(physical.width()).arg(physical.height());
            const QPoint textAnchor = selected.topLeft() + QPoint(6, -22);
            const QRect textRect(textAnchor, QSize(140, 20));
            painter.fillRect(textRect.adjusted(-4, -2, 4, 2), palette().highlight());
            painter.setPen(palette().highlightedText().color());
            painter.drawText(textRect, Qt::AlignLeft | Qt::AlignVCenter, text);
        }

        if (!m_state.dragging) {
            painter.setPen(Qt::white);
            const QString hint = tr("拖动鼠标框选录制区域；按 Esc 取消");
            QRect hintRect = rect().adjusted(0, 0, 0, -60);
            painter.drawText(hintRect, Qt::AlignHCenter | Qt::AlignBottom, hint);
        }
    }

    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::RightButton) {
            m_state.cancelled = true;
            m_state.done = true;
            if (m_state.loop != nullptr) {
                m_state.loop->quit();
            }
            return;
        }
        if (event->button() != Qt::LeftButton) {
            return;
        }
        m_state.origin = mapToGlobal(event->pos());
        m_state.logical = QRect(m_state.origin, QSize());
        m_state.dragging = true;
        repaintAll();
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        if (!m_state.dragging) {
            return;
        }
        // 拖到本屏之外时夹在本屏里：跨屏的选择在采集层只有一块矩形可用，
        // 与其猜一个不存在的并集，不如明确限制在一块屏内。
        const QPoint global = mapToGlobal(event->pos());
        const QRect bounds = m_screen->geometry();
        const QPoint clamped(std::clamp(global.x(), bounds.left(), bounds.right()),
                             std::clamp(global.y(), bounds.top(), bounds.bottom()));
        m_state.logical = QRect(m_state.origin, clamped).normalized();
        repaintAll();
    }

    void mouseReleaseEvent(QMouseEvent* event) override
    {
        if (event->button() != Qt::LeftButton || !m_state.dragging) {
            return;
        }
        m_state.dragging = false;
        m_state.done = true;
        if (m_state.loop != nullptr) {
            m_state.loop->quit();
        }
    }

    void keyPressEvent(QKeyEvent* event) override
    {
        if (event->key() == Qt::Key_Escape) {
            m_state.cancelled = true;
            m_state.done = true;
            if (m_state.loop != nullptr) {
                m_state.loop->quit();
            }
            return;
        }
        QWidget::keyPressEvent(event);
    }

private:
    /** @brief 让所有屏上的遮罩一起重画（选区跨屏时两块都要更新）。 */
    void repaintAll()
    {
        for (QWidget* overlay : m_state.overlays) {
            if (overlay != nullptr) {
                overlay->update();
            }
        }
    }

    HydrocapSelectionState& m_state; /**< 共享状态。 */
    QScreen* m_screen;             /**< 本遮罩所属屏幕。 */
};

QRect selectCaptureRegion(QWidget* parent)
{
    HydrocapSelectionState state;
    state.maps = screenMaps();

    QEventLoop loop;
    state.loop = &loop;

    QVector<HydrocapRegionOverlay*> overlays;
    const auto screens = QGuiApplication::screens();
    overlays.reserve(screens.size());
    for (QScreen* screen : screens) {
        auto* overlay = new HydrocapRegionOverlay(state, screen, parent);
        state.overlays.push_back(overlay);
        overlays.push_back(overlay);
        overlay->show();
        overlay->raise();
        overlay->activateWindow();
        overlay->setFocus(Qt::ActiveWindowFocusReason);
    }

    if (!overlays.isEmpty()) {
        loop.exec();
    }

    // 清理：撤掉所有遮罩。用 close() 而不是 delete，走 WA_DeleteOnClose 的延迟删除，
    // 避免在事件循环刚退出的栈上析构正在投递事件的窗口。
    for (HydrocapRegionOverlay* overlay : overlays) {
        if (overlay != nullptr) {
            overlay->close();
        }
    }
    state.loop = nullptr;

    if (state.cancelled || state.logical.isEmpty()) {
        return {};
    }
    return logicalToPhysical(state.logical, state.maps);
}

} // namespace hydrocap::gui

// AUTOMOC：本文件里有带 Q_OBJECT 的类，需要把生成的 moc 包含进来。
#include "hydrocapregionselector.moc"
