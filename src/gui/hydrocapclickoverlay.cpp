#include "gui/hydrocapclickoverlay.h"

#include "gui/hydrocapscreengeometry.h"

#include <QPainter>
#include <QWidget>
#include <QtMath>

#include <windows.h>

#include <algorithm>
#include <chrono>

namespace hydrocap::gui {
namespace {

using capture::HydrocapClickHighlightRenderer;
using capture::HydrocapClickHighlightStyle;

std::int64_t clickClockMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace

HydrocapClickHighlightStyle clickRingStyle(int radius, int width, int duration,
                                         const QColor& color, const QColor& shadow)
{
    HydrocapClickHighlightStyle style;
    style.enabled = true;
    style.radiusPx = static_cast<std::uint32_t>(radius);
    style.ringWidthPx = static_cast<std::uint32_t>(width);
    style.durationMs = static_cast<std::uint32_t>(duration);
    style.red = static_cast<std::uint8_t>(color.red());
    style.green = static_cast<std::uint8_t>(color.green());
    style.blue = static_cast<std::uint8_t>(color.blue());
    style.shadowRed = static_cast<std::uint8_t>(shadow.red());
    style.shadowGreen = static_cast<std::uint8_t>(shadow.green());
    style.shadowBlue = static_cast<std::uint8_t>(shadow.blue());
    return style;
}

void paintClickRing(QPainter& painter, const QPointF& center,
                    const HydrocapClickHighlightStyle& style, std::int64_t ageMs, qreal scale)
{
    const auto alpha = HydrocapClickHighlightRenderer::alphaAt(ageMs, style.durationMs);
    if (alpha <= 0.0 || scale <= 0.0) {
        return;
    }
    const qreal pixelRatio = painter.device()->devicePixelRatioF();
    const qreal pixelScale = scale * pixelRatio;
    const double radius = HydrocapClickHighlightRenderer::radiusAt(ageMs, style.durationMs, style.radiusPx)
        * pixelScale;
    const double thickness = HydrocapClickHighlightRenderer::thicknessAt(radius, style.ringWidthPx,
                                                                       pixelScale);
    const int extent = qCeil(radius + HydrocapClickHighlightRenderer::edgePadding);
    QImage image(2 * extent + 1, 2 * extent + 1, QImage::Format_ARGB32_Premultiplied);
    if (image.isNull()) {
        return;
    }
    image.setDevicePixelRatio(pixelRatio);
    for (int y = -extent; y <= extent; ++y) {
        auto* row = reinterpret_cast<QRgb*>(image.scanLine(y + extent));
        for (int x = -extent; x <= extent; ++x) {
            const auto coverage = HydrocapClickHighlightRenderer::sample(double(x) * x + double(y) * y,
                                                                       radius, thickness);
            const double ring = coverage.ring * alpha;
            const double halo = coverage.halo * alpha;
            row[x + extent] = qRgba(qRound(ring * style.red + halo * style.shadowRed),
                                   qRound(ring * style.green + halo * style.shadowGreen),
                                   qRound(ring * style.blue + halo * style.shadowBlue),
                                   qRound((ring + halo) * 255));
        }
    }
    const qreal offset = (extent + 0.5) / pixelRatio;
    painter.drawImage(center - QPointF(offset, offset), image);
}

class HydrocapClickOverlay::RingWindow final : public QWidget {
public:
    RingWindow()
        : QWidget(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                           | Qt::WindowTransparentForInput | Qt::WindowDoesNotAcceptFocus)
    {
        setObjectName(QStringLiteral("clickRingWindow"));
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_ShowWithoutActivating);
        setAttribute(Qt::WA_TransparentForMouseEvents);
    }

    void showRing(const QRect& geometry, const HydrocapClickHighlightStyle& style,
                  std::int64_t ageMs, qreal scale)
    {
        if (this->geometry() != geometry) {
            setGeometry(geometry);
        }
        const HWND window = reinterpret_cast<HWND>(winId());
        if (window != m_protectedWindow) {
            DWORD affinity = WDA_NONE;
            if (!SetWindowDisplayAffinity(window, WDA_EXCLUDEFROMCAPTURE)
                || !GetWindowDisplayAffinity(window, &affinity)
                || affinity != WDA_EXCLUDEFROMCAPTURE) {
                hide();
                return;
            }
            m_protectedWindow = window;
        }
        m_style = style;
        m_ageMs = ageMs;
        m_scale = scale;
        if (!isVisible()) {
            show();
        }
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        paintClickRing(painter, QPointF(width() / 2.0, height() / 2.0), m_style, m_ageMs, m_scale);
    }

private:
    HWND m_protectedWindow{nullptr};
    HydrocapClickHighlightStyle m_style;
    std::int64_t m_ageMs{0};
    qreal m_scale{1.0};
};

HydrocapClickOverlay::HydrocapClickOverlay(const capture::HydrocapClickHotspot& hotspot)
    : m_hotspot(hotspot)
{
    m_timer.setInterval(16);
    m_timer.setTimerType(Qt::PreciseTimer);
    QObject::connect(&m_timer, &QTimer::timeout, &m_timer, [this] { refresh(); });
}

HydrocapClickOverlay::~HydrocapClickOverlay() = default;

void HydrocapClickOverlay::start(const HydrocapClickHighlightStyle& style)
{
    m_style = style;
    if (!m_timer.isActive()) {
        m_startedAt = clickClockMs();
        m_timer.start();
    }
}

void HydrocapClickOverlay::stop()
{
    m_timer.stop();
    for (const auto& window : m_windows) {
        if (window) {
            window->hide();
        }
    }
}

void HydrocapClickOverlay::refresh()
{
    const auto now = clickClockMs();
    const auto marks = m_hotspot.snapshot();
    std::size_t used = 0;
    if (!marks.empty() && marks.back().timeMs >= m_startedAt
        && HydrocapClickHighlightRenderer::alphaAt(now - marks.back().timeMs, m_style.durationMs) > 0) {
        const auto screens = screenMaps();
        for (const auto& mark : marks) {
            const auto age = now - mark.timeMs;
            if (mark.timeMs < m_startedAt || HydrocapClickHighlightRenderer::alphaAt(
                    age, m_style.durationMs) <= 0) {
                continue;
            }
            const auto screen = std::find_if(screens.begin(), screens.end(), [&mark](const auto& map) {
                return map.physical.contains(mark.x, mark.y) && !map.logical.isEmpty();
            });
            if (screen == screens.end()) {
                continue;
            }
            const qreal scale = qreal(screen->logical.width()) / screen->physical.width();
            const QPoint center = screen->logical.topLeft()
                + ((QPointF(mark.x, mark.y) - screen->physical.topLeft()) * scale).toPoint();
            const int padding = qCeil(scale * (m_style.radiusPx
                                         + HydrocapClickHighlightRenderer::edgePadding)) + 1;
            const QRect geometry(center - QPoint(padding, padding), QSize(2 * padding, 2 * padding));
            auto& window = m_windows[used++];
            if (!window) {
                window = std::make_unique<RingWindow>();
            }
            window->showRing(geometry, m_style, age, scale);
        }
    }
    for (; used < m_windows.size(); ++used) {
        if (m_windows[used]) {
            m_windows[used]->hide();
        }
    }
}

} // namespace hydrocap::gui
