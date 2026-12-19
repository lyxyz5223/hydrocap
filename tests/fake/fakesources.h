#pragma once

/**
 * @file fakesources.h
 * @brief 假采集源：按调用方指定的 pts 推帧，用来验证"帧进出接口"这条链，不碰任何真实设备。
 *
 * 线程约定与真源一致：start() 之后 sink 可能被别的线程使用，stop() 与推帧可以并发。
 * 因此 sink 用原子指针保存，emitFrame 先把它取到局部变量再用——真源靠"stop 时 join"
 * 消除这个窗口，替身没有线程可 join，只能自己把窗口堵上。
 */

#include "hydrocap/port/ihydrocapmediasource.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>

namespace hydrocap::test {

/**
 * @brief 视频源替身：由测试主动驱动 emitFrame()，不启动任何线程。
 */
class HydrocapFakeVideoSource final : public port::IHydrocapVideoSource {
public:
    /**
     * @brief 用指定格式构造。
     * @param[in] format 推帧时使用的格式。
     */
    explicit HydrocapFakeVideoSource(media::HydrocapVideoFormat format)
        : m_format(format)
    {
    }

    /**
     * @brief 取后端标识。
     * @return 固定返回 "fake.video"。
     */
    [[nodiscard]] std::string_view sourceId() const noexcept override { return "fake.video"; }

    /**
     * @brief 判断是否已 start。
     * @return true 表示持有 sink。
     */
    [[nodiscard]] bool running() const noexcept override
    {
        return m_sink.load(std::memory_order_acquire) != nullptr;
    }

    /**
     * @brief 绑定下游 sink。
     * @param[in] sink 下游出口。
     * @return 首次调用返回 ok；重复调用返回 failedPrecondition。
     * @note start hook 在绑定之前执行：此时会话已经改完状态、采集源还没真正起来，
     *       正是"状态与动作之间"那个窗口——测试用它把窗口拉长到可以稳定复现。
     */
    HydrocapStatus start(port::IHydrocapVideoFrameSink& sink) override
    {
        if (m_startHook) {
            m_startHook();
        }
        port::IHydrocapVideoFrameSink* expected = nullptr;
        if (!m_sink.compare_exchange_strong(expected, &sink, std::memory_order_acq_rel)) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "source already started"};
        }
        m_lastError = HydrocapStatus{}; // 与真实源一致：每一轮从"没有错误"开始
        m_emittedSamples = 0;         // 计数也跟着从 0 开始，否则 resumed 之后会累加两段
        return HydrocapStatus{};
    }

    /**
     * @brief 解绑 sink。
     * @return 恒为 ok（幂等），返回后不再触碰 sink。
     */
    HydrocapStatus stop() override
    {
        // 钩子先跑、sink 后解绑：钩子里塞进来的帧走的就是真源那条路径——
        // 采集线程在 stop 生效之前把手上那一帧交给 sink。
        if (m_stopHook) {
            m_stopHook();
        }
        m_sink.store(nullptr, std::memory_order_release); // 约定：返回后不再触碰 sink
        return HydrocapStatus{};
    }

    /**
     * @brief 取当前格式。
     * @return 构造时传入的格式。
     */
    [[nodiscard]] media::HydrocapVideoFormat format() const override { return m_format; }

    /**
     * @brief 取能力声明。
     * @return 支持区域抓取、最高 60fps 的假能力。
     */
    [[nodiscard]] port::HydrocapVideoSourceCaps capabilities() const noexcept override
    {
        port::HydrocapVideoSourceCaps caps;
        caps.supportsRegion = true;
        caps.maxFps = 60;
        return caps;
    }

    /**
     * @brief 测试驱动：向下游推一帧。
     * @param[in] pts 该帧的时间戳。
     * @return 未 start 返回 failedPrecondition；否则原样返回下游的返回值。
     */
    HydrocapStatus emitFrame(media::HydrocapMediaTime pts)
    {
        // 先取局部：stop() 可能在两行之间把成员置空，直接用成员就会踩空指针。
        port::IHydrocapVideoFrameSink* sink = m_sink.load(std::memory_order_acquire);
        if (sink == nullptr) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "source not started"};
        }

        const auto stride = static_cast<std::size_t>(m_format.width) * 4U;
        auto buffer = media::HydrocapFrameBuffer::allocate(stride
                                                         * static_cast<std::size_t>(m_format.height));
        std::memset(buffer->data(), 0x20, buffer->size());

        std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
        planes[0] = media::HydrocapPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(stride)};

        const media::HydrocapVideoFrame frame(m_format, pts, buffer, planes, 1,
                                            media::frameInterval(m_format.frameRate));
        ++m_emitted;
        ++m_emittedSamples;
        const HydrocapStatus status = sink->onVideoFrame(frame);
        // 真源的 runLoop 这么做：下游拒绝就记进 lastError() 并停下，等调用方 stop() 收线程。
        // 默认关着，需要复现"采集线程里的失败"时由用例打开——不打开时返回给调用方即可。
        if (m_recordSinkErrors.load(std::memory_order_relaxed) && !status.ok()) {
            m_lastError = status;
        }
        return status;
    }

    /**
     * @brief 已推送的帧数。
     * @return 计数器。
     */
    [[nodiscard]] int emitted() const noexcept { return m_emitted; }

    /**
     * @brief 累计交付的采样帧数。
     * @return 会话层用它判断"这一路到底有没有在供数"。
     */
    [[nodiscard]] std::int64_t emittedFrames() const noexcept override
    {
        return m_emittedSamples;
    }

    /**
     * @brief 取当前绑定的下游出口。
     * @return 未 start 或已 stop 时为空。
     * @note 会话测试靠它验证一件事：即使采集源已经停了，只要有人还拿着 sink 塞帧，
     *       会话也必须挡住（这正是 flush 之后"不再喂帧"那条约定的另一半）。
     */
    [[nodiscard]] port::IHydrocapVideoFrameSink* sink() const noexcept
    {
        return m_sink.load(std::memory_order_acquire);
    }

    /**
     * @brief 测试钩子：start() 在绑定 sink 之前调用它。
     * @param[in] hook 钩子，传空表示取消；生命周期由调用方保证。
     * @note 只服务于"会话状态已改、采集源动作未完成"这类并发用例，见
     *       testrecordingsession.cpp 的 StopDoesNotInterleaveWithResume。
     */
    void setStartHook(std::function<void()> hook) { m_startHook = std::move(hook); }

    /**
     * @brief 测试钩子：stop() 在解绑 sink 之前调用它。
     * @param[in] hook 钩子，传空表示取消；生命周期由调用方保证。
     * @note 用来稳定复现"采集线程交帧与 stop() 撞在一起"这段窗口，见
     *       testrecordingsession.cpp 的 FrameInFlightDuringStopIsEncodedNotFailed。
     */
    void setStopHook(std::function<void()> hook) { m_stopHook = std::move(hook); }

    /**
     * @brief 让 emitFrame() 像真源的 runLoop 那样，把下游的拒绝记进 lastError()。
     * @param[in] value true 表示记录，默认 false（只把状态返回给调用方）。
     * @note 默认关着是为了不改变既有用例的语义：那些用例塞帧只关心返回值。
     *       一旦打开，下游拒绝就会走"采集源自己失败了"这条路——正是真源的行为。
     */
    void setRecordSinkErrors(bool value) noexcept
    {
        m_recordSinkErrors.store(value, std::memory_order_relaxed);
    }

    /**
     * @brief 测试驱动：摆出"采集线程里发生了失败"这个状态。
     * @param[in] status 错误状态；传 Ok 表示清掉。
     * @note 替身没有采集线程，所以由测试直接把结果放到 lastError() 上；这正好对应真实源
     *       的行为：stop() 仍返回 Ok，失败只在这个读数里。start() 会清零，与真实源一致。
     */
    void setLastError(HydrocapStatus status) { m_lastError = std::move(status); }

    /**
     * @brief 取采集线程里的失败。
     * @return 由 setLastError() 摆出的状态；没摆过时返回 Ok。
     */
    [[nodiscard]] HydrocapStatus lastError() const override { return m_lastError; }

private:
    media::HydrocapVideoFormat m_format;
    std::atomic<port::IHydrocapVideoFrameSink*> m_sink{nullptr};
    std::function<void()> m_startHook; /**< 可为空的 start 钩子。 */
    std::function<void()> m_stopHook;  /**< 可为空的 stop 钩子。 */
    std::atomic<bool> m_recordSinkErrors{false}; /**< 是否把下游拒绝记进 lastError。 */
    int m_emitted{0};
    std::int64_t m_emittedSamples{0}; /**< 视频源按帧计数，与 m_emitted 同步。 */
    HydrocapStatus m_lastError{}; /**< 由测试摆出的异步失败，start() 清零。 */
};

/**
 * @brief 音频源替身：由测试主动驱动 emitFrames()。
 * @note start() 默认会先交出一块（10 ms / 480 采样）：真设备的首块在 start 返回前后就到，
 *       会话的音频预热等的正是它。不这样做的话，每条带音频的用例都要白等一次 300 ms 超时，
 *       既慢又测不到"等到了首块"这条路径。需要精确控制时间轴的用例可以关掉它。
 */
class HydrocapFakeAudioSource final : public port::IHydrocapAudioSource {
public:
    /** @brief start() 自动交出的那块音频的采样数（48 kHz 下正好 10 ms）。 */
    static constexpr std::int64_t kPreheatFrames = 480;

    /**
     * @brief 用指定格式构造。
     * @param[in] format 推帧时使用的格式。
     */
    explicit HydrocapFakeAudioSource(media::HydrocapAudioFormat format)
        : m_format(format)
    {
    }

    /**
     * @brief 取后端标识。
     * @return 固定返回 "fake.audio"。
     */
    [[nodiscard]] std::string_view sourceId() const noexcept override { return "fake.audio"; }

    /**
     * @brief 判断是否已 start。
     * @return true 表示持有 sink。
     */
    [[nodiscard]] bool running() const noexcept override
    {
        return m_sink.load(std::memory_order_acquire) != nullptr;
    }

    /**
     * @brief 绑定下游 sink，并按需延迟交出一块。
     * @param[in] sink 下游出口。
     * @return 首次调用返回 ok；重复调用返回 failedPrecondition；首块被下游拒绝时透传该错误。
     * @note 设了启动延迟时，首块由一条**独立线程**在延迟之后交出来，start() 立刻返回：
     *       真实的 WASAPI 源就是这样——start() 打开设备后返回，首块由采集线程晚几十
     *       毫秒才送到。若在 start() 里同步睡够再交，那段时间会落在会话"记音频起点"
     *       之前，等于没有延迟（会话算出来的起点差恒为 0）。
     */
    HydrocapStatus start(port::IHydrocapAudioFrameSink& sink) override
    {
        port::IHydrocapAudioFrameSink* expected = nullptr;
        if (!m_sink.compare_exchange_strong(expected, &sink, std::memory_order_acq_rel)) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "source already started"};
        }
        m_emittedSamples = 0; // 与真源一致：每次 start 重新计数
        if (!m_emitOnStart) {
            return HydrocapStatus{};
        }
        if (m_startDelay.count() > 0) {
            m_thread = std::thread([this, delay = m_startDelay] {
                std::this_thread::sleep_for(delay);
                (void)emitFrames(kPreheatFrames, media::HydrocapMediaTime{0});
            });
            return HydrocapStatus{};
        }
        return emitFrames(kPreheatFrames, media::HydrocapMediaTime{0});
    }

    /**
     * @brief 解绑 sink，幂等；返回前把延迟出块的那条线程收回来。
     * @return 恒为 ok。
     */
    HydrocapStatus stop() override
    {
        m_sink.store(nullptr, std::memory_order_release);
        if (m_thread.joinable()) {
            m_thread.join();
        }
        return HydrocapStatus{};
    }

    ~HydrocapFakeAudioSource() override
    {
        m_sink.store(nullptr, std::memory_order_release);
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }

    /**
     * @brief 取当前格式。
     * @return 构造时传入的格式。
     */
    [[nodiscard]] media::HydrocapAudioFormat format() const override { return m_format; }

    /**
     * @brief 取能力声明。
     * @return 标记为回环设备，采样率与通道数取自格式。
     */
    [[nodiscard]] port::HydrocapAudioSourceCaps capabilities() const noexcept override
    {
        port::HydrocapAudioSourceCaps caps;
        caps.isLoopback = true;
        caps.nativeSampleRate = m_format.sampleRate;
        caps.nativeChannels = m_format.channels;
        return caps;
    }

    /**
     * @brief 测试驱动：向下游推一段静音。
     * @param[in] frameCount 每声道采样数。
     * @param[in] pts         该段起始时间戳。
     * @return 未 start 返回 failedPrecondition；否则原样返回下游的返回值。
     */
    HydrocapStatus emitFrames(std::int64_t frameCount, media::HydrocapMediaTime pts)
    {
        // 先取局部：延迟出块的那条线程可能与 stop() 并发，直接用成员会踩空指针。
        port::IHydrocapAudioFrameSink* sink = m_sink.load(std::memory_order_acquire);
        if (sink == nullptr) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "source not started"};
        }
        auto buffer = media::HydrocapFrameBuffer::allocate(
            static_cast<std::size_t>(frameCount) * m_format.bytesPerFrame());
        std::memset(buffer->data(), 0x00, buffer->size());

        const media::HydrocapAudioFrame frame(m_format, pts, buffer, frameCount);
        ++m_emitted;
        m_emittedSamples += frameCount;
        return sink->onAudioFrame(frame);
    }

    /**
     * @brief 已推送的块数。
     * @return 计数器。
     */
    [[nodiscard]] int emitted() const noexcept { return m_emitted; }

    /**
     * @brief 累计交付的采样帧数。
     * @return 会话层用它判断"这一路到底有没有在供数"。
     */
    [[nodiscard]] std::int64_t emittedFrames() const noexcept override
    {
        return m_emittedSamples;
    }

    /**
     * @brief 取当前绑定的下游出口。
     * @return 未 start 或已 stop 时为空。
     */
    [[nodiscard]] port::IHydrocapAudioFrameSink* sink() const noexcept
    {
        return m_sink.load(std::memory_order_acquire);
    }

    /**
     * @brief 测试钩子：start() 是否自动交出一块。
     * @param[in] value false 表示要测试自己驱动第一块（默认 true）。
     */
    void setEmitOnStart(bool value) noexcept { m_emitOnStart = value; }

    /**
     * @brief 测试钩子：start() 里先等多久再交首块。
     * @param[in] delay 等待时长，0 表示不等（默认 0）。
     * @note 用来模拟真实设备打开要花的几十毫秒：会话会把这段时间算进视频的偏移。
     */
    void setStartDelay(std::chrono::milliseconds delay) noexcept { m_startDelay = delay; }

private:
    media::HydrocapAudioFormat m_format;
    std::atomic<port::IHydrocapAudioFrameSink*> m_sink{nullptr};
    bool m_emitOnStart{true}; /**< start 时是否自动出一块。 */
    std::chrono::milliseconds m_startDelay{0}; /**< start 里过多久才出首块（0 表示同步出）。 */
    std::thread m_thread;     /**< 延迟出首块用的线程，仅 startDelay > 0 时创建。 */
    int m_emitted{0};         /**< 已推送块数。 */
    std::int64_t m_emittedSamples{0}; /**< 累计交付的采样帧数，每次 start 归零。 */
};

} // namespace hydrocap::test
