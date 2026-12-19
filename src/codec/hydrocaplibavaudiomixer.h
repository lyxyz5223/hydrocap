#pragma once

/**
 * @file hydrocaplibavaudiomixer.h
 * @brief 多路音频混音处理器（麦克风 + 系统回环 + 额外来源，任意 N 路）。
 *
 * 解决的问题（FR-B3-3）：两路音频来自同一张声卡的两个端点，共享硬件时钟，但**各自
 * 从自己的 0 起算 pts**。先启动的那一路从它启动的那一刻计时，后启动的那一路晚几十到
 * 几百毫秒才开始计时。直接逐样本相加会把这几十毫秒变成恒定的错位，听感上是"两个声音"。
 *
 * 做法：混音器内部维护**一条**样本时间轴。每一路在这条轴上的起点 =
 * `(本路启动时刻 - 最早那一路的启动时刻) + (本路首块 pts - 时间轴原点)`，
 * 只对重叠区间相加。两个启动时刻由 `setInputStartTimes()` 补进来（会话层先 start()
 * 采集源才知道），**时刻没到齐之前混音器只攒数据、不定位、不输出**。
 *
 * 注意：光靠 pts 是**对不齐**的。两路 pts 都从各自的第一块起算、每次 start 归零，
 * 首块 pts 恒为 0，相减恒为 0——"后到的那一路自然被平移"这个说法要求两路 pts 同源，
 * 而前提并不成立。启动时刻必须由外部给，这是这套对齐算法唯一的信息来源。
 *
 * 为什么对齐放在混音器里、不放在会话层：对齐是混音语义的一部分。会话层若也要算一遍
 * "第几路挪多少"，这份算术就有两处实现，一处改了另一处不变时不会报错，只会让音画慢慢
 * 错开。会话层因此只负责"把两路源接到混音器上"，不碰任何样本算术。
 *
 * 输出格式固定 48 kHz / 立体声 / s16：
 *   * 与 FR-B3-5 的默认值一致，编码器与流描述、码率、测试期望值全部可以写死；
 *   * 若取"第一路的设备格式"，输出就取决于哪一路先 prepare 成功——把不确定性引进
 *     最不该有不确定性的地方。多一道重采样的代价换输出恒定，这个交换是划算的。
 *
 * 线程契约：两路采集线程会并发调 `process()`，内部用一把锁串行化。与单路处理器
 * （`HydrocapLibavScaler`，只在一条线程上跑）不同，这里**必须**自带锁。
 */

#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocapaudioformat.h"
#include "hydrocap/media/hydrocapaudioframe.h"
#include "hydrocap/port/ihydrocapmediaprocessor.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

struct SwrContext;

namespace hydrocap::codec {

/**
 * @brief 混音器输出格式：固定 48 kHz / 立体声 / s16。
 * @return 常量格式。
 * @note 单独暴露成函数而不是散在实现里：会话层要按它开编码器，测试要按它断言。
 */
[[nodiscard]] media::HydrocapAudioFormat mixedAudioFormat() noexcept;

/**
 * @brief 多路混音处理器（N 路，构造时由 inputs 的长度决定）。
 * @note 输入各路格式可以不同（44.1k 单声道 / 48k 立体声都行），内部统一重采样到
 *       `mixedAudioFormat()`。混音在 float 域做，最后限幅回 s16，避免 16 位整数相加溢出。
 */
class HydrocapLibavAudioMixer final : public port::IHydrocapAudioProcessor {
public:
    /**
     * @brief 构造。
     * @param[in] inputs 每路的增益与标签；路数由本向量的长度决定（允许 0 路，仅供
     *                   outputFormat 等不碰混合路径的调用使用）。
     */
    explicit HydrocapLibavAudioMixer(std::vector<port::HydrocapMixerInput> inputs);

    ~HydrocapLibavAudioMixer() override;

    HydrocapLibavAudioMixer(const HydrocapLibavAudioMixer&) = delete;
    HydrocapLibavAudioMixer& operator=(const HydrocapLibavAudioMixer&) = delete;

    /**
     * @brief 处理器名。
     * @return "mix"。
     */
    [[nodiscard]] std::string_view name() const noexcept override { return "mix"; }

    /**
     * @brief 混入一路数据并输出混合结果。
     * @param[in]  in  该路的一段 PCM。
     * @param[out] out 输出出口；本次没有可输出的完整样本时不调用它。
     * @return 成功返回 Ok；路数用尽返回 FailedPrecondition；重采样失败返回 EncodeFailed。
     * @note 哪一路进来都走这里，靠线程自带的"路号"区分——见 `setCurrentInput()` 的说明。
     */
    HydrocapStatus process(const media::HydrocapAudioFrame& in,
                         port::IHydrocapAudioFrameSink& out) override;

    /**
     * @brief 预判输出格式。
     * @param[in] in 输入格式。
     * @return 恒为 `mixedAudioFormat()`。
     */
    [[nodiscard]] media::HydrocapAudioFormat outputFormat(
        const media::HydrocapAudioFormat& in) const override;

    /**
     * @brief 指定当前调用属于哪一路。
     * @param[in] index 路号，0 ~ 路数-1；越界夹到最后一 路，0 路时忽略。
     * @note `IHydrocapAudioProcessor::process()` 没有路号参数，而会话层给每路接了一个
     *       独立的 sink。这两个 sink 在调 process 之前各自声明自己是第几路，
     *       混音器据此选增益与时间轴。**不能用线程 id 反查**：WASAPI 每路一条线程，
     *       但测试里两路可能来自同一线程，那时就无法区分了。
     */
    void setCurrentInput(std::size_t index) noexcept override;

    /**
     * @brief 补充每路的启动时刻（单调时钟，纳秒）。
     * @param[in] startTimesNs 第 0..n-1 路的启动时刻；长度不足的按原值保留。
     * @note 构造时还没有这些值：会话层必须先 start() 采集源才知道"它几点真的开始出数据"。
     *       所以对齐所需的物理时刻由这里后补，而 `HydrocapMixerInput::startedAtNs`
     *       只是构造时的默认值（0），**不算"已声明"**。
     * @note 不要求"首块之前调用"。会话层做不到：start() 里采集线程就开始交付，
     *       第二路尤其如此（WASAPI 回环通常带预缓冲包），补时刻必然在其后。
     *       所以本类的做法是——时刻到齐之前**只攒数据、不定位、不输出**；
     *       它到达之后，下一次 process() 按新时刻统一定位，攒下的数据一起放行。
     *       因此不存在"第一块把 cursor 定死、之后补时刻不生效"这回事。
     * @note **它会生效只限于"还没定位"的输入**：已定位是粘性的，所以第二次调用
     *       不会重新对齐。要在段间重新对齐（分段录制），先 `resetForResume()`
     *       清掉定位状态，再调本方法给新时刻。当前会话层不会调两次，但接口没限制，
     *       接线的人容易踩。
     */
    void setInputStartTimes(const std::vector<std::int64_t>& startTimesNs) override;

    /**
     * @brief 暂停恢复后清空时间轴状态，让下一次 start 的 pts 重新从 0 对起。
     * @note 采集源每次 start() 都从 pts 0 重算，而本类已经推进到暂停点。不重置的话
     *       恢复后 ready 永远 <= emitted：一路的 available 冻在暂停点，
     *       min(各路) 上不去，**一个样本都不再输出**，且不报任何错。
     */
    void resetForResume() override;

    /**
     * @brief 结束**当前这一段**：把 pending 里不足一块的尾巴交出去。
     * @param[out] out 输出出口。
     * @note 调用方是 `stop()` **和** `pause()`——两处都是"这一段到此为止"，
     *       不是"整场录制结束"。暂停之后 resume 会接着录下一段。
     * @note 不交出去就是丢掉——混音模式下音频会比视频短最多一个块周期（约 10 ms），
     *       重采样时还要多一点 swr 内部延迟；暂停点也一样丢。
     * @note 与 `process()` 的唯一差别是输出上限取各路里**较丰**的那个：这一段已经结束，
     *       在本次调用的时刻不会再有数据补齐其余路，取 min 就永远停在较贫的那一路、
     *       剩下的全是丢弃。缺席的路按静音补齐。
     *       注意这只对**本次调用**成立：调用返回后采集源若还活着并继续交帧，
     *       那部分就是下一段的内容。
     * @note 按普通块大小分段交出去，不把整段塞进一个音频帧——某一路"很慢但不是零"
     *       时 pending 可能攒出十几秒。
     */
    HydrocapStatus flush(port::IHydrocapAudioFrameSink& out) override;

private:
    struct InputState;
    struct Impl;

    std::unique_ptr<Impl> m_impl;
};

} // namespace hydrocap::codec
