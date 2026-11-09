#pragma once

/**
 * @file wpsrecvideoformat.h
 * @brief 视频格式与像素格式，与具体图形 API 无关。
 */

#include "wpsrec/media/wpsrectimebase.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace wpsrec::media {

/**
 * @brief 像素格式枚举。
 * @note 适配层负责把 QImage / AVFrame / D3D 纹理转成这里的一种，接口层不认识 Qt 与 FFmpeg。
 */
enum class WpsRecPixelFormat : int {
    Bgra,    /**< 32 位 BGRA（Windows 抓屏原生顺序）。 */
    Rgba,    /**< 32 位 RGBA。 */
    Rgb24,   /**< 24 位 RGB，无 alpha。 */
    Nv12,    /**< YUV 4:2:0 半平面，2 个平面。 */
    Yuv420p, /**< YUV 4:2:0 三平面。 */
    Yuv444p, /**< YUV 4:4:4 三平面。 */
};

/**
 * @brief 像素格式转稳定字符串。
 * @param[in] format 待转换的像素格式。
 * @return 静态存储期的字符串视图。
 */
constexpr std::string_view toString(WpsRecPixelFormat format) noexcept
{
    switch (format) {
    case WpsRecPixelFormat::Bgra: return "bgra";
    case WpsRecPixelFormat::Rgba: return "rgba";
    case WpsRecPixelFormat::Rgb24: return "rgb24";
    case WpsRecPixelFormat::Nv12: return "nv12";
    case WpsRecPixelFormat::Yuv420p: return "yuv420p";
    case WpsRecPixelFormat::Yuv444p: return "yuv444p";
    }
    return "unknown";
}

/**
 * @brief 视频格式：尺寸 + 像素格式 + 帧率。
 * @note 采集源与编码器之间只交换它，谁也不认识对方的内部句柄。
 */
struct WpsRecVideoFormat {
    std::int32_t width{0};                                  /**< 宽（像素），必须大于 0。 */
    std::int32_t height{0};                                 /**< 高（像素），必须大于 0。 */
    WpsRecPixelFormat pixelFormat{WpsRecPixelFormat::Bgra}; /**< 像素排列。 */
    WpsRecRational frameRate{30, 1};                        /**< 帧率，必须有效。 */

    /**
     * @brief 判断格式是否自洽。
     * @return true 表示宽高为正且帧率有效。
     */
    [[nodiscard]] constexpr bool valid() const noexcept
    {
        return width > 0 && height > 0 && frameRate.valid();
    }

    /**
     * @brief 按像素格式推算平面数。
     * @return 打包格式 1 个平面，nv12 为 2 个，yuv420p/yuv444p 为 3 个。
     */
    [[nodiscard]] constexpr std::size_t planeCount() const noexcept
    {
        switch (pixelFormat) {
        case WpsRecPixelFormat::Bgra:
        case WpsRecPixelFormat::Rgba:
        case WpsRecPixelFormat::Rgb24: return 1;
        case WpsRecPixelFormat::Nv12: return 2;
        case WpsRecPixelFormat::Yuv420p:
        case WpsRecPixelFormat::Yuv444p: return 3;
        }
        return 0;
    }

    /**
     * @brief 判断是否带 alpha 通道。
     * @return true 表示 BGRA / RGBA。
     */
    [[nodiscard]] constexpr bool hasAlpha() const noexcept
    {
        return pixelFormat == WpsRecPixelFormat::Bgra || pixelFormat == WpsRecPixelFormat::Rgba;
    }
};

/**
 * @brief 判断宽高是否都是偶数。
 * @param[in] format 待检查的格式。
 * @return true 表示宽高均为偶数。
 * @note H.264/H.265 普遍要求偶数宽高；是否对齐由调用方决定，接口不会偷偷改尺寸。
 */
[[nodiscard]] constexpr bool isEvenDimension(const WpsRecVideoFormat& format) noexcept
{
    return (format.width % 2 == 0) && (format.height % 2 == 0);
}

/**
 * @brief 逐字段比较两个视频格式。
 * @param[in] a 左操作数。
 * @param[in] b 右操作数。
 * @return true 表示完全一致。
 */
[[nodiscard]] constexpr bool operator==(const WpsRecVideoFormat& a,
                                        const WpsRecVideoFormat& b) noexcept
{
    return a.width == b.width && a.height == b.height && a.pixelFormat == b.pixelFormat
        && a.frameRate == b.frameRate;
}

/**
 * @brief 逐字段比较两个视频格式是否不同。
 * @param[in] a 左操作数。
 * @param[in] b 右操作数。
 * @return true 表示至少有一个字段不同。
 */
[[nodiscard]] constexpr bool operator!=(const WpsRecVideoFormat& a,
                                        const WpsRecVideoFormat& b) noexcept
{
    return !(a == b);
}

} // namespace wpsrec::media
