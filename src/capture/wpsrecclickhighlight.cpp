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
 * @brief 阴影相对光环的偏移量占环厚的比例。
 * @note 三分之一是折中：偏移到半个环厚时影子会被环吃掉一半、看着像发虚；偏移到一整个
 *       环厚时又变成两个分开的圈。三分之一是"看得出有影子、但读起来仍是一个圈"的位置。
 */
constexpr double g_shadowOffsetRatio = 1.0 / 3.0;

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

/**
 * @brief 判断某个像素是否落在环带上，并在命中时给出该写的颜色。
 * @param[in]  distanceSquared 像素到圆心的距离平方。
 * @param[in]  innerSquared    内圈半径平方。
 * @param[in]  outerSquared    外圈半径平方。
 * @param[in]  red/green/blue  命中时使用的主色。
 * @param[out] out             命中时写入的颜色（BGRA 顺序的 R、G、B）。
 * @return true 表示命中。
 */
constexpr bool hitBand(double distanceSquared, double innerSquared, double outerSquared,
                       std::uint8_t red, std::uint8_t green, std::uint8_t blue,
                       std::uint8_t (&out)[3]) noexcept
{
    if (distanceSquared > outerSquared || distanceSquared < innerSquared) {
        return false;
    }
    out[0] = red;
    out[1] = green;
    out[2] = blue;
    return true;
}

} // namespace

std::int64_t WpsRecClickHighlightRenderer::drawRing(
    std::uint8_t* buffer, std::ptrdiff_t stride, std::int32_t width, std::int32_t height,
    std::int32_t centerX, std::int32_t centerY, std::int32_t radius, std::uint8_t ringRed,
    std::uint8_t ringGreen, std::uint8_t ringBlue, std::uint8_t shadowRed,
    std::uint8_t shadowGreen, std::uint8_t shadowBlue, double alpha) noexcept
{
    if (buffer == nullptr || width <= 0 || height <= 0 || radius <= 0 || alpha <= 0.0) {
        return 0;
    }

    const double outer = static_cast<double>(radius);
    // 环厚至少 1 像素：半径小到 2、3 像素时，按比例算出来的厚度会不到 1，整圈就消失了。
    const double thickness = std::max(1.0, outer * g_ringThicknessRatio);
    const double inner = outer - thickness;
    // 双色圆：主色画环，阴影色画同一圈环向右下偏移一点点的那份，被主色压住的地方不显示。
    // 单色环在同色背景上会彻底消失（白圈压白文档、黑圈压终端），加一层同样形状、
    // 只是位置错开的暗色/亮色底，就总有一侧能跟背景拉开对比，而视觉上仍是一个圈。
    const auto offset =
        std::max<std::int32_t>(1, static_cast<std::int32_t>(thickness * g_shadowOffsetRatio + 0.5));

    const double innerSquared = inner * inner;
    const double outerSquared = outer * outer;

    // 包围盒要覆盖两份：环本身（圆心 ± radius）与偏移后的阴影（圆心 + offset 起）。
    const std::int32_t left = std::max(centerX - radius, 0);
    const std::int32_t right = std::min(centerX + offset + radius, width - 1);
    const std::int32_t top = std::max(centerY - radius, 0);
    const std::int32_t bottom = std::min(centerY + offset + radius, height - 1);
    if (left > right || top > bottom) {
        return 0; // 整个圆都在画面外
    }

    std::int64_t painted = 0;

    for (std::int32_t row = top; row <= bottom; ++row) {
        const double dy = static_cast<double>(row - centerY);
        const double dySquared = dy * dy;
        const double shadowDy = static_cast<double>(row - centerY - offset);
        const double shadowDySquared = shadowDy * shadowDy;
        auto* line = buffer + static_cast<std::ptrdiff_t>(row) * stride;
        for (std::int32_t column = left; column <= right; ++column) {
            const double dx = static_cast<double>(column - centerX);
            const double distanceSquared = dx * dx + dySquared;

            std::uint8_t color[3]{};
            bool resolved = false;
            // 主色优先：环画在阴影上面，否则影子会从环的内外缺口里透出来，
            // 变成"一个深色圆 + 一道亮弧"而不是"带影子的圈"。
            resolved = hitBand(distanceSquared, innerSquared, outerSquared, ringRed, ringGreen,
                               ringBlue, color);
            if (!resolved) {
                const double shadowDx = static_cast<double>(column - centerX - offset);
                resolved = hitBand(shadowDx * shadowDx + shadowDySquared, innerSquared,
                                   outerSquared, shadowRed, shadowGreen, shadowBlue, color);
            }
            if (!resolved) {
                continue;
            }

            // 帧是 BGRA：字节序 B、G、R、A。alpha 通道保持原样，不写 0——
            // 写 0 会把这一帧变成"有透明洞"的半透明像素，编码器按 BGR 读没事，
            // 但预览把它当 ARGB32 画出来就是一个个黑洞。
            auto* pixel = line + static_cast<std::ptrdiff_t>(column) * 4;
            pixel[0] = blend(pixel[0], color[2], alpha);
            pixel[1] = blend(pixel[1], color[1], alpha);
            pixel[2] = blend(pixel[2], color[0], alpha);
            ++painted;
        }
    }
    return painted;
}

WpsRecStatus WpsRecClickHighlightRenderer::drawOnNv12(
    const WpsRecClickHighlightStyle& style, const std::vector<WpsRecClickMark>& marks,
    std::int64_t nowMs, const WpsRecGrabRegion& region, std::uint8_t* luma,
    std::ptrdiff_t lumaStride, std::uint8_t* chroma, std::ptrdiff_t chromaStride,
    std::int32_t width, std::int32_t height)
{
    if (!style.enabled) {
        return {};
    }
    if (luma == nullptr || chroma == nullptr || width <= 0 || height <= 0) {
        return {WpsRecErrorCode::InvalidArgument, "NV12 frame buffer is invalid"};
    }
    if (!style.valid()) {
        return {WpsRecErrorCode::InvalidArgument, "click highlight radius or duration is zero"};
    }
    if (lumaStride < static_cast<std::ptrdiff_t>(width)
        || chromaStride < static_cast<std::ptrdiff_t>(width)) {
        return {WpsRecErrorCode::InvalidArgument, "NV12 plane stride is too small"};
    }

    // 与 BGRA 版本同样的换算：帧比区域大时（GPU 顺带缩放过）圆心和半径按同一比例映射。
    const double scaleX =
        region.width > 0 ? static_cast<double>(width) / static_cast<double>(region.width) : 1.0;
    const double scaleY =
        region.height > 0 ? static_cast<double>(height) / static_cast<double>(region.height) : 1.0;
    const double scale = (scaleX + scaleY) * 0.5;

    const auto clampByte = [](double value) {
        if (value <= 0.0) {
            return static_cast<std::uint8_t>(0);
        }
        if (value >= 255.0) {
            return static_cast<std::uint8_t>(255);
        }
        return static_cast<std::uint8_t>(value + 0.5);
    };

    for (const WpsRecClickMark& mark : marks) {
        const std::int64_t age = nowMs - mark.timeMs;
        const std::int32_t radius = radiusAt(age, style.durationMs, style.radiusPx);
        if (radius <= 0) {
            continue;
        }
        const std::int32_t centerX = static_cast<std::int32_t>(
            std::lround(static_cast<double>(mark.x - region.x) * scaleX));
        const std::int32_t centerY = static_cast<std::int32_t>(
            std::lround(static_cast<double>(mark.y - region.y) * scaleY));
        const std::int32_t scaledRadius = std::max<std::int32_t>(
            1, static_cast<std::int32_t>(std::lround(static_cast<double>(radius) * scale)));
        const double alpha = alphaAt(age, style.durationMs);
        if (alpha <= 0.0) {
            continue;
        }

        const double outer = static_cast<double>(scaledRadius);
        const double thickness = std::max(1.0, outer * g_ringThicknessRatio);
        const double inner = outer - thickness;
        const double innerSquared = inner * inner;
        const double outerSquared = outer * outer;

        // 主色优先、阴影在右下方偏移，与 BGRA 版本一致；差别只在着色空间：
        // 亮度按覆盖率混进 Y，色度直接写进对应的 2×2 单元。
        const auto ringY = clampByte(0.299 * style.red + 0.587 * style.green + 0.114 * style.blue);
        const auto ringU = clampByte(-0.169 * style.red - 0.331 * style.green + 0.500 * style.blue + 128.0);
        const auto ringV = clampByte(0.500 * style.red - 0.419 * style.green - 0.081 * style.blue + 128.0);
        const auto shadowY = clampByte(0.299 * style.shadowRed + 0.587 * style.shadowGreen
                                       + 0.114 * style.shadowBlue);
        const auto shadowU = clampByte(-0.169 * style.shadowRed - 0.331 * style.shadowGreen
                                       + 0.500 * style.shadowBlue + 128.0);
        const auto shadowV = clampByte(0.500 * style.shadowRed - 0.419 * style.shadowGreen
                                       - 0.081 * style.shadowBlue + 128.0);

        const std::int32_t left = std::max(centerX - scaledRadius, 0);
        const std::int32_t right = std::min(centerX + scaledRadius, width - 1);
        const std::int32_t top = std::max(centerY - scaledRadius, 0);
        const std::int32_t bottom = std::min(centerY + scaledRadius, height - 1);
        if (left > right || top > bottom) {
            continue;
        }

        const auto blend = [alpha](std::uint8_t base, std::uint8_t color) {
            const double mixed = static_cast<double>(base) * (1.0 - alpha)
                + static_cast<double>(color) * alpha;
            return static_cast<std::uint8_t>(mixed + 0.5);
        };

        for (std::int32_t row = top; row <= bottom; ++row) {
            const double dy = static_cast<double>(row - centerY);
            const double dySquared = dy * dy;
            auto* line = luma + static_cast<std::ptrdiff_t>(row) * lumaStride;
            for (std::int32_t column = left; column <= right; ++column) {
                const double dx = static_cast<double>(column - centerX);
                const double distanceSquared = dx * dx + dySquared;
                if (distanceSquared < innerSquared || distanceSquared > outerSquared) {
                    continue;
                }
                line[column] = blend(line[column], ringY);
            }
        }

        // 色度：环覆盖到的每个 2×2 单元都写主色，覆盖率不再细分（2 像素宽的环上看不出差别）。
        for (std::int32_t row = top; row <= bottom; row += 2) {
            const double dy = static_cast<double>(row - centerY);
            auto* chromaLine = chroma + static_cast<std::ptrdiff_t>(row / 2) * chromaStride;
            for (std::int32_t column = left; column <= right; column += 2) {
                const double dx = static_cast<double>(column - centerX);
                const double distanceSquared = dx * dx + dy * dy;
                if (distanceSquared < innerSquared || distanceSquared > outerSquared) {
                    continue;
                }
                chromaLine[column] = blend(chromaLine[column], ringU);
                chromaLine[column + 1] = blend(chromaLine[column + 1], ringV);
            }
        }
        static_cast<void>(shadowY);
        static_cast<void>(shadowU);
        static_cast<void>(shadowV);
    }
    return {};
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

    // 帧可能已经不是区域原始尺寸：抓屏后端可以在 GPU 上顺手缩到目标尺寸（省掉编码侧
    // 一次全画面颜色转换）。这时标记点与半径都要按同一比例映射——只按 `mark - region.origin`
    // 算，光圈会跑到左上角附近、而且只有原来的一半大。
    const double scaleX =
        region.width > 0 ? static_cast<double>(width) / static_cast<double>(region.width) : 1.0;
    const double scaleY =
        region.height > 0 ? static_cast<double>(height) / static_cast<double>(region.height) : 1.0;
    const double scale = (scaleX + scaleY) * 0.5;

    for (const WpsRecClickMark& mark : marks) {
        const std::int64_t age = nowMs - mark.timeMs;
        const std::int32_t radius = radiusAt(age, style.durationMs, style.radiusPx);
        if (radius <= 0) {
            continue;
        }
        // 虚拟桌面坐标 → 帧内坐标。区域本身有原点，点在这块之外时画出来只会是自己
        // 造的一个不存在于画面的圆圈，所以先判一次，省掉整圈无用功。
        const std::int32_t centerX = static_cast<std::int32_t>(
            std::lround(static_cast<double>(mark.x - region.x) * scaleX));
        const std::int32_t centerY = static_cast<std::int32_t>(
            std::lround(static_cast<double>(mark.y - region.y) * scaleY));
        const std::int32_t scaledRadius =
            radius > 0 ? std::max<std::int32_t>(1, static_cast<std::int32_t>(
                                                   std::lround(static_cast<double>(radius) * scale)))
                       : 0;
        if (centerX + scaledRadius < 0 || centerY + scaledRadius < 0
            || centerX - scaledRadius >= width || centerY - scaledRadius >= height) {
            continue;
        }
        (void)drawRing(buffer, stride, width, height, centerX, centerY, scaledRadius, style.red,
                       style.green, style.blue, style.shadowRed, style.shadowGreen,
                       style.shadowBlue, alphaAt(age, style.durationMs));
    }
    return {};
}

} // namespace wpsrec::capture
