#pragma once

#include "capture/wpsrecclickhighlight.h"

#include <QPointF>
#include <QTimer>

#include <array>
#include <memory>

class QPainter;
class QColor;

namespace wpsrec::gui {

capture::WpsRecClickHighlightStyle clickRingStyle(int radius, int width, int duration,
                                                  const QColor& color, const QColor& shadow);
void paintClickRing(QPainter& painter, const QPointF& center,
                    const capture::WpsRecClickHighlightStyle& style, std::int64_t ageMs,
                    qreal scale = 1.0);

class WpsRecClickOverlay final {
public:
    explicit WpsRecClickOverlay(const capture::WpsRecClickHotspot& hotspot);
    ~WpsRecClickOverlay();

    void start(const capture::WpsRecClickHighlightStyle& style);
    void stop();

private:
    class RingWindow;
    void refresh();

    const capture::WpsRecClickHotspot& m_hotspot;
    capture::WpsRecClickHighlightStyle m_style;
    QTimer m_timer;
    std::int64_t m_startedAt{0};
    std::array<std::unique_ptr<RingWindow>, capture::WpsRecClickHotspot::kCapacity> m_windows;
};

} // namespace wpsrec::gui
