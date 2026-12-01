#include "capture/wpsrecclickhighlight.h"

#include "capture/wpsrecscreengrabber.h"

#include <algorithm>
#include <cmath>

namespace wpsrec::capture {
namespace {

/**
 * @brief 环带的厚度占外圈半径的比例。
 * @note 0.35 是"一眼能看见、又不至于糊住被点的那个控件"的折中：半径 36 时环厚约 12 像素。
 */
constexpr double g_ringThicknessRatio = 0.35;

/**
 * @brief 源像素分量与颜色分量按 alpha 混合。
 * @param[in] source  源分量。
 * @param[in] color   目标颜色分量。
 * @param[in] alpha   不透明度。
 * @return 混合后的分量。
 */
constexpr std::uint8_t blend(std::uint8_t source, std::uint8_t color, double alpha) noexcept
{
    const double value = static_cast<double>(source) * (1.0 - alpha) + static_cast<double>(color) * alpha;
    if (value <= 0.0) {
        return 0;
    }
    if (value >= 255.0) {
        return 255;
    }
    return static_cast<std::uint8_t>(value + 0.5);
}

} // namespace

std::int64_t WpsRecClickHighlightRenderer::drawRing(std::uint8_t* buffer, std::ptrdiff_t stride,
                                                    std::int32_t width, std::int32_t height,
                                                    std::int32_t centerX, std::int32_t centerY,
                                                    std::int32_t radius, std::uint8_t red,
                                                    std::uint8_t green, std::uint8_t blue,
                                                    double alpha) noexcept
{
    if (buffer == nullptr || width <= 0 || height <= 0 || radius <= 0 || alpha <= 0.0) {
        return 0;
    }

    const double outer = static_cast<double>(radius);
    // 环厚至少 1 像素：半径小到 2、3 像素时，按比例算出来的厚度会不到 1，整圈就消失了。
    const double thickness = std::max(1.0, outer * g_ringThicknessRatio);
    const double inner = outer - thickness;
    // 环分三段：外圈黑、中间用户颜色、内圈白。纯色在浅色背景（白）或深色背景（黑）
    // 上会消失；黑/白包边保证至少有一侧与背景形成对比，任何场景都看得见。
    const double band = thickness / 3.0;
    const double blackStart = outer - band;
    const double colorStart = outer - band * 2.0;

    const std::int32_t left = std::max(centerX - radius, 0);
    const std::int32_t right = std::min(centerX + radius, width - 1);
    const std::int32_t top = std::max(centerY - radius, 0);
    const std::int32_t bottom = std::min(centerY + radius, height - 1);
    if (left > right || top > bottom) {
        return 0; // 整个圆都在画面外
    }

    const double innerSquared = inner * inner;
    const double outerSquared = outer * outer;
    std::int64_t painted = 0;

    for (std::int32_t row = top; row <= bottom; ++row) {
        const double dy = static_cast<double>(row - centerY);
        const double dySquared = dy * dy;
        auto* line = buffer + static_cast<std::ptrdiff_t>(row) * stride;
        for (std::int32_t column = left; column <= right; ++column) {
            const double dx = static_cast<double>(column - centerX);
            const double distanceSquared = dx * dx + dySquared;
            if (distanceSquared > outerSquared || distanceSquared < innerSquared) {
                continue;
            }
            const double distance = std::sqrt(distanceSquared);
            std::uint8_t bandRed = 255;
            std::uint8_t bandGreen = 255;
            std::uint8_t bandBlue = 255;
            if (distance >= blackStart) {
                // 外侧包边：浅色背景上的对比。
                bandRed = 0;
                bandGreen = 0;
                bandBlue = 0;
            } else if (distance >= colorStart) {
                // 中间保留配置颜色。
                bandRed = red;
                bandGreen = green;
                bandBlue = blue;
            }
            // 内侧保持白色：深色背景上的对比。
            // 帧是 BGRA：字节序 B、G、R、A。alpha 通道保持原样，不写 0——
            // 写 0 会把这一帧变成"有透明洞"的半透明像素，编码器按 BGR 读没事，
            // 但预览把它当 ARGB32 画出来就是一个个黑洞。
            auto* pixel = line + static_cast<std::ptrdiff_t>(column) * 4;
            pixel[0] = blend(pixel[0], bandBlue, alpha);
            pixel[1] = blend(pixel[1], bandGreen, alpha);
            pixel[2] = blend(pixel[2], bandRed, alpha);
            ++painted;
        }
    }
    return painted;
}

WpsRecStatus WpsRecClickHighlightRenderer::draw(const WpsRecClickHighlightStyle& style,
                                                const std::vector<WpsRecClickMark>& marks,
                                                std::int64_t nowMs,
                                                const WpsRecGrabRegion& region,
                                                std::uint8_t* buffer, std::ptrdiff_t stride,
                                                std::int32_t width, std::int32_t height)
{
    if (!style.enabled) {
        return {};
    }
    if (buffer == nullptr || width <= 0 || height <= 0) {
        return {WpsRecErrorCode::InvalidArgument, "点击高亮：帧缓冲无效"};
    }
    if (!style.valid()) {
        return {WpsRecErrorCode::InvalidArgument, "点击高亮：半径与时长必须为正"};
    }
    if (stride < static_cast<std::ptrdiff_t>(width) * 4) {
        return {WpsRecErrorCode::InvalidArgument, "点击高亮：行跨度过小"};
    }

    for (const WpsRecClickMark& mark : marks) {
        const std::int64_t age = nowMs - mark.timeMs;
        const std::int32_t radius = radiusAt(age, style.durationMs, style.radiusPx);
        if (radius <= 0) {
            continue;
        }
        // 虚拟桌面坐标 → 帧内坐标。区域本身有原点，点在这块之外时画出来只会是自己
        // 造的一个不存在于画面的圆圈，所以先判一次，省掉整圈无用功。
        const std::int32_t centerX = mark.x - region.x;
        const std::int32_t centerY = mark.y - region.y;
        if (centerX + radius < 0 || centerY + radius < 0 || centerX - radius >= width
            || centerY - radius >= height) {
            continue;
        }
        (void)drawRing(buffer, stride, width, height, centerX, centerY, radius, style.red,
                       style.green, style.blue, alphaAt(age, style.durationMs));
    }
    return {};
}

} // namespace wpsrec::capture
