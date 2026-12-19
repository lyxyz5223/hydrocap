#pragma once

/**
 * @file ihydrocapencoder.h
 * @brief 编码器抽象。
 *
 * 基接口只管"生命周期 + 身份"，具体模态的重载放在派生接口上：
 *   * 会话编排层可以统一持有 IHydrocapEncoder*（数组、工厂产物、遍历关闭）
 *   * 业务代码拿到 IHydrocapVideoEncoder& 时只看到 HydrocapVideoFrame，不需要 union/variant 分派
 *
 * 生命周期：
 *   closed --open(...)--> open --encode(...)*--> open --flush--> drained --close--> closed
 *   * 未 open 就 encode → FailedPrecondition（不许崩）
 *   * flush 冲刷延迟帧并**结束本次编码会话**：之后 encode 返回 FailedPrecondition，
 *     只能 close；flush 本身可重复调用（第二次起不再产出包，仍返回 Ok）
 *   * 会话状态用 isOpen() + isDrained() 两个查询表达：
 *     `isOpen() && !isDrained()` 才能继续 encode
 *   * 续录 / 分段必须新建一个编码器实例——延迟编码器（MediaFoundation 的 h264_mf 等）
 *     收到 EOS 后内部状态不可回滚，avcodec_flush_buffers() 也救不回来（见 docs/06 §3.3）
 *   * close 幂等，且析构函数必须等价于 close()
 */

#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocapaudioframe.h"
#include "hydrocap/media/hydrocapcodecparameters.h"
#include "hydrocap/media/hydrocapencodedpacket.h"
#include "hydrocap/media/hydrocapmediakind.h"
#include "hydrocap/media/hydrocapvideoframe.h"
#include "hydrocap/port/ihydrocapframesink.h"

#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

namespace hydrocap::port {

/**
 * @brief 视频编码后端的偏好。
 * @note 只影响视频编码器；音频编码器忽略它。
 * @note 这是**性能/可控性**选择，不是编码质量档：`Software` 打开快（几十毫秒），
 *       `Hardware` 每帧更快但初始化要 1~3 秒。显式选择的后端一个都打不开时
 *       报 `NotSupported`，不偷偷跨类回落——用户点明了要软件/硬件，静默换掉
 *       只会让"为什么还是这么慢/这么快"变成查不出的问题。`Auto` 才跨类兜底。
 */
enum class HydrocapEncoderPreference {
    Auto,     /**< 按目标负载自动选：30fps 软件优先，60fps 硬件优先。 */
    Software, /**< 只用软件后端（libx264 / libopenh264 / libx265）。 */
    Hardware, /**< 只用硬件后端（nvenc / qsv / amf / mf）。 */
};

/**
 * @brief 编码后端偏好的稳定名字。
 * @param[in] preference 枚举值。
 * @return "auto" / "software" / "hardware"。
 */
[[nodiscard]] constexpr const char* encoderPreferenceName(HydrocapEncoderPreference preference) noexcept
{
    switch (preference) {
    case HydrocapEncoderPreference::Software: return "software";
    case HydrocapEncoderPreference::Hardware: return "hardware";
    case HydrocapEncoderPreference::Auto: break;
    }
    return "auto";
}

/**
 * @brief 从文本解析编码后端偏好（大小写不敏感）。
 * @param[in]  text "auto" / "software" / "hardware"。
 * @param[out] preference 解析结果。
 * @return true 表示解析成功。
 */
inline bool parseEncoderPreference(std::string_view text, HydrocapEncoderPreference& preference) noexcept
{
    std::string lowered{text};
    for (char& character : lowered) {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }
    if (lowered == "auto") {
        preference = HydrocapEncoderPreference::Auto;
        return true;
    }
    if (lowered == "software") {
        preference = HydrocapEncoderPreference::Software;
        return true;
    }
    if (lowered == "hardware") {
        preference = HydrocapEncoderPreference::Hardware;
        return true;
    }
    return false;
}

/**
 * @brief 编码参数：码率 / 质量 / 调优档 / 后端偏好。
 */
struct HydrocapEncoderConfig {
    std::uint32_t bitrateKbps{0};  /**< 目标码率；0 表示让实现按分辨率与质量自选。 */
    int quality{0};                /**< 大于 0 走 CRF/CQ 质量模式，等于 0 走码率模式。 */
    std::string preset;            /**< "veryfast" 等调优档；空表示实现默认。 */
    bool zeroLatency{false};       /**< 关闭 B 帧、缩短 GOP，供实时录制使用。 */
    /**
     * @brief 后端偏好；音频编码器忽略它。
     * @note 默认 Auto 保持"30fps 软件优先、60fps 硬件优先"的快速启动策略。
     */
    HydrocapEncoderPreference preference{HydrocapEncoderPreference::Auto};
};

/**
 * @brief 编码器的共同祖先：生命周期与身份，不含任何具体帧类型。
 */
class IHydrocapEncoder {
public:
    virtual ~IHydrocapEncoder() = default;

    IHydrocapEncoder(const IHydrocapEncoder&) = delete;
    IHydrocapEncoder& operator=(const IHydrocapEncoder&) = delete;

    /**
     * @brief 取模态。
     * @return 视频或音频。
     */
    [[nodiscard]] virtual media::HydrocapMediaKind kind() const noexcept = 0;

    /**
     * @brief 取编码标识。
     * @return "h264" / "hevc" / "aac" 等；用于写容器与日志。
     */
    [[nodiscard]] virtual std::string_view codecId() const noexcept = 0;

    /**
     * @brief 判断是否仍持有已打开的编码器资源。
     * @return true 表示 open() 成功且尚未 close()。
     * @note 本函数**不代表"可以继续 encode"**：flush() 之后它仍返回 true（资源与参数集都还在），
     *       但 encode() 会返回 FailedPrecondition。要判断"能不能继续喂帧"，请由调用方自己
     *       记录是否调用过 flush()——本工程的生命周期里 flush 是收尾动作，不是中间动作。
     */
    [[nodiscard]] virtual bool isOpen() const noexcept = 0;

    /**
     * @brief 判断本次编码会话是否已被 flush 结束。
     * @return true 表示已 flush：资源仍持有，但 encode 会返回 FailedPrecondition。
     * @note 与 isOpen() 正交：`isOpen() && !isDrained()` 才是"还能继续喂帧"。
     *       未 open 或已 close 时返回 false。提供这个查询是为了让调用方不必靠
     *       "撞一次 FailedPrecondition" 来发现会话已结束。
     */
    [[nodiscard]] virtual bool isDrained() const noexcept = 0;

    /**
     * @brief 冲刷编码器内部缓冲，产生的包通过 sink 交出，并结束本次编码会话。
     * @param[in] sink 包出口。
     * @return 成功返回 Ok；未 open 返回 FailedPrecondition。
     * @post 会话结束但资源未释放：isOpen() == true、parameters() 仍可读；
     *       不再接受 encode（返回 FailedPrecondition），只能 close()，续录须新建实例。
     * @note 可重复调用：第二次起不产出包，仅返回 Ok。
     * @warning 这条"冲刷即结束"的语义来自实测约束，不是设计偏好：延迟编码器收到 EOS 后
     *          内部状态无法回滚，若接口承诺"flush 后可继续 encode"，实现只能撒谎。
     *          详见 docs/06-编码模块实现.md §3.3 与 §9。
     */
    virtual HydrocapStatus flush(IHydrocapPacketSink& sink) = 0;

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
    [[nodiscard]] virtual const media::HydrocapCodecParameters& parameters() const noexcept = 0;

protected:
    IHydrocapEncoder() = default;
};

/**
 * @brief 视频编码器。
 */
class IHydrocapVideoEncoder : public IHydrocapEncoder {
public:
    /**
     * @brief 取模态，固定为 video。
     * @return media::HydrocapMediaKind::Video。
     */
    [[nodiscard]] media::HydrocapMediaKind kind() const noexcept final
    {
        return media::HydrocapMediaKind::Video;
    }

    /**
     * @brief 打开编码器并完成参数协商。
     * @param[in] format 期望的输入帧格式。
     * @param[in] config 码率 / 质量 / 调优档。
     * @return 成功返回 Ok；参数非法返回 InvalidArgument；重复打开返回 AlreadyExists；
     *         实现不支持该格式返回 NotSupported（由上层降级换实现或换格式）。
     * @post 成功后 isOpen() == true 且 parameters() 自洽；失败时不改变对象状态。
     */
    virtual HydrocapStatus open(const media::HydrocapVideoFormat& format,
                              const HydrocapEncoderConfig& config) = 0;

    /**
     * @brief 编码一帧视频。
     * @param[in] frame 只读输入帧。
     * @param[in] sink  包出口，一帧可能产生 0..N 个包（B 帧与延迟需要缓冲）。
     * @return 返回 Ok 只代表"这一帧被接受"，不代表立即有包输出。
     */
    virtual HydrocapStatus encode(const media::HydrocapVideoFrame& frame, IHydrocapPacketSink& sink) = 0;
};

/**
 * @brief 音频编码器。
 */
class IHydrocapAudioEncoder : public IHydrocapEncoder {
public:
    /**
     * @brief 取模态，固定为 audio。
     * @return media::HydrocapMediaKind::Audio。
     */
    [[nodiscard]] media::HydrocapMediaKind kind() const noexcept final
    {
        return media::HydrocapMediaKind::Audio;
    }

    /**
     * @brief 打开编码器并完成参数协商。
     * @param[in] format 期望的输入格式（交错 PCM）。
     * @param[in] config 码率与调优参数。
     * @return 成功返回 Ok；参数非法返回 InvalidArgument；重复打开返回 AlreadyExists。
     */
    virtual HydrocapStatus open(const media::HydrocapAudioFormat& format,
                              const HydrocapEncoderConfig& config) = 0;

    /**
     * @brief 编码一段音频。
     * @param[in] frame 只读输入帧。
     * @param[in] sink  包出口，编码器可能按自身帧长重新切分，因此输入一段可能输出多包。
     * @return 返回 Ok 只代表"这一段被接受"。
     */
    virtual HydrocapStatus encode(const media::HydrocapAudioFrame& frame, IHydrocapPacketSink& sink) = 0;
};

} // namespace hydrocap::port
