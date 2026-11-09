#pragma once

/**
 * @file iwpsrecencoder.h
 * @brief 编码器抽象。
 *
 * 基接口只管"生命周期 + 身份"，具体模态的重载放在派生接口上：
 *   * 会话编排层可以统一持有 IWpsRecEncoder*（数组、工厂产物、遍历关闭）
 *   * 业务代码拿到 IWpsRecVideoEncoder& 时只看到 WpsRecVideoFrame，不需要 union/variant 分派
 *
 * 生命周期：
 *   closed --open(...)--> open --encode(...)*--> open --flush--> open --close--> closed
 *   * 未 open 就 encode → FailedPrecondition（不许崩）
 *   * flush 只冲刷延迟帧，不改变 open 状态；可以多次调用
 *   * close 幂等，且析构函数必须等价于 close()
 */

#include "wpsrec/core/wpsrecstatus.h"
#include "wpsrec/media/wpsrecaudioframe.h"
#include "wpsrec/media/wpsreccodecparameters.h"
#include "wpsrec/media/wpsrecencodedpacket.h"
#include "wpsrec/media/wpsrecmediakind.h"
#include "wpsrec/media/wpsrecvideoframe.h"
#include "wpsrec/port/iwpsrecframesink.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace wpsrec::port {

/**
 * @brief 编码参数：码率 / 质量 / 调优档。
 */
struct WpsRecEncoderConfig {
    std::uint32_t bitrateKbps{0};  /**< 目标码率；0 表示让实现按分辨率与质量自选。 */
    int quality{0};                /**< 大于 0 走 CRF/CQ 质量模式，等于 0 走码率模式。 */
    std::string preset;            /**< "veryfast" 等调优档；空表示实现默认。 */
    bool zeroLatency{false};       /**< 关闭 B 帧、缩短 GOP，供实时录制使用。 */
};

/**
 * @brief 编码器的共同祖先：生命周期与身份，不含任何具体帧类型。
 */
class IWpsRecEncoder {
public:
    virtual ~IWpsRecEncoder() = default;

    IWpsRecEncoder(const IWpsRecEncoder&) = delete;
    IWpsRecEncoder& operator=(const IWpsRecEncoder&) = delete;

    /**
     * @brief 取模态。
     * @return 视频或音频。
     */
    [[nodiscard]] virtual media::WpsRecMediaKind kind() const noexcept = 0;

    /**
     * @brief 取编码标识。
     * @return "h264" / "hevc" / "aac" 等；用于写容器与日志。
     */
    [[nodiscard]] virtual std::string_view codecId() const noexcept = 0;

    /**
     * @brief 判断是否已打开。
     * @return true 表示可以接受 encode 调用。
     */
    [[nodiscard]] virtual bool isOpen() const noexcept = 0;

    /**
     * @brief 冲刷编码器内部缓冲，产生的包通过 sink 交出。
     * @param[in] sink 包出口。
     * @return 成功返回 Ok；未 open 返回 FailedPrecondition。
     * @post 编码器仍处于 open 状态，可以继续 encode。
     */
    virtual WpsRecStatus flush(IWpsRecPacketSink& sink) = 0;

    /**
     * @brief 关闭并释放内部资源。
     * @post isOpen() == false；未 open 时为空操作。
     * @note 幂等，且不得抛异常；析构函数必须等价于调用它。
     */
    virtual void close() noexcept = 0;

    /**
     * @brief 取编码参数集。
     * @return 描述下游建流所需信息的常引用。
     * @pre isOpen() == true。
     */
    [[nodiscard]] virtual const media::WpsRecCodecParameters& parameters() const noexcept = 0;

protected:
    IWpsRecEncoder() = default;
};

/**
 * @brief 视频编码器。
 */
class IWpsRecVideoEncoder : public IWpsRecEncoder {
public:
    /**
     * @brief 取模态，固定为 video。
     * @return media::WpsRecMediaKind::Video。
     */
    [[nodiscard]] media::WpsRecMediaKind kind() const noexcept final
    {
        return media::WpsRecMediaKind::Video;
    }

    /**
     * @brief 打开编码器并完成参数协商。
     * @param[in] format 期望的输入帧格式。
     * @param[in] config 码率 / 质量 / 调优档。
     * @return 成功返回 Ok；参数非法返回 InvalidArgument；重复打开返回 AlreadyExists；
     *         实现不支持该格式返回 NotSupported（由上层降级换实现或换格式）。
     * @post 成功后 isOpen() == true 且 parameters() 自洽；失败时不改变对象状态。
     */
    virtual WpsRecStatus open(const media::WpsRecVideoFormat& format,
                              const WpsRecEncoderConfig& config) = 0;

    /**
     * @brief 编码一帧视频。
     * @param[in] frame 只读输入帧。
     * @param[in] sink  包出口，一帧可能产生 0..N 个包（B 帧与延迟需要缓冲）。
     * @return 返回 Ok 只代表"这一帧被接受"，不代表立即有包输出。
     */
    virtual WpsRecStatus encode(const media::WpsRecVideoFrame& frame, IWpsRecPacketSink& sink) = 0;
};

/**
 * @brief 音频编码器。
 */
class IWpsRecAudioEncoder : public IWpsRecEncoder {
public:
    /**
     * @brief 取模态，固定为 audio。
     * @return media::WpsRecMediaKind::Audio。
     */
    [[nodiscard]] media::WpsRecMediaKind kind() const noexcept final
    {
        return media::WpsRecMediaKind::Audio;
    }

    /**
     * @brief 打开编码器并完成参数协商。
     * @param[in] format 期望的输入格式（交错 PCM）。
     * @param[in] config 码率与调优参数。
     * @return 成功返回 Ok；参数非法返回 InvalidArgument；重复打开返回 AlreadyExists。
     */
    virtual WpsRecStatus open(const media::WpsRecAudioFormat& format,
                              const WpsRecEncoderConfig& config) = 0;

    /**
     * @brief 编码一段音频。
     * @param[in] frame 只读输入帧。
     * @param[in] sink  包出口，编码器可能按自身帧长重新切分，因此输入一段可能输出多包。
     * @return 返回 Ok 只代表"这一段被接受"。
     */
    virtual WpsRecStatus encode(const media::WpsRecAudioFrame& frame, IWpsRecPacketSink& sink) = 0;
};

} // namespace wpsrec::port
