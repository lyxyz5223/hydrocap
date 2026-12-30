#pragma once

/**
 * @file hydrocapwasapiaudiosource.h
 * @brief WASAPI 音频采集源（共享模式，麦克风与系统回环共用一套实现）。
 *
 * 只做五件事：提前协商设备格式、打开设备、把设备缓冲里的 PCM 拷成自己的帧、
 * 按采样数推进 pts、管住 start/stop 的线程边界。重采样、编码、混音都不在这里——
 * 设备给什么格式就报什么格式，格式不符由编码器一侧处理（与视频侧"按源的真实格式开会编码器"
 * 是同一条约定）。唯一例外是**24 位打包**（wBitsPerSample=24、nBlockAlign=3×通道）：
 * 管线里没有能消费它的样本格式，源在读格式时就拒绝（NotSupported，错误里带设备真实位深），
 * 而不是把它当成一个"源支持"的格式报上去——那样失败会挪到下游，要么建流时整场录制失败，
 * 要么录制中每一块都被编码器以"格式与 open() 不符"拒掉，两种都比这里拒绝更难解释。
 *
 * 线程约定：
 *   * 所有 COM 对象都在创建它的线程内使用与释放（采集线程，或 prepare() 的临时线程）。
 *     IAudioClient 是套间绑定的，在 A 线程打开、B 线程使用会失败（或更糟，静默返回空数据）。
 *   * prepare() 在一条**临时线程**里做一次"打开设备 → 读混音格式 → 立刻关闭"，
 *     线程结束才交出结果；线程内部同样遵守"COM 对象不跨线程"这条约束。
 *   * start() 会等采集线程报告"设备已就绪或失败"再返回，所以 start() 返回 Ok 就意味着
 *     format() 已经可用，不会出现"启动成功但格式还是默认值"的窗口。
 *   * stop() 返回后不会再有 onAudioFrame。
 */

#include "hydrocap/media/hydrocapaudioformat.h"
#include "hydrocap/port/ihydrocapmediasource.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace hydrocap::capture {

/**
 * @brief 采集源的构造参数。
 */
struct HydrocapWasapiSourceOptions {
    std::string sourceId{"wasapi:default"}; /**< 稳定标识，写进日志与配置回填。 */
    std::string deviceId;                   /**< 设备 id；空表示该方向的默认设备。 */
    bool loopback{false};                   /**< true 录系统回放（扬声器），false 录麦克风。 */
    std::uint32_t loopbackProcessId{0};
    std::string loopbackProcessPath;
    bool recoverOnDeviceLoss{true};         /**< true 表示设备热拔出时静音兜底并尝试后台重连。 */
};

/**
 * @brief 计算 WASAPI 时间轴缺口需要补齐的静音采样帧数。
 * @param[in] emittedFrames 已交付给下游的累计采样帧数。
 * @param[in] observedNs    自首包以来经过的挂钟/QPC 纳秒数。
 * @param[in] sampleRate    采样率（Hz）。
 * @param[in] thresholdNs   触发补零的最小漂移阈值（默认 20 ms）。
 * @return 需要补齐的静音采样帧数；低于阈值或参数无效时返回 0。
 */
[[nodiscard]] std::int64_t computeWasapiGapFrames(
    std::int64_t emittedFrames,
    std::int64_t observedNs,
    std::int32_t sampleRate,
    std::int64_t thresholdNs = 20'000'000LL) noexcept;

/**
 * @brief WASAPI 采集源。
 */
class HydrocapWasapiAudioSource final : public port::IHydrocapAudioSource {
public:
    /**
     * @brief 构造采集源（不占用设备，设备在 start() 时才被打开）。
     * @param[in] options 设备选择与回环开关。
     */
    explicit HydrocapWasapiAudioSource(HydrocapWasapiSourceOptions options);

    ~HydrocapWasapiAudioSource() override;

    HydrocapWasapiAudioSource(const HydrocapWasapiAudioSource&) = delete;
    HydrocapWasapiAudioSource& operator=(const HydrocapWasapiAudioSource&) = delete;

    /**
     * @brief 打开设备并开始采集。
     * @param[in] sink 下游出口，生命周期必须覆盖运行期间。
     * @return 成功返回 Ok；已在运行返回 FailedPrecondition；设备被独占返回 DeviceBusy；
     *         找不到设备返回 DeviceUnavailable；混音格式不支持返回 NotSupported。
     * @post 成功返回时 format() 已可读、running() 已是 true，二者都不存在"启动成功但状态还没跟上"的窗口。
     * @note 会同步阻塞到设备打开完成（COM 激活 + Initialize + Start），正常是毫秒级；
     *       音频服务异常或驱动挂起时可能到秒级，甚至不返回。调用方不要把它当非阻塞调用
     *       放在 UI 线程或等不起的实时线程上。
     */
    HydrocapStatus start(port::IHydrocapAudioFrameSink& sink) override;

    /**
     * @brief 只协商设备格式，不开始采集。
     * @return 成功返回 Ok；找不到设备返回 DeviceUnavailable / InvalidArgument；
     *         设备被独占返回 DeviceBusy；混音格式不支持返回 NotSupported。
     * @post 成功之后 format() 与 capabilities() 已反映设备真实参数，running() 仍为 false，
     *       且不会产生任何帧回调。
     * @note 幂等：已准备过（或已在采集）时直接返回 Ok，不再碰设备。
     * @note 实现方式：在临时线程里打开设备、读混音格式、立刻关闭。设备共享模式允许
     *       这样试开，代价是一次额外的设备打开（毫秒级）。
     * @note 若 prepare() 与 start() 之间设备格式发生变化，start() 会返回 NotSupported
     *       而不是静默按新格式采集——封装器的流描述是按 prepare() 报出的格式写好的。
     * @note 同步阻塞，不要在 UI 线程或等不起的实时线程上调用。
     */
    HydrocapStatus prepare() override;

    /**
     * @brief 停止采集并等待线程退出。
     * @return 恒为 Ok（幂等）；采集线程里的失败通过 lastError() 取。
     * @post 返回后 sink 不再被触碰。
     */
    HydrocapStatus stop() override;

    /**
     * @brief 取实际生效的音频格式。
     * @return prepare() 或 start() 成功之后是设备混音格式；两者都未成功时返回默认值
     *         （48 kHz / 立体声 / s16）。
     */
    [[nodiscard]] media::HydrocapAudioFormat format() const override;

    /**
     * @brief 取能力声明。
     * @return 回环标志与设备原生采样率/通道数；prepare() 或 start() 成功之后采样率与
     *         通道数是设备真实值，之前是默认值（48 kHz / 立体声），回环标志始终是
     *         构造参数的取值。
     * @note 不加锁，任意线程可调。
     */
    [[nodiscard]] port::HydrocapAudioSourceCaps capabilities() const noexcept override;

    /**
     * @brief 取后端稳定标识。
     * @return 构造时传入的 sourceId。
     */
    [[nodiscard]] std::string_view sourceId() const noexcept override;

    /**
     * @brief 判断是否正在采集。
     * @return true 表示已 start 且线程尚未退出。
     */
    [[nodiscard]] bool running() const noexcept override;

    /**
     * @brief 已交付给 sink 的采样帧数（每声道）。
     * @return 累计帧数；不是"块数"。每次 start 从 0 重新计数，与 pts 同一起点。
     * @note 会话层靠它判断"这一路到底有没有在供数"（见 IHydrocapMediaSource::emittedFrames）。
     */
    [[nodiscard]] std::int64_t emittedFrames() const noexcept override;

    /**
     * @brief 采集线程遇到的最后一个错误。
     * @return 错误状态；没有错误时返回 Ok。
     * @note 采集线程不能把错误穿回调用方（那时 start() 早就返回了），只能记在这里。
     */
    [[nodiscard]] HydrocapStatus lastError() const override;

    /**
     * @brief 注册运行期非致命告警回调。
     * @param[in] callback 告警回调；传空对象清除。
     */
    void setWarningCallback(std::function<void(const HydrocapStatus&)> callback) override;

private:
    struct Impl; /**< COM 对象与设备缓冲信息，只在创建它的线程内使用。 */

    /** @brief 向已注册的观察者发送运行期非致命告警。 */
    void emitWarning(const HydrocapStatus& warning) const;

    /**
     * @brief 采集线程体：初始化 COM、打开设备、循环取包，退出时按相反顺序释放。
     */
    void captureLoop();

    /**
     * @brief 在采集线程内打开设备并完成初始化，然后启动流。
     * @return 成功返回 Ok，失败返回可直接交回调用方的错误。
     * @note 只能在 captureLoop() 里调用——它建立的 COM 对象属于那个线程。
     * @note 若此前调用过 prepare()，这里会校验设备格式与 prepare() 报出的一致；
     *       不一致返回 NotSupported，不启动采集。
     */
    HydrocapStatus openDevice();

    /**
     * @brief 在指定线程内打开设备并读到混音格式，可选启动流。
     * @param[in,out] impl        设备对象集合；必须是本线程独有的。
     * @param[in]     startClient true 表示打开后立即 Start()，false 只初始化到可采集状态。
     * @param[out]    outFormat   设备实际格式，仅在返回 Ok 时有意义。
     * @return 成功返回 Ok，失败返回可直接交回调用方的错误。
     * @note 失败时 impl 里可能已经建立了部分对象，调用方必须调用 closeImpl() 收尾。
     */
    HydrocapStatus openDeviceCore(Impl& impl, bool startClient, media::HydrocapAudioFormat& outFormat);

    /**
     * @brief 释放采集线程内建立的 COM 对象。
     */
    void closeDevice() noexcept;

    /**
     * @brief 释放指定设备对象集合，幂等。
     * @param[in,out] impl 要释放的对象集合。
     */
    void closeImpl(Impl& impl) noexcept;

    std::unique_ptr<Impl> m_impl;      /**< 采集线程私有状态。 */
    HydrocapWasapiSourceOptions m_options; /**< 设备选择与回环开关。 */

    std::atomic<bool> m_running{false};       /**< 采集线程是否在跑。 */
    std::atomic<bool> m_stopRequested{false}; /**< stop() 置位，线程轮询它退出。 */
    std::atomic<std::int64_t> m_emittedFrames{0}; /**< 已交付的采样帧数，每次 start 归零。 */

    // capabilities() 是 noexcept：在里面锁互斥量，lock 抛异常就会 terminate。
    // 所以能力字段单独放：回环标志构造时就定下（读之前 start 也能拿到正确值），
    // 另外两个是整数，用原子量读。
    const bool m_loopback;                        /**< 是否录系统回放，构造时定下。 */
    std::atomic<std::int32_t> m_nativeSampleRate{48000}; /**< 设备原生采样率，prepare/start 后更新。 */
    std::atomic<std::uint16_t> m_nativeChannels{2};      /**< 设备原生通道数，prepare/start 后更新。 */

    mutable std::mutex m_stateMutex;          /**< 保护 m_format / m_lastError / m_prepared / m_warningCallback。 */
    media::HydrocapAudioFormat m_format{};      /**< 设备实际格式，prepare 或 start 成功后填写。 */
    bool m_prepared{false};                   /**< prepare() 是否已成功报出过设备格式。 */
    HydrocapStatus m_lastError;                 /**< 采集线程记录的最后一个错误。 */
    std::function<void(const HydrocapStatus&)> m_warningCallback; /**< 运行期非致命告警回调。 */

    // start() 等采集线程"设备已就绪或已失败"用的握手。
    std::mutex m_readyMutex;                  /**< 保护 m_ready / m_startStatus。 */
    std::condition_variable m_readySignal;    /**< 采集线程就绪或失败时通知。 */
    bool m_ready{false};                      /**< 线程是否已经给出结论。 */
    HydrocapStatus m_startStatus;               /**< 线程给出的启动结论。 */

    port::IHydrocapAudioFrameSink* m_sink{nullptr}; /**< 下游出口，由 start() 写入。 */
    std::thread m_thread;                     /**< 采集线程。 */
};

} // namespace hydrocap::capture
