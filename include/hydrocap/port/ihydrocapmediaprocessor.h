#pragma once

/**
 * @file ihydrocapmediaprocessor.h
 * @brief 帧级处理器（滤镜）抽象：缩放、水印、混音、静音检测都属于它。
 * @note 处理器只做"一帧进、一帧出"，不持有编码器，也不碰封装器。会话层可以随意插拔：
 *       source → [processor...] → encoder → muxer。
 */

#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocapaudioformat.h"
#include "hydrocap/media/hydrocapvideoformat.h"
#include "hydrocap/port/ihydrocapframesink.h"

#include <string_view>
#include <vector>

namespace hydrocap::port {

/**
 * @brief 一路混音输入。
 * @note 放在这里而不是某个适配层：工厂接口要用它，而接口层不许引用适配层的头。
 */
struct HydrocapMixerInput {
    double gain{1.0};         /**< 线性增益，1.0 为原样；0.0 表示静音但仍占位。 */
    std::string_view label{}; /**< 标签，只用于日志。 */

    /**
     * @brief 本路采集源真正开始出数据的时刻（单调时钟，纳秒，任意起点）。
     * @note **必须由调用方填**，而且两路要用同一把时钟。
     *
     * 为什么不能只靠帧上的 pts：采集源的 pts 是"从本路第一块起算的采样数换算"，
     * 每次 start 都从 0 开始，**不含任何物理时刻**。两路各自从 0 起算时，
     * 混音器拿两路 pts 相减恒为 0——等于完全没对齐。而第二路实际比第一路晚启动
     * （设备预缓冲 + 首帧编码，几十毫秒），这段差会原样变成两路声音的恒定错位。
     *
     * 所以对齐需要"物理时刻"这个额外信息：混音器用 `startedAtNs - 最早的那一路`
     * 作为该路的初始 cursor，再用帧 pts 在其上累加。
     * @note 全部填 0（默认）时退化成"只按帧 pts 对齐"，即旧行为。
     */
    std::int64_t startedAtNs{0};
};

/**
 * @brief 视频帧处理器。
 */
class IHydrocapVideoProcessor {
public:
    virtual ~IHydrocapVideoProcessor() = default;

    IHydrocapVideoProcessor(const IHydrocapVideoProcessor&) = delete;
    IHydrocapVideoProcessor& operator=(const IHydrocapVideoProcessor&) = delete;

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
    virtual HydrocapStatus process(const media::HydrocapVideoFrame& in, IHydrocapVideoFrameSink& out) = 0;

    /**
     * @brief 预判输出格式。
     * @param[in] in 输入格式。
     * @return 处理后格式，例如缩放后的分辨率；不改变格式时原样返回。
     * @note 供上游决定是否需要重新配置编码器，避免"跑起来才发现尺寸变了"。
     */
    [[nodiscard]] virtual media::HydrocapVideoFormat outputFormat(
        const media::HydrocapVideoFormat& in) const = 0;

protected:
    IHydrocapVideoProcessor() = default;
};

/**
 * @brief 音频帧处理器。
 */
class IHydrocapAudioProcessor {
public:
    virtual ~IHydrocapAudioProcessor() = default;

    IHydrocapAudioProcessor(const IHydrocapAudioProcessor&) = delete;
    IHydrocapAudioProcessor& operator=(const IHydrocapAudioProcessor&) = delete;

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
    virtual HydrocapStatus process(const media::HydrocapAudioFrame& in, IHydrocapAudioFrameSink& out) = 0;

    /**
     * @brief 声明本次 `process()` 属于第几路输入。
     * @param[in] index 路号，0 起。
     * @note 多路处理器（混音）需要它来区分增益与时间轴。单路处理器忽略即可。
     * @note 为什么不在 `process()` 上加参数：单路处理器（重采样、增益）没有"第几路"
     *       的概念，给它们也加一个用不上的参数，等于让所有实现替多路买单。
     *       多路处理器的调用方必须在每次 `process()` 之前声明一次——它是一条"调用约定"，
     *       不声明就按上一路算。
     * @note 用"显式声明"而不是"按线程 id 反查"：真实采集里每路一条线程，但测试里
     *       两路可能来自同一线程，那时反查就分不清了。
     */
    virtual void setCurrentInput(std::size_t /*index*/) noexcept {}

    /**
     * @brief 补充每路输入开始出数据的物理时刻（单调时钟，纳秒）。
     * @param[in] startTimesNs 第 0..n-1 路的时刻。
     * @note 单路处理器忽略即可。多路处理器要用它做"跨路对齐"——帧上的 pts 只描述
     *       "本路内部过了多久"，不含"从哪个物理时刻开始"，光靠 pts 无法消掉启动差。
     * @note 应当尽早调用，但它**不是**可以依赖的前提。接口只声明"应当"，是因为调用方
     *       未必做得到：真实会话层必须 `start()` 采集源之后才知道真实时刻，而采集线程
     *       在 `start()` 里就可能开始交付，第二路尤其如此（WASAPI 回环通常带预缓冲包）。
     *       所以实现方**不能**假定"首块之前一定收到过它"：没收到时时定位所需的信息
     *       不完整，实现应当先攒数据、不定位也不输出，等它到达再统一定位放行。
     *       把数据按"未就绪"状态混出去，事后再补时刻是修不回来的（那一段已经进了编码器）。
     */
    virtual void setInputStartTimes(const std::vector<std::int64_t>& /*startTimesNs*/) {}

    /**
     * @brief 暂停恢复后重整内部时间轴状态。
     * @note 单路处理器忽略即可（默认空实现）：它们不保留跨帧的时间轴位置。
     * @note 多路处理器**必须**覆写。理由：采集源每次 `start()` 都从 pts 0 重新计数
     *       （暂停恢复会重新 start），而多路处理器已经推进到暂停点了。不重置的话，
     *       恢复后收到的 pts 从 0 开始、内部游标却停在暂停点，两边永远对不上——
     *       表现为"恢复之后再也不输出任何数据"，而且不报错。
     *       覆写方应当清空定位状态与暂存数据，并把"启动时刻已声明"也置回未声明，
     *       等 `setInputStartTimes()` 重新给一次。
     */
    virtual void resetForResume() {}

    /**
     * @brief 收尾：把内部还攒着的、不足一块的数据交出去。
     * @param[out] out 输出出口。
     * @note 单路处理器忽略即可（默认空实现）：它们收到多少就交多少，没有内部暂存。
     * @note 多路处理器**应当**覆写。混音器要等两路都到齐才拼一块，收尾时 pending 里
     *       总会剩下不足一块的尾巴；不交出去就是丢掉——表现为混音模式下音频比视频短
     *       最多一个块周期（约 10 ms），重采样时还要多一点 swr 内部延迟。
     * @note 调用时机：采集源已全部停止、编码器 flush **之前**。此刻不会再有新帧进来，
     *       所以剩下的一律当作"这一段已经结束"处理（缺的那一路按静音补齐）。
     */
    virtual HydrocapStatus flush(IHydrocapAudioFrameSink& /*out*/) { return HydrocapStatus{}; }

    /**
     * @brief 预判输出格式。
     * @param[in] in 输入格式。
     * @return 处理后格式，例如重采样后的采样率。
     */
    [[nodiscard]] virtual media::HydrocapAudioFormat outputFormat(
        const media::HydrocapAudioFormat& in) const = 0;

protected:
    IHydrocapAudioProcessor() = default;
};

} // namespace hydrocap::port
