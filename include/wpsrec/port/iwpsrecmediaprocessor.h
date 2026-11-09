#pragma once

/**
 * @file iwpsrecmediaprocessor.h
 * @brief 帧级处理器（滤镜）抽象：缩放、水印、混音、静音检测都属于它。
 * @note 处理器只做"一帧进、一帧出"，不持有编码器，也不碰封装器。会话层可以随意插拔：
 *       source → [processor...] → encoder → muxer。
 */

#include "wpsrec/core/wpsrecstatus.h"
#include "wpsrec/media/wpsrecaudioformat.h"
#include "wpsrec/media/wpsrecvideoformat.h"
#include "wpsrec/port/iwpsrecframesink.h"

#include <string_view>

namespace wpsrec::port {

/**
 * @brief 视频帧处理器。
 */
class IWpsRecVideoProcessor {
public:
    virtual ~IWpsRecVideoProcessor() = default;

    IWpsRecVideoProcessor(const IWpsRecVideoProcessor&) = delete;
    IWpsRecVideoProcessor& operator=(const IWpsRecVideoProcessor&) = delete;

    /**
     * @brief 取处理器名称，用于日志与 CLI 参数映射。
     * @return 例如 "scale"、"watermark"。
     */
    [[nodiscard]] virtual std::string_view name() const noexcept = 0;

    /**
     * @brief 处理一帧。
     * @param[in] in  输入帧。
     * @param[in] out 输出出口；需要丢帧时返回 Ok 但不调用它（例如去重用帧）。
     * @return 成功返回 Ok；处理失败返回具体错误码，上游应原样上报。
     */
    virtual WpsRecStatus process(const media::WpsRecVideoFrame& in, IWpsRecVideoFrameSink& out) = 0;

    /**
     * @brief 预判输出格式。
     * @param[in] in 输入格式。
     * @return 处理后格式，例如缩放后的分辨率；不改变格式时原样返回。
     * @note 供上游决定是否需要重新配置编码器，避免"跑起来才发现尺寸变了"。
     */
    [[nodiscard]] virtual media::WpsRecVideoFormat outputFormat(
        const media::WpsRecVideoFormat& in) const = 0;

protected:
    IWpsRecVideoProcessor() = default;
};

/**
 * @brief 音频帧处理器。
 */
class IWpsRecAudioProcessor {
public:
    virtual ~IWpsRecAudioProcessor() = default;

    IWpsRecAudioProcessor(const IWpsRecAudioProcessor&) = delete;
    IWpsRecAudioProcessor& operator=(const IWpsRecAudioProcessor&) = delete;

    /**
     * @brief 取处理器名称。
     * @return 例如 "resample"、"mix"、"gain"。
     */
    [[nodiscard]] virtual std::string_view name() const noexcept = 0;

    /**
     * @brief 处理一段音频。
     * @param[in] in  输入帧（交错 PCM）。
     * @param[in] out 输出出口。
     * @return 成功返回 Ok；处理失败返回具体错误码。
     */
    virtual WpsRecStatus process(const media::WpsRecAudioFrame& in, IWpsRecAudioFrameSink& out) = 0;

    /**
     * @brief 预判输出格式。
     * @param[in] in 输入格式。
     * @return 处理后格式，例如重采样后的采样率。
     */
    [[nodiscard]] virtual media::WpsRecAudioFormat outputFormat(
        const media::WpsRecAudioFormat& in) const = 0;

protected:
    IWpsRecAudioProcessor() = default;
};

} // namespace wpsrec::port
