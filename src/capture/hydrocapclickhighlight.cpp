#include "capture/hydrocapclickhighlight.h"

#include "capture/hydrocapscreengrabber.h"

#include <algorithm>
#include <cmath>

namespace hydrocap::capture {
namespace {

using Coverage = HydrocapClickHighlightRenderer::Coverage;

constexpr double smoothstep(double value) noexcept
{
    const double t = std::clamp(value, 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

std::uint8_t toByte(double value) noexcept
{
    return static_cast<std::uint8_t>(std::clamp(value, 0.0, 255.0) + 0.5);
}

std::uint8_t blend(std::uint8_t base, std::uint8_t foreground, std::uint8_t shadow,
                   Coverage coverage, double alpha) noexcept
{
    const double ring = coverage.ring * alpha;
    const double halo = coverage.halo * alpha;
    return toByte(base * (1.0 - ring - halo) + foreground * ring + shadow * halo);
}

} // namespace

HydrocapClickHighlightRenderer::Coverage HydrocapClickHighlightRenderer::sample(
    double distanceSquared, double radius, double thickness) noexcept
{
    const double inner = radius - thickness;
    const double softEdge = std::clamp(thickness * 0.85, 1.25, 3.25);
    const double minDistance = std::max(0.0, inner - softEdge);
    const double maxDistance = radius + softEdge;
    if (distanceSquared < minDistance * minDistance || distanceSquared > maxDistance * maxDistance) {
        return {};
    }
    const double distance = std::sqrt(distanceSquared);
    const double edge = std::max(inner - distance, distance - radius);
    const double clearCenter = smoothstep(distance / std::max(1.0, inner * 0.6));
    const double ring = smoothstep(0.5 - edge) * clearCenter;
    const double halo = 0.6 * smoothstep(1.0 - edge / softEdge)
        * clearCenter * (1.0 - ring);
    return {ring, halo};
}

std::int64_t HydrocapClickHighlightRenderer::drawRing(
    std::uint8_t* buffer, std::ptrdiff_t stride, std::int32_t width, std::int32_t height,
    std::int32_t centerX, std::int32_t centerY, double radius, double thickness,
    std::uint8_t ringRed, std::uint8_t ringGreen, std::uint8_t ringBlue,
    std::uint8_t shadowRed, std::uint8_t shadowGreen, std::uint8_t shadowBlue, double alpha) noexcept
{
    if (buffer == nullptr || width <= 0 || height <= 0 || radius <= 0.0 || alpha <= 0.0) {
        return 0;
    }
    const auto extent = static_cast<std::int32_t>(std::ceil(radius + edgePadding));
    const auto left = std::max(0, centerX - extent);
    const auto right = std::min(width - 1, centerX + extent);
    const auto top = std::max(0, centerY - extent);
    const auto bottom = std::min(height - 1, centerY + extent);
    std::int64_t painted = 0;
    for (int y = top; y <= bottom; ++y) {
        const double dy = y - centerY;
        auto* line = buffer + static_cast<std::ptrdiff_t>(y) * stride;
        for (int x = left; x <= right; ++x) {
            const double dx = x - centerX;
            const auto coverage = sample(dx * dx + dy * dy, radius, thickness);
            if (coverage.ring == 0.0 && coverage.halo == 0.0) {
                continue;
            }
            auto* pixel = line + static_cast<std::ptrdiff_t>(x) * 4;
            pixel[0] = blend(pixel[0], ringBlue, shadowBlue, coverage, alpha);
            pixel[1] = blend(pixel[1], ringGreen, shadowGreen, coverage, alpha);
            pixel[2] = blend(pixel[2], ringRed, shadowRed, coverage, alpha);
            ++painted;
        }
    }
    return painted;
}

HydrocapStatus HydrocapClickHighlightRenderer::drawOnNv12(
    const HydrocapClickHighlightStyle& style, const std::vector<HydrocapClickMark>& marks,
    std::int64_t nowMs, const HydrocapGrabRegion& region, std::uint8_t* luma,
    std::ptrdiff_t lumaStride, std::uint8_t* chroma, std::ptrdiff_t chromaStride,
    std::int32_t width, std::int32_t height)
{
    if (!style.enabled) {
        return {};
    }
    if (luma == nullptr || chroma == nullptr || width <= 0 || height <= 0) {
        return {HydrocapErrorCode::InvalidArgument, "NV12 frame buffer is invalid"};
    }
    if (!style.valid()) {
        return {HydrocapErrorCode::InvalidArgument, "click highlight radius or duration is zero"};
    }
    if (lumaStride < width || chromaStride < static_cast<std::ptrdiff_t>(width) + (width & 1)) {
        return {HydrocapErrorCode::InvalidArgument, "NV12 plane stride is too small"};
    }

    const double scaleX = region.width > 0 ? double(width) / region.width : 1.0;
    const double scaleY = region.height > 0 ? double(height) / region.height : 1.0;
    const double scale = (scaleX + scaleY) * 0.5;
    const auto shadowY = toByte(0.299 * style.shadowRed + 0.587 * style.shadowGreen
                                + 0.114 * style.shadowBlue);
    const auto shadowU = toByte(-0.169 * style.shadowRed - 0.331 * style.shadowGreen
                                + 0.500 * style.shadowBlue + 128.0);
    const auto shadowV = toByte(0.500 * style.shadowRed - 0.419 * style.shadowGreen
                                - 0.081 * style.shadowBlue + 128.0);

    for (const auto& mark : marks) {
        if ((style.buttonMask & mark.button) == 0) {
            continue;
        }
        const auto color = style.colorFor(mark.button);
        const double r = (color >> 16) & 255, g = (color >> 8) & 255, b = color & 255;
        const auto ringY = toByte(0.299 * r + 0.587 * g + 0.114 * b);
        const auto ringU = toByte(-0.169 * r - 0.331 * g + 0.500 * b + 128.0);
        const auto ringV = toByte(0.500 * r - 0.419 * g - 0.081 * b + 128.0);
        const auto age = nowMs - mark.timeMs;
        const double alpha = alphaAt(age, style.durationMs);
        if (alpha <= 0.0) {
            continue;
        }
        const double radius = std::max(1.0, radiusAt(age, style.durationMs, style.radiusPx) * scale);
        const double thickness = thicknessAt(radius, style.ringWidthPx, scale);
        const int centerX = static_cast<int>(std::lround((double(mark.x) - region.x + style.offsetX) * scaleX));
        const int centerY = static_cast<int>(std::lround((double(mark.y) - region.y + style.offsetY) * scaleY));
        const int extent = static_cast<int>(std::ceil(radius + edgePadding));
        const int left = std::max(0, centerX - extent) & ~1;
        const int right = std::min(width - 1, centerX + extent);
        const int top = std::max(0, centerY - extent) & ~1;
        const int bottom = std::min(height - 1, centerY + extent);

        for (int y = top; y <= bottom; y += 2) {
            auto* uv = chroma + static_cast<std::ptrdiff_t>(y / 2) * chromaStride;
            const int blockHeight = std::min(2, height - y);
            for (int x = left; x <= right; x += 2) {
                const int blockWidth = std::min(2, width - x);
                Coverage total;
                for (int dy = 0; dy < blockHeight; ++dy) {
                    auto* row = luma + static_cast<std::ptrdiff_t>(y + dy) * lumaStride;
                    const double oy = y + dy - centerY;
                    for (int dx = 0; dx < blockWidth; ++dx) {
                        const double ox = x + dx - centerX;
                        const auto coverage = sample(ox * ox + oy * oy, radius, thickness);
                        total.ring += coverage.ring;
                        total.halo += coverage.halo;
                        if (coverage.ring > 0.0 || coverage.halo > 0.0) {
                            row[x + dx] = blend(row[x + dx], ringY, shadowY, coverage, alpha);
                        }
                    }
                }
                if (total.ring > 0.0 || total.halo > 0.0) {
                    const double weight = alpha / (blockWidth * blockHeight);
                    uv[x] = blend(uv[x], ringU, shadowU, total, weight);
                    uv[x + 1] = blend(uv[x + 1], ringV, shadowV, total, weight);
                }
            }
        }
    }
    return {};
}

HydrocapStatus HydrocapClickHighlightRenderer::draw(const HydrocapClickHighlightStyle& style,
                                                const std::vector<HydrocapClickMark>& marks,
                                                std::int64_t nowMs,
                                                const HydrocapGrabRegion& region,
                                                std::uint8_t* buffer, std::ptrdiff_t stride,
                                                std::int32_t width, std::int32_t height)
{
    if (!style.enabled) {
        return {};
    }
    if (buffer == nullptr || width <= 0 || height <= 0) {
        return {HydrocapErrorCode::InvalidArgument, "点击高亮：帧缓冲无效"};
    }
    if (!style.valid()) {
        return {HydrocapErrorCode::InvalidArgument, "点击高亮：半径与时长必须为正"};
    }
    if (stride < static_cast<std::ptrdiff_t>(width) * 4) {
        return {HydrocapErrorCode::InvalidArgument, "点击高亮：行跨度过小"};
    }

    // 帧可能已经不是区域原始尺寸：抓屏后端可以在 GPU 上顺手缩到目标尺寸（省掉编码侧
    // 一次全画面颜色转换）。这时标记点与半径都要按同一比例映射——只按 `mark - region.origin`
    // 算，光圈会跑到左上角附近、而且只有原来的一半大。
    const double scaleX =
        region.width > 0 ? static_cast<double>(width) / static_cast<double>(region.width) : 1.0;
    const double scaleY =
        region.height > 0 ? static_cast<double>(height) / static_cast<double>(region.height) : 1.0;
    const double scale = (scaleX + scaleY) * 0.5;

    for (const HydrocapClickMark& mark : marks) {
        if ((style.buttonMask & mark.button) == 0) {
            continue;
        }
        const auto color = style.colorFor(mark.button);
        const std::int64_t age = nowMs - mark.timeMs;
        const double radius = radiusAt(age, style.durationMs, style.radiusPx);
        if (radius <= 0) {
            continue;
        }
        // 虚拟桌面坐标 → 帧内坐标。区域本身有原点，点在这块之外时画出来只会是自己
        // 造的一个不存在于画面的圆圈，所以先判一次，省掉整圈无用功。
        const std::int32_t centerX = static_cast<std::int32_t>(
            std::lround(static_cast<double>(mark.x - region.x + style.offsetX) * scaleX));
        const std::int32_t centerY = static_cast<std::int32_t>(
            std::lround(static_cast<double>(mark.y - region.y + style.offsetY) * scaleY));
        const double scaledRadius = std::max(1.0, radius * scale);
        (void)drawRing(buffer, stride, width, height, centerX, centerY, scaledRadius,
                       thicknessAt(scaledRadius, style.ringWidthPx, scale), (color >> 16) & 255,
                       (color >> 8) & 255, color & 255, style.shadowRed, style.shadowGreen,
                       style.shadowBlue, alphaAt(age, style.durationMs));
    }
    return {};
}

} // namespace hydrocap::capture
