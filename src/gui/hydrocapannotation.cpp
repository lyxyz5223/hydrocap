#include "gui/hydrocapannotation.h"
#include "hydrocapiconbutton.h"

#include "gui/hydrocapicons.h"
#include "gui/hydrocapframegrabber.h"
#include "hydrocap/media/hydrocapframebuffer.h"
#include "hydrocap/media/hydrocapvideoframe.h"

#include <QAbstractSpinBox>
#include <QButtonGroup>
#include <QColorDialog>
#include <QCloseEvent>
#include <QFont>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QIcon>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineF>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPolygonF>
#include <QRegion>
#include <QResizeEvent>
#include <QScreen>
#include <QShowEvent>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSizeF>
#include <QSpinBox>
#include <QTextLayout>
#include <QToolButton>
#include <QVariant>
#include <QtMath>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <unordered_set>
#include <utility>

#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace hydrocap::gui {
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

struct AnnotationLabelLayout {
    QPainterPath glyphs;
    QRectF badge;
    QTransform placement;

    QRectF bounds() const
    {
        return placement.mapRect(badge.isEmpty() ? glyphs.boundingRect() : badge);
    }
};

AnnotationLabelLayout annotationLabelLayout(const HydrocapAnnotationStroke& stroke, const QSize& size)
{
    const QPointF anchor = scaledPoint(stroke.points.first(), size);
    const QPointF direction = scaledPoint(stroke.points.last(), size) - anchor;
    AnnotationLabelLayout layout;
    layout.placement.translate(anchor.x(), anchor.y());
    layout.placement.rotate(qRadiansToDegrees(std::atan2(direction.y(), direction.x())));

    const bool numbered = stroke.tool == HydrocapAnnotationTool::Number;
    QFont font;
    font.setBold(true);
    const int pixels = std::max(1, qRound(stroke.widthRatio * unitFor(size) * 5.0));
    font.setPixelSize(pixels);
    layout.glyphs.addText(QPointF(), font, numbered ? QString::number(stroke.number) : stroke.text);
    const QRectF ink = layout.glyphs.boundingRect();
    if (numbered) {
        const qreal diameter = std::max<qreal>(pixels * 1.4, ink.width() + pixels * 0.6);
        layout.badge = QRectF(-diameter / 2, -diameter / 2, diameter, diameter);
        layout.glyphs.translate(-ink.center());
    } else {
        layout.glyphs.translate(-ink.topLeft());
    }
    return layout;
}

QVector<QPointF> freehandAnchors(const HydrocapAnnotationStroke& stroke, const QSize& sampling)
{
    if (stroke.points.size() <= 2) {
        return stroke.points;
    }

    // Adjacent samples on a diagonal can quantize in opposite directions.
    const qreal tolerance = 2.25 * stroke.samplingScale;
    const qsizetype last = stroke.points.size() - 1;
    QVector<bool> keep(stroke.points.size(), false);
    keep[0] = keep[last] = true;
    std::vector<std::pair<qsizetype, qsizetype>> ranges{{0, last}};

    // 在落笔时的像素坐标中简化折线。容差随原始采样精度走，与放大倍率无关。
    while (!ranges.empty()) {
        const auto [start, end] = ranges.back();
        ranges.pop_back();
        const QPointF first = scaledPoint(stroke.points[start], sampling);
        const QPointF segment = scaledPoint(stroke.points[end], sampling) - first;
        const qreal lengthSquared = QPointF::dotProduct(segment, segment);
        const qreal runTolerance = std::min(tolerance,
            std::max(stroke.samplingScale, std::sqrt(lengthSquared) * 0.16));
        qreal maxDistanceSquared = runTolerance * runTolerance;
        qsizetype farthest = start;
        for (qsizetype i = start + 1; i < end; ++i) {
            const QPointF offset = scaledPoint(stroke.points[i], sampling) - first;
            const qreal projection = lengthSquared > 0.0
                ? std::clamp(QPointF::dotProduct(offset, segment) / lengthSquared, 0.0, 1.0)
                : 0.0;
            const QPointF error = offset - projection * segment;
            const qreal distanceSquared = QPointF::dotProduct(error, error);
            if (distanceSquared > maxDistanceSquared) {
                farthest = i;
                maxDistanceSquared = distanceSquared;
            }
        }
        if (farthest != start) {
            keep[farthest] = true;
            ranges.emplace_back(start, farthest);
            ranges.emplace_back(farthest, end);
        }
    }

    QVector<QPointF> anchors;
    for (qsizetype i = 0; i <= last; ++i) {
        if (keep[i]) {
            anchors.append(stroke.points[i]);
        }
    }
    return anchors;
}

QPainterPath freehandPath(const HydrocapAnnotationStroke& stroke, const QSize& size,
                          bool inProgress = false)
{
    // 旧笔迹未记录落笔尺寸，用预览画布的最小尺寸估算一个采样像素。
    const QSize sampling = stroke.samplingSize.isEmpty() ? QSize(320, 180) : stroke.samplingSize;
    // 落笔期间只让新采样影响笔尾，抬笔后才用完整轨迹去除采样抖动。
    const auto points = inProgress ? stroke.points : freehandAnchors(stroke, sampling);
    const auto toCanvas = [&](const QPointF& point) {
        return scaledPoint(stroke.placement.map(point), size);
    };
    QPainterPath path(toCanvas(points.first()));
    if (points.size() == 1) {
        return path;
    }
    if (points.size() == 2) {
        path.lineTo(toCanvas(points.last()));
        return path;
    }

    const auto slope = [](qreal before, qreal after) {
        // 两个控制点都留在线段的坐标范围内，避免回勾或越过局部极值。
        return before * after > 0.0 ? 2.0 * before * after / (before + after) : 0.0;
    };
    QVector<std::optional<QPointF>> tangent(points.size());
    for (qsizetype i = 1; i + 1 < points.size(); ++i) {
        const QPointF before = points[i] - points[i - 1];
        const QPointF after = points[i + 1] - points[i];
        const QPointF incoming = scaledPoint(before, sampling);
        const QPointF outgoing = scaledPoint(after, sampling);
        if (QPointF::dotProduct(incoming, outgoing)
            > 0.25 * std::hypot(incoming.x(), incoming.y()) * std::hypot(outgoing.x(), outgoing.y())) {
            tangent[i] = QPointF(slope(before.x(), after.x()), slope(before.y(), after.y()));
        }
    }
    for (qsizetype i = 1; i < points.size(); ++i) {
        const QPointF segment = points[i] - points[i - 1];
        const QPointF from = points[i - 1] + tangent[i - 1].value_or(segment) / 3.0;
        const QPointF to = points[i] - tangent[i].value_or(segment) / 3.0;
        path.cubicTo(toCanvas(from), toCanvas(to), toCanvas(points[i]));
    }
    return path;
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
media::HydrocapVideoFrame cloneFrame(
    const media::HydrocapVideoFrame& in,
    std::vector<std::shared_ptr<media::HydrocapFrameBuffer>>& scratch)
{
    const std::size_t needed = in.buffer()->size();
    std::shared_ptr<media::HydrocapFrameBuffer> buffer;
    for (auto& candidate : scratch) {
        if (candidate != nullptr && candidate.use_count() == 1 && candidate->size() >= needed) {
            buffer = candidate;
            break;
        }
    }
    if (buffer == nullptr) {
        buffer = media::HydrocapFrameBuffer::allocateUninitialized(needed);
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

    std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    const auto source = in.planes();
    for (std::size_t i = 0; i < source.size(); ++i) {
        const auto offset = source[i].data - in.buffer()->data();
        planes[i] = media::HydrocapPlaneView{buffer->data() + offset, source[i].stride};
    }

    return media::HydrocapVideoFrame{in.format(), in.pts(), buffer, planes, source.size(),
                                   in.duration()};
}

/** @brief 把 RGBA 覆盖图按非空分块画到打包像素帧上。 */
bool compositePacked(const media::HydrocapVideoFrame& in, const QImage& overlay,
                     const std::vector<QRect>& tiles, const media::HydrocapVideoFrame& out)
{
    QImage::Format format;
    switch (in.format().pixelFormat) {
    case media::HydrocapPixelFormat::Bgra: format = QImage::Format_ARGB32; break;
    case media::HydrocapPixelFormat::Rgba: format = QImage::Format_RGBA8888; break;
    case media::HydrocapPixelFormat::Rgb24: format = QImage::Format_RGB888; break;
    case media::HydrocapPixelFormat::Nv12:
    case media::HydrocapPixelFormat::Yuv420p:
    case media::HydrocapPixelFormat::Yuv444p: return false;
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
std::vector<QRect> paintRects(const std::vector<HydrocapAnnotationStroke>& strokes,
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
        if (isAnnotationLabel(stroke.tool)) {
            markRect(annotationLabelLayout(stroke, size).bounds().adjusted(-2, -2, 2, 2).toAlignedRect());
            continue;
        }
        double width = std::max(1.0, stroke.widthRatio * unit);
        if (stroke.tool == HydrocapAnnotationTool::Highlighter) {
            width *= 2.4;
        }

        if (stroke.tool == HydrocapAnnotationTool::Rectangle) {
            const auto corners = annotationRectangleCorners(stroke);
            for (qsizetype i = 0; i < corners.size(); ++i) {
                addSegment(scaledPoint(corners[i], size),
                           scaledPoint(corners[(i + 1) % corners.size()], size), width);
            }
            continue;
        }

        if (stroke.tool == HydrocapAnnotationTool::Arrow) {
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

        const QPainterPath path = freehandPath(stroke, size);
        if (path.isEmpty()) {
            const QPointF point = path.currentPosition();
            addSegment(point, point, width);
            continue;
        }
        const auto polylines = path.toSubpathPolygons();
        for (const auto& polyline : polylines) {
            for (qsizetype i = 1; i < polyline.size(); ++i) {
                addSegment(polyline[i - 1], polyline[i], width);
            }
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
void compositeYuv(const media::HydrocapVideoFrame& in, const QImage& overlay, const QRect& dirty,
                  const media::HydrocapVideoFrame& out)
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
    if (in.format().pixelFormat == media::HydrocapPixelFormat::Nv12) {
        uPlane = const_cast<std::uint8_t*>(planes[1].data);
        uStride = planes[1].stride;
        chromaWidth = (width + 1) / 2;
    } else {
        uPlane = const_cast<std::uint8_t*>(planes[1].data);
        vPlane = const_cast<std::uint8_t*>(planes[2].data);
        uStride = planes[1].stride;
        vStride = planes[2].stride;
        chromaWidth = width;
        if (in.format().pixelFormat == media::HydrocapPixelFormat::Yuv420p) {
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

    if (in.format().pixelFormat == media::HydrocapPixelFormat::Yuv444p) {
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

namespace {

constexpr int kSourceTextFontPixels = 48;
constexpr int kSourceTextPaddingX = 16;
constexpr int kSourceTextPaddingY = 12;
constexpr int kSourceTextMaxWidth = 1368;
constexpr int kSourceTextMaxHeight = 1376;

QFont sourceTextFont(const QString& family, bool bold, int pixelSize)
{
    QFont font;
    if (!family.isEmpty()) {
        font.setFamily(family);
    }
    font.setPixelSize(std::max(1, pixelSize));
    font.setBold(bold);
    return font;
}

} // namespace

QImage renderSourceTextImage(const QString& text, const QString& family, const QColor& color,
                             bool bold, bool background, int fontPixels, qreal lineHeight)
{
    const QFont font = sourceTextFont(family, bold, fontPixels);
    const QFontMetrics metrics(font);
    const QRect textBounds = metrics.boundingRect(
        QRect(0, 0, kSourceTextMaxWidth, kSourceTextMaxHeight), Qt::TextWordWrap, text);
    const QSize size(std::clamp(textBounds.width() + kSourceTextPaddingX * 2, 32, 1400),
                     std::clamp(qRound(textBounds.height() * lineHeight) + kSourceTextPaddingY * 2, 24, 1400));
    QImage image(size, QImage::Format_ARGB32);
    image.fill(background ? QColor(20, 20, 20, 180) : QColor(Qt::transparent));
    QPainter painter(&image);
    painter.setFont(font);
    painter.setPen(color.isValid() ? color : QColor(Qt::white));
    painter.drawText(image.rect().adjusted(kSourceTextPaddingX, kSourceTextPaddingY,
                                           -kSourceTextPaddingX, -kSourceTextPaddingY),
                     Qt::TextWordWrap, text);
    painter.end();
    return image;
}

std::vector<QRect> sourceLayerRects(const QSize& size,
                                  const QList<HydrocapSourceLayerVisual>& layers)
{
    std::vector<QRect> rects;
    const int margin = std::min(size.width() / 40, size.height() / 8);
    const int maxHeight = std::max(1, size.height() / 5);
    const QSize bounds(std::max(1, size.width() / 3), maxHeight);
    int y = margin;
    int x = margin;
    for (const auto& layer : layers) {
        if (layer.image.isNull() && !layer.sharedCapture) {
            rects.emplace_back();
            continue;
        }
        if (layer.canvasPlacement) {
            const auto& box = *layer.canvasPlacement;
            const auto origin = layer.position.value_or(box.topLeft());
            rects.push_back(QRectF(origin.x() * size.width(), origin.y() * size.height(),
                                  layer.scale * box.width() * size.width(),
                                  layer.scale * box.height() * size.height()).toRect());
            continue;
        }
        QSize natural = layer.sharedCapture ? size : layer.image.size();
        if (layer.appearance.frameAspect > 0) {
            natural.setWidth(std::max(1, qRound(natural.height() * layer.appearance.frameAspect)));
        }
        QSize base = natural
                         .scaled(bounds, Qt::KeepAspectRatio).expandedTo(QSize(1, 1));
        if (!layer.text.isEmpty() && layer.appearance.fontPixels != kSourceTextFontPixels) {
            base = (base * (qreal(layer.appearance.fontPixels) / kSourceTextFontPixels))
                .expandedTo(QSize(1, 1));
        }
        const qreal maximum = std::min(qreal(size.width()) / base.width(),
                                       qreal(size.height()) / base.height());
        const QSize fitted = (base * std::min(layer.scale, maximum)).expandedTo(QSize(1, 1));
        if (y + base.height() > size.height() && y != margin) {
            y = margin;
            x += bounds.width() + margin;
            if (x + bounds.width() > size.width()) {
                x = margin;
            }
        }
        QPoint origin(x, y);
        if (layer.position) {
            origin.setX(qRound(layer.position->x() * size.width()));
            origin.setY(qRound(layer.position->y() * size.height()));
        }
        y += base.height() + margin;
        rects.emplace_back(origin, fitted);
    }
    return rects;
}

QTransform sourceLayerTransform(const QRectF& bounds, qreal rotation)
{
    const QPointF center = bounds.center();
    return QTransform().translate(center.x(), center.y()).rotate(rotation)
                       .translate(-center.x(), -center.y());
}

namespace {

class ScreenPlacement final : public port::IHydrocapVideoProcessor {
public:
    ScreenPlacement(const QRectF& placement, QList<HydrocapSourceLayerVisual> layers = {})
        : m_placement(placement), m_layers(std::move(layers)) {}

    std::string_view name() const noexcept override { return "screen-placement"; }
    media::HydrocapVideoFormat outputFormat(const media::HydrocapVideoFormat& in) const override
    {
        return in;
    }

    HydrocapStatus process(const media::HydrocapVideoFrame& in,
                         port::IHydrocapVideoFrameSink& out) override
    {
        if (!in.valid() || (m_layers.isEmpty() && m_placement == QRectF(0, 0, 1, 1))) {
            return out.onVideoFrame(in);
        }
        const auto format = in.format();
        const bool nv12 = format.pixelFormat == media::HydrocapPixelFormat::Nv12;
        const bool subsampled = nv12 || format.pixelFormat == media::HydrocapPixelFormat::Yuv420p;
        const QSize frameSize(format.width, format.height);
        const QTransform normalize = QTransform::fromScale(1.0 / format.width, 1.0 / format.height);
        QList<QRectF> placements;
        if (!m_placement.isEmpty()) {
            placements.append(m_placement);
        }
        const auto rects = sourceLayerRects(frameSize, m_layers);
        for (qsizetype i = 0; i < m_layers.size(); ++i) {
            if (m_layers[i].sharedCapture && m_layers[i].visible) {
                placements.append(normalize.mapRect(QRectF(rects[static_cast<std::size_t>(i)])));
            }
        }
        auto output = cloneFrame(in, m_buffers);
        for (std::size_t i = 0; i < in.planes().size(); ++i) {
            const bool chroma = i > 0;
            const int divisor = chroma && subsampled ? 2 : 1;
            const QSize size((format.width + divisor - 1) / divisor,
                             (format.height + divisor - 1) / divisor);
            const auto& source = in.planes()[i];
            const auto& destination = output.planes()[i];
            auto* data = const_cast<std::uint8_t*>(destination.data);
            const bool interleavedChroma = nv12 && chroma;
            QImage::Format imageFormat = QImage::Format_Grayscale8;
            switch (format.pixelFormat) {
            case media::HydrocapPixelFormat::Bgra: imageFormat = QImage::Format_RGB32; break;
            case media::HydrocapPixelFormat::Rgba: imageFormat = QImage::Format_RGBX8888; break;
            case media::HydrocapPixelFormat::Rgb24: imageFormat = QImage::Format_RGB888; break;
            default: break;
            }
            const QImage image(source.data, size.width(), size.height(), source.stride, imageFormat);
            QImage canvas(data, size.width(), size.height(), destination.stride, imageFormat);
            if (imageFormat == QImage::Format_Grayscale8) {
                for (int y = 0; y < size.height(); ++y) {
                    auto* row = data + y * destination.stride;
                    std::memset(row, chroma ? 128 : 16,
                                static_cast<std::size_t>(size.width()) * (interleavedChroma ? 2 : 1));
                }
            } else {
                canvas.fill(Qt::black);
            }
            for (const auto& placement : placements) {
                const QRect target = QTransform::fromScale(size.width(), size.height())
                                         .mapRect(placement).toRect();
                const QRect box = target.intersected(QRect(QPoint(), size));
                if (box.isEmpty()) {
                    continue;
                }
                if (interleavedChroma) {
                    // UV 是交错存储的，裁切和缩放时始终成对取样。
                    for (int y = box.top(); y <= box.bottom(); ++y) {
                        auto* row = data + y * destination.stride;
                        const int sampleY = (y - target.top()) * size.height() / target.height();
                        const auto* src = source.data + sampleY * source.stride;
                        for (int x = box.left(); x <= box.right(); ++x) {
                            const int sampleX = (x - target.left()) * size.width() / target.width();
                            std::memcpy(row + 2 * x, src + 2 * sampleX, 2);
                        }
                    }
                } else if (imageFormat == QImage::Format_Grayscale8) {
                    const QImage scaled = image.scaled(target.size(), Qt::IgnoreAspectRatio,
                                                       Qt::SmoothTransformation);
                    if (!scaled.isNull()) {
                        for (int y = box.top(); y <= box.bottom(); ++y) {
                            auto* row = data + y * destination.stride;
                            const auto* src = scaled.constScanLine(y - target.top());
                            std::memcpy(row + box.left(), src + box.left() - target.left(), box.width());
                        }
                    }
                } else {
                    QPainter painter(&canvas);
                    painter.setRenderHint(QPainter::SmoothPixmapTransform);
                    painter.drawImage(target, image);
                }
            }
        }
        return out.onVideoFrame(output);
    }

private:
    QRectF m_placement;
    QList<HydrocapSourceLayerVisual> m_layers;
    std::vector<std::shared_ptr<media::HydrocapFrameBuffer>> m_buffers;
};

// 采集画布通常在整段录制中保持布局不变。提前计算像素映射，直接写目标平面。
struct ScreenPlaneScale {
    struct Sample {
        int first;
        int second;
        int weight;
    };
    QRect source;
    QRect target;
    QRect visible;
    bool nearest{false};
    std::vector<Sample> columns;
    std::vector<Sample> rows;
    std::array<std::vector<std::int16_t>, 2> horizontalRows;

    void prepare(const QRect& sample, const QRect& destination, const QRect& clipped, bool useNearest)
    {
        if (source == sample && target == destination && visible == clipped && nearest == useNearest) {
            return;
        }
        source = sample;
        target = destination;
        visible = clipped;
        nearest = useNearest;
        const auto mapAxis = [useNearest](std::vector<Sample>& result, int first, int count,
                                       int targetStart, int targetSize, int sourceStart, int sourceSize) {
            result.resize(count);
            for (int i = 0; i < count; ++i) {
                const int p = first + i - targetStart;
                if (useNearest) {
                    const int index = sourceStart + static_cast<int>(std::int64_t(p) * sourceSize / targetSize);
                    result[i] = {index, index, 0};
                } else {
                    const double position = std::clamp((p + 0.5) * sourceSize / targetSize - 0.5,
                                                       0.0, double(sourceSize - 1));
                    const int index = static_cast<int>(position);
                    result[i] = {sourceStart + index, sourceStart + std::min(index + 1, sourceSize - 1),
                                 qRound((position - index) * 256)};
                }
            }
        };
        mapAxis(columns, clipped.x(), clipped.width(), destination.x(), destination.width(),
                sample.x(), sample.width());
        mapAxis(rows, clipped.y(), clipped.height(), destination.y(), destination.height(),
                sample.y(), sample.height());
        if (!useNearest) {
            for (auto& row : horizontalRows) {
                row.resize(clipped.width());
            }
        }
    }
};

struct ScreenBlitScratch {
    std::vector<std::shared_ptr<media::HydrocapFrameBuffer>> buffers;
    std::array<ScreenPlaneScale, media::g_maxVideoPlanes> planes;
};

void blitScreenPlane(const media::HydrocapPlaneView& source, const media::HydrocapPlaneView& destination,
                     const QRect& sample, const QRect& target, const QRect& box,
                     bool interleaved, ScreenPlaneScale& scale)
{
    auto* output = const_cast<std::uint8_t*>(destination.data);
    const int bytes = interleaved ? 2 : 1;
    if (sample.size() == target.size()) {
        const QPoint origin = sample.topLeft() + box.topLeft() - target.topLeft();
        for (int y = 0; y < box.height(); ++y) {
            std::memcpy(output + (box.y() + y) * destination.stride + box.x() * bytes,
                        source.data + (origin.y() + y) * source.stride + origin.x() * bytes,
                        static_cast<std::size_t>(box.width()) * bytes);
        }
        return;
    }
    scale.prepare(sample, target, box, interleaved);
    if (interleaved) {
        for (int y = 0; y < box.height(); ++y) {
            const auto* input = source.data + scale.rows[y].first * source.stride;
            auto* row = output + (box.y() + y) * destination.stride + box.x() * bytes;
            for (int x = 0; x < box.width(); ++x) {
                std::memcpy(row + 2 * x, input + 2 * scale.columns[x].first, 2);
            }
        }
        return;
    }

    // 相邻目标行通常共享一个采样行，只对新出现的源行做水平插值。
    auto& [top, bottom] = scale.horizontalRows;
    int topIndex = -1;
    int bottomIndex = -1;
    // 双线性权重使用 8 位小数。将水平结果移到 int16_t 的有符号范围内。
    constexpr int horizontalBias = 32768;
    constexpr int verticalBias = horizontalBias * 256 + 32768;
    const auto resampleRow = [&](std::vector<std::int16_t>& row, int index) {
        const auto* input = source.data + index * source.stride;
        for (int x = 0; x < box.width(); ++x) {
            const auto& h = scale.columns[x];
            row[x] = static_cast<std::int16_t>(input[h.first] * 256
                + (input[h.second] - input[h.first]) * h.weight - horizontalBias);
        }
    };
    for (int y = 0; y < box.height(); ++y) {
        const auto& vertical = scale.rows[y];
        if (vertical.first == bottomIndex) {
            top.swap(bottom);
            std::swap(topIndex, bottomIndex);
        }
        if (vertical.first != topIndex) {
            topIndex = vertical.first;
            resampleRow(top, topIndex);
        }
        if (vertical.second != topIndex && vertical.second != bottomIndex) {
            bottomIndex = vertical.second;
            resampleRow(bottom, bottomIndex);
        }
        const auto* a = top.data();
        const auto* b = vertical.second == topIndex ? a : bottom.data();
        auto* row = output + (box.y() + y) * destination.stride + box.x();
        const int weight = vertical.weight;
        int x = 0;
#if defined(_M_X64) || defined(__SSE2__)
        const auto weights = _mm_set1_epi32((weight << 16) | (256 - weight));
        const auto bias = _mm_set1_epi32(verticalBias);
        for (; x + 8 <= box.width(); x += 8) {
            const auto first = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + x));
            const auto second = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + x));
            const auto low = _mm_srli_epi32(_mm_add_epi32(
                _mm_madd_epi16(_mm_unpacklo_epi16(first, second), weights), bias), 16);
            const auto high = _mm_srli_epi32(_mm_add_epi32(
                _mm_madd_epi16(_mm_unpackhi_epi16(first, second), weights), bias), 16);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(row + x),
                            _mm_packus_epi16(_mm_packs_epi32(low, high), _mm_setzero_si128()));
        }
#endif
        for (; x < box.width(); ++x) {
            row[x] = static_cast<std::uint8_t>((a[x] * (256 - weight) + b[x] * weight + verticalBias) >> 16);
        }
    }
}

/**
 * @brief 把屏幕缓存帧按归一化矩形画到画布上，保留画布上已有的其他内容。
 * @note 与 ScreenPlacement 的区别：后者从黑底重建整个画面（只能垫在最底层），
 *       这里是在已有画布上把屏幕叠进去，因此屏幕可以出现在来源列表的任意位置。
 */
bool blitScreenFrame(const media::HydrocapVideoFrame& source,
                     const media::HydrocapVideoFrame& canvas,
                     const QRectF& placement,
                     std::optional<media::HydrocapVideoFrame>& output,
                     ScreenBlitScratch& scratch,
                     const QRectF& crop = QRectF(0, 0, 1, 1))
{
    if (!source.valid() || !canvas.valid() || placement.isEmpty()) {
        return false;
    }
    const auto format = canvas.format();
    if (source.format().width != format.width || source.format().height != format.height
        || source.format().pixelFormat != format.pixelFormat) {
        return false;
    }
    if (placement == QRectF(0, 0, 1, 1) && crop == QRectF(0, 0, 1, 1)) {
        // 整屏覆盖：下层内容完全被盖住，直接输出缓存帧，省掉一次整帧拷贝。
        output = source;
        return true;
    }
    output = cloneFrame(canvas, scratch.buffers);
    const bool nv12 = format.pixelFormat == media::HydrocapPixelFormat::Nv12;
    const bool subsampled = nv12 || format.pixelFormat == media::HydrocapPixelFormat::Yuv420p;
    for (std::size_t i = 0; i < canvas.planes().size(); ++i) {
        const bool chroma = i > 0;
        const int divisor = chroma && subsampled ? 2 : 1;
        const QSize size((format.width + divisor - 1) / divisor,
                         (format.height + divisor - 1) / divisor);
        const auto& srcPlane = source.planes()[i];
        const auto& destPlane = output->planes()[i];
        auto* data = const_cast<std::uint8_t*>(destPlane.data);
        const bool interleavedChroma = nv12 && chroma;
        QImage::Format imageFormat = QImage::Format_Grayscale8;
        switch (format.pixelFormat) {
        case media::HydrocapPixelFormat::Bgra: imageFormat = QImage::Format_RGB32; break;
        case media::HydrocapPixelFormat::Rgba: imageFormat = QImage::Format_RGBX8888; break;
        case media::HydrocapPixelFormat::Rgb24: imageFormat = QImage::Format_RGB888; break;
        default: break;
        }
        const QRect target = QTransform::fromScale(size.width(), size.height())
                                 .mapRect(placement).toRect();
        const QRect box = target.intersected(QRect(QPoint(), size));
        if (box.isEmpty()) {
            continue;
        }
        const QRect sample = QTransform::fromScale(size.width(), size.height()).mapRect(crop)
            .toAlignedRect().intersected(QRect(QPoint(), size));
        if (sample.isEmpty()) {
            continue;
        }
        if (imageFormat == QImage::Format_Grayscale8) {
            blitScreenPlane(srcPlane, destPlane, sample, target, box, interleavedChroma, scratch.planes[i]);
        } else {
            const QImage image(srcPlane.data, size.width(), size.height(), srcPlane.stride, imageFormat);
            QImage canvasImage(data, size.width(), size.height(), destPlane.stride, imageFormat);
            QPainter painter(&canvasImage);
            painter.setRenderHint(QPainter::SmoothPixmapTransform);
            painter.drawImage(target, image, sample);
        }
    }
    return true;
}

class ScreenSnapshotProcessor final : public port::IHydrocapVideoProcessor {
public:
    explicit ScreenSnapshotProcessor(std::shared_ptr<HydrocapScreenSnapshot> snapshot)
        : m_snapshot(std::move(snapshot)) {}
    std::string_view name() const noexcept override { return "screen-snapshot"; }
    media::HydrocapVideoFormat outputFormat(const media::HydrocapVideoFormat& in) const override
    {
        return in;
    }
    HydrocapStatus process(const media::HydrocapVideoFrame& in,
                         port::IHydrocapVideoFrameSink& out) override
    {
        if (in.valid() && !in.captureCanvasPlaced() && m_snapshot != nullptr) {
            m_snapshot->store(in);
        }
        return out.onVideoFrame(in);
    }

private:
    std::shared_ptr<HydrocapScreenSnapshot> m_snapshot;
};

class ScreenBlitProcessor final : public port::IHydrocapVideoProcessor {
public:
    ScreenBlitProcessor(std::shared_ptr<HydrocapScreenSnapshot> snapshot, QRectF placement)
        : m_snapshot(std::move(snapshot)), m_placement(std::move(placement)) {}
    std::string_view name() const noexcept override { return "screen-blit"; }
    media::HydrocapVideoFormat outputFormat(const media::HydrocapVideoFormat& in) const override
    {
        return in;
    }
    HydrocapStatus process(const media::HydrocapVideoFrame& in,
                         port::IHydrocapVideoFrameSink& out) override
    {
        if (!in.valid() || in.captureCanvasPlaced() || m_snapshot == nullptr) {
            return out.onVideoFrame(in);
        }
        const auto source = m_snapshot->frame();
        if (!source) {
            return out.onVideoFrame(in);
        }
        std::optional<media::HydrocapVideoFrame> result;
        if (!blitScreenFrame(*source, in, m_placement, result, m_scratch) || !result) {
            return out.onVideoFrame(in);
        }
        return out.onVideoFrame(*result);
    }

private:
    std::shared_ptr<HydrocapScreenSnapshot> m_snapshot;
    QRectF m_placement;
    ScreenBlitScratch m_scratch;
};

class ScreenLayerBlitProcessor final : public port::IHydrocapVideoProcessor {
public:
    ScreenLayerBlitProcessor(std::shared_ptr<HydrocapScreenSnapshot> snapshot,
                             const HydrocapSourceLayerVisual& layer)
        : m_snapshot(std::move(snapshot)), m_layer(layer) {}
    std::string_view name() const noexcept override { return "screen-layer-blit"; }
    media::HydrocapVideoFormat outputFormat(const media::HydrocapVideoFormat& in) const override
    {
        return in;
    }
    HydrocapStatus process(const media::HydrocapVideoFrame& in,
                         port::IHydrocapVideoFrameSink& out) override
    {
        if (!in.valid() || in.captureCanvasPlaced() || m_snapshot == nullptr || !m_layer.visible) {
            return out.onVideoFrame(in);
        }
        const auto source = m_snapshot->frame();
        if (!source || !source->valid()) {
            return out.onVideoFrame(in);
        }
        const auto format = in.format();
        const QSize frameSize(format.width, format.height);
        const auto rects = sourceLayerRects(frameSize, {m_layer});
        if (rects.empty() || rects.front().isEmpty()) {
            return out.onVideoFrame(in);
        }
        const auto image = sourceImagePlacement(rects.front(), frameSize, m_layer.appearance);
        const auto placement = QTransform::fromScale(1.0 / frameSize.width(), 1.0 / frameSize.height())
            .mapRect(image.destination);
        std::optional<media::HydrocapVideoFrame> result;
        if (!blitScreenFrame(*source, in, placement, result, m_scratch, image.source) || !result) {
            return out.onVideoFrame(in);
        }
        return out.onVideoFrame(*result);
    }

private:
    std::shared_ptr<HydrocapScreenSnapshot> m_snapshot;
    HydrocapSourceLayerVisual m_layer;
    ScreenBlitScratch m_scratch;
};

class SourceLayers final : public port::IHydrocapVideoProcessor {
public:
    SourceLayers(QList<HydrocapSourceLayerVisual> layers, bool opaqueBackground,
                 std::function<QImage()> latest = {}, std::shared_ptr<const QList<bool>> visibility = {})
        : m_layers(std::move(layers)), m_opaqueBackground(opaqueBackground),
          m_latest(std::move(latest)), m_visibility(std::move(visibility)) {}
    std::string_view name() const noexcept override { return "source-layers"; }
    media::HydrocapVideoFormat outputFormat(const media::HydrocapVideoFormat& in) const override
    {
        return in;
    }
    HydrocapStatus process(const media::HydrocapVideoFrame& in,
                         port::IHydrocapVideoFrameSink& out) override
    {
        if (!in.valid()) {
            return out.onVideoFrame(in);
        }
        if (m_opaqueBackground && m_layers.isEmpty()) {
            if (in.captureCanvasPlaced()) {
                return out.onVideoFrame(in);
            }
            if (!m_blackCanvas || !(m_blackCanvas->format() == in.format())) {
                m_blackCanvas.reset();
                m_blackCanvas = cloneFrame(in, m_buffer);
                const auto& format = in.format();
                const auto planes = m_blackCanvas->planes();
                auto* first = const_cast<std::uint8_t*>(planes[0].data);
                switch (format.pixelFormat) {
                case media::HydrocapPixelFormat::Bgra:
                case media::HydrocapPixelFormat::Rgba:
                case media::HydrocapPixelFormat::Rgb24: {
                    const auto imageFormat = format.pixelFormat == media::HydrocapPixelFormat::Rgb24
                        ? QImage::Format_RGB888 : format.pixelFormat == media::HydrocapPixelFormat::Rgba
                        ? QImage::Format_RGBX8888 : QImage::Format_RGB32;
                    QImage image(first, format.width, format.height, planes[0].stride, imageFormat);
                    image.fill(Qt::black);
                    break;
                }
                case media::HydrocapPixelFormat::Nv12:
                case media::HydrocapPixelFormat::Yuv420p:
                case media::HydrocapPixelFormat::Yuv444p: {
                    const bool subsampled = format.pixelFormat != media::HydrocapPixelFormat::Yuv444p;
                    for (std::size_t i = 0; i < planes.size(); ++i) {
                        const bool chroma = i != 0;
                        const int divisor = chroma && subsampled ? 2 : 1;
                        const int height = (format.height + divisor - 1) / divisor;
                        const int width = (format.width + divisor - 1) / divisor
                            * (chroma && format.pixelFormat == media::HydrocapPixelFormat::Nv12 ? 2 : 1);
                        auto* data = const_cast<std::uint8_t*>(planes[i].data);
                        for (int y = 0; y < height; ++y) {
                            std::memset(data + y * planes[i].stride, chroma ? 128 : 16, width);
                        }
                    }
                    break;
                }
                }
            }
            const auto cachedPlanes = m_blackCanvas->planes();
            std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
            std::copy(cachedPlanes.begin(), cachedPlanes.end(), planes.begin());
            return out.onVideoFrame(media::HydrocapVideoFrame(in.format(), in.pts(), m_blackCanvas->buffer(),
                                                            planes, cachedPlanes.size(), in.duration()));
        }
        const QSize size(in.format().width, in.format().height);
        bool imageChanged = false;
        if (m_latest) {
            auto image = m_latest();
            if (image.isNull()) {
                return out.onVideoFrame(in);
            }
            imageChanged = m_layers.front().image.cacheKey() != image.cacheKey();
            m_layers.front().image = std::move(image);
        }
        if (m_overlay.size() != size || imageChanged) {
            m_staticCanvas.reset();
            if (m_overlay.size() != size) {
                m_overlay = QImage(size, QImage::Format_ARGB32);
            }
            m_overlay.fill(m_opaqueBackground ? Qt::black : Qt::transparent);
            QPainter painter(&m_overlay);
            auto visibleLayers = m_layers;
            if (m_visibility && m_visibility->size() == visibleLayers.size()) {
                for (qsizetype i = 0; i < visibleLayers.size(); ++i) visibleLayers[i].visible &= (*m_visibility)[i];
            }
            paintSourceLayers(painter, m_overlay.rect(), visibleLayers);
            painter.end();
            QRegion covered = m_opaqueBackground ? QRegion(m_overlay.rect()) : QRegion();
            const auto rects = sourceLayerRects(size, m_layers);
            QRegion opaque;
            for (std::size_t index = 0; index < rects.size(); ++index) {
                const auto& layer = visibleLayers[static_cast<qsizetype>(index)];
                if (!layer.visible || layer.sharedCapture) {
                    continue;
                }
                const auto& bounds = rects[index];
                if (!m_latest) opaque += sourceLayerFootprint(layer, bounds).opaque;
                const auto rect = sourceLayerTransform(QRectF(bounds),
                    layer.rotation).mapRect(QRectF(bounds))
                    .toAlignedRect();
                if (!rect.isEmpty()) {
                    // 对齐色度块并取并集，让有交叠的图层也只混合一次。
                    const QRect aligned(QPoint(rect.left() & ~1, rect.top() & ~1),
                                        QPoint(rect.right() | 1, rect.bottom() | 1));
                    covered += aligned.intersected(m_overlay.rect());
                }
            }
            m_rects.assign(covered.begin(), covered.end());
            m_coversCanvas = !m_latest && QRegion(m_overlay.rect()).subtracted(opaque).isEmpty();
        }
        if (m_rects.empty()) {
            return out.onVideoFrame(in);
        }
        if (m_staticCanvas && m_staticCanvas->format() == in.format()) {
            const auto cached = m_staticCanvas->planes();
            std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
            std::copy(cached.begin(), cached.end(), planes.begin());
            return out.onVideoFrame(media::HydrocapVideoFrame(in.format(), in.pts(), m_staticCanvas->buffer(),
                                                             planes, cached.size(), in.duration()));
        }
        auto frame = cloneFrame(in, m_buffer);
        if (!compositePacked(in, m_overlay, m_rects, frame)) {
            for (const auto& rect : m_rects) {
                compositeYuv(in, m_overlay, rect, frame);
            }
        }
        if (m_coversCanvas) m_staticCanvas = frame;
        return out.onVideoFrame(frame);
    }

private:
    QList<HydrocapSourceLayerVisual> m_layers;
    bool m_opaqueBackground;
    std::function<QImage()> m_latest;
    std::shared_ptr<const QList<bool>> m_visibility;
    std::optional<media::HydrocapVideoFrame> m_blackCanvas;
    std::optional<media::HydrocapVideoFrame> m_staticCanvas;
    bool m_coversCanvas{false};
    std::vector<QRect> m_rects;
    QImage m_overlay;
    std::vector<std::shared_ptr<media::HydrocapFrameBuffer>> m_buffer;
};

} // namespace

HydrocapImagePlacement sourceImagePlacement(const QRectF& bounds, const QSize& size,
                                            const HydrocapSourceAppearance& appearance)
{
    HydrocapImagePlacement result{bounds, appearance.crop};
    if (bounds.isEmpty() || size.isEmpty() || appearance.fit == HydrocapImageFit::Stretch) {
        return result;
    }
    const QSizeF cropped(appearance.crop.width() * size.width(), appearance.crop.height() * size.height());
    const auto fitted = cropped.scaled(bounds.size(), appearance.fit == HydrocapImageFit::Contain
        ? Qt::KeepAspectRatio : Qt::KeepAspectRatioByExpanding);
    if (appearance.fit == HydrocapImageFit::Contain) {
        result.destination.setSize(fitted);
        result.destination.moveCenter(bounds.center());
    } else if (!fitted.isEmpty()) {
        result.source.setSize(QSizeF(result.source.width() * bounds.width() / fitted.width(),
                                     result.source.height() * bounds.height() / fitted.height()));
        result.source.moveCenter(appearance.crop.center());
    }
    return result;
}

void paintSourceImage(QPainter& painter, const QRectF& bounds, const QImage& image,
                      const HydrocapSourceAppearance& appearance)
{
    const auto placement = sourceImagePlacement(bounds, image.size(), appearance);
    painter.save();
    painter.setOpacity(painter.opacity() * appearance.opacity);
    painter.drawImage(placement.destination, image,
        QTransform::fromScale(image.width(), image.height()).mapRect(placement.source));
    painter.restore();
}

void paintSourceLayer(QPainter& painter, const QRectF& bounds,
                      const HydrocapSourceLayerVisual& layer)
{
    const bool hasText = !layer.text.isEmpty() && layer.image.width() > 0
        && layer.image.height() > 0;
    if (!hasText || bounds.width() <= 0.0 || bounds.height() <= 0.0) {
        paintSourceImage(painter, bounds, layer.image, layer.appearance);
        return;
    }
    // 文字层不放大 48px 位图，而是按目标矩形重新排版并光栅化，边界保持锐利。
    const qreal scaleX = bounds.width() / layer.image.width();
    const qreal scaleY = bounds.height() / layer.image.height();
    painter.save();
    painter.setOpacity(painter.opacity() * layer.appearance.opacity);
    painter.setClipRect(bounds, Qt::IntersectClip);
    painter.setRenderHint(QPainter::TextAntialiasing, true);
    if (layer.textBackground) {
        painter.fillRect(bounds, layer.appearance.backgroundColor);
    }
    const int pixelSize = std::max(1, qRound(layer.appearance.fontPixels * scaleY));
    const auto font = sourceTextFont(layer.fontFamily, layer.bold, pixelSize);
    painter.setFont(font);
    painter.setPen(layer.textColor.isValid() ? layer.textColor : QColor(Qt::white));
    const QRectF textRect(bounds.left() + kSourceTextPaddingX * scaleX,
                          bounds.top() + kSourceTextPaddingY * scaleY,
                          std::max(1.0, bounds.width() - kSourceTextPaddingX * 2.0 * scaleX),
                          std::max(1.0, bounds.height() - kSourceTextPaddingY * 2.0 * scaleY));
    if (layer.appearance.lineHeight == 1) {
        painter.drawText(textRect, int(layer.appearance.alignment) | Qt::TextWordWrap, layer.text);
    } else {
        QTextOption option(layer.appearance.alignment);
        option.setWrapMode(QTextOption::WordWrap);
        qreal y = 0;
        for (const auto& paragraph : layer.text.split(u'\n')) {
            QTextLayout layout(paragraph, font);
            layout.setTextOption(option);
            layout.beginLayout();
            if (paragraph.isEmpty()) {
                y += QFontMetricsF(font).height() * layer.appearance.lineHeight;
            }
            for (auto line = layout.createLine(); line.isValid(); line = layout.createLine()) {
                line.setLineWidth(textRect.width());
                line.setPosition(QPointF(0, y));
                y += line.height() * layer.appearance.lineHeight;
            }
            layout.endLayout();
            layout.draw(&painter, textRect.topLeft());
        }
    }
    painter.restore();
}

HydrocapLayerFootprint sourceLayerFootprint(const HydrocapSourceLayerVisual& layer, const QRectF& bounds,
                                          const QSize& inputSize)
{
    if (!layer.visible || bounds.isEmpty() || layer.appearance.opacity <= 0) return {};
    const auto imageSize = inputSize.isEmpty() ? layer.image.size() : inputSize;
    const QRectF box = layer.text.isEmpty()
        ? sourceImagePlacement(bounds, imageSize, layer.appearance).destination : QRectF(bounds);
    const auto transform = sourceLayerTransform(bounds, layer.rotation);
    const auto extent = transform.mapRect(box).toAlignedRect();
    const bool opaque = layer.appearance.opacity == 1
        && layer.text.isEmpty() && (layer.sharedCapture || (!layer.image.isNull() && !layer.image.hasAlphaChannel()));
    if (!opaque) return {extent, {}};
    if (layer.rotation != 0) {
        // 内缩一个像素后才栅格化，避免把旋转边缘的部分覆盖像素当成不透明区域。
        const QRectF inset = box.adjusted(1, 1, -1, -1);
        return {extent, inset.isEmpty() ? QRegion{} : QRegion(transform.map(QPolygonF(inset)).toPolygon())};
    }
    const auto inner = QRectF(QPointF(std::ceil(box.left()), std::ceil(box.top())),
                              QPointF(std::floor(box.right()), std::floor(box.bottom())));
    return {extent, inner.isEmpty() ? QRegion() : QRegion(inner.toRect())};
}

QList<bool> visibleCompositionLayers(const QRect& canvas, const QList<HydrocapLayerFootprint>& layers,
                                    QList<QRegion>* opaqueAbove)
{
    QList<bool> visible(layers.size(), true);
    QRegion covered;
    if (opaqueAbove) opaqueAbove->resize(layers.size());
    for (qsizetype i = layers.size(); i-- > 0;) {
        if (opaqueAbove) (*opaqueAbove)[i] = covered;
        const auto& layer = layers[i];
        const QRect extent = layer.known ? layer.extent.intersected(canvas) : canvas;
        visible[i] = !extent.isEmpty() && (covered.isEmpty() || !QRegion(extent).subtracted(covered).isEmpty());
        if (visible[i] && !layer.opaque.isEmpty()) covered += layer.opaque.intersected(QRegion(canvas));
    }
    return visible;
}

void paintSourceLayers(QPainter& painter, const QRect& canvas,
                       const QList<HydrocapSourceLayerVisual>& layers, bool clipToCanvas)
{
    const auto rects = sourceLayerRects(canvas.size(), layers);
    QList<HydrocapLayerFootprint> footprints;
    QList<bool> visible;
    if (clipToCanvas && layers.size() > 1) {
        for (qsizetype index = 0; index < layers.size(); ++index) {
            footprints.append(layers[index].sharedCapture ? HydrocapLayerFootprint{}
                : sourceLayerFootprint(layers[index], rects[index].translated(canvas.topLeft())));
        }
        visible = visibleCompositionLayers(canvas, footprints);
    }
    painter.save();
    if (clipToCanvas) {
        painter.setClipRect(canvas, Qt::IntersectClip);
    }
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    for (qsizetype index = 0; index < layers.size(); ++index) {
        const auto& rect = rects[static_cast<std::size_t>(index)];
        if (!rect.isEmpty() && layers[index].visible && !layers[index].sharedCapture
            && (visible.isEmpty() || visible[index])) {
            const QRectF bounds(rect.translated(canvas.topLeft()));
            painter.save();
            painter.setWorldTransform(sourceLayerTransform(bounds, layers[index].rotation), true);
            paintSourceLayer(painter, bounds, layers[index]);
            painter.restore();
        }
    }
    painter.restore();
}

std::shared_ptr<port::IHydrocapVideoProcessor> makeSourceLayers(QList<HydrocapSourceLayerVisual> layers,
                                                             bool opaqueBackground,
                                                             std::shared_ptr<const QList<bool>> visibility)
{
    return std::make_shared<SourceLayers>(std::move(layers), opaqueBackground, std::function<QImage()>{},
                                          std::move(visibility));
}

std::shared_ptr<port::IHydrocapVideoProcessor> makeLiveScreenLayer(
    HydrocapSourceLayerVisual layer, std::function<QImage()> latest)
{
    return std::make_shared<SourceLayers>(QList<HydrocapSourceLayerVisual>{std::move(layer)},
                                          false, std::move(latest));
}

std::shared_ptr<port::IHydrocapVideoProcessor> makeScreenPlacement(const QRectF& placement)
{
    return std::make_shared<ScreenPlacement>(placement);
}

std::shared_ptr<port::IHydrocapVideoProcessor> makeSharedScreenLayers(
    const QRectF& primary, QList<HydrocapSourceLayerVisual> layers)
{
    return std::make_shared<ScreenPlacement>(primary, std::move(layers));
}

void HydrocapScreenSnapshot::store(const media::HydrocapVideoFrame& frame)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_frame = frame;
}

std::optional<media::HydrocapVideoFrame> HydrocapScreenSnapshot::frame() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_frame;
}

std::shared_ptr<port::IHydrocapVideoProcessor> makeScreenSnapshot(
    std::shared_ptr<HydrocapScreenSnapshot> snapshot)
{
    return std::make_shared<ScreenSnapshotProcessor>(std::move(snapshot));
}

std::shared_ptr<port::IHydrocapVideoProcessor> makeScreenBlit(
    std::shared_ptr<HydrocapScreenSnapshot> snapshot, const QRectF& placement)
{
    return std::make_shared<ScreenBlitProcessor>(std::move(snapshot), placement);
}

std::shared_ptr<port::IHydrocapVideoProcessor> makeScreenLayerBlit(
    std::shared_ptr<HydrocapScreenSnapshot> snapshot, const HydrocapSourceLayerVisual& layer)
{
    if (layer.rotation != 0 || layer.appearance.opacity != 1) {
        auto visual = layer;
        visual.sharedCapture = false;
        return makeLiveScreenLayer(std::move(visual), [snapshot = std::move(snapshot),
                lastBuffer = std::shared_ptr<const media::HydrocapFrameBuffer>{}, image = QImage{}]() mutable {
            const auto frame = snapshot ? snapshot->frame() : std::nullopt;
            if (!frame || !frame->valid()) return QImage{};
            if (lastBuffer != frame->buffer()) {
                image = frameToImage(*frame).image;
                lastBuffer = frame->buffer();
            }
            return image;
        });
    }
    return std::make_shared<ScreenLayerBlitProcessor>(std::move(snapshot), layer);
}

QVector<QPointF> annotationRectangleCorners(const HydrocapAnnotationStroke& stroke)
{
    if (stroke.points.size() == 4) {
        return stroke.points;
    }
    if (stroke.points.size() < 2) {
        return {};
    }
    const QRectF bounds = QRectF(stroke.points.first(), stroke.points.last()).normalized();
    return {bounds.topLeft(), bounds.topRight(), bounds.bottomRight(), bounds.bottomLeft()};
}

QStringList encodeDrawing(const std::vector<HydrocapAnnotationStroke>& strokes)
{
    QStringList records;
    for (const auto& stroke : strokes) {
        QJsonArray points;
        for (const auto& point : stroke.points) {
            points.append(QJsonArray{point.x(), point.y()});
        }
        QJsonObject record{{QStringLiteral("tool"), static_cast<int>(stroke.tool)},
                           {QStringLiteral("color"), stroke.color.name(QColor::HexArgb)},
                           {QStringLiteral("width"), stroke.widthRatio},
                           {QStringLiteral("points"), points}};
        if (stroke.tool == HydrocapAnnotationTool::Number) {
            record.insert(QStringLiteral("number"), stroke.number);
        } else if (stroke.tool == HydrocapAnnotationTool::Text) {
            record.insert(QStringLiteral("text"), stroke.text);
        }
        if (!stroke.samplingSize.isEmpty()) {
            record.insert(QStringLiteral("samplingSize"),
                          QJsonArray{stroke.samplingSize.width(), stroke.samplingSize.height()});
        }
        if (stroke.samplingScale != 1.0) {
            record.insert(QStringLiteral("samplingScale"), stroke.samplingScale);
        }
        if (!stroke.placement.isIdentity()) {
            const auto& t = stroke.placement;
            record.insert(QStringLiteral("placement"), QJsonArray{t.m11(), t.m12(), t.m21(),
                                                                     t.m22(), t.dx(), t.dy()});
        }
        records.append(QString::fromUtf8(QJsonDocument(record).toJson(QJsonDocument::Compact)));
    }
    return records;
}

std::vector<HydrocapAnnotationStroke> decodeDrawing(const QStringList& records)
{
    std::vector<HydrocapAnnotationStroke> strokes;
    for (const auto& encoded : records) {
        const auto record = QJsonDocument::fromJson(encoded.toUtf8()).object();
        const int tool = record.value(QStringLiteral("tool")).toInt(-1);
        const QColor color(record.value(QStringLiteral("color")).toString());
        const double width = record.value(QStringLiteral("width")).toDouble();
        if (tool < static_cast<int>(HydrocapAnnotationTool::Pen)
            || tool == static_cast<int>(HydrocapAnnotationTool::Eraser)
            || tool > static_cast<int>(HydrocapAnnotationTool::Text)
            || !color.isValid() || !std::isfinite(width) || width <= 0 || width > 1.0) {
            continue;
        }
        HydrocapAnnotationStroke stroke{static_cast<HydrocapAnnotationTool>(tool), color, width, {}, {}};
        if (stroke.tool == HydrocapAnnotationTool::Number) {
            stroke.number = record.value(QStringLiteral("number")).toInt();
            if (stroke.number < 1) continue;
        } else if (stroke.tool == HydrocapAnnotationTool::Text) {
            stroke.text = record.value(QStringLiteral("text")).toString().trimmed();
            if (stroke.text.isEmpty()) continue;
        }
        const auto sampling = record.value(QStringLiteral("samplingSize")).toArray();
        if (sampling.size() == 2) {
            stroke.samplingSize = QSize(sampling[0].toInt(), sampling[1].toInt());
        }
        const double samplingScale = record.value(QStringLiteral("samplingScale")).toDouble(1.0);
        if (std::isfinite(samplingScale) && samplingScale > 0.0) {
            stroke.samplingScale = samplingScale;
        }
        const auto placement = record.value(QStringLiteral("placement")).toArray();
        if ((stroke.tool == HydrocapAnnotationTool::Pen || stroke.tool == HydrocapAnnotationTool::Highlighter)
            && placement.size() == 6 && std::all_of(placement.begin(), placement.end(), [](const auto value) {
                return value.isDouble() && std::abs(value.toDouble()) < 4096.0;
            })) {
            const QTransform transform(placement[0].toDouble(), placement[1].toDouble(),
                                       placement[2].toDouble(), placement[3].toDouble(),
                                       placement[4].toDouble(), placement[5].toDouble());
            if (transform.determinant() > 0.0) {
                stroke.placement = transform;
            }
        }
        for (const auto& value : record.value(QStringLiteral("points")).toArray()) {
            const auto pair = value.toArray();
            if (pair.size() == 2 && pair[0].isDouble() && pair[1].isDouble()) {
                stroke.points.append(QPointF(std::clamp(pair[0].toDouble(), -8.0, 8.0),
                                             std::clamp(pair[1].toDouble(), -8.0, 8.0)));
            }
        }
        if (!stroke.points.isEmpty()) {
            strokes.push_back(std::move(stroke));
        }
    }
    return strokes;
}

void transformAnnotationStroke(HydrocapAnnotationStroke& stroke, const QTransform& transform,
                               double scale, bool rotate)
{
    if (stroke.tool != HydrocapAnnotationTool::Rectangle) {
        stroke.widthRatio *= scale;
    }
    if (stroke.tool == HydrocapAnnotationTool::Pen || stroke.tool == HydrocapAnnotationTool::Highlighter) {
        stroke.placement *= transform;
        return;
    }

    stroke.samplingScale *= scale;
    if (rotate && stroke.tool == HydrocapAnnotationTool::Rectangle) {
        stroke.points = annotationRectangleCorners(stroke);
    }
    for (auto& point : stroke.points) {
        point = transform.map(point);
    }
}

void paintAnnotationStrokes(QPainter& painter, const QSize& size,
                            const std::vector<HydrocapAnnotationStroke>& strokes, bool inProgress)
{
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setBrush(Qt::NoBrush);

    const double unit = unitFor(size);
    for (const auto& stroke : strokes) {
        if (stroke.points.isEmpty()) {
            continue;
        }
        if (isAnnotationLabel(stroke.tool)) {
            const auto layout = annotationLabelLayout(stroke, size);
            if (!layout.badge.isEmpty()) {
                QPainterPath badge;
                badge.addEllipse(layout.badge);
                painter.fillPath(layout.placement.map(badge), stroke.color);
            }
            const QColor ink = layout.badge.isEmpty() ? stroke.color
                : stroke.color.lightness() > 145 ? QColor(Qt::black) : QColor(Qt::white);
            painter.fillPath(layout.placement.map(layout.glyphs), ink);
            continue;
        }
        QColor color = stroke.color;
        double width = std::max(1.0, stroke.widthRatio * unit);
        if (stroke.tool == HydrocapAnnotationTool::Highlighter) {
            color.setAlpha(96);
            width *= 2.4;
        }

        QPen pen(color, width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        painter.setPen(pen);

        if (stroke.tool == HydrocapAnnotationTool::Rectangle) {
            if (stroke.points.size() == 4) {
                QPolygonF polygon;
                for (const auto& corner : stroke.points) {
                    polygon.append(scaledPoint(corner, size));
                }
                painter.drawPolygon(polygon);
            } else if (stroke.points.size() >= 2) {
                const QPointF first = scaledPoint(stroke.points.first(), size);
                const QPointF last = scaledPoint(stroke.points.last(), size);
                painter.drawRect(QRectF(first, last).normalized());
            }
            continue;
        }

        if (stroke.tool == HydrocapAnnotationTool::Arrow) {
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

        const QPainterPath path = freehandPath(stroke, size, inProgress);
        if (path.isEmpty()) {
            painter.drawPoint(path.currentPosition());
        } else {
            painter.drawPath(path);
        }
    }
}

QImage makeAnnotationImage(const QSize& logicalSize, qreal pixelRatio)
{
    QImage image(logicalSize * pixelRatio, QImage::Format_ARGB32_Premultiplied);
    image.setDevicePixelRatio(pixelRatio);
    image.fill(Qt::transparent);
    return image;
}

bool annotationImageMatches(const QImage& image, const QSize& logicalSize, qreal pixelRatio)
{
    return !image.isNull() && image.size() == logicalSize * pixelRatio
           && image.devicePixelRatio() == pixelRatio;
}

QRect annotationDirtyRect(const std::vector<HydrocapAnnotationStroke>& strokes, const QSize& size,
                          bool clipToCanvas)
{
    if (strokes.empty() || size.isEmpty()) {
        return {};
    }
    const double unit = unitFor(size);
    QRectF bounds;
    for (const auto& stroke : strokes) {
        if (stroke.points.isEmpty()) {
            continue;
        }
        if (isAnnotationLabel(stroke.tool)) {
            bounds = bounds.united(annotationLabelLayout(stroke, size).bounds().adjusted(-2, -2, 2, 2));
            continue;
        }
        const double width = std::max(1.0, stroke.widthRatio * unit);
        const double padding = stroke.tool == HydrocapAnnotationTool::Arrow
            ? std::max(10.0, width * 4.5) + width * 0.5
            : std::max(2.0, width * 1.2);
        if (!stroke.placement.isIdentity()) {
            const QPainterPath path = freehandPath(stroke, size);
            const QRectF pathBounds = path.isEmpty()
                ? QRectF(path.currentPosition(), QSizeF(1, 1)) : path.boundingRect();
            bounds = bounds.united(pathBounds.adjusted(-padding, -padding, padding, padding));
            continue;
        }
        QRectF strokeBounds;
        for (const auto& point : stroke.points) {
            const QPointF pixel = scaledPoint(point, size);
            // 用 1×1 而不是零尺寸矩形：QRectF 的零尺寸会被当成 null，united() 遇到 null
            // 会直接返回另一个矩形，整段包围盒就只剩最后一个点了。
            const QRectF dot(pixel, QSizeF(1.0, 1.0));
            strokeBounds = strokeBounds.united(dot);
        }
        bounds = bounds.united(strokeBounds.adjusted(-padding, -padding, padding, padding));
    }
    if (bounds.isEmpty()) {
        return {};
    }
    const QRect rect = bounds.toAlignedRect().adjusted(-2, -2, 2, 2);
    return clipToCanvas ? rect.intersected(QRect(QPoint(0, 0), size)) : rect;
}

HydrocapAnnotationOverlay::HydrocapAnnotationOverlay(QWidget* parent)
    : QWidget(parent, parent ? Qt::WindowFlags(Qt::Widget)
                             : Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                                   | Qt::NoDropShadowWindowHint)
{
    setObjectName(QStringLiteral("annotationOverlay"));
    if (isWindow()) {
        setAttribute(Qt::WA_TranslucentBackground, true);
        setAttribute(Qt::WA_NoSystemBackground, true);
    }
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setCursor(Qt::CrossCursor);
}

HydrocapAnnotationOverlay::~HydrocapAnnotationOverlay() = default;

void HydrocapAnnotationOverlay::begin()
{
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_current = HydrocapAnnotationStroke{};
        m_drawing = false;
    }
    m_active = true;
    m_compositing = true;
    update();
    emit strokesChanged();
}

void HydrocapAnnotationOverlay::reset()
{
    if (m_textDialog) m_textDialog->reject();
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_strokes.clear();
        m_current = HydrocapAnnotationStroke{};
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

void HydrocapAnnotationOverlay::end()
{
    if (m_textDialog) m_textDialog->reject();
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

void HydrocapAnnotationOverlay::setCompositing(bool enabled)
{
    m_compositing = enabled;
}

void HydrocapAnnotationOverlay::setTool(HydrocapAnnotationTool tool)
{
    m_tool = tool;
    setCursor(tool == HydrocapAnnotationTool::Eraser ? Qt::PointingHandCursor : Qt::CrossCursor);
}

void HydrocapAnnotationOverlay::setColor(const QColor& color)
{
    m_color = color;
}

void HydrocapAnnotationOverlay::setWidthPixels(int pixels)
{
    m_widthPixels = std::clamp(pixels, 1, 40);
}

void HydrocapAnnotationOverlay::undo()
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

void HydrocapAnnotationOverlay::clear()
{
    if (m_textDialog) m_textDialog->reject();
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_strokes.clear();
        m_current = HydrocapAnnotationStroke{};
        m_drawing = false;
        ++m_strokesRevision;
        m_dirty = true;
    }
    invalidateCache();
    update();
    emit strokesChanged();
}

bool HydrocapAnnotationOverlay::eraseAt(const QPointF& normalizedPoint, double radiusRatio)
{
    bool erased = false;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        const auto before = m_strokes.size();
        m_strokes.erase(std::remove_if(m_strokes.begin(), m_strokes.end(),
                                       [&](const HydrocapAnnotationStroke& stroke) {
                                           if (isAnnotationLabel(stroke.tool) && !stroke.points.isEmpty()) {
                                               const double padding = radiusRatio * unitFor(size());
                                               const QRectF bounds = annotationLabelLayout(stroke, size()).bounds();
                                               return bounds.adjusted(-padding, -padding, padding, padding)
                                                   .contains(scaledPoint(normalizedPoint, size()));
                                           }
                                           for (const auto& sample : stroke.points) {
                                               const QPointF point = stroke.placement.map(sample);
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

std::size_t HydrocapAnnotationOverlay::strokeCount() const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_strokes.size();
}

bool HydrocapAnnotationOverlay::hasStrokes() const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    return !m_strokes.empty();
}

void HydrocapAnnotationOverlay::ensureCache()
{
    if (!m_cacheValid || !annotationImageMatches(m_cache, size(), devicePixelRatioF())) {
        rebuildCache();
    }
}

void HydrocapAnnotationOverlay::rebuildCache()
{
    if (size().isEmpty()) {
        m_cache = QImage();
        m_cacheValid = false;
        return;
    }
    m_cache = makeAnnotationImage(size(), devicePixelRatioF());
    QPainter painter(&m_cache);
    paintAnnotationStrokes(painter, size(), snapshot());
    painter.end();
    m_cacheValid = true;
}

void HydrocapAnnotationOverlay::paintCurrentIntoCache()
{
    if (!m_cacheValid || !annotationImageMatches(m_cache, size(), devicePixelRatioF())) {
        return;
    }
    QPainter painter(&m_cache);
    paintAnnotationStrokes(painter, size(), {m_current});
}

void HydrocapAnnotationOverlay::invalidateCache()
{
    m_cacheValid = false;
    m_cache = QImage();
}

void HydrocapAnnotationOverlay::paintEvent(QPaintEvent* event)
{
    QPainter painter(this);
    // 只重绘脏区：整窗 4K 每来一次鼠标移动就 drawImage 一整帧，会把界面线程
    // 和显存带宽吃满，摄像头帧还会因此排队。裁剪后只碰真正变化的像素。
    painter.setClipRegion(event->region());
    // 半透明顶层窗口在 Windows 上是分层窗口：完全透明的像素不参与命中测试，
    // 鼠标会直接穿到下面的窗口，一笔都画不出来。铺一层 alpha=1 的底色让整块画布
    // 都可点击；它肉眼不可见，而且这个窗口本来就被排除出捕获。
    painter.fillRect(event->rect(), QColor(0, 0, 0, 1));
    paintDrawing(painter);
}

void HydrocapAnnotationOverlay::paintDrawing(QPainter& painter)
{
    ensureCache();
    if (!m_cache.isNull()) {
        painter.drawImage(QPoint(0, 0), m_cache);
    }

    HydrocapAnnotationStroke current;
    bool drawing = false;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        current = m_current;
        drawing = m_drawing;
    }
    if (drawing && !current.points.isEmpty() && !isAnnotationLabel(current.tool)) {
        paintAnnotationStrokes(painter, size(), {current}, true);
    }
}

QPointF HydrocapAnnotationOverlay::normalized(const QPointF& local) const
{
    const double width = std::max(1, this->width());
    const double height = std::max(1, this->height());
    return {std::clamp(local.x() / width, 0.0, 1.0),
            std::clamp(local.y() / height, 0.0, 1.0)};
}

void HydrocapAnnotationOverlay::mousePressEvent(QMouseEvent* event)
{
    if (!m_active || event->button() != Qt::LeftButton) {
        QWidget::mousePressEvent(event);
        return;
    }
    startStroke(event->position());
    event->accept();
}

void HydrocapAnnotationOverlay::startStroke(const QPointF& position)
{
    if (!m_active) return;
    const QPointF point = normalized(position);
    if (m_tool == HydrocapAnnotationTool::Eraser) {
        eraseAt(point, 0.012);
        return;
    }

    HydrocapAnnotationStroke started{m_tool, m_color, m_widthPixels / 1000.0, {point},
                                     size() * devicePixelRatioF()};
    if (isAnnotationLabel(started.tool)) {
        started.points.append(point + QPointF(1.0 / std::max(1, width()), 0));
    }
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_current = started;
        m_drawing = true;
    }
    if (!isAnnotationLabel(started.tool)) {
        update(annotationDirtyRect({started}, size()));
    }
}

void HydrocapAnnotationOverlay::startLabel(HydrocapAnnotationStroke stroke)
{
    if (stroke.tool == HydrocapAnnotationTool::Number) {
        commitLabel(std::move(stroke));
        return;
    }
    if (m_textDialog) return;

    auto* dialog = new QInputDialog(window());
    m_textDialog = dialog;
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(tr("文字标注"));
    dialog->setLabelText(tr("输入文字"));
    dialog->setOkButtonText(tr("添加"));
    dialog->setCancelButtonText(tr("取消"));
    connect(dialog, &QInputDialog::finished, this, [this] { m_textDialog = nullptr; });
    connect(dialog, &QInputDialog::textValueSelected, this,
            [this, stroke = std::move(stroke)](const QString& text) mutable {
                stroke.text = text.trimmed();
                if (m_active && !stroke.text.isEmpty()) {
                    commitLabel(std::move(stroke));
                }
            });
    dialog->setWindowModality(Qt::ApplicationModal);
    dialog->show();
    excludeWindowFromCapture(*dialog);
}

void HydrocapAnnotationOverlay::commitLabel(HydrocapAnnotationStroke stroke)
{
    QRect dirty;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (stroke.tool == HydrocapAnnotationTool::Number) {
            for (const auto& existing : m_strokes) {
                stroke.number = std::max(stroke.number, existing.number);
            }
            if (stroke.number == std::numeric_limits<int>::max()) return;
            ++stroke.number;
        }
        dirty = annotationDirtyRect({stroke}, size());
        m_strokes.push_back(std::move(stroke));
        m_dirty = true;
        ++m_strokesRevision;
    }
    invalidateCache();
    update(dirty);
    emit strokesChanged();
}

void HydrocapAnnotationOverlay::mouseMoveEvent(QMouseEvent* event)
{
    if (m_tool != HydrocapAnnotationTool::Eraser || event->buttons() & Qt::LeftButton) {
        extendStroke(event->position());
    }
}

void HydrocapAnnotationOverlay::extendStroke(const QPointF& position)
{
    if (!m_active) {
        return;
    }
    const QPointF point = normalized(position);
    if (m_tool == HydrocapAnnotationTool::Eraser) {
        eraseAt(point, 0.012);
        return;
    }
    if (!m_drawing || isAnnotationLabel(m_current.tool)) {
        return;
    }

    QRect dirty;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (m_tool == HydrocapAnnotationTool::Pen
            || m_tool == HydrocapAnnotationTool::Highlighter) {
            if (point == m_current.points.last()) {
                return;
            }
            // The new sample changes both the incoming curve at the former endpoint
            // and the new segment.
            HydrocapAnnotationStroke tail{m_current.tool, m_current.color, m_current.widthRatio,
                                       m_current.points.last(std::min<qsizetype>(2, m_current.points.size())),
                                       m_current.samplingSize};
            tail.points.append(point);
            m_current.points.append(point);
            dirty = annotationDirtyRect({tail}, size());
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

void HydrocapAnnotationOverlay::mouseReleaseEvent(QMouseEvent* event)
{
    if (!m_active || event->button() != Qt::LeftButton || !m_drawing) {
        return;
    }
    finishStroke(event->position());
    event->accept();
}

void HydrocapAnnotationOverlay::finishStroke(const QPointF& position)
{
    if (!m_active || !m_drawing) return;
    if (isAnnotationLabel(m_current.tool)) {
        HydrocapAnnotationStroke label;
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            label = std::exchange(m_current, {});
            m_drawing = false;
        }
        startLabel(std::move(label));
        return;
    }
    HydrocapAnnotationStroke finished;
    QRect dirty;
    bool keep = false;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        const QPointF endpoint = normalized(position);
        if (endpoint != m_current.points.last()) {
            if (m_current.tool == HydrocapAnnotationTool::Pen
                || m_current.tool == HydrocapAnnotationTool::Highlighter
                || m_current.points.size() == 1) {
                m_current.points.append(endpoint);
            } else {
                dirty = annotationDirtyRect({m_current}, size());
                m_current.points.last() = endpoint;
            }
        }
        finished = m_current;
        keep = finished.points.size() >= 2 || m_tool == HydrocapAnnotationTool::Pen
               || m_tool == HydrocapAnnotationTool::Highlighter;
    }

    dirty = dirty.united(annotationDirtyRect({finished}, size()));
    if (keep) {
        // 只把这一笔补画进有效缓存。缓存失效时，提交后由 paintEvent 重建。
        paintCurrentIntoCache();
    }
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (keep) {
            m_strokes.push_back(finished);
            m_dirty = true;
            ++m_strokesRevision;
        }
        m_current = HydrocapAnnotationStroke{};
        m_drawing = false;
    }
    update(dirty);
    emit strokesChanged();
}

void HydrocapAnnotationOverlay::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Escape) {
        emit closeRequested();
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

void HydrocapAnnotationOverlay::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    // 归一化笔画要按新尺寸重算像素位置，旧缓存直接作废。
    invalidateCache();
}

void HydrocapAnnotationOverlay::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    excludeFromCapture();
    setFocus(Qt::OtherFocusReason);
}

void HydrocapAnnotationOverlay::excludeFromCapture()
{
    if (isWindow()) {
        excludeWindowFromCapture(*this);
    }
}

std::vector<HydrocapAnnotationStroke> HydrocapAnnotationOverlay::snapshot() const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_strokes;
}

void HydrocapAnnotationOverlay::replaceStrokes(std::vector<HydrocapAnnotationStroke> strokes)
{
    {
        const std::lock_guard lock(m_mutex);
        m_strokes = std::move(strokes);
        m_dirty = !m_strokes.empty();
        ++m_strokesRevision;
    }
    invalidateCache();
    update();
    emit strokesChanged();
}

HydrocapStatus HydrocapAnnotationOverlay::process(const media::HydrocapVideoFrame& in,
                                              port::IHydrocapVideoFrameSink& out)
{
    std::vector<HydrocapAnnotationStroke> strokes;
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

    std::optional<media::HydrocapVideoFrame> output;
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

HydrocapAnnotationToolbar::HydrocapAnnotationToolbar(QWidget* parent, Mode mode)
    : QWidget(parent, parent != nullptr && mode != Mode::PreviewWindow
                          ? Qt::WindowFlags(Qt::Widget)
                          : Qt::WindowFlags(Qt::Tool | Qt::FramelessWindowHint
                                            | Qt::WindowStaysOnTopHint
                                            | Qt::NoDropShadowWindowHint)),
      m_excludeFromCapture(mode != Mode::PreviewWindow)
{
    setObjectName(QStringLiteral("annotationToolbar"));
    setProperty("annotationTools", true);
    if (isWindow()) {
        setAttribute(Qt::WA_TranslucentBackground, true);
        setAttribute(Qt::WA_NoSystemBackground, true);
    }
    const bool compact = !isWindow();
    const int toolSize = compact ? 25 : 34;
    const int padding = compact ? 6 : 8;
    setFixedHeight(compact ? 40 : 52);

    auto* row = new QHBoxLayout(this);
    row->setContentsMargins(padding, padding, padding, padding);
    row->setSpacing(compact ? 2 : 4);

    const QColor iconColor(0x26, 0x2a, 0x30);
    auto makeTool = [this, iconColor, toolSize](HydrocapIcon which, const QString& tip) {
        auto* button = new HydrocapIconToolButton(this);
        button->setIcon(icon(which, iconColor));
        button->setIconSize(QSize(18, 18));
        button->setToolTip(tip);
        button->setAccessibleName(tip);
        button->setCheckable(true);
        button->setAutoRaise(true);
        button->setFixedSize(toolSize, toolSize);
        button->setCursor(Qt::PointingHandCursor);
        button->setFocusPolicy(Qt::NoFocus);
        return button;
    };

    m_grip = new QLabel(this);
    m_grip->setObjectName(QStringLiteral("annotationGrip"));
    m_grip->setPixmap(icon(HydrocapIcon::Grip, QColor(0x8a, 0x91, 0x9c)).pixmap(14, 14));
    m_grip->setAlignment(Qt::AlignCenter);
    m_grip->setFixedSize(14, toolSize);
    m_grip->setToolTip(QStringLiteral("拖动工具栏"));
    m_grip->setCursor(Qt::SizeAllCursor);
    // 手柄只负责显示，鼠标事件交给工具栏本身，拖动逻辑只有一处。
    m_grip->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    row->addWidget(m_grip);

    m_toolButtons = new QButtonGroup(this);
    m_toolButtons->setExclusive(true);
    const auto addTool = [&](HydrocapAnnotationTool tool, HydrocapIcon symbol,
                             const QString& name, const QString& objectName) {
        auto* button = makeTool(symbol, name);
        button->setObjectName(objectName);
        m_toolButtons->addButton(button, static_cast<int>(tool));
        row->addWidget(button);
    };
    addTool(HydrocapAnnotationTool::Pen, HydrocapIcon::Pen, tr("画笔"), QStringLiteral("annotationPenButton"));
    addTool(HydrocapAnnotationTool::Highlighter, HydrocapIcon::Highlighter, tr("高亮"),
            QStringLiteral("annotationHighlighterButton"));
    addTool(HydrocapAnnotationTool::Rectangle, HydrocapIcon::Rectangle, tr("矩形"),
            QStringLiteral("annotationRectangleButton"));
    addTool(HydrocapAnnotationTool::Arrow, HydrocapIcon::Arrow, tr("箭头"), QStringLiteral("annotationArrowButton"));
    addTool(HydrocapAnnotationTool::Number, HydrocapIcon::Number, tr("序号"), QStringLiteral("annotationNumberButton"));
    addTool(HydrocapAnnotationTool::Text, HydrocapIcon::Text, tr("文字"), QStringLiteral("annotationTextButton"));
    addTool(HydrocapAnnotationTool::Eraser, HydrocapIcon::Eraser, tr("擦除整笔"),
            QStringLiteral("annotationEraserButton"));

    auto* colorButton = new HydrocapIconToolButton(this, toolSize, 18);
    m_colorButton = colorButton;
    m_colorButton->setObjectName(QStringLiteral("annotationColorButton"));
    m_colorButton->setToolTip(QStringLiteral("颜色"));
    m_colorButton->setAccessibleName(QStringLiteral("颜色"));
    row->addWidget(m_colorButton);

    m_widthSpin = new QSpinBox(this);
    m_widthSpin->setObjectName(QStringLiteral("annotationWidthSpin"));
    m_widthSpin->setRange(1, 40);
    m_widthSpin->setValue(4);
    m_widthSpin->setSuffix(QStringLiteral(" px"));
    m_widthSpin->setButtonSymbols(QAbstractSpinBox::NoButtons);
    m_widthSpin->setAlignment(Qt::AlignCenter);
    m_widthSpin->setToolTip(QStringLiteral("线宽（按画面比例缩放）"));
    row->addWidget(m_widthSpin, 0, Qt::AlignVCenter);

    auto* undoButton = new HydrocapIconToolButton(this);
    m_undoButton = undoButton;
    m_undoButton->setObjectName(QStringLiteral("annotationUndoButton"));
    m_undoButton->setIcon(icon(HydrocapIcon::Undo, iconColor));
    m_undoButton->setIconSize(QSize(18, 18));
    m_undoButton->setToolTip(QStringLiteral("撤销一笔"));
    m_undoButton->setAccessibleName(QStringLiteral("撤销一笔"));
    m_undoButton->setAutoRaise(true);
    m_undoButton->setFixedSize(toolSize, toolSize);
    m_undoButton->setCursor(Qt::PointingHandCursor);
    row->addWidget(m_undoButton);

    auto* clearButton = new HydrocapIconToolButton(this);
    m_clearButton = clearButton;
    m_clearButton->setObjectName(QStringLiteral("annotationClearButton"));
    m_clearButton->setIcon(icon(HydrocapIcon::Trash, iconColor));
    m_clearButton->setIconSize(QSize(18, 18));
    m_clearButton->setToolTip(QStringLiteral("清空标注"));
    m_clearButton->setAccessibleName(QStringLiteral("清空标注"));
    m_clearButton->setAutoRaise(true);
    m_clearButton->setFixedSize(toolSize, toolSize);
    m_clearButton->setCursor(Qt::PointingHandCursor);
    row->addWidget(m_clearButton);

    auto* closeButton = new HydrocapIconToolButton(this);
    m_closeButton = closeButton;
    m_closeButton->setObjectName(QStringLiteral("annotationCloseButton"));
    m_closeButton->setIcon(icon(HydrocapIcon::Close, iconColor));
    m_closeButton->setIconSize(QSize(18, 18));
    m_closeButton->setToolTip(QStringLiteral("退出标注（Esc）"));
    m_closeButton->setAccessibleName(QStringLiteral("退出标注"));
    m_closeButton->setAutoRaise(true);
    m_closeButton->setFixedSize(toolSize, toolSize);
    m_closeButton->setCursor(Qt::PointingHandCursor);
    row->addWidget(m_closeButton);

    // 背景由 paintEvent 画成与主界面一致的浅色卡片；按钮外观统一来自应用级样式表，
    // 这里只保留数字框的局部样式。
    setStyleSheet(QStringLiteral(
        "QWidget[annotationTools=\"true\"] QSpinBox { color: #262a30; background: rgba(0,0,0,6);"
        " border: 1px solid rgba(0,0,0,30); border-radius: 5px; padding: 1px 2px;"
        " min-width: %1px; max-width: %1px; min-height: %2px; max-height: %2px; font-size: 12px; }"
        "QWidget[annotationTools=\"true\"] QSpinBox QLineEdit { min-width: 0; min-height: 0;"
        " padding: 0; margin: 0; border: 0; background: transparent; }"
        "QWidget[annotationTools=\"true\"] QSpinBox::up-button, QWidget[annotationTools=\"true\"] QSpinBox::down-button {"
        " width: 0; border: none; }")
        .arg(compact ? 40 : 54)
        .arg(compact ? 20 : 26));

    connect(m_toolButtons, &QButtonGroup::idClicked, this, [this](int id) {
        const auto tool = static_cast<HydrocapAnnotationTool>(id);
        setTool(tool);
        emit toolChanged(tool);
    });
    connect(m_colorButton, &QToolButton::clicked, this,
            &HydrocapAnnotationToolbar::pickColor);
    connect(m_widthSpin, &QSpinBox::valueChanged, this,
            &HydrocapAnnotationToolbar::widthChanged);
    connect(m_undoButton, &QToolButton::clicked, this,
            &HydrocapAnnotationToolbar::undoRequested);
    connect(m_clearButton, &QToolButton::clicked, this,
            &HydrocapAnnotationToolbar::clearRequested);
    connect(m_closeButton, &QToolButton::clicked, this,
            &HydrocapAnnotationToolbar::closeRequested);
    auto* escape = new QShortcut(QKeySequence(Qt::Key_Escape), this);
    escape->setContext(Qt::WidgetWithChildrenShortcut);
    connect(escape, &QShortcut::activated, this, &HydrocapAnnotationToolbar::closeRequested);

    setTool(HydrocapAnnotationTool::Pen);
    setColor(m_color);
    adjustSize();
}

void HydrocapAnnotationToolbar::bindCanvas(HydrocapAnnotationOverlay& canvas)
{
    connect(this, &HydrocapAnnotationToolbar::toolChanged, &canvas, &HydrocapAnnotationOverlay::setTool);
    connect(this, &HydrocapAnnotationToolbar::colorChanged, &canvas, &HydrocapAnnotationOverlay::setColor);
    connect(this, &HydrocapAnnotationToolbar::widthChanged, &canvas, &HydrocapAnnotationOverlay::setWidthPixels);
    connect(this, &HydrocapAnnotationToolbar::undoRequested, &canvas, &HydrocapAnnotationOverlay::undo);
    connect(this, &HydrocapAnnotationToolbar::clearRequested, &canvas, &HydrocapAnnotationOverlay::clear);
    const auto updateActions = [this, &canvas] {
        const bool hasStrokes = canvas.hasStrokes();
        setCanUndo(hasStrokes);
        setCanClear(hasStrokes);
    };
    connect(&canvas, &HydrocapAnnotationOverlay::strokesChanged, this, updateActions);
    setTool(canvas.tool());
    setColor(canvas.color());
    setWidthPixels(canvas.widthPixels());
    updateActions();
}

void HydrocapAnnotationToolbar::setTool(HydrocapAnnotationTool tool)
{
    if (auto* button = m_toolButtons->button(static_cast<int>(tool))) {
        button->setChecked(true);
    }
    m_widthSpin->setToolTip(isAnnotationLabel(tool) ? tr("标注大小（按画面比例缩放）")
                                                   : tr("线宽（按画面比例缩放）"));
}

void HydrocapAnnotationToolbar::setColor(const QColor& color)
{
    m_color = color;
    const qreal dpr = m_colorButton->devicePixelRatioF();
    const int extent = 18;
    QPixmap swatch(QSize(extent, extent) * dpr);
    swatch.setDevicePixelRatio(dpr);
    swatch.fill(Qt::transparent);
    QPainter painter(&swatch);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(QPen(QColor(0, 0, 0, 90), 1));
    painter.setBrush(color);
    painter.drawEllipse(QRectF(1.5, 1.5, extent - 3.0, extent - 3.0));
    painter.end();
    m_colorButton->setIcon(QIcon(swatch));
    m_colorButton->setIconSize(QSize(extent, extent));
}

void HydrocapAnnotationToolbar::setWidthPixels(int pixels)
{
    const QSignalBlocker blocker(m_widthSpin);
    m_widthSpin->setValue(std::clamp(pixels, 1, 40));
}

void HydrocapAnnotationToolbar::setCanUndo(bool canUndo)
{
    m_undoButton->setEnabled(canUndo);
}

void HydrocapAnnotationToolbar::setCanClear(bool canClear)
{
    m_clearButton->setEnabled(canClear);
}

void HydrocapAnnotationToolbar::pickColor()
{
    const QColor chosen = QColorDialog::getColor(m_color, this, QStringLiteral("标注颜色"));
    if (chosen.isValid()) {
        setColor(chosen);
        emit colorChanged(chosen);
    }
}

void HydrocapAnnotationToolbar::paintEvent(QPaintEvent* event)
{
    Q_UNUSED(event);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    const QRectF body = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    QPainterPath path;
    path.addRoundedRect(body, 10.0, 10.0);
    // 与录制悬浮条同一套浅色卡片，和主界面的白色主题保持一致。
    painter.fillPath(path, QColor(255, 255, 255, 242));
    painter.setPen(QPen(QColor(0, 0, 0, 28), 1.0));
    painter.drawPath(path);
}

void HydrocapAnnotationToolbar::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    if (isWindow()) {
        if (m_excludeFromCapture) {
            excludeFromCapture();
        }
        adjustSize();
    }
}

void HydrocapAnnotationToolbar::closeEvent(QCloseEvent* event)
{
    emit closeRequested();
    QWidget::closeEvent(event);
}

void HydrocapAnnotationToolbar::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        m_dragging = true;
        m_dragOffset = event->position().toPoint();
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void HydrocapAnnotationToolbar::mouseMoveEvent(QMouseEvent* event)
{
    if (!m_dragging) {
        QWidget::mouseMoveEvent(event);
        return;
    }
    if (!isWindow() && parentWidget() != nullptr) {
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

void HydrocapAnnotationToolbar::mouseReleaseEvent(QMouseEvent* event)
{
    m_dragging = false;
    QWidget::mouseReleaseEvent(event);
}

void HydrocapAnnotationToolbar::excludeFromCapture()
{
    excludeWindowFromCapture(*this);
}

} // namespace hydrocap::gui
