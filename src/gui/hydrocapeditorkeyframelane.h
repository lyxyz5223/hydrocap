#pragma once

#include <QAction>
#include <QApplication>
#include <QContextMenuEvent>
#include <QCoreApplication>
#include <QFocusEvent>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPen>
#include <QPointer>
#include <QPolygonF>
#include <QString>
#include <QVector>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>
#include <utility>

namespace hydrocap::gui::editor {

class KeyframeLane final : public QWidget {
public:
    struct Row {
        QString label;
        QVector<qint64> markers;
    };

    explicit KeyframeLane(QWidget* parent = nullptr) : QWidget(parent)
    {
        setObjectName(QStringLiteral("editorKeyframeLane"));
        setAccessibleName(QCoreApplication::translate("KeyframeLane", "关键帧轨道"));
        setToolTip(QCoreApplication::translate("KeyframeLane",
            "单击定位，拖动移动关键帧；按 Delete 或使用右键菜单删除关键帧。"));
        setFocusPolicy(Qt::StrongFocus);
        setFixedHeight(0);
    }

    std::function<void(qint64)> seek;
    std::function<bool(int, qint64, qint64)> moveKey;
    std::function<void(int, qint64)> removeKey;

    void setData(QVector<Row> rows, qint64 start, qint64 end, qint64 playhead,
                 double pixelsPerSecond, int offset, int gutter)
    {
        const double scale = std::isfinite(pixelsPerSecond) && pixelsPerSecond > 0
            ? pixelsPerSecond : 1.0;
        gutter = std::max(0, gutter);
        const auto sameRow = [](const Row& a, const Row& b) {
            return a.label == b.label && a.markers == b.markers;
        };
        const bool rowsChanged = !std::equal(m_rows.cbegin(), m_rows.cend(),
                                              rows.cbegin(), rows.cend(), sameRow);
        const bool rangeChanged = m_start != start || m_end != end;
        const bool viewChanged = m_scale != scale || m_offset != offset || m_gutter != gutter;
        if (!rowsChanged && !rangeChanged && !viewChanged && m_playhead == playhead) {
            return;
        }
        if (rowsChanged && m_selected
                && (m_selected->row >= rows.size()
                    || m_rows[m_selected->row].label != rows[m_selected->row].label)) {
            m_selected.reset();
        }
        m_start = start;
        m_end = end;
        m_playhead = playhead;
        m_scale = scale;
        m_offset = offset;
        m_gutter = gutter;
        if (rowsChanged) {
            m_rows = std::move(rows);
            const int newHeight = int(m_rows.size()) * rowHeight;
            if (newHeight != height()) {
                setFixedHeight(newHeight);
            }
        }
        if (m_selected && !contains(*m_selected)) {
            m_selected.reset();
        }
        if (m_press && (!m_selected || m_press->marker != *m_selected || viewChanged || rangeChanged)) {
            m_press.reset();
        }
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        const auto colors = palette();
        const QRect body(m_gutter, 0, std::max(0, width() - m_gutter), height());
        p.fillRect(rect(), colors.base());
        for (int row = 0; row < m_rows.size(); ++row) {
            const int y = row * rowHeight;
            p.fillRect(QRect(0, y, m_gutter, rowHeight), colors.button());
            if (row % 2 != 0) {
                p.fillRect(QRect(body.x(), y, body.width(), rowHeight), colors.alternateBase());
            }
            const int textWidth = std::max(0, m_gutter - 16);
            p.setPen(colors.buttonText().color());
            p.drawText(QRect(8, y, textWidth, rowHeight), Qt::AlignVCenter,
                       p.fontMetrics().elidedText(m_rows[row].label, Qt::ElideRight, textWidth));
        }
        if (body.isEmpty()) {
            return;
        }

        p.setClipRect(body);
        if (m_start < m_end) {
            const double left = std::max(double(m_gutter), xAt(m_start));
            const double right = std::min(double(width()), rangeRight());
            if (right > left) {
                auto tint = colors.highlight().color();
                tint.setAlpha(38);
                p.fillRect(QRectF(left, 0, right - left, height()), tint);
            }
        }
        const double cursor = xAt(m_playhead);
        if (cursor >= body.left() && cursor <= body.right()) {
            p.setPen(colors.highlight().color());
            p.drawLine(QLineF(cursor, 0, cursor, height()));
        }
        p.setRenderHint(QPainter::Antialiasing);
        for (int row = 0; row < m_rows.size(); ++row) {
            for (const qint64 time : m_rows[row].markers) {
                if (!inRange(time)) {
                    continue;
                }
                const Marker marker{row, time};
                if (m_selected != marker) {
                    drawMarker(p, marker, false, 1.0, false);
                }
            }
        }
        if (m_selected && contains(*m_selected)) {
            drawMarker(p, *m_selected, true, m_press && m_press->ghost ? 0.35 : 1.0, false);
        }
        if (m_press && m_press->ghost) {
            drawMarker(p, {m_press->marker.row, *m_press->ghost}, true, 0.85, true);
        }
    }

    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() != Qt::LeftButton) {
            QWidget::mousePressEvent(event);
            return;
        }
        setFocus(Qt::MouseFocusReason);
        const QPointF point = event->position();
        if (const auto marker = markerAt(point)) {
            m_selected = marker;
            m_press = Press{*marker, point, std::nullopt};
            update();
            event->accept();
        } else if (pointInRange(point)) {
            m_selected.reset();
            update();
            event->accept();
            const auto callback = seek;
            if (callback) {
                callback(timeFromX(point.x()));
            }
        } else {
            QWidget::mousePressEvent(event);
        }
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        if (!m_press || !event->buttons().testFlag(Qt::LeftButton)) {
            QWidget::mouseMoveEvent(event);
            return;
        }
        updateGhost(event->position().x());
        event->accept();
    }

    void mouseReleaseEvent(QMouseEvent* event) override
    {
        if (event->button() != Qt::LeftButton || !m_press) {
            QWidget::mouseReleaseEvent(event);
            return;
        }
        updateGhost(event->position().x());
        const Press press = *m_press;
        m_press.reset();
        update();
        event->accept();

        if (!press.ghost) {
            const auto callback = seek;
            if (callback) {
                callback(press.marker.time);
            }
            return;
        }
        const auto callback = moveKey;
        if (!callback || *press.ghost == press.marker.time) {
            return;
        }
        const QString label = m_rows[press.marker.row].label;
        const qint64 start = m_start;
        const qint64 end = m_end;
        const QPointer<KeyframeLane> self(this);
        if (callback(press.marker.row, press.marker.time, *press.ghost) && self
            && m_start == start && m_end == end && press.marker.row < m_rows.size()
            && m_rows[press.marker.row].label == label) {
            // The model can refresh this widget synchronously during either callback.
            m_selected = Marker{press.marker.row, *press.ghost};
            update();
            const auto seekCallback = seek;
            if (seekCallback) {
                seekCallback(*press.ghost);
            }
        }
    }

    void keyPressEvent(QKeyEvent* event) override
    {
        if (event->key() == Qt::Key_Escape && m_press) {
            m_press.reset();
            update();
            event->accept();
        } else if (event->key() == Qt::Key_Delete && m_selected && contains(*m_selected)) {
            const Marker marker = *m_selected;
            const auto callback = removeKey;
            m_press.reset();
            update();
            event->accept();
            if (callback) {
                callback(marker.row, marker.time);
            }
        } else {
            QWidget::keyPressEvent(event);
        }
    }

    void focusOutEvent(QFocusEvent* event) override
    {
        if (m_press) {
            m_press.reset();
            update();
        }
        QWidget::focusOutEvent(event);
    }

    void contextMenuEvent(QContextMenuEvent* event) override
    {
        const auto marker = event->reason() == QContextMenuEvent::Keyboard
            ? m_selected : markerAt(event->pos());
        if (!marker || !contains(*marker)) {
            QWidget::contextMenuEvent(event);
            return;
        }
        setFocus(Qt::MouseFocusReason);
        m_selected = marker;
        m_press.reset();
        update();
        event->accept();

        QMenu menu;
        auto* jump = menu.addAction(QCoreApplication::translate("KeyframeLane", "定位到关键帧"));
        auto* remove = menu.addAction(QCoreApplication::translate("KeyframeLane", "删除关键帧"));
        jump->setEnabled(bool(seek));
        remove->setEnabled(bool(removeKey));
        const QPointer<KeyframeLane> self(this);
        const qint64 start = m_start;
        const qint64 end = m_end;
        const auto* choice = menu.exec(event->globalPos());
        if (!self || m_start != start || m_end != end || m_selected != marker || !contains(*marker)) {
            return;
        }
        if (choice == jump) {
            const auto callback = seek;
            if (callback) {
                callback(marker->time);
            }
        } else if (choice == remove) {
            const auto callback = removeKey;
            if (callback) {
                callback(marker->row, marker->time);
            }
        }
    }

private:
    static constexpr int rowHeight = 21;

    struct Marker {
        int row;
        qint64 time;
        bool operator==(const Marker&) const = default;
    };

    struct Press {
        Marker marker;
        QPointF origin;
        std::optional<qint64> ghost;
    };

    QVector<Row> m_rows;
    qint64 m_start{0};
    qint64 m_end{0};
    qint64 m_playhead{0};
    double m_scale{1.0};
    int m_offset{0};
    int m_gutter{0};
    std::optional<Marker> m_selected;
    std::optional<Press> m_press;

    double xAt(qint64 time) const
    {
        return double(m_gutter) + std::round(time * m_scale / 1000.0) - m_offset;
    }

    double rangeRight() const { return std::max(xAt(m_start) + 1.0, xAt(m_end)); }

    bool inRange(qint64 time) const { return time >= m_start && time < m_end; }

    bool contains(const Marker& marker) const
    {
        return marker.row >= 0 && marker.row < m_rows.size() && inRange(marker.time)
            && m_rows[marker.row].markers.contains(marker.time);
    }

    bool pointInBody(const QPointF& point) const
    {
        return point.x() >= m_gutter && point.x() < width()
            && point.y() >= 0 && point.y() < height();
    }

    bool pointInRange(const QPointF& point) const
    {
        return m_start < m_end && pointInBody(point)
            && point.x() >= xAt(m_start) && point.x() < rangeRight();
    }

    qint64 clampTime(long double time) const
    {
        if (time <= m_start) {
            return m_start;
        }
        if (time >= m_end - 1) {
            return m_end - 1;
        }
        return qint64(time);
    }

    qint64 timeFromX(double x) const
    {
        return clampTime(std::round((x - m_gutter + m_offset) * 1000.0L / m_scale));
    }

    std::optional<Marker> markerAt(const QPointF& point) const
    {
        if (!pointInBody(point)) {
            return std::nullopt;
        }
        const int row = int(point.y()) / rowHeight;
        if (row >= m_rows.size()) {
            return std::nullopt;
        }
        const int center = row * rowHeight + rowHeight / 2;
        std::optional<Marker> result;
        double nearest = 8.0;
        for (const qint64 time : m_rows[row].markers) {
            const double x = xAt(time);
            if (!inRange(time) || x < m_gutter || x >= width()) {
                continue;
            }
            const Marker marker{row, time};
            const double distance = std::abs(point.x() - x) + std::abs(point.y() - center);
            if (distance < nearest || (distance == nearest && m_selected == marker)) {
                nearest = distance;
                result = marker;
            }
        }
        return result;
    }

    void updateGhost(double x)
    {
        const double delta = x - m_press->origin.x();
        if (!m_press->ghost && std::abs(delta) < QApplication::startDragDistance()) {
            return;
        }
        // Use displacement rather than the absolute pointer position, so clicking a
        // marker's edge or using a scale below 1 px/ms does not round away its time.
        const qint64 time = clampTime(static_cast<long double>(m_press->marker.time)
            + std::round(delta * 1000.0L / m_scale));
        if (m_press->ghost != time) {
            m_press->ghost = time;
            update();
        }
    }

    void drawMarker(QPainter& p, const Marker& marker, bool selected, double opacity, bool ghost) const
    {
        const double x = xAt(marker.time);
        if (x < m_gutter || x >= width()) {
            return;
        }
        const double y = marker.row * rowHeight + rowHeight / 2;
        const double radius = selected ? 5.5 : 4.5;
        QPolygonF diamond;
        diamond << QPointF(x, y - radius) << QPointF(x + radius, y)
                << QPointF(x, y + radius) << QPointF(x - radius, y);
        const auto colors = palette();
        QPen outline(selected ? colors.highlightedText().color() : colors.base().color());
        if (ghost) {
            outline.setStyle(Qt::DashLine);
        }
        p.setOpacity(opacity);
        p.setPen(outline);
        p.setBrush(selected ? colors.highlight() : colors.text());
        p.drawPolygon(diamond);
        p.setOpacity(1.0);
    }
};

} // namespace hydrocap::gui::editor
