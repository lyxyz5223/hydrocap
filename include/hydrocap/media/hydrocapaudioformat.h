#pragma once

/**
 * @file hydrocapaudioformat.h
 * @brief 音频格式：采样率、声道数、样本格式、声道布局。
 */

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace hydrocap::media {

/**
 * @brief 单样本的数值格式。
 */
enum class HydrocapSampleFormat : int {
    U8,  /**< 无符号 8 位。 */
    S16, /**< 有符号 16 位，WASAPI 共享模式最常见。 */
    S24, /**< 有符号 24 位。 */
    S32, /**< 有符号 32 位。 */
    F32, /**< 32 位浮点，混音与滤镜内部常用。 */
    F64, /**< 64 位浮点。 */
};

/**
 * @brief 样本格式转稳定字符串。
 * @param[in] format 待转换的样本格式。
 * @return 静态存储期的字符串视图。
 */
constexpr std::string_view toString(HydrocapSampleFormat format) noexcept
{
    switch (format) {
    case HydrocapSampleFormat::U8: return "u8";
    case HydrocapSampleFormat::S16: return "s16";
    case HydrocapSampleFormat::S24: return "s24";
    case HydrocapSampleFormat::S32: return "s32";
    case HydrocapSampleFormat::F32: return "f32";
    case HydrocapSampleFormat::F64: return "f64";
    }
    return "unknown";
}

/**
 * @brief 声道布局。
 * @note 接口只承诺"通道数"，布局用于混音决策；不引入 AVChannelLayout 之类的第三方类型。
 */
enum class HydrocapChannelLayout : int {
    Mono,          /**< 单声道。 */
    Stereo,        /**< 立体声。 */
    Surround51,    /**< 5.1 环绕。 */
    Surround71,    /**< 7.1 环绕。 */
};

/**
 * @brief 由声道布局推算通道数。
 * @param[in] layout 声道布局。
 * @return 通道数；未知布局返回 0。
 */
constexpr std::uint16_t channelCount(HydrocapChannelLayout layout) noexcept
{
    switch (layout) {
    case HydrocapChannelLayout::Mono: return 1;
    case HydrocapChannelLayout::Stereo: return 2;
    case HydrocapChannelLayout::Surround51: return 6;
    case HydrocapChannelLayout::Surround71: return 8;
    }
    return 0;
}

/**
 * @brief 音频格式。
 * @note 约定为**交错（interleaved）存储**：WASAPI 回环与 AAC 编码器输入都按交错处理，
 *       这样接口层不会出现"平面/交错"双形态，调用方不必先问一句"这数据怎么排的"。
 */
struct HydrocapAudioFormat {
    std::int32_t sampleRate{48000};                            /**< 采样率（Hz），必须大于 0。 */
    std::uint16_t channels{2};                                 /**< 通道数，1~8。 */
    HydrocapSampleFormat sampleFormat{HydrocapSampleFormat::S16};  /**< 样本格式。 */
    HydrocapChannelLayout layout{HydrocapChannelLayout::Stereo};   /**< 声道布局。 */

    /**
     * @brief 判断格式是否自洽。
     * @return true 表示采样率大于 0 且通道数在 1~8 之间。
     */
    [[nodiscard]] constexpr bool valid() const noexcept
    {
        return sampleRate > 0 && channels > 0 && channels <= 8;
    }

    /**
     * @brief 单个样本的字节数（容器字节数，不是有效位数）。
     * @return s16 → 2、s24 → 3、f32 → 4、f64 → 8。
     */
    [[nodiscard]] constexpr std::size_t bytesPerSample() const noexcept
    {
        switch (sampleFormat) {
        case HydrocapSampleFormat::U8: return 1;
        case HydrocapSampleFormat::S16: return 2;
        case HydrocapSampleFormat::S24: return 3;
        case HydrocapSampleFormat::S32: return 4;
        case HydrocapSampleFormat::F32: return 4;
        case HydrocapSampleFormat::F64: return 8;
        }
        return 0;
    }

    /**
     * @brief 一"帧"音频（每个声道一个采样）的字节数。
     * @return bytesPerSample() × channels。
     */
    [[nodiscard]] constexpr std::size_t bytesPerFrame() const noexcept
    {
        return bytesPerSample() * channels;
    }
};

/**
 * @brief 逐字段比较两个音频格式。
 * @param[in] a 左操作数。
 * @param[in] b 右操作数。
 * @return true 表示完全一致。
 */
[[nodiscard]] constexpr bool operator==(const HydrocapAudioFormat& a,
                                        const HydrocapAudioFormat& b) noexcept
{
    return a.sampleRate == b.sampleRate && a.channels == b.channels
        && a.sampleFormat == b.sampleFormat && a.layout == b.layout;
}

/**
 * @brief 逐字段比较两个音频格式是否不同。
 * @param[in] a 左操作数。
 * @param[in] b 右操作数。
 * @return true 表示至少有一个字段不同。
 */
[[nodiscard]] constexpr bool operator!=(const HydrocapAudioFormat& a,
                                        const HydrocapAudioFormat& b) noexcept
{
    return !(a == b);
}

} // namespace hydrocap::media
