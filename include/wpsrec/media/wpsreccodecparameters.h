#pragma once

/**
 * @file wpsreccodecparameters.h
 * @brief 编码器协商完成后的"参数集"。
 * @note 封装模块靠它建流，因此不需要知道是哪个编码器实现。extraData 装 SPS/PPS（视频）
 *       或 AudioSpecificConfig（音频），用本工程自己的字节容器，避免把 AVCodecParameters
 *       泄漏到接口上。
 */

#include "wpsrec/media/wpsrecaudioformat.h"
#include "wpsrec/media/wpsrecmediakind.h"
#include "wpsrec/media/wpsrectimebase.h"
#include "wpsrec/media/wpsrecvideoformat.h"

#include <cstddef>
#include <string>
#include <vector>

namespace wpsrec::media {

/**
 * @brief 一条流的完整描述：模态 + 编码标识 + 参数集 + 格式。
 */
struct WpsRecCodecParameters {
    WpsRecMediaKind kind{WpsRecMediaKind::Video}; /**< 流所属模态。 */
    std::string codecId;                          /**< "h264" / "hevc" / "aac" / "opus"。 */
    std::vector<std::byte> extraData;             /**< SPS/PPS 或 AudioSpecificConfig。 */
    WpsRecVideoFormat videoFormat{};              /**< 视频流有效；描述**编码输出**的尺寸/像素格式/帧率，
                                                       不是 open() 时的输入格式（输入可能是 BGRA）。 */
    WpsRecAudioFormat audioFormat{};              /**< 音频流有效。 */
    WpsRecTimebase timebase{1, 1'000'000};        /**< 包时间戳所用的时间基。 */

    /**
     * @brief 结构性自检。
     * @return true 表示 codecId 非空、时间基有效，且对应模态的格式有效。
     */
    [[nodiscard]] bool valid() const noexcept
    {
        if (codecId.empty() || !timebase.valid()) {
            return false;
        }
        return kind == WpsRecMediaKind::Video ? videoFormat.valid() : audioFormat.valid();
    }
};

} // namespace wpsrec::media
