#pragma once

#include "capture/hydrocapclickhighlight.h"

#include <QPointF>
#include <QTimer>

#include <array>
#include <memory>

class QPainter;
class QColor;

namespace hydrocap::gui {

capture::HydrocapClickHighlightStyle clickRingStyle(int radius, int width, int duration,
                                                  const QColor& color, const QColor& shadow);
void paintClickRing(QPainter& painter, const QPointF& center,
                    const capture::HydrocapClickHighlightStyle& style, std::int64_t ageMs,
                    qreal scale = 1.0);

class HydrocapClickOverlay final {
public:
    explicit HydrocapClickOverlay(const capture::HydrocapClickHotspot& hotspot);
    ~HydrocapClickOverlay();

    void start(const capture::HydrocapClickHighlightStyle& style);
    void stop();

private:
    class RingWindow;
    void refresh();

    const capture::HydrocapClickHotspot& m_hotspot;
    capture::HydrocapClickHighlightStyle m_style;
    QTimer m_timer;
    std::int64_t m_startedAt{0};
    std::array<std::unique_ptr<RingWindow>, capture::HydrocapClickHotspot::kCapacity> m_windows;
};

} // namespace hydrocap::gui
