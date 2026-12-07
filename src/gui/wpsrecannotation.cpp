#include "gui/wpsrecannotation.h"

#include "gui/wpsrecicons.h"
#include "wpsrec/media/wpsrecframebuffer.h"
#include "wpsrec/media/wpsrecvideoframe.h"

#include <QAbstractSpinBox>
#include <QButtonGroup>
#include <QColorDialog>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineF>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPolygonF>
#include <QResizeEvent>
#include <QScreen>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSizeF>
#include <QSpinBox>
#include <QToolButton>
#include <QtMath>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <optional>
#include <unordered_set>
#include <utility>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace wpsrec::gui {
namespace {

/** @brief 覆盖层/工具栏都排除出捕获；失败不补偿（与悬浮条同一策略）。 */
void excludeWindowFromCapture(QWidget& widget)
{
#ifdef Q_OS_WIN
    const HWND handle = reinterpret_cast<HWND>(widget.winId());
    if (handle != nullptr) {
        (void)SetWindowDisplayAffinity(handle, WDA_EXCLUDEFROMCAPTURE);
    }
#else
    (void)widget;
#endif
}

/** @brief 归一化点换算到目标画布。 */
QPointF scaledPoint(const QPointF& point, const QSize& size)
{
    return {point.x() * size.width(), point.y() * size.height()};
}

double unitFor(const QSize& size)
{
    return std::max(1, std::min(size.width(), size.height()));
}

/** @brief 把颜色按比例混合进目标通道。 */
std::uint8_t blendChannel(std::uint8_t destination, int source, int alpha)
{
    const int blended = (source * alpha + static_cast<int>(destination) * (255 - alpha)) / 255;
    return static_cast<std::uint8_t>(std::clamp(blended, 0, 255));
}

/** @brief RGB 转 BT.601 limited 的 Y/U/V。 */
std::array<int, 3> toYuv(int r, int g, int b)
{
    const int y = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
    const int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
    const int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
    return {std::clamp(y, 0, 255), std::clamp(u, 0, 255), std::clamp(v, 0, 255)};
}

/** @brief 处理器输出帧缓冲复用上限。 */
constexpr std::size_t kFrameScratchLimit = 3;

/** @brief 复制输入帧，优先复用已释放的缓冲，避免每帧分配几十 MB。 */
media::WpsRecVideoFrame cloneFrame(
    const media::WpsRecVideoFrame& in,
    std::vector<std::shared_ptr<media::WpsRecFrameBuffer>>& scratch)
{
    const std::size_t needed = in.buffer()->size();
    std::shared_ptr<media::WpsRecFrameBuffer> buffer;
    for (auto& candidate : scratch) {
        if (candidate != nullptr && candidate.use_count() == 1 && candidate->size() >= needed) {
            buffer = candidate;
            break;
        }
    }
    if (buffer == nullptr) {
        buffer = media::WpsRecFrameBuffer::allocateUninitialized(needed);
        if (scratch.size() < kFrameScratchLimit) {
            scratch.push_back(buffer);
        } else {
            for (auto& candidate : scratch) {
                if (candidate != nullptr && candidate.use_count() == 1) {
                    candidate = buffer;
                    break;
                }
            }
        }
    }
    std::memcpy(buffer->data(), in.buffer()->data(), needed);

    std::array<media::WpsRecPlaneView, media::g_maxVideoPlanes> planes{};
    const auto source = in.planes();
    for (std::size_t i = 0; i < source.size(); ++i) {
        const auto offset = source[i].data - in.buffer()->data();
        planes[i] = media::WpsRecPlaneView{buffer->data() + offset, source[i].stride};
    }

    return media::WpsRecVideoFrame{in.format(), in.pts(), buffer, planes, source.size(),
                                   in.duration()};
}

/** @brief 把 RGBA 覆盖图按非空分块画到打包像素帧上。 */
bool compositePacked(const media::WpsRecVideoFrame& in, const QImage& overlay,
                     const std::vector<QRect>& tiles, const media::WpsRecVideoFrame& out)
{
    QImage::Format format;
    switch (in.format().pixelFormat) {
    case media::WpsRecPixelFormat::Bgra: format = QImage::Format_ARGB32; break;
    case media::WpsRecPixelFormat::Rgba: format = QImage::Format_RGBA8888; break;
    case media::WpsRecPixelFormat::Rgb24: format = QImage::Format_RGB888; break;
    case media::WpsRecPixelFormat::Nv12:
    case media::WpsRecPixelFormat::Yuv420p:
    case media::WpsRecPixelFormat::Yuv444p: return false;
    }

    const auto& plane = out.planes()[0];
    QImage canvas(const_cast<std::uint8_t*>(plane.data), in.format().width,
                  in.format().height, static_cast<int>(plane.stride), format);
    if (canvas.isNull()) {
        return false;
    }
    QPainter painter(&canvas);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    // 只合成有笔迹的分块，避免每帧把 4K 整幅图重新混合一遍。
    for (const auto& tile : tiles) {
        painter.drawImage(tile.topLeft(), overlay, tile);
    }
    painter.end();
    return true;
}

/**
 * @brief 按笔画实际覆盖的像素区域生成合成小块。
 *
 * 一条横跨屏幕的斜线，包围盒接近整屏，但真正有颜色的只有线宽那么宽的一条。
 * 逐段算出小矩形，只把被覆盖的 32×32 小块记下来；既不会漏掉抗锯齿边缘，
 * 也不会因为一条线去混合整屏，更不会产生成百上千个 1 像素高的碎片矩形。
 */
std::vector<QRect> paintRects(const std::vector<WpsRecAnnotationStroke>& strokes,
                              const QSize& size)
{
    if (strokes.empty() || size.isEmpty()) {
        return {};
    }
    constexpr int kTile = 32;
    const QRect canvas(0, 0, size.width(), size.height());
    const double unit = unitFor(size);
    std::unordered_set<quint64> touched;

    const auto markRect = [&](const QRect& rect) {
        const QRect clipped = rect.intersected(canvas);
        if (clipped.isEmpty()) {
            return;
        }
        const int firstX = clipped.left() / kTile;
        const int lastX = clipped.right() / kTile;
        const int firstY = clipped.top() / kTile;
        const int lastY = clipped.bottom() / kTile;
        for (int ty = firstY; ty <= lastY; ++ty) {
            for (int tx = firstX; tx <= lastX; ++tx) {
                touched.insert((static_cast<quint64>(ty) << 32) | static_cast<quint32>(tx));
            }
        }
    };

    const auto addSegment = [&](const QPointF& from, const QPointF& to, double width) {
        const double pad = width * 0.5 + 2.0;
        const double dx = to.x() - from.x();
        const double dy = to.y() - from.y();
        const double length = std::hypot(dx, dy);
        // 沿线段采样，而不是拿整条线段的包围盒去铺块：斜线横跨屏幕时包围盒就是整屏。
        const int samples = std::max(1, static_cast<int>(std::ceil(length / (kTile / 2.0))));
        for (int i = 0; i <= samples; ++i) {
            const double t = static_cast<double>(i) / samples;
            const double x = from.x() + dx * t;
            const double y = from.y() + dy * t;
            markRect(QRectF(x - pad, y - pad, pad * 2.0, pad * 2.0).toAlignedRect());
        }
    };

    for (const auto& stroke : strokes) {
        if (stroke.points.isEmpty()) {
            continue;
        }
        double width = std::max(1.0, stroke.widthRatio * unit);
        if (stroke.tool == WpsRecAnnotationTool::Highlighter) {
            width *= 2.4;
        }

        if (stroke.tool == WpsRecAnnotationTool::Rectangle) {
            if (stroke.points.size() < 2) {
                continue;
            }
            const QRectF box = QRectF(scaledPoint(stroke.points.first(), size),
                                      scaledPoint(stroke.points.last(), size))
                                   .normalized();
            addSegment(box.topLeft(), box.topRight(), width);
            addSegment(box.bottomLeft(), box.bottomRight(), width);
            addSegment(box.topLeft(), box.bottomLeft(), width);
            addSegment(box.topRight(), box.bottomRight(), width);
            continue;
        }

        if (stroke.tool == WpsRecAnnotationTool::Arrow) {
            if (stroke.points.size() < 2) {
                continue;
            }
            const QPointF from = scaledPoint(stroke.points.first(), size);
            const QPointF to = scaledPoint(stroke.points.last(), size);
            addSegment(from, to, width);

            const double angle = std::atan2(to.y() - from.y(), to.x() - from.x());
            const double head = std::max(10.0, width * 4.5);
            const double spread = 0.5;
            addSegment(to, to - QPointF(std::cos(angle - spread), std::sin(angle - spread)) * head,
                       width);
            addSegment(to, to - QPointF(std::cos(angle + spread), std::sin(angle + spread)) * head,
                       width);
            continue;
        }

        if (stroke.points.size() == 1) {
            addSegment(scaledPoint(stroke.points.first(), size),
                       scaledPoint(stroke.points.first(), size), width);
            continue;
        }
        for (qsizetype i = 1; i < stroke.points.size(); ++i) {
            addSegment(scaledPoint(stroke.points.at(i - 1), size),
                       scaledPoint(stroke.points.at(i), size), width);
        }
    }

    std::vector<QRect> tiles;
    tiles.reserve(touched.size());
    for (const quint64 key : touched) {
        const int ty = static_cast<int>(key >> 32);
        const int tx = static_cast<int>(key & 0xffffffffu);
        const int left = tx * kTile;
        const int top = ty * kTile;
        tiles.emplace_back(left, top, std::min(kTile, size.width() - left),
                           std::min(kTile, size.height() - top));
    }
    return tiles;
}


/** @brief 把 RGBA 覆盖图混合进 YUV 平面（支持 NV12 / I420 / I444）。 */
void compositeYuv(const media::WpsRecVideoFrame& in, const QImage& overlay, const QRect& dirty,
                  const media::WpsRecVideoFrame& out)
{
    const int width = in.format().width;
    const int height = in.format().height;
    const int maxX = std::min(dirty.right() + 1, width);
    const int maxY = std::min(dirty.bottom() + 1, height);
    const auto planes = out.planes();

    auto* luma = const_cast<std::uint8_t*>(planes[0].data);
    const auto lumaStride = planes[0].stride;

    std::uint8_t* uPlane = nullptr;
    std::uint8_t* vPlane = nullptr;
    std::ptrdiff_t uStride = 0;
    std::ptrdiff_t vStride = 0;
    int chromaWidth = 0;
    if (in.format().pixelFormat == media::WpsRecPixelFormat::Nv12) {
        uPlane = const_cast<std::uint8_t*>(planes[1].data);
        uStride = planes[1].stride;
        chromaWidth = (width + 1) / 2;
    } else {
        uPlane = const_cast<std::uint8_t*>(planes[1].data);
        vPlane = const_cast<std::uint8_t*>(planes[2].data);
        uStride = planes[1].stride;
        vStride = planes[2].stride;
        chromaWidth = width;
        if (in.format().pixelFormat == media::WpsRecPixelFormat::Yuv420p) {
            chromaWidth = (width + 1) / 2;
        }
    }

    // Y 每像素一次；4:2:0 的色度按 2×2 块取加权平均，避免单像素覆盖把整块染色。
    for (int y = std::max(0, dirty.top()); y < maxY; ++y) {
        const auto* line = reinterpret_cast<const QRgb*>(overlay.constScanLine(y));
        auto* lumaRow = luma + static_cast<std::ptrdiff_t>(y) * lumaStride;
        for (int x = std::max(0, dirty.left()); x < maxX; ++x) {
            const QRgb pixel = line[x];
            const int alpha = qAlpha(pixel);
            if (alpha == 0) {
                continue;
            }
            const auto yuv = toYuv(qRed(pixel), qGreen(pixel), qBlue(pixel));
            lumaRow[x] = blendChannel(lumaRow[x], yuv[0], alpha);
        }
    }

    if (in.format().pixelFormat == media::WpsRecPixelFormat::Yuv444p) {
        for (int y = std::max(0, dirty.top()); y < maxY; ++y) {
            const auto* line = reinterpret_cast<const QRgb*>(overlay.constScanLine(y));
            auto* uRow = uPlane + static_cast<std::ptrdiff_t>(y) * uStride;
            auto* vRow = vPlane + static_cast<std::ptrdiff_t>(y) * vStride;
            for (int x = std::max(0, dirty.left()); x < maxX; ++x) {
                const QRgb pixel = line[x];
                const int alpha = qAlpha(pixel);
                if (alpha == 0) {
                    continue;
                }
                const auto yuv = toYuv(qRed(pixel), qGreen(pixel), qBlue(pixel));
                uRow[x] = blendChannel(uRow[x], yuv[1], alpha);
                vRow[x] = blendChannel(vRow[x], yuv[2], alpha);
            }
        }
        return;
    }

    const int chromaStride = static_cast<int>(uStride);
    const int chromaHeight = (height + 1) / 2;
    for (int cy = std::max(0, dirty.top() / 2); cy < chromaHeight && cy * 2 < maxY; ++cy) {
        auto* uRow = uPlane + static_cast<std::ptrdiff_t>(cy) * chromaStride;
        auto* vRow = vPlane != nullptr ? vPlane + static_cast<std::ptrdiff_t>(cy) * vStride
                                       : nullptr;
        auto* nvRow = uPlane + static_cast<std::ptrdiff_t>(cy) * chromaStride;
        for (int cx = std::max(0, dirty.left() / 2); cx < chromaWidth && cx * 2 < maxX; ++cx) {
            int sumAlpha = 0;
            int sumR = 0;
            int sumG = 0;
            int sumB = 0;
            for (int dy = 0; dy < 2; ++dy) {
                const int y = cy * 2 + dy;
                if (y >= maxY) {
                    break;
                }
                const auto* line = reinterpret_cast<const QRgb*>(overlay.constScanLine(y));
                for (int dx = 0; dx < 2; ++dx) {
                    const int x = cx * 2 + dx;
                    if (x >= maxX) {
                        break;
                    }
                    const QRgb pixel = line[x];
                    const int alpha = qAlpha(pixel);
                    sumAlpha += alpha;
                    sumR += qRed(pixel) * alpha;
                    sumG += qGreen(pixel) * alpha;
                    sumB += qBlue(pixel) * alpha;
                }
            }
            if (sumAlpha == 0) {
                continue;
            }
            const int avgAlpha = sumAlpha / 4;
            const auto yuv =
                toYuv(sumR / sumAlpha, sumG / sumAlpha, sumB / sumAlpha);
            if (vRow != nullptr) {
                uRow[cx] = blendChannel(uRow[cx], yuv[1], avgAlpha);
                vRow[cx] = blendChannel(vRow[cx], yuv[2], avgAlpha);
            } else {
                nvRow[cx * 2 + 0] = blendChannel(nvRow[cx * 2 + 0], yuv[1], avgAlpha);
                nvRow[cx * 2 + 1] = blendChannel(nvRow[cx * 2 + 1], yuv[2], avgAlpha);
            }
        }
    }
}

} // namespace

void paintAnnotationStrokes(QPainter& painter, const QSize& size,
                            const std::vector<WpsRecAnnotationStroke>& strokes)
{
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setBrush(Qt::NoBrush);

    const double unit = unitFor(size);
    for (const auto& stroke : strokes) {
        if (stroke.points.isEmpty()) {
            continue;
        }
        QColor color = stroke.color;
        double width = std::max(1.0, stroke.widthRatio * unit);
        if (stroke.tool == WpsRecAnnotationTool::Highlighter) {
            color.setAlpha(96);
            width *= 2.4;
        }

        QPen pen(color, width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        painter.setPen(pen);

        if (stroke.tool == WpsRecAnnotationTool::Rectangle) {
            if (stroke.points.size() < 2) {
                continue;
            }
            const QPointF first = scaledPoint(stroke.points.first(), size);
            const QPointF last = scaledPoint(stroke.points.last(), size);
            painter.drawRect(QRectF(first, last).normalized());
            continue;
        }

        if (stroke.tool == WpsRecAnnotationTool::Arrow) {
            if (stroke.points.size() < 2) {
                continue;
            }
            const QPointF from = scaledPoint(stroke.points.first(), size);
            const QPointF to = scaledPoint(stroke.points.last(), size);
            painter.drawLine(from, to);

            const double angle = std::atan2(to.y() - from.y(), to.x() - from.x());
            const double head = std::max(10.0, width * 4.5);
            const double spread = 0.5;
            painter.drawLine(to, to - QPointF(std::cos(angle - spread), std::sin(angle - spread)) * head);
            painter.drawLine(to, to - QPointF(std::cos(angle + spread), std::sin(angle + spread)) * head);
            continue;
        }

        QPolygonF polyline;
        polyline.reserve(stroke.points.size());
        for (const auto& point : stroke.points) {
            polyline.append(scaledPoint(point, size));
        }
        if (polyline.size() == 1) {
            painter.drawPoint(polyline.first());
        } else {
            painter.drawPolyline(polyline);
        }
    }
}

QRect annotationDirtyRect(const std::vector<WpsRecAnnotationStroke>& strokes, const QSize& size)
{
    if (strokes.empty() || size.isEmpty()) {
        return {};
    }
    const double unit = unitFor(size);
    QRectF bounds;
    bool first = true;
    for (const auto& stroke : strokes) {
        if (stroke.points.isEmpty()) {
            continue;
        }
        const double padding = std::max(2.0, stroke.widthRatio * unit * 2.5);
        for (const auto& point : stroke.points) {
            const QPointF pixel = scaledPoint(point, size);
            // 用 1×1 而不是零尺寸矩形：QRectF 的零尺寸会被当成 null，united() 遇到 null
            // 会直接返回另一个矩形，整段包围盒就只剩最后一个点了。
            const QRectF dot(pixel, QSizeF(1.0, 1.0));
            bounds = first ? dot : bounds.united(dot);
            first = false;
        }
        bounds = bounds.adjusted(-padding, -padding, padding, padding);
    }
    if (first) {
        return {};
    }
    const QRect rect = bounds.toAlignedRect().intersected(QRect(QPoint(0, 0), size));
    // 加一点 padding 覆盖抗锯齿边缘，但不能再越出画布：分块扫描会直接取扫描线。
    return rect.adjusted(-2, -2, 2, 2).intersected(QRect(QPoint(0, 0), size));
}

WpsRecAnnotationOverlay::WpsRecAnnotationOverlay(QWidget* parent)
    : QWidget(parent, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                         | Qt::NoDropShadowWindowHint)
{
    setObjectName(QStringLiteral("annotationOverlay"));
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_NoSystemBackground, true);
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setCursor(Qt::CrossCursor);
}

WpsRecAnnotationOverlay::~WpsRecAnnotationOverlay() = default;

void WpsRecAnnotationOverlay::begin()
{
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_current = WpsRecAnnotationStroke{};
        m_drawing = false;
    }
    m_active = true;
    m_compositing = true;
    update();
    emit strokesChanged();
}

void WpsRecAnnotationOverlay::reset()
{
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_strokes.clear();
        m_current = WpsRecAnnotationStroke{};
        m_drawing = false;
        ++m_strokesRevision;
        m_dirty = false;
        const std::lock_guard<std::mutex> renderLock(m_renderMutex);
        m_frameScratch.clear();
        m_compositeScratch = QImage();
    }
    m_active = false;
    m_compositing = false;
    invalidateCache();
    update();
    emit strokesChanged();
}

void WpsRecAnnotationOverlay::end()
{
    m_active = false;
    // 关键：结束标注必须同时停止合成。否则处理器还会每帧克隆整帧、画一遍旧笔画，
    // 用户关掉标注后 CPU 占用率一直降不下来。笔画保留到下次 begin()，由它清空。
    m_compositing = false;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_drawing = false;
        // 关掉标注后不再合成，顺带把复用的输出帧和叠加图还给系统：4K 下它们是
        // 几十 MB 一块，留着会让任务管理器里的占用一直停在几百 MB。
        // 必须先拿渲染锁：合成线程可能正拿着这些缓冲。
        const std::lock_guard<std::mutex> renderLock(m_renderMutex);
        m_frameScratch.clear();
        m_compositeScratch = QImage();
    }
    update();
}

void WpsRecAnnotationOverlay::setCompositing(bool enabled)
{
    m_compositing = enabled;
}

void WpsRecAnnotationOverlay::setTool(WpsRecAnnotationTool tool)
{
    m_tool = tool;
    setCursor(tool == WpsRecAnnotationTool::Eraser ? Qt::PointingHandCursor : Qt::CrossCursor);
}

void WpsRecAnnotationOverlay::setColor(const QColor& color)
{
    m_color = color;
}

void WpsRecAnnotationOverlay::setWidthPixels(int pixels)
{
    m_widthPixels = std::clamp(pixels, 1, 40);
}

void WpsRecAnnotationOverlay::undo()
{
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (m_strokes.empty()) {
            return;
        }
        m_strokes.pop_back();
        m_dirty = true;
        ++m_strokesRevision;
    }
    invalidateCache();
    update();
    emit strokesChanged();
}

void WpsRecAnnotationOverlay::clear()
{
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_strokes.clear();
        m_current = WpsRecAnnotationStroke{};
        m_drawing = false;
        ++m_strokesRevision;
        m_dirty = true;
    }
    invalidateCache();
    update();
    emit strokesChanged();
}

bool WpsRecAnnotationOverlay::eraseAt(const QPointF& normalizedPoint, double radiusRatio)
{
    bool erased = false;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        const auto before = m_strokes.size();
        m_strokes.erase(std::remove_if(m_strokes.begin(), m_strokes.end(),
                                       [&](const WpsRecAnnotationStroke& stroke) {
                                           for (const auto& point : stroke.points) {
                                               const double dx = point.x() - normalizedPoint.x();
                                               const double dy = point.y() - normalizedPoint.y();
                                               if (dx * dx + dy * dy <= radiusRatio * radiusRatio) {
                                                   return true;
                                               }
                                           }
                                           return false;
                                       }),
                        m_strokes.end());
        erased = m_strokes.size() != before;
        m_dirty = m_dirty || erased;
        if (erased) {
            ++m_strokesRevision;
        }
    }
    if (erased) {
        invalidateCache();
        update();
        emit strokesChanged();
    }
    return erased;
}

std::size_t WpsRecAnnotationOverlay::strokeCount() const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_strokes.size();
}

bool WpsRecAnnotationOverlay::hasStrokes() const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    return !m_strokes.empty();
}

void WpsRecAnnotationOverlay::ensureCache()
{
    if (!m_cacheValid || m_cache.size() != size()) {
        rebuildCache();
    }
}

void WpsRecAnnotationOverlay::rebuildCache()
{
    if (size().isEmpty()) {
        m_cache = QImage();
        m_cacheValid = false;
        return;
    }
    m_cache = QImage(size(), QImage::Format_ARGB32_Premultiplied);
    m_cache.fill(Qt::transparent);
    std::vector<WpsRecAnnotationStroke> strokes = snapshot();
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (m_drawing && !m_current.points.isEmpty()) {
            strokes.push_back(m_current);
        }
    }
    QPainter painter(&m_cache);
    paintAnnotationStrokes(painter, size(), strokes);
    painter.end();
    m_cacheValid = true;
}

void WpsRecAnnotationOverlay::paintCurrentIntoCache()
{
    if (!m_cacheValid || m_cache.size() != size()) {
        rebuildCache();
        return;
    }
    QPainter painter(&m_cache);
    paintAnnotationStrokes(painter, size(), {m_current});
}

void WpsRecAnnotationOverlay::invalidateCache()
{
    m_cacheValid = false;
    m_cache = QImage();
}

void WpsRecAnnotationOverlay::paintEvent(QPaintEvent* event)
{
    ensureCache();
    QPainter painter(this);
    // 只重绘脏区：整窗 4K 每来一次鼠标移动就 drawImage 一整帧，会把界面线程
    // 和显存带宽吃满，摄像头帧还会因此排队。裁剪后只碰真正变化的像素。
    painter.setClipRect(event->rect());
    // 半透明顶层窗口在 Windows 上是分层窗口：完全透明的像素不参与命中测试，
    // 鼠标会直接穿到下面的窗口，一笔都画不出来。铺一层 alpha=1 的底色让整块画布
    // 都可点击；它肉眼不可见，而且这个窗口本来就被排除出捕获。
    painter.fillRect(event->rect(), QColor(0, 0, 0, 1));
    if (!m_cache.isNull()) {
        painter.drawImage(event->rect(), m_cache, event->rect());
    }

    WpsRecAnnotationStroke current;
    bool drawing = false;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        current = m_current;
        drawing = m_drawing;
    }
    if (drawing && !current.points.isEmpty()) {
        paintAnnotationStrokes(painter, size(), {current});
    }
}

QPointF WpsRecAnnotationOverlay::normalized(const QPointF& local) const
{
    const double width = std::max(1, this->width());
    const double height = std::max(1, this->height());
    return {std::clamp(local.x() / width, 0.0, 1.0),
            std::clamp(local.y() / height, 0.0, 1.0)};
}

void WpsRecAnnotationOverlay::mousePressEvent(QMouseEvent* event)
{
    if (!m_active || event->button() != Qt::LeftButton) {
        QWidget::mousePressEvent(event);
        return;
    }

    const QPointF point = normalized(event->position());
    if (m_tool == WpsRecAnnotationTool::Eraser) {
        eraseAt(point, 0.012);
        event->accept();
        return;
    }

    WpsRecAnnotationStroke started;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_current = WpsRecAnnotationStroke{};
        m_current.tool = m_tool;
        m_current.color = m_color;
        m_current.widthRatio = m_widthPixels / 1000.0;
        m_current.points.append(point);
        m_drawing = true;
        started = m_current;
    }
    update(annotationDirtyRect({started}, size()));
    event->accept();
}

void WpsRecAnnotationOverlay::mouseMoveEvent(QMouseEvent* event)
{
    if (!m_active) {
        return;
    }
    const QPointF point = normalized(event->position());
    if (m_tool == WpsRecAnnotationTool::Eraser) {
        if (event->buttons() & Qt::LeftButton) {
            eraseAt(point, 0.012);
        }
        return;
    }
    if (!m_drawing) {
        return;
    }

    QRect dirty;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (m_tool == WpsRecAnnotationTool::Pen
            || m_tool == WpsRecAnnotationTool::Highlighter) {
            WpsRecAnnotationStroke segment = m_current;
            segment.points.clear();
            if (!m_current.points.isEmpty()) {
                segment.points.append(m_current.points.last());
            }
            segment.points.append(point);
            m_current.points.append(point);
            dirty = annotationDirtyRect({segment}, size());
        } else {
            const QRect before = annotationDirtyRect({m_current}, size());
            if (m_current.points.size() == 1) {
                m_current.points.append(point);
            } else {
                m_current.points.last() = point;
            }
            // 矩形/箭头每次移动都会重画整条，旧位置与新位置的并集才是真正要刷新的区域。
            dirty = before.united(annotationDirtyRect({m_current}, size()));
        }
    }
    if (!dirty.isEmpty()) {
        update(dirty);
    }
}

void WpsRecAnnotationOverlay::mouseReleaseEvent(QMouseEvent* event)
{
    if (!m_active || event->button() != Qt::LeftButton || !m_drawing) {
        return;
    }
    WpsRecAnnotationStroke finished;
    bool keep = false;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        finished = m_current;
        keep = finished.points.size() >= 2 || m_tool == WpsRecAnnotationTool::Pen
               || m_tool == WpsRecAnnotationTool::Highlighter;
    }

    const QRect dirty = annotationDirtyRect({finished}, size());
    if (keep) {
        // 只把这一笔补画进缓存；缓存失效时才整幅重建（重建会连同正在画的这一笔一起画）。
        paintCurrentIntoCache();
    }
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (keep) {
            m_strokes.push_back(finished);
            m_dirty = true;
            ++m_strokesRevision;
        }
        m_current = WpsRecAnnotationStroke{};
        m_drawing = false;
    }
    update(dirty);
    emit strokesChanged();
    event->accept();
}

void WpsRecAnnotationOverlay::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Escape) {
        emit closeRequested();
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

void WpsRecAnnotationOverlay::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    // 归一化笔画要按新尺寸重算像素位置，旧缓存直接作废。
    invalidateCache();
}

void WpsRecAnnotationOverlay::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    excludeFromCapture();
    setFocus(Qt::OtherFocusReason);
}

void WpsRecAnnotationOverlay::excludeFromCapture()
{
    excludeWindowFromCapture(*this);
}

std::vector<WpsRecAnnotationStroke> WpsRecAnnotationOverlay::snapshot() const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_strokes;
}

WpsRecStatus WpsRecAnnotationOverlay::process(const media::WpsRecVideoFrame& in,
                                              port::IWpsRecVideoFrameSink& out)
{
    std::vector<WpsRecAnnotationStroke> strokes;
    bool compositing = false;
    quint64 revision = 0;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        strokes = m_strokes;
        compositing = m_compositing;
        revision = m_strokesRevision;
    }
    if (!compositing || strokes.empty() || !in.valid()) {
        return out.onVideoFrame(in);
    }

    const QSize frameSize(in.format().width, in.format().height);
    const QRect dirty = annotationDirtyRect(strokes, frameSize);
    if (dirty.isEmpty()) {
        return out.onVideoFrame(in);
    }

    std::optional<media::WpsRecVideoFrame> output;
    {
        // 合成与缓冲释放在这里串行化：end()/reset() 会清空复用池，不能让它们在
        // 合成中途把 QImage/帧缓冲释放掉。下游 onVideoFrame 放到锁外。
        const std::lock_guard<std::mutex> renderLock(m_renderMutex);
        if (m_compositeScratch.size() != frameSize) {
            m_compositeScratch = QImage(frameSize, QImage::Format_ARGB32);
            m_overlayValid = false;
        }
        if (!m_overlayValid || m_overlayRevision != revision || m_overlayDirty != dirty) {
            // 既要清掉旧笔画的范围，也要清掉新笔画的范围；撤销一笔后旧像素不能留在缓存里。
            const QRect clearArea = dirty.united(m_overlayDirty);
            QPainter cleaner(&m_compositeScratch);
            cleaner.setCompositionMode(QPainter::CompositionMode_Clear);
            cleaner.fillRect(clearArea, Qt::transparent);
            cleaner.end();

            QPainter painter(&m_compositeScratch);
            painter.setClipRect(dirty);
            paintAnnotationStrokes(painter, frameSize, strokes);
            painter.end();

            m_overlayDirty = dirty;
            m_overlayRects = paintRects(strokes, frameSize);
            m_overlayRevision = revision;
            m_overlayValid = true;
        }

        output = cloneFrame(in, m_frameScratch);
        if (compositePacked(in, m_compositeScratch, m_overlayRects, *output)) {
            // 打包格式已经写好，直接交给下游。
        } else {
            // YUV 只混合有笔迹的小块；整屏逐像素在 4K 60fps 下扛不住。
            for (const auto& rect : m_overlayRects) {
                compositeYuv(in, m_compositeScratch, rect, *output);
            }
        }
    }
    return out.onVideoFrame(*output);
}

// ── 工具栏 ────────────────────────────────────────────────────────────────

WpsRecAnnotationToolbar::WpsRecAnnotationToolbar(QWidget* parent)
    : QWidget(parent, parent != nullptr
                          ? Qt::WindowFlags(Qt::Widget)
                          : Qt::WindowFlags(Qt::Tool | Qt::FramelessWindowHint
                                            | Qt::WindowStaysOnTopHint
                                            | Qt::NoDropShadowWindowHint))
{
    setObjectName(QStringLiteral("annotationToolbar"));
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_NoSystemBackground, true);
    setFixedHeight(52);

    auto* row = new QHBoxLayout(this);
    row->setContentsMargins(8, 8, 8, 8);
    row->setSpacing(4);

    const QColor iconColor(0xe8, 0xed, 0xf7);
    auto makeTool = [this, iconColor](WpsRecIcon which, const QString& tip) {
        auto* button = new QToolButton(this);
        button->setIcon(icon(which, iconColor));
        button->setIconSize(QSize(18, 18));
        button->setToolTip(tip);
        button->setAccessibleName(tip);
        button->setCheckable(true);
        button->setAutoRaise(true);
        button->setFixedSize(34, 34);
        button->setCursor(Qt::PointingHandCursor);
        button->setFocusPolicy(Qt::NoFocus);
        return button;
    };

    m_grip = new QLabel(this);
    m_grip->setObjectName(QStringLiteral("annotationGrip"));
    m_grip->setPixmap(icon(WpsRecIcon::Grip, QColor(0x9a, 0xa6, 0xba)).pixmap(14, 14));
    m_grip->setFixedSize(14, 34);
    m_grip->setToolTip(QStringLiteral("拖动工具栏"));
    m_grip->setCursor(Qt::SizeAllCursor);
    // 手柄只负责显示，鼠标事件交给工具栏本身，拖动逻辑只有一处。
    m_grip->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    row->addWidget(m_grip);

    m_penButton = makeTool(WpsRecIcon::Pen, QStringLiteral("画笔"));
    m_penButton->setObjectName(QStringLiteral("annotationPenButton"));
    m_highlighterButton = makeTool(WpsRecIcon::Highlighter, QStringLiteral("高亮"));
    m_highlighterButton->setObjectName(QStringLiteral("annotationHighlighterButton"));
    m_rectangleButton = makeTool(WpsRecIcon::Rectangle, QStringLiteral("矩形"));
    m_rectangleButton->setObjectName(QStringLiteral("annotationRectangleButton"));
    m_arrowButton = makeTool(WpsRecIcon::Arrow, QStringLiteral("箭头"));
    m_arrowButton->setObjectName(QStringLiteral("annotationArrowButton"));
    m_eraserButton = makeTool(WpsRecIcon::Eraser, QStringLiteral("擦除整笔"));
    m_eraserButton->setObjectName(QStringLiteral("annotationEraserButton"));

    auto* group = new QButtonGroup(this);
    group->setExclusive(true);
    for (auto* button : {m_penButton, m_highlighterButton, m_rectangleButton, m_arrowButton,
                         m_eraserButton}) {
        group->addButton(button);
        row->addWidget(button);
    }
    m_penButton->setChecked(true);

    m_colorButton = new QToolButton(this);
    m_colorButton->setObjectName(QStringLiteral("annotationColorButton"));
    m_colorButton->setToolTip(QStringLiteral("颜色"));
    m_colorButton->setFixedSize(34, 34);
    m_colorButton->setCursor(Qt::PointingHandCursor);
    row->addWidget(m_colorButton);

    m_widthSpin = new QSpinBox(this);
    m_widthSpin->setObjectName(QStringLiteral("annotationWidthSpin"));
    m_widthSpin->setRange(1, 40);
    m_widthSpin->setValue(4);
    m_widthSpin->setSuffix(QStringLiteral(" px"));
    m_widthSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_widthSpin->setAlignment(Qt::AlignCenter);
    m_widthSpin->setFixedSize(60, 30);
    m_widthSpin->setToolTip(QStringLiteral("线宽（按画面比例缩放）"));
    row->addWidget(m_widthSpin);

    m_undoButton = new QToolButton(this);
    m_undoButton->setObjectName(QStringLiteral("annotationUndoButton"));
    m_undoButton->setIcon(icon(WpsRecIcon::Undo, iconColor));
    m_undoButton->setIconSize(QSize(18, 18));
    m_undoButton->setToolTip(QStringLiteral("撤销一笔"));
    m_undoButton->setAccessibleName(QStringLiteral("撤销一笔"));
    m_undoButton->setAutoRaise(true);
    m_undoButton->setFixedSize(34, 34);
    m_undoButton->setCursor(Qt::PointingHandCursor);
    row->addWidget(m_undoButton);

    m_clearButton = new QToolButton(this);
    m_clearButton->setObjectName(QStringLiteral("annotationClearButton"));
    m_clearButton->setIcon(icon(WpsRecIcon::Trash, iconColor));
    m_clearButton->setIconSize(QSize(18, 18));
    m_clearButton->setToolTip(QStringLiteral("清空标注"));
    m_clearButton->setAccessibleName(QStringLiteral("清空标注"));
    m_clearButton->setAutoRaise(true);
    m_clearButton->setFixedSize(34, 34);
    m_clearButton->setCursor(Qt::PointingHandCursor);
    row->addWidget(m_clearButton);

    m_closeButton = new QToolButton(this);
    m_closeButton->setObjectName(QStringLiteral("annotationCloseButton"));
    m_closeButton->setIcon(icon(WpsRecIcon::Close, iconColor));
    m_closeButton->setIconSize(QSize(18, 18));
    m_closeButton->setToolTip(QStringLiteral("退出标注（Esc）"));
    m_closeButton->setAccessibleName(QStringLiteral("退出标注"));
    m_closeButton->setAutoRaise(true);
    m_closeButton->setFixedSize(34, 34);
    m_closeButton->setCursor(Qt::PointingHandCursor);
    row->addWidget(m_closeButton);

    // 背景由 paintEvent 画：QSS 的 QWidget 规则会递归作用到所有子控件，
    // 这里只保留按钮/数字框的局部样式，避免把工具按钮也刷成不透明底。
    setStyleSheet(QStringLiteral(
        "#annotationToolbar QToolButton { background: transparent; border: none;"
        " border-radius: 5px; padding: 0; }"
        "#annotationToolbar QToolButton:hover { background: rgba(255,255,255,26); }"
        "#annotationToolbar QToolButton:checked { background: #3d7eff; }"
        "#annotationToolbar QSpinBox { color: #e8edf7; background: rgba(255,255,255,12);"
        " border: 1px solid rgba(255,255,255,30); border-radius: 5px; padding: 1px 2px;"
        " font-size: 12px; }"
        "#annotationToolbar QSpinBox::up-button, #annotationToolbar QSpinBox::down-button {"
        " width: 0; border: none; }"));

    connect(m_penButton, &QToolButton::clicked, this,
            [this] { emit toolChanged(WpsRecAnnotationTool::Pen); });
    connect(m_highlighterButton, &QToolButton::clicked, this,
            [this] { emit toolChanged(WpsRecAnnotationTool::Highlighter); });
    connect(m_rectangleButton, &QToolButton::clicked, this,
            [this] { emit toolChanged(WpsRecAnnotationTool::Rectangle); });
    connect(m_arrowButton, &QToolButton::clicked, this,
            [this] { emit toolChanged(WpsRecAnnotationTool::Arrow); });
    connect(m_eraserButton, &QToolButton::clicked, this,
            [this] { emit toolChanged(WpsRecAnnotationTool::Eraser); });
    connect(m_colorButton, &QToolButton::clicked, this,
            &WpsRecAnnotationToolbar::pickColor);
    connect(m_widthSpin, &QSpinBox::valueChanged, this,
            &WpsRecAnnotationToolbar::widthChanged);
    connect(m_undoButton, &QToolButton::clicked, this,
            &WpsRecAnnotationToolbar::undoRequested);
    connect(m_clearButton, &QToolButton::clicked, this,
            &WpsRecAnnotationToolbar::clearRequested);
    connect(m_closeButton, &QToolButton::clicked, this,
            &WpsRecAnnotationToolbar::closeRequested);

    setColor(m_color);
    adjustSize();
}

void WpsRecAnnotationToolbar::setTool(WpsRecAnnotationTool tool)
{
    const std::array<std::pair<WpsRecAnnotationTool, QToolButton*>, 5> buttons{{
        {WpsRecAnnotationTool::Pen, m_penButton},
        {WpsRecAnnotationTool::Highlighter, m_highlighterButton},
        {WpsRecAnnotationTool::Rectangle, m_rectangleButton},
        {WpsRecAnnotationTool::Arrow, m_arrowButton},
        {WpsRecAnnotationTool::Eraser, m_eraserButton},
    }};
    for (const auto& [value, button] : buttons) {
        const QSignalBlocker blocker(button);
        button->setChecked(value == tool);
    }
}

void WpsRecAnnotationToolbar::setColor(const QColor& color)
{
    m_color = color;
    m_colorButton->setStyleSheet(
        QStringLiteral("QToolButton { background: %1; border: 2px solid rgba(255,255,255,80);"
                       " border-radius: 15px; }")
            .arg(color.name()));
}

void WpsRecAnnotationToolbar::setWidthPixels(int pixels)
{
    const QSignalBlocker blocker(m_widthSpin);
    m_widthSpin->setValue(std::clamp(pixels, 1, 40));
}

void WpsRecAnnotationToolbar::setCanUndo(bool canUndo)
{
    m_undoButton->setEnabled(canUndo);
}

void WpsRecAnnotationToolbar::setCanClear(bool canClear)
{
    m_clearButton->setEnabled(canClear);
}

void WpsRecAnnotationToolbar::pickColor()
{
    const QColor chosen = QColorDialog::getColor(m_color, this, QStringLiteral("标注颜色"));
    if (chosen.isValid()) {
        setColor(chosen);
        emit colorChanged(chosen);
    }
}

void WpsRecAnnotationToolbar::paintEvent(QPaintEvent* event)
{
    Q_UNUSED(event);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    const QRectF body = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    QPainterPath path;
    path.addRoundedRect(body, 10.0, 10.0);
    // 与录制悬浮条同一套深色底：半透明背景在明亮的录制画面上会让白色图标糊掉。
    painter.fillPath(path, QColor(28, 28, 30, 235));
    painter.setPen(QPen(QColor(255, 255, 255, 40), 1.0));
    painter.drawPath(path);
}

void WpsRecAnnotationToolbar::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    excludeFromCapture();
    adjustSize();
}

void WpsRecAnnotationToolbar::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        m_dragging = true;
        m_dragOffset = event->position().toPoint();
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void WpsRecAnnotationToolbar::mouseMoveEvent(QMouseEvent* event)
{
    if (!m_dragging) {
        QWidget::mouseMoveEvent(event);
        return;
    }
    if (parentWidget() != nullptr) {
        // 子控件只能在自己的父窗口内移动；用父坐标计算，避免被裁到屏幕外。
        const QPoint wanted = mapToParent(event->position().toPoint()) - m_dragOffset;
        const int maxX = std::max(0, parentWidget()->width() - width());
        const int maxY = std::max(0, parentWidget()->height() - height());
        move(std::clamp(wanted.x(), 0, maxX), std::clamp(wanted.y(), 0, maxY));
    } else {
        const QPoint global = event->globalPosition().toPoint() - m_dragOffset;
        move(global);
    }
    event->accept();
}

void WpsRecAnnotationToolbar::mouseReleaseEvent(QMouseEvent* event)
{
    m_dragging = false;
    QWidget::mouseReleaseEvent(event);
}

void WpsRecAnnotationToolbar::excludeFromCapture()
{
    excludeWindowFromCapture(*this);
}

} // namespace wpsrec::gui
