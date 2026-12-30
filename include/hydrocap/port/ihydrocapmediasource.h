#pragma once

/**
 * @file ihydrocapmediasource.h
 * @brief 采集源抽象（视频 / 音频）。
 *
 * 生命周期（所有模态一致）：
 *   running() == false --start(sink)--> true --stop()--> false
 *   * start 在已运行状态调用 → FailedPrecondition
 *   * stop 在未运行状态调用 → Ok（幂等）
 *   * 源保证在 stop() 返回之后不会再回调 sink
 *   * 源自己决定采样节奏；接口不提供"取下一帧"，避免调用方被迫写调度循环
 *
 * 可选准备阶段：
 *   prepare() 只协商参数、不推帧、不点亮 running()。调用方若要在 start() 之前就拿到
 *   真实格式（例如先按格式打开编码器、再开始采集），必须先调用它。默认实现返回 Ok，
 *   给"构造时格式就已确定"的源用。
 */

#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocapaudioformat.h"
#include "hydrocap/media/hydrocapmediakind.h"
#include "hydrocap/media/hydrocapvideoformat.h"
#include "hydrocap/port/ihydrocapframesink.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace hydrocap::port {

/**
 * @brief 视频采集源的能力声明。
 * @note 调用方**先读能力再决定参数**，而不是先尝试、失败后再猜。
 */
struct HydrocapVideoSourceCaps {
    bool supportsRegion{false};        /**< 是否支持只抓一块矩形。 */
    bool supportsCursorToggle{false};  /**< 是否能在画面里带/不带鼠标指针。 */
    std::int32_t maxFps{60};           /**< 该源能稳定输出的最高帧率。 */
    bool hardwareAccelerated{false};   /**< 是否走 GPU 抓屏（DDA / WGC）。 */
};

/**
 * @brief 音频采集源的能力声明。
 */
struct HydrocapAudioSourceCaps {
    bool isLoopback{false};               /**< true 表示录系统回放（扬声器）而非输入设备。 */
    std::int32_t nativeSampleRate{48000}; /**< 设备原生采样率，重采样前用它决策。 */
    std::uint16_t nativeChannels{2};      /**< 设备原生通道数。 */
    bool exclusiveModeRequired{false};    /**< 是否必须独占设备（会抢走其它程序的音频）。 */
};

/**
 * @brief 所有采集源的共同祖先：只暴露"我是谁、我在不在跑、怎么停"。
 * @note 会话层用 IHydrocapMediaSource& 统一持有两路源，遍历关闭时不需要知道模态。
 */
class IHydrocapMediaSource {
public:
    virtual ~IHydrocapMediaSource() = default;

    IHydrocapMediaSource(const IHydrocapMediaSource&) = delete;
    IHydrocapMediaSource& operator=(const IHydrocapMediaSource&) = delete;

    /**
     * @brief 取模态。
     * @return 视频或音频。
     * @note 在基接口上就能拿到，避免 dynamic_cast 或额外的枚举参数。
     */
    [[nodiscard]] virtual media::HydrocapMediaKind kind() const noexcept = 0;

    /**
     * @brief 取后端稳定标识。
     * @return 例如 "ddi:monitor:0"、"wasapi:loopback:default"；用于日志与配置回填。
     */
    [[nodiscard]] virtual std::string_view sourceId() const noexcept = 0;

    /**
     * @brief 判断是否正在采集。
     * @return true 表示已 start 且尚未 stop。
     */
    [[nodiscard]] virtual bool running() const noexcept = 0;

    /**
     * @brief 停止采集，并等待内部回调线程退出。
     * @return 成功返回 Ok；在未运行状态调用也返回 Ok（幂等）。
     * @post 返回后 sink 不再被触碰，调用方可以安全销毁 sink。
     */
    virtual HydrocapStatus stop() = 0;

    /**
     * @brief 协商并确定源的实际参数，但不开始采集。
     * @return 成功返回 Ok；设备不可用返回 DeviceUnavailable / DeviceBusy / PermissionDenied，
     *         设备格式不受支持返回 NotSupported。
     * @post 成功之后 format() 与 capabilities() 已反映真实参数；running() 仍为 false，
     *       且不会产生任何帧回调。
     * @note 幂等：已准备或已在采集时再次调用返回 Ok，不会重复占用设备。
     * @note 存在的理由：编码器与封装器的流描述必须在采集线程开始推帧之前定下来，
     *       而真实设备的格式往往只有打开设备之后才知道。没有这一步，调用方只能拿
     *       format() 的默认值去开编码器，与设备真实格式不符时第一块音频就会被拒。
     * @note 默认实现返回 Ok，适用于"构造时格式就固定"的源；这类源不调用 prepare()
     *       也能在 start() 之后读到正确格式，但需要"先开编码器后 start"的调用方
     *       仍应统一走 prepare()，以保证两种源的行为一致。
     */
    [[nodiscard]] virtual HydrocapStatus prepare() { return HydrocapStatus{}; }

    /**
     * @brief 取采集线程里发生的第一个异步错误。
     * @return 错误状态；没有错误（含从未启动、实现不区分异步错误）时返回 Ok。
     * @note **必须**在 stop() 返回之后调用才有意义：采集线程在 stop() 之前随时可能改写它。
     * @note 存在的理由：stop() 恒为 Ok（接口要求的幂等语义），设备中途失效这类错误又没有
     *       "一帧"可以搭载，若接口上不给读数，会话层就永远看不到它——录制会带着截断的音轨
     *       正常收尾，产物还被当成成功。默认实现返回 Ok，是给"没有异步失败的实现"用的，
     *       不是给真实后端偷懒用的。
     */
    [[nodiscard]] virtual HydrocapStatus lastError() const { return HydrocapStatus{}; }

    /**
     * @brief 本次 start() 之后累计交付的计数。
     * @return 已交付的计数；实现不统计时返回 -1（未知）。
     * @note **单位按模态不同，不能混用**：
     *       * 视频源返回**帧数**（一帧就是一个采样时刻）；
     *       * 音频源返回**采样帧数**（每声道；48 kHz 下 1 秒是 48000）。
     *       会话层只用它判 `== 0`（有没有在供数），所以现在无害；
     *       但**拿它算时长或算块数的人必须按模态换算**，否则音频会差三个数量级。
     * @note **必须**在 stop() 返回之后调用：线程还在跑时读数没有确定含义。
     * @note 存在的理由：会话层要判断"这一路到底有没有在供数"。它不能靠"混音输出为零"
     *       （录制太短时本来就凑不齐一块），也不能靠墙钟时长（`start()` 自身耗时会被算进
     *       去，而真实设备在 start() 返回之后才出首包）。只有问采集源"你交过几帧"才准确。
     * @note 默认返回 -1 而不是 0：0 是"确实一帧没交"这个**有意义的结论**，
     *       不能拿它表示"实现没统计"，否则不统计的实现会被误判成设备故障。
     */
    [[nodiscard]] virtual std::int64_t emittedFrames() const noexcept { return -1; }

    /**
     * @brief 因为跟不上节拍而没能产出的帧数（仅视频源有意义）。
     * @return 累计数；实现不统计时返回 -1。
     *
     * @note 这一个数字回答"为什么帧率不够"——它只算**采集侧**自己没抓上来的帧，
     *       不含下游拒收、也不含编码队列满丢弃（那些是另一回事，见下）。
     *       用户报"设置 60 实际只有 50"时，先看它：
     *         * 它非零 → 采集循环本身没跑满，节拍等待或抓屏耗时超了帧间隔；
     *         * 它是零 → 采集在按节拍产帧，掉帧发生在这之后。
     *
     * @note `emitted + skipped` 约等于"按节拍本该产出的帧数"。两者都是采集侧口径，
     *       与 `HydrocapRecordingStats::frameCount`（真正写进文件的包数）不是一个概念，
     *       不要把三个数混着比。
     *
     * @note 与 emittedFrames 一样，必须 stop() 之后读才有确定含义。
     */
    [[nodiscard]] virtual std::int64_t skippedFrames() const noexcept { return -1; }

    /**
     * @brief 注册运行期非致命告警回调（例如设备热拔出后切换静音兜底）。
     * @param[in] callback 告警回调；传空对象清除。
     * @note 默认实现什么都不做；仅支持降级恢复的采集源会触发它。
     */
    virtual void setWarningCallback(std::function<void(const HydrocapStatus&)> /*callback*/) {}

protected:
    IHydrocapMediaSource() = default;
};

/**
 * @brief 视频采集源。
 */
class IHydrocapVideoSource : public IHydrocapMediaSource {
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
     * @brief 开始采集，帧将异步推给 sink。
     * @param[in] sink 下游出口，调用方必须保证其生命周期覆盖运行期间。
     * @return 成功返回 Ok；已运行时返回 FailedPrecondition；设备不可用返回
     *         DeviceUnavailable / PermissionDenied。
     * @post 成功后可反复收到 onVideoFrame 回调，直到 stop() 返回。
     */
    virtual HydrocapStatus start(IHydrocapVideoFrameSink& sink) = 0;

    /**
     * @brief 取实际生效的帧格式。
     * @return 采集端协商后的格式；prepare() 或 start() 成功之后即可读，
     *         两者都未成功时返回默认值。
     * @note 调用方应先用 capabilities() 判断能力，再决定是否要求重配。
     */
    [[nodiscard]] virtual media::HydrocapVideoFormat format() const = 0;

    /**
     * @brief 取能力声明。
     * @return 能力结构，可在 start 之前调用。
     */
    [[nodiscard]] virtual HydrocapVideoSourceCaps capabilities() const noexcept = 0;

    /**
     * @brief start() 里"等到能出第一帧"花掉的时间。
     * @return 纳秒；没有预热成本的实现在 start() 之前或未 start 时返回 0。
     * @note 首帧的内容出现在 start() 之后这么久的时刻，所以实现必须把它算进帧的 pts
     *       （本工程的桌面源把这段加在每一帧上，首帧 pts 因此不是 0）。调用方**不要**
     *       再把它加进音画偏移：那是双重补偿，画面会比声音晚一个预热时长。
     *       这个查询留给诊断与需要解释首帧起点的人（例如日志、统计）。
     */
    [[nodiscard]] virtual std::int64_t startupDelayNs() const noexcept { return 0; }
};

/**
 * @brief 音频采集源。
 */
class IHydrocapAudioSource : public IHydrocapMediaSource {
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
     * @brief 开始采集，音频块将异步推给 sink。
     * @param[in] sink 下游出口，生命周期必须覆盖运行期间。
     * @return 成功返回 Ok；已运行时返回 FailedPrecondition；设备被独占返回 DeviceBusy。
     */
    virtual HydrocapStatus start(IHydrocapAudioFrameSink& sink) = 0;

    /**
     * @brief 取实际生效的音频格式。
     * @return 采集端协商后的格式；prepare() 或 start() 成功之后即可读，
     *         两者都未成功时返回默认值（48 kHz / 立体声 / s16）。
     */
    [[nodiscard]] virtual media::HydrocapAudioFormat format() const = 0;

    /**
     * @brief 取能力声明。
     * @return 能力结构，可在 start 之前调用。
     */
    [[nodiscard]] virtual HydrocapAudioSourceCaps capabilities() const noexcept = 0;
};

} // namespace hydrocap::port
