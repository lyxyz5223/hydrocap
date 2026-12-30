// 会话行为测试：用三个假工厂跑真实会话实现。
//
// 这一组用例的重点不是覆盖率，而是把"停止序列"钉死：
//   ① 停采集 → ② flush 编码器 → ③ close → finalize，
// 且 flush 之后**不许**再向编码器喂帧。真机上违反这条的表现是"录制莫名中断"，
// 替身上却可能一路绿灯——所以它必须是被断言过的行为，不是文档里的一句话。

#include "fake/fakesession.h"

#include "session/hydrocapdefaultsessionfactory.h"
#include "session/hydrocapflighthistory.h"
#include "session/hydrocaprecordingsession.h"
#include "hydrocap/media/hydrocapaudioformat.h"
#include "hydrocap/media/hydrocapcodecparameters.h"
#include "hydrocap/media/hydrocapframebuffer.h"
#include "hydrocap/media/hydrocapvideoframe.h"
#include "hydrocap/port/ihydrocapsession.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace hydrocap {
namespace {

using media::HydrocapMediaTime;
using media::HydrocapPixelFormat;
using media::HydrocapVideoFormat;
using port::HydrocapSessionState;

constexpr HydrocapVideoFormat kFormat{320, 240, HydrocapPixelFormat::Bgra, {30, 1}};

/**
 * @brief 造一帧合法画面，供"会话停止后仍有人塞帧"这类测试直接调用。
 * @param[in] pts 时间戳。
 * @return 共享缓冲的只读帧。
 */
media::HydrocapVideoFrame makeFrame(HydrocapMediaTime pts)
{
    const auto stride = static_cast<std::size_t>(kFormat.width) * 4U;
    auto buffer = media::HydrocapFrameBuffer::allocate(stride
                                                     * static_cast<std::size_t>(kFormat.height));
    std::memset(buffer->data(), 0x40, buffer->size());

    std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = media::HydrocapPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(stride)};

    return media::HydrocapVideoFrame(kFormat, pts, buffer, planes, 1,
                                   media::frameInterval(kFormat.frameRate));
}

/**
 * @brief 记录观察者收到的回调。
 * @note 回调可能来自采集线程（出错时），与测试主线程并发，因此内部加锁；
 *       对外只给快照，避免测试在 vector 扩容的瞬间读到半截数据。
 */
class RecordingObserver final : public port::IHydrocapSessionObserver {
public:
    void onStateChanged(HydrocapSessionState state) override
    {
        std::lock_guard lock(m_mutex);
        m_states.push_back(state);
    }

    void onError(const HydrocapStatus& status) override
    {
        std::lock_guard lock(m_mutex);
        m_errors.push_back(status);
    }

    void onCompleted(const port::HydrocapSessionResult& sessionResult) override
    {
        std::lock_guard lock(m_mutex);
        m_completed = true;
        m_result = sessionResult;
    }

    /** @brief 状态序列快照。 @return 按到达顺序排列的状态。 */
    [[nodiscard]] std::vector<HydrocapSessionState> states() const
    {
        std::lock_guard lock(m_mutex);
        return m_states;
    }

    /** @brief 错误快照。 @return 按到达顺序排列的错误。 */
    [[nodiscard]] std::vector<HydrocapStatus> errors() const
    {
        std::lock_guard lock(m_mutex);
        return m_errors;
    }

    /** @brief 是否收到完成回调。 @return 标志位。 */
    [[nodiscard]] bool completed() const
    {
        std::lock_guard lock(m_mutex);
        return m_completed;
    }

private:
    mutable std::mutex m_mutex;             /**< 保护下面四个成员。 */
    std::vector<HydrocapSessionState> m_states; /**< 收到的状态序列。 */
    std::vector<HydrocapStatus> m_errors;     /**< 收到的错误。 */
    bool m_completed{false};                /**< 是否收到完成回调。 */
    port::HydrocapSessionResult m_result{};   /**< 完成回调里的产物描述。 */
};

/**
 * @brief 在回调里调用 stop() 的观察者。
 * @note 这个写法在 GUI 上极自然（"出错了，顺手清理一下"），所以它必须有一个确定的后果：
 *       返回 FailedPrecondition，而不是让 std::system_error（MSVC）从回调里穿出去、
 *       或者干脆挂在那把生命周期锁上。
 */
class ReentrantObserver final : public port::IHydrocapSessionObserver {
public:
    /**
     * @brief 绑定要重入的会话。
     * @param[in] session 会话，生命周期由测试保证。
     */
    explicit ReentrantObserver(port::IHydrocapRecordingSession& session) noexcept
        : m_session(session)
    {
    }

    void onStateChanged(HydrocapSessionState state) override
    {
        if (m_stopOnFailed && state == HydrocapSessionState::Failed) {
            reenterStop();
        }
    }

    void onError(const HydrocapStatus& /*status*/) override
    {
        if (m_stopOnError) {
            reenterStop();
        }
    }

    void onCompleted(const port::HydrocapSessionResult& /*result*/) override
    {
        if (m_stopOnCompleted) {
            reenterStop();
        }
    }

    /** @brief 让 onError 里也调一次 stop()。 @param[in] value 开关。 */
    void stopOnError(bool value) noexcept { m_stopOnError = value; }

    /** @brief 让状态切到 Failed 时调一次 stop()。 @param[in] value 开关。 */
    void stopOnFailed(bool value) noexcept { m_stopOnFailed = value; }

    /** @brief 让 onCompleted 里调一次 stop()。 @param[in] value 开关。 */
    void stopOnCompleted(bool value) noexcept { m_stopOnCompleted = value; }

    /** @brief 在回调里调过几次 stop()。 @return 次数。 */
    [[nodiscard]] int stopCalls() const noexcept { return m_calls; }

    /** @brief 回调里那次 stop() 的结果。 @return 最后一次的状态。 */
    [[nodiscard]] HydrocapStatus stopStatus() const noexcept { return m_stopStatus; }

private:
    /** @brief 在回调里调一次 stop() 并记下结果。 */
    void reenterStop()
    {
        m_stopStatus = m_session.stop().status();
        ++m_calls;
    }

    port::IHydrocapRecordingSession& m_session; /**< 被测会话。 */
    HydrocapStatus m_stopStatus;                /**< 回调里那次 stop() 的结果。 */
    int m_calls{0};                           /**< 回调里调 stop() 的次数。 */
    bool m_stopOnError{false};
    bool m_stopOnFailed{false};
    bool m_stopOnCompleted{false};
};

/**
 * @brief 在 A 会话的回调里停 B 会话。
 * @note 用来看住"守卫是会话级而不是线程级"：B 的锁此刻是空的，没有任何理由拒绝它。
 */
class CrossSessionObserver final : public port::IHydrocapSessionObserver {
public:
    /**
     * @brief 绑定"另一个"会话。
     * @param[in] other 回调里要去停的会话，生命周期由测试保证。
     */
    explicit CrossSessionObserver(port::IHydrocapRecordingSession& other) noexcept
        : m_other(other)
    {
    }

    void onStateChanged(HydrocapSessionState state) override
    {
        if (state == HydrocapSessionState::Recording && !m_called) {
            m_called = true;
            m_status = m_other.stop().status();
        }
    }

    /** @brief 回调里那次"停别的会话"的结果。 @return 状态。 */
    [[nodiscard]] HydrocapStatus status() const { return m_status; }

private:
    port::IHydrocapRecordingSession& m_other; /**< 回调里要停的另一个会话。 */
    HydrocapStatus m_status;                  /**< 那次 stop() 的结果。 */
    bool m_called{false};                   /**< 只停一次，避免重入自己。 */
};

/**
 * @brief 回调里抛异常的观察者。
 * @note 模拟宿主自己的代码出问题：bad_alloc、日志库、拼字符串。这类异常不该由会话承担，
 *       尤其是采集线程那条路——异常一穿出线程入口就是 std::terminate，录制中途进程没了。
 */
class ThrowingObserver final : public port::IHydrocapSessionObserver {
public:
    void onStateChanged(HydrocapSessionState /*state*/) override { throwIf(m_throwOnState); }

    void onError(const HydrocapStatus& /*status*/) override { throwIf(m_throwOnError); }

    void onCompleted(const port::HydrocapSessionResult& /*result*/) override
    {
        throwIf(m_throwOnCompleted);
    }

    /** @brief 让 onStateChanged 抛异常。 @param[in] value 开关。 */
    void throwOnState(bool value) noexcept { m_throwOnState = value; }

    /** @brief 让 onError 抛异常。 @param[in] value 开关。 */
    void throwOnError(bool value) noexcept { m_throwOnError = value; }

    /** @brief 让 onCompleted 抛异常。 @param[in] value 开关。 */
    void throwOnCompleted(bool value) noexcept { m_throwOnCompleted = value; }

private:
    /**
     * @brief 按开关抛一个典型的"宿主 bug"异常。
     * @param[in] enabled 是否抛。
     */
    static void throwIf(bool enabled)
    {
        if (enabled) {
            throw std::runtime_error("observer callback bug");
        }
    }

    bool m_throwOnState{false};     /**< onStateChanged 是否抛。 */
    bool m_throwOnError{false};     /**< onError 是否抛。 */
    bool m_throwOnCompleted{false}; /**< onCompleted 是否抛。 */
};

/**
 * @brief 一次测试用的装配：三个假工厂 + 配置 + 会话。
 */
class Harness {
public:
    Harness()
        : factory(sources, encoders, muxers)
    {
        config.video.enabled = true;
        config.video.format = kFormat;
        config.audio.enabled = false;
        config.output.directory = std::filesystem::temp_directory_path() / "hydrocap-session-fake";
        config.output.nameTemplate = "fake";
        config.output.container = "mp4";
        config.output.fastStart = true;

        encoders.setEventLog(&events);
        muxers.setEventLog(&events);
        muxers.setThreadLog(&writeThreads);
    }

    /**
     * @brief 按当前配置创建会话并订阅观察者。
     * @return true 表示创建成功。
     */
    bool create()
    {
        auto created = factory.create(config);
        if (!created.ok()) {
            return false;
        }
        session = std::move(created).value();
        session->attach(&observer);
        return true;
    }

    /**
     * @brief 让采集源推一帧。
     * @param[in] index 帧序号，用于算时间戳。
     * @return 采集源（即会话入口）返回的状态。
     */
    HydrocapStatus emit(int index)
    {
        return sources.lastVideoSource()->emitFrame(media::frameInterval(kFormat.frameRate)
                                                    * index);
    }

    /**
     * @brief 打开音频轨（默认 48 kHz / 立体声 / s16），必须在 create() 之前调用。
     * @param[in] enabled true 表示这次录制带声音。
     */
    void enableAudio(bool enabled = true)
    {
        config.audio.enabled = enabled;
        config.audio.format = media::HydrocapAudioFormat{48000, 2, media::HydrocapSampleFormat::S16,
                                                       media::HydrocapChannelLayout::Stereo};
    }

    /**
     * @brief 让假音频源推一块音频。
     * @param[in] frames 每声道采样数，默认 480（48 kHz 下的 10 ms）。
     * @param[in] pts    这一块的起始时间戳。
     * @return 采集源（即会话入口）返回的状态。
     */
    HydrocapStatus emitAudio(std::int64_t frames, HydrocapMediaTime pts)
    {
        auto* source = sources.lastAudioSource();
        if (source == nullptr) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "no audio source"};
        }
        return source->emitFrames(frames, pts);
    }

    /**
     * @brief 取事件日志里某个事件首次出现的位置。
     * @param[in] name 事件名（带 kind 前缀，精确匹配）。
     * @return 下标；没出现时返回 events.size()。
     * @note 查询走日志自己的加锁接口：会话有三条线程会往里写事件，
     *       测试线程直接遍历内部的 vector 同样是数据竞争。
     */
    [[nodiscard]] std::size_t indexOf(const std::string& name) const
    {
        return events.indexOf(name);
    }

    /**
     * @brief 统计某个事件出现的次数。
     * @param[in] name 事件名（带 kind 前缀，精确匹配）。
     * @return 次数。
     */
    [[nodiscard]] std::size_t countOf(const std::string& name) const
    {
        return events.countOf(name);
    }

    /**
     * @brief 观察者回调是否抛过异常。
     * @return true 表示抛过且被会话挡下。
     * @note 走的是**接口**，不是具体类：工厂只交出 `unique_ptr<IHydrocapRecordingSession>`，
     *       宿主能拿到的诊断能力必须在这一层，否则这个能力只有测试可达。
     */
    [[nodiscard]] bool observerThrew() const
    {
        return session != nullptr && session->observerThrew();
    }

    test::HydrocapFakeSourceFactory sources;   /**< 采集源工厂替身。 */
    test::HydrocapFakeEncoderFactory encoders; /**< 编码器工厂替身。 */
    test::HydrocapFakeMuxerFactory muxers;     /**< 封装器工厂替身。 */
    session::HydrocapDefaultSessionFactory factory; /**< 被测会话的工厂。 */
    config::HydrocapRecordingConfig config;    /**< 录制配置。 */
    test::HydrocapEventLog events;             /**< 编码器与封装器共用的事件日志（线程安全）。 */
    std::set<std::thread::id> writeThreads;  /**< 真正调用过 writePacket 的线程。 */
    RecordingObserver observer;              /**< 观察者。 */
    std::unique_ptr<port::IHydrocapRecordingSession> session; /**< 被测会话。 */
};

/**
 * @brief stop() 报错的视频源：专门造"暂停时停采集失败"这条路径。
 * @note 真源把采集线程里的失败藏在 lastError() 里、stop() 恒返回 Ok（见 capture 层头文件），
 *       而 port 接口允许 stop() 失败。这个替身只实现接口允许、现有替身没覆盖的那一半：
 *       用来钉住"stopSources 的失败必须以带上下文的同一个状态交回调用方"。
 */
class StopFailingVideoSource final : public port::IHydrocapVideoSource {
public:
    /**
     * @brief 用指定格式构造。
     * @param[in] format 报给会话的帧格式。
     */
    explicit StopFailingVideoSource(media::HydrocapVideoFormat format)
        : m_format(format)
    {
    }

    /**
     * @brief 取后端标识。
     * @return 固定返回 "fake.stop-failing"。
     */
    [[nodiscard]] std::string_view sourceId() const noexcept override { return "fake.stop-failing"; }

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
     */
    HydrocapStatus start(port::IHydrocapVideoFrameSink& sink) override
    {
        port::IHydrocapVideoFrameSink* expected = nullptr;
        if (!m_sink.compare_exchange_strong(expected, &sink, std::memory_order_acq_rel)) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "source already started"};
        }
        return HydrocapStatus{};
    }

    /**
     * @brief 解绑 sink 并报"设备没了"。
     * @return 恒为 DeviceUnavailable。
     */
    HydrocapStatus stop() override
    {
        m_sink.store(nullptr, std::memory_order_release);
        return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable, "capture device disappeared"};
    }

    /**
     * @brief 取当前格式。
     * @return 构造时传入的格式。
     */
    [[nodiscard]] media::HydrocapVideoFormat format() const override { return m_format; }

    /**
     * @brief 取能力声明。
     * @return 支持区域抓取的最小能力集。
     */
    [[nodiscard]] port::HydrocapVideoSourceCaps capabilities() const noexcept override
    {
        port::HydrocapVideoSourceCaps caps;
        caps.supportsRegion = true;
        return caps;
    }

private:
    media::HydrocapVideoFormat m_format;                        /**< 报给会话的格式。 */
    std::atomic<port::IHydrocapVideoFrameSink*> m_sink{nullptr}; /**< 下游出口。 */
};

/**
 * @brief 只造"stop() 会失败"的视频源的采集源工厂。
 */
class StopFailingSourceFactory final : public port::IHydrocapSourceFactory {
public:
    /**
     * @brief 造一个 stop() 恒失败的视频源。
     * @param[in] trackConfig 视频轨道配置，format 原样用作源格式。
     * @return 成功时携带源对象。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapVideoSource>> createVideoSource(
        const config::HydrocapVideoTrackConfig& trackConfig) override
    {
        return std::unique_ptr<port::IHydrocapVideoSource>{
            std::make_unique<StopFailingVideoSource>(trackConfig.format)};
    }

    /**
     * @brief 本工厂不提供音频源。
     * @return NotSupported。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapAudioSource>> createAudioSource(
        const config::HydrocapAudioTrackConfig& /*trackConfig*/) override
    {
        return HydrocapStatus{HydrocapErrorCode::NotSupported, "this fake only provides video"};
    }
};

/**
 * @brief 首块会被编码器拒绝、但 start() 照样返回 Ok 的音频源。
 * @note 真源就是这个形状：start() 只负责打开设备，采集线程里的失败记在自己的
 *       lastError() 上、不回传给 start()（见 capture 层头文件的 stop()/lastError() 说明）。
 *       用它把"会话在 start() 内部就已经失败"变成确定的时序。
 */
class FirstBlockRejectedAudioSource final : public port::IHydrocapAudioSource {
public:
    /**
     * @brief 用指定格式构造。
     * @param[in] format 报给会话的格式（编码器按它 open）。
     */
    explicit FirstBlockRejectedAudioSource(media::HydrocapAudioFormat format, bool failStart)
        : m_format(format), m_failStart(failStart)
    {
    }

    /**
     * @brief 取后端标识。
     * @return 固定返回 "fake.first-rejected"。
     */
    [[nodiscard]] std::string_view sourceId() const noexcept override
    {
        return "fake.first-rejected";
    }

    /**
     * @brief 判断是否已 start。
     * @return true 表示持有 sink。
     */
    [[nodiscard]] bool running() const noexcept override
    {
        return m_sink.load(std::memory_order_acquire) != nullptr;
    }

    /**
     * @brief 绑定 sink，并立刻交出一块"格式与 open() 时不同"的音频。
     * @param[in] sink 下游出口。
     * @return 默认 ok，也可模拟首块被拒后源启动再独立报错。
     */
    HydrocapStatus start(port::IHydrocapAudioFrameSink& sink) override
    {
        port::IHydrocapAudioFrameSink* expected = nullptr;
        if (!m_sink.compare_exchange_strong(expected, &sink, std::memory_order_acq_rel)) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "source already started"};
        }

        // 8 kHz / 单声道：与会话按 format() 打开的编码器不符，编码器必然拒绝这一块。
        const media::HydrocapAudioFormat mismatched{8000, 1, media::HydrocapSampleFormat::S16,
                                                  media::HydrocapChannelLayout::Mono};
        constexpr std::int64_t frames = 80; // 8 kHz 下 10 ms
        auto buffer = media::HydrocapFrameBuffer::allocate(
            static_cast<std::size_t>(frames) * mismatched.bytesPerFrame());
        const media::HydrocapAudioFrame frame(mismatched, media::HydrocapMediaTime{0}, buffer, frames);
        (void)sink.onAudioFrame(frame);
        if (m_failStart) return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable, "secondary failure"};
        return HydrocapStatus{};
    }

    /**
     * @brief 解绑 sink，幂等。
     * @return 恒为 ok。
     */
    HydrocapStatus stop() override
    {
        m_sink.store(nullptr, std::memory_order_release);
        return HydrocapStatus{};
    }

    /**
     * @brief 取当前格式。
     * @return 构造时传入的格式。
     */
    [[nodiscard]] media::HydrocapAudioFormat format() const override { return m_format; }

    /**
     * @brief 取能力声明。
     * @return 回环标志与格式里的采样率/通道数。
     */
    [[nodiscard]] port::HydrocapAudioSourceCaps capabilities() const noexcept override
    {
        port::HydrocapAudioSourceCaps caps;
        caps.isLoopback = true;
        caps.nativeSampleRate = m_format.sampleRate;
        caps.nativeChannels = m_format.channels;
        return caps;
    }

private:
    media::HydrocapAudioFormat m_format;                     /**< 报给会话的格式。 */
    bool m_failStart;
    std::atomic<port::IHydrocapAudioFrameSink*> m_sink{nullptr}; /**< 下游出口。 */
};

/**
 * @brief 只造"首块会被拒绝"的音频源的采集源工厂。
 */
class FirstBlockRejectedSourceFactory final : public port::IHydrocapSourceFactory {
public:
    bool failStart{false};
    /**
     * @brief 本工厂不提供视频源。
     * @return NotSupported。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapVideoSource>> createVideoSource(
        const config::HydrocapVideoTrackConfig& /*trackConfig*/) override
    {
        return HydrocapStatus{HydrocapErrorCode::NotSupported, "this fake only provides audio"};
    }

    /**
     * @brief 造一个 start() 里就会交出一块坏音频的源。
     * @param[in] trackConfig 音频轨道配置，format 原样用作源格式。
     * @return 成功时携带源对象。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapAudioSource>> createAudioSource(
        const config::HydrocapAudioTrackConfig& trackConfig) override
    {
        return std::unique_ptr<port::IHydrocapAudioSource>{
            std::make_unique<FirstBlockRejectedAudioSource>(trackConfig.format, failStart)};
    }
};

TEST(RecordingSessionTest, FailureInTheCaptureThreadFailsTheRecording)
{
    // 真实采集源的失败长这样：设备中途失效时采集线程自己停下（不再有帧），stop() 按接口
    // 约定仍返回 Ok，原因只留在 lastError() 上。会话若只看 stop() 的返回值，这段录制会
    // 带着截断的轨道正常收尾，产物还被当成成功——这条用例钉的就是"必须去看 lastError()"。
    Harness harness;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());
    ASSERT_TRUE(harness.emit(0).ok());

    harness.sources.lastVideoSource()->setLastError(
        HydrocapStatus{HydrocapErrorCode::DeviceUnavailable, "device was unplugged"});

    const auto stopped = harness.session->stop();

    ASSERT_FALSE(stopped.ok()) << "采集线程的失败必须让 stop() 报错，否则截断的产物被当成成功";
    EXPECT_EQ(stopped.status().code(), HydrocapErrorCode::DeviceUnavailable);
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Failed);
    EXPECT_EQ(harness.countOf("mux:abort"), 1U) << "失败收尾必须放弃半成品";
    EXPECT_FALSE(harness.muxers.lastMuxer()->finalized()) << "半成品不该被写成完整文件";
}

TEST(RecordingSessionTest, StartsIdleAndRejectsStopBeforeStart)
{
    Harness harness;
    ASSERT_TRUE(harness.create());
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Idle);

    const auto stopped = harness.session->stop();
    ASSERT_FALSE(stopped.ok());
    EXPECT_EQ(stopped.status().code(), HydrocapErrorCode::FailedPrecondition);
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Idle);
}

TEST(RecordingSessionTest, StartWalksThroughPreparingToRecording)
{
    Harness harness;
    ASSERT_TRUE(harness.create());

    ASSERT_TRUE(harness.session->start().ok());
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Recording);

    const auto states = harness.observer.states();
    ASSERT_EQ(states.size(), 2U);
    EXPECT_EQ(states[0], HydrocapSessionState::Preparing);
    EXPECT_EQ(states[1], HydrocapSessionState::Recording);

    // 流水线按固定顺序装配：先开封装器，再开编码器，最后才启动采集。
    EXPECT_LT(harness.indexOf("mux:open"), harness.indexOf("mux:addStream"));
    EXPECT_LT(harness.indexOf("mux:addStream"), harness.indexOf("mux:writeHeader"));
    EXPECT_EQ(harness.muxers.lastMuxer()->streams().size(), 1U);

    const auto second = harness.session->start();
    EXPECT_EQ(second.code(), HydrocapErrorCode::AlreadyExists);
}

TEST(RecordingSessionTest, PrepareOpensThePipelineWithoutStartingSources)
{
    Harness harness;
    harness.muxers.setCreateFileOnOpen(true);
    ASSERT_TRUE(harness.create());

    ASSERT_TRUE(harness.session->prepare().ok());
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Preparing);

    auto part = std::filesystem::path(harness.session->outputPath());
    part += ".part";
    EXPECT_TRUE(std::filesystem::exists(part)) << "prepare() 要先把 .part 和文件头建出来";

    ASSERT_NE(harness.sources.lastVideoSource(), nullptr);
    EXPECT_FALSE(harness.sources.lastVideoSource()->running())
        << "prepare() 只开设备/编码器，不能启动采集源";

    ASSERT_TRUE(harness.session->start().ok());
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Recording);
    EXPECT_TRUE(harness.sources.lastVideoSource()->running())
        << "start() 在已 prepare 的会话上只负责启动采集源";
}

TEST(RecordingSessionTest, MixCreatesTwoAudioSourcesAndOneMixer)
{
    // FR-B3-3：混音要两路音频源、一个混音器，最终仍只有**一条**音轨。
    Harness harness;
    harness.enableAudio();
    harness.config.audio.loopback = false; // 主路麦克风
    config::HydrocapAudioTrackConfig system{};
    system.enabled = true;
    system.loopback = true;                // 第二路系统回环
    system.format = harness.config.audio.format;
    harness.config.audioMixWith = system;
    ASSERT_TRUE(harness.create());

    // start() 不能白等满预热超时（kAudioPreheatTimeout = 300 ms）。
    //
    // 混音器在 setInputStartTimes() 之前不输出，所以它不会回调 m_mixedSink；
    // 预热信号若只在 encodeAudioFrame 里放，混音路径就永远等不到，start() 必然满 300 ms
    // 超时——用户点"开始"后有 0.3 秒没反应，而且返回值 false 会让视频偏移补偿整段跳过。
    const auto startBegan = std::chrono::steady_clock::now();
    ASSERT_TRUE(harness.session->start().ok());
    const auto startCost = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startBegan);
    EXPECT_LT(startCost.count(), 250)
        << "混音模式的 start() 等满了预热超时（" << startCost.count()
        << " ms）：预热信号在混音路径上没人放";

    EXPECT_EQ(harness.sources.audioSourceCount(), 2U) << "混音必须造两路音频源";
    EXPECT_EQ(harness.encoders.mixerCreated(), 1) << "只造一个混音器";
    // 会话层必须把两路的启动时刻报给混音器：混音器只拿得到"本路 pts 过了多久"，
    // 拿不到"从哪个物理时刻开始"，没有这份时刻就只能按 pts 对齐，启动差整段落空。
    // 之前这条没有任何断言，把会话层那行调用删掉，全部用例照样绿。
    const test::HydrocapFakeAudioMixer* mixer = harness.encoders.lastMixer();
    ASSERT_NE(mixer, nullptr) << "拿不到混音器实例";
    EXPECT_EQ(mixer->startTimes().size(), 2U)
        << "混音器没收到两路的启动时刻；会话层的 setInputStartTimes 调用丢了？";
    // 混音之后仍然只有一条音轨：一条视频 + 一条音频。
    EXPECT_EQ(harness.muxers.lastMuxer()->streams().size(), 2U);
}

TEST(RecordingSessionTest, MixCreatesThreeAudioSourcesAndOneMixer)
{
    // N 路混音：主路 + 第二路 + 一个启用的额外来源，关掉的额外来源不算输入。
    Harness harness;
    harness.enableAudio();
    harness.config.audio.loopback = false;
    config::HydrocapAudioTrackConfig system{};
    system.enabled = true;
    system.loopback = true;
    system.format = harness.config.audio.format;
    harness.config.audioMixWith = system;
    config::HydrocapAudioTrackConfig extraEnabled{};
    extraEnabled.enabled = true;
    extraEnabled.loopback = false;
    extraEnabled.format = harness.config.audio.format;
    config::HydrocapAudioTrackConfig extraDisabled{};
    extraDisabled.enabled = false;
    extraDisabled.format = harness.config.audio.format;
    harness.config.extraAudioTracks.push_back(extraEnabled);
    harness.config.extraAudioTracks.push_back(extraDisabled);
    ASSERT_TRUE(harness.create());

    const auto startBegan = std::chrono::steady_clock::now();
    ASSERT_TRUE(harness.session->start().ok());
    const auto startCost = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startBegan);
    EXPECT_LT(startCost.count(), 250) << "三路混音的 start() 等满了预热超时";

    EXPECT_EQ(harness.sources.audioSourceCount(), 3U) << "关掉的额外来源不该被打开";
    EXPECT_EQ(harness.encoders.mixerCreated(), 1) << "只造一个混音器";
    const test::HydrocapFakeAudioMixer* mixer = harness.encoders.lastMixer();
    ASSERT_NE(mixer, nullptr);
    EXPECT_EQ(mixer->startTimes().size(), 3U)
        << "混音器没收到三路的启动时刻；会话层的 setInputStartTimes 调用丢了？";
    EXPECT_EQ(harness.muxers.lastMuxer()->streams().size(), 2U)
        << "三路混音后仍然只有一条音轨";

    const auto stopped = harness.session->stop();
    EXPECT_TRUE(stopped.ok()) << std::string(stopped.status().message());
}

TEST(RecordingSessionTest, MixWithExtraTracksOnlyStartsAllOfThem)
{
    // 没有 audioMixWith、只有 extraAudioTracks 也是混音；关掉的条目不算路。
    Harness harness;
    harness.enableAudio();
    harness.config.audio.loopback = false;
    for (int i = 0; i < 2; ++i) {
        config::HydrocapAudioTrackConfig extra{};
        extra.enabled = true;
        extra.loopback = (i == 0);
        extra.format = harness.config.audio.format;
        harness.config.extraAudioTracks.push_back(extra);
    }
    config::HydrocapAudioTrackConfig disabled{};
    disabled.enabled = false;
    disabled.format = harness.config.audio.format;
    harness.config.extraAudioTracks.push_back(disabled);
    ASSERT_TRUE(harness.create());

    ASSERT_TRUE(harness.session->start().ok());
    EXPECT_EQ(harness.sources.audioSourceCount(), 3U);
    EXPECT_EQ(harness.encoders.mixerCreated(), 1);
    ASSERT_NE(harness.encoders.lastMixer(), nullptr);
    EXPECT_EQ(harness.encoders.lastMixer()->startTimes().size(), 3U);
    EXPECT_EQ(harness.muxers.lastMuxer()->streams().size(), 2U);

    const auto stopped = harness.session->stop();
    EXPECT_TRUE(stopped.ok()) << std::string(stopped.status().message());
}

TEST(RecordingSessionTest, MixWithSilentThirdSourceReportsAudioInputTwo)
{
    // 零帧检查必须覆盖每一条额外输入，且错误信息点名正确的路号。
    Harness harness;
    harness.enableAudio();
    harness.config.audio.loopback = false;
    config::HydrocapAudioTrackConfig system{};
    system.enabled = true;
    system.loopback = true;
    system.format = harness.config.audio.format;
    harness.config.audioMixWith = system;
    config::HydrocapAudioTrackConfig extra{};
    extra.enabled = true;
    extra.loopback = false;
    extra.format = harness.config.audio.format;
    harness.config.extraAudioTracks.push_back(extra);
    harness.sources.setAudioSilentIndex(2);
    ASSERT_TRUE(harness.create());

    ASSERT_TRUE(harness.session->start().ok());
    const auto stopped = harness.session->stop();
    ASSERT_FALSE(stopped.ok()) << "第三路整场一帧没交，stop() 必须报错";
    EXPECT_NE(std::string(stopped.status().message()).find("audio input 2"),
              std::string::npos)
        << "错误信息要点名是第三路（audio input 2）没交帧，实际是："
        << std::string(stopped.status().message());
}

TEST(RecordingSessionTest, ResumeRestartsThreeAudioSourcesAndResubmitsStartTimes)
{
    // 暂停恢复必须重启每一条额外输入，并把三路的启动时刻重新报给混音器。
    Harness harness;
    harness.enableAudio();
    harness.config.audio.loopback = false;
    config::HydrocapAudioTrackConfig system{};
    system.enabled = true;
    system.loopback = true;
    system.format = harness.config.audio.format;
    harness.config.audioMixWith = system;
    config::HydrocapAudioTrackConfig extra{};
    extra.enabled = true;
    extra.loopback = false;
    extra.format = harness.config.audio.format;
    harness.config.extraAudioTracks.push_back(extra);
    ASSERT_TRUE(harness.create());

    ASSERT_TRUE(harness.session->start().ok());
    const test::HydrocapFakeAudioMixer* mixer = harness.encoders.lastMixer();
    ASSERT_NE(mixer, nullptr);
    ASSERT_TRUE(harness.session->pause().ok());
    const auto resumed = harness.session->resume();
    ASSERT_TRUE(resumed.ok()) << std::string(resumed.message());
    EXPECT_EQ(mixer->resetCount(), 1) << "resume() 没有重置混音器的时间轴状态";
    EXPECT_EQ(mixer->startTimes().size(), 3U)
        << "resume() 之后混音器没收到新的三路启动时刻";

    ASSERT_TRUE(harness.emit(0).ok());
    const auto stopped = harness.session->stop();
    EXPECT_TRUE(stopped.ok()) << std::string(stopped.status().message());
}

TEST(RecordingSessionTest, MixModeReportsFirstAudioFrameSoTheVideoOffsetIsNotSkipped)
{
    // P0「混音模式下预热信号永远等不到」的第二个后果。
    //
    // startSources() 用 waitForFirstAudioFrame() 的返回值决定要不要把视频整体后移。
    // 混音路径若等满 300 ms 超时，返回值恒为 false → 整段补偿被跳过 → 视频首帧落在 0，
    // 而音频内容从 0 起已经录了 300 ms → 每一份混音录像的音画都恒定错开约 300 ms。
    //
    // 断言的落点：第一路音频把帧喂给混音器之后，预热信号必须已经置位，
    // 也就是 waitForFirstAudioFrame() 立刻返回 true 而不是等满超时。
    Harness harness;
    harness.enableAudio();
    harness.config.audio.loopback = false;
    config::HydrocapAudioTrackConfig system{};
    system.enabled = true;
    system.loopback = true;
    system.format = harness.config.audio.format;
    harness.config.audioMixWith = system;
    ASSERT_TRUE(harness.create());

    // start() 的正常耗时就是这条断言：超时会多出 300 ms。
    const auto startBegan = std::chrono::steady_clock::now();
    ASSERT_TRUE(harness.session->start().ok());
    const auto startCost = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startBegan);
    EXPECT_LT(startCost.count(), 250)
        << "混音模式的 start() 等满了预热超时，说明首块喂进混音器之后没人放预热信号";

    // 再确认流程还能继续正常走：emit 一帧视频后产物里应当有包。
    // 第一包是哪一路不重要——混音器可能已经先混出了音频（预热信号置位后两路到齐）。
    ASSERT_TRUE(harness.emit(0).ok());
    const auto& packets = harness.muxers.lastMuxer()->packets();
    EXPECT_FALSE(packets.empty()) << "start() 之后没有任何包写进封装器";

    ASSERT_TRUE(harness.session->stop().ok());
}

TEST(RecordingSessionTest, MixWithOneSilentSourceReportsFailureInsteadOfSilentVideo)
{
    // P1「只有一路持续交付时，混音器既不输出也不报错」的回归。
    //
    // 场景：两路音频设备都 start() 成功，但第二路一个帧都不交（驱动给了设备却不出数据，
    // 或回环端点静默到连空包都不给）。混音器要求两路都定位才输出，于是整条音轨 0 个样本；
    // 旧行为是 start()/stop() 都返回成功，用户只看到"视频没声音"，毫无线索。
    //
    // 现在 stop() 必须报出来。这是**用户可见的行为契约**，不能只靠内部计数。
    //
    // 注意判据是"**某一路整场一帧都没交**"，不是"混音输出为零"。后者会把短录制误伤——
    // 配对用例 MixShortRecordingWithBothInputsDeliveringIsNotAnError 守的就是那条边界：
    // 两路都健康、只录很短一段，同样 0 个混音样本，但必须**成功**。两条用例合起来才说明
    // 判据选对了，单独一条只断言"stop 失败"证明不了异常来自第二路静默。
    Harness harness;
    harness.enableAudio();
    harness.config.audio.loopback = false;
    config::HydrocapAudioTrackConfig system{};
    system.enabled = true;
    system.loopback = true;
    system.format = harness.config.audio.format;
    harness.config.audioMixWith = system;
    // 第一路（索引 0）正常交帧，只有第二路被掐掉。
    harness.sources.setAudioSilentIndex(1);
    ASSERT_TRUE(harness.create());

    ASSERT_TRUE(harness.session->start().ok()) << "start 本身应当成功：设备起来了";

    const auto stopped = harness.session->stop();
    // **必须**是 ASSERT_FALSE：下一条要读 status()，而 `HydrocapResult::status()` 的
    // 前置条件是 `Ok() == false`（它直接 `std::get<1>(m_storage)`）。
    // 用 EXPECT_FALSE 的话，一旦"本该失败却成功了"，下一条会抛 bad_variant_access，
    // 把真正的原因（"第二路零帧检查没生效"）整条盖掉——反向验证时踩过。
    ASSERT_FALSE(stopped.ok())
        << "第二路整场一帧没交，音轨会是空的，stop() 必须报错而不是返回成功";
    // 错误信息必须点名**是第几路**没交帧。只说"混音没出样本"的话，读日志的人分不清
    // 是设备问题还是录制太短——这正是上一版判据的毛病。
    EXPECT_NE(std::string(stopped.status().message()).find("audio input 1"),
              std::string::npos)
        << "错误信息要点名是哪一路没交帧，实际是：" << std::string(stopped.status().message());
}

TEST(RecordingSessionTest, MixShortRecordingWithBothInputsDeliveringIsNotAnError)
{
    // 与上一条配对：这条守"不许误伤短录制"。
    //
    // 判据是会话自己的**跨段累计标记** `m_audioEverDelivered`（这一路在任何一段里
    // 交过帧就算供过数），不看"混音输出为零"，也不靠墙钟时长。
    // 原因见 stopSources 里的注释：
    //   * 混音输出为零在短录制里是正常的（凑不齐一块）；
    //   * 墙钟时长会被 start() 自身耗时污染（真源在打开设备后就返回、首包要等一个
    //     缓冲周期），所以"刚起就停"永远落在任何门槛内，那样写测不出什么。
    //   * 采集源自己的 `emittedFrames()` 也不行：它每次 start() 归零，
    //     暂停恢复之后就只剩"这一段"的量。
    //
    // 这里造"很短的一段时间"就停：两路都正常交过帧，要求 stop() 成功。
    // 注意替身在 start() 里同步交块，所以这条在替身上**必然**也会出混音块——
    // "凑不齐一块"这个精确场景在替身上造不出来（那是真源才有的时序）。
    // 因此这里守的是判据本身：只要两路都（跨段）交过帧，就不许报错。
    Harness harness;
    harness.enableAudio();
    harness.config.audio.loopback = false;
    config::HydrocapAudioTrackConfig system{};
    system.enabled = true;
    system.loopback = true;
    system.format = harness.config.audio.format;
    harness.config.audioMixWith = system;
    ASSERT_TRUE(harness.create());

    ASSERT_TRUE(harness.session->start().ok());

    // 判据的依据：两路都交过帧。
    ASSERT_GT(harness.sources.audioSourceAt(0)->emittedFrames(), 0)
        << "用例前提不成立：第一路没交帧";
    ASSERT_GT(harness.sources.audioSourceAt(1)->emittedFrames(), 0)
        << "用例前提不成立：第二路没交帧";

    const auto stopped = harness.session->stop();
    EXPECT_TRUE(stopped.ok())
        << "两路都交过帧，不该判成设备不供数。实际错误："
        << std::string(stopped.status().message());
}

TEST(RecordingSessionTest, PausingRightAfterStartIsNotTreatedAsASilentSource)
{
    // stopSources() 是 stop() 与 pause() 共用的。零帧检查若不分场合地跑，
    // "开始后立刻暂停、那一瞬间第二路还没来得及交帧"就会被判成"设备不供数"，
    // 而那次暂停本身完全正常——resume 之后两路会继续交。
    //
    // 所以检查只在真正收尾（stop / teardown）时做，pause 时跳过。
    Harness harness;
    harness.enableAudio();
    harness.config.audio.loopback = false;
    config::HydrocapAudioTrackConfig system{};
    system.enabled = true;
    system.loopback = true;
    system.format = harness.config.audio.format;
    harness.config.audioMixWith = system;
    // 第二路真的一个帧都不交 —— 只有在"一路零帧"这个前提下，pause 不检查才有意义。
    // 否则两路都交过预热块，无论 finalizing 传什么都通过，这条用例就是个空断言
    //（踩过：第一版就是这么写的，把 finalizing 改回 true 照样绿）。
    harness.sources.setAudioSilentIndex(1);
    ASSERT_TRUE(harness.create());

    ASSERT_TRUE(harness.session->start().ok());

    const HydrocapStatus paused = harness.session->pause();
    // 这一条就是 finalizing 参数存在的全部理由：第二路此刻一帧没交，
    // 但 pause 只是暂停（之后 resume 会重新启动采集、继续交帧），
    // 不是"设备不供数"的结论。若 pause 也跑零帧检查，这里会误报
    // "audio input 1 delivered no frames during the whole recording"。
    EXPECT_TRUE(paused.ok())
        << "暂停不该跑零帧检查。实际错误：" << std::string(paused.message());
}

TEST(RecordingSessionTest, ResumeRestartsBothAudioSourcesAndResetsTheMixer)
{
    // P0「暂停恢复后第二路音频源不再启动」的回归。
    //
    // pause() 走 stopSources(false)，三路全停（含第二路）。resume() 早先只重启了
    // 主音频和视频——第二路再也没被 start() 过，于是：
    //   * 混音器 ready = min(两路 available) 里那一路冻在暂停点，ready <= emitted
    //     恒成立 → 恢复之后一个样本都不再输出；
    //   * 表现是"声音在暂停点结束、视频继续往下录"，且不报任何错。
    Harness harness;
    harness.enableAudio();
    harness.config.audio.loopback = false;
    config::HydrocapAudioTrackConfig system{};
    system.enabled = true;
    system.loopback = true;
    system.format = harness.config.audio.format;
    harness.config.audioMixWith = system;
    ASSERT_TRUE(harness.create());

    ASSERT_TRUE(harness.session->start().ok());

    const test::HydrocapFakeAudioMixer* mixer = harness.encoders.lastMixer();
    ASSERT_NE(mixer, nullptr);
    EXPECT_EQ(mixer->resetCount(), 0) << "start() 不该调 resetForResume";

    ASSERT_TRUE(harness.session->pause().ok());

    const auto resumed = harness.session->resume();
    ASSERT_TRUE(resumed.ok()) << std::string(resumed.message());

    // 混音器必须被重置：采集源重新 start() 后 pts 从 0 重来，
    // 而混音器游标停在暂停点，不重置就对不上、再也不输出。
    EXPECT_EQ(mixer->resetCount(), 1) << "resume() 没有重置混音器的时间轴状态";

    // 两路都要重新报启动时刻：resetForResume 已把"已声明"置回未声明，
    // 不补的话混音器一直攒数据、不定位、不输出。
    EXPECT_EQ(mixer->startTimes().size(), 2U)
        << "resume() 之后混音器没收到新的两路启动时刻";

    // 第二路必须真的被重启过。靠帧计数间接验：resume 之后两路都继续交帧，
    // 收尾时的零帧检查才能通过（早期版本这里会因为第二路没起而报错）。
    ASSERT_TRUE(harness.emit(0).ok());
    const auto stopped = harness.session->stop();
    EXPECT_TRUE(stopped.ok())
        << "resume() 之后第二路没重启，收尾的零帧检查会失败。实际错误："
        << std::string(stopped.status().message());
}

TEST(RecordingSessionTest, StopFlushesTheMixerTailBeforeClosingTheEncoder)
{
    // 收尾时混音器的尾巴必须交出去，而且要在编码器 flush 之前。
    //
    // 混音器要两路到齐才拼一块，pending 里总会剩不足一块的数据。不交就是丢掉——
    // 混音模式下音频比视频短最多一个块周期（约 10 ms），重采样时还要多一点 swr 延迟。
    Harness harness;
    harness.enableAudio();
    harness.config.audio.loopback = false;
    config::HydrocapAudioTrackConfig system{};
    system.enabled = true;
    system.loopback = true;
    system.format = harness.config.audio.format;
    harness.config.audioMixWith = system;
    ASSERT_TRUE(harness.create());

    ASSERT_TRUE(harness.session->start().ok());
    const test::HydrocapFakeAudioMixer* mixer = harness.encoders.lastMixer();
    ASSERT_NE(mixer, nullptr);
    EXPECT_EQ(mixer->flushCount(), 0) << "start() 阶段不该 flush";

    ASSERT_TRUE(harness.session->stop().ok());
    EXPECT_EQ(mixer->flushCount(), 1)
        << "stop() 没有让混音器交尾巴，音频会比视频短一块";
}

TEST(RecordingSessionTest, MixerTailFromAnOddBlockActuallyReachesTheEncoder)
{
    // 收尾时混音器交出的尾巴必须是一帧**合法**音频，能过编码器的第一道校验。
    //
    // 背景：替身混音器的 flush 早先把声道数写死成 1（`m_inputs.empty() ? 1U : 1U`，
    // 两个分支一样），缓冲按单声道分配，而帧声明成 m_lastFormat（立体声）→ 尺寸不够、
    // frame.valid() 为假 → 编码器回 InvalidArgument → recordError → **整段录制判失败、
    // 产物只剩 .part**。真机上两路交块数几乎总是奇数，所以这是常态路径。
    //
    // 旧用例没抓到，是因为会话测试里两路成对交块：混音器凑齐一次就把 m_seen 清零，
    // 收尾时 anySeen 恰好为 false、flush 直接早退——尾巴根本没走到编码器。
    // 这里特意造出"凑齐过一次 + 之后只有一路再来一块"，让 flush 必须真的输出。
    Harness harness;
    harness.enableAudio();
    harness.config.audio.loopback = false;
    config::HydrocapAudioTrackConfig system{};
    system.enabled = true;
    system.loopback = true;
    system.format = harness.config.audio.format;
    harness.config.audioMixWith = system;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    test::HydrocapFakeAudioSource* first = harness.sources.audioSourceAt(0);
    test::HydrocapFakeAudioSource* second = harness.sources.audioSourceAt(1);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);

    // 两路各来一块 → 混音器凑齐、输出一次、清标记。
    ASSERT_TRUE(first->emitFrames(480, media::HydrocapMediaTime{0}).ok());
    ASSERT_TRUE(second->emitFrames(480, media::HydrocapMediaTime{0}).ok());
    ASSERT_GE(harness.encoders.lastMixer()->mixedBlocks(), 1) << "用例前提不成立：第一段没凑齐";

    // 之后**只有第一路**再来一块 → 收尾时 m_seen 不为空，flush 会真的输出尾巴。
    ASSERT_TRUE(first->emitFrames(480, media::HydrocapMediaTime{10000000}).ok());

    const auto stopped = harness.session->stop();
    EXPECT_TRUE(stopped.ok())
        << "混音尾巴是奇数块，flush 交出的帧必须合法。实际错误："
        << std::string(stopped.status().message());
}

TEST(RecordingSessionTest, PauseAlsoFlushesTheMixerTail)
{
    // 暂停时混音器里不足一块的尾巴也要交出去。
    //
    // resume() 会调 resetForResume()，那里 pending.clear()。暂停时若不像 stop() 那样
    // flush 一次，那约 10 ms 的音频就被直接丢掉、不在产物里——每次暂停都少一段。
    Harness harness;
    harness.enableAudio();
    harness.config.audio.loopback = false;
    config::HydrocapAudioTrackConfig system{};
    system.enabled = true;
    system.loopback = true;
    system.format = harness.config.audio.format;
    harness.config.audioMixWith = system;
    ASSERT_TRUE(harness.create());

    ASSERT_TRUE(harness.session->start().ok());
    const test::HydrocapFakeAudioMixer* mixer = harness.encoders.lastMixer();
    ASSERT_NE(mixer, nullptr);
    EXPECT_EQ(mixer->flushCount(), 0) << "start() 阶段不该 flush";

    ASSERT_TRUE(harness.session->pause().ok());
    EXPECT_EQ(mixer->flushCount(), 1) << "pause() 没让混音器交尾巴，暂停点会丢一块音频";

    ASSERT_TRUE(harness.session->stop().ok());
    EXPECT_EQ(mixer->flushCount(), 2) << "stop() 也要交一次";
}

TEST(RecordingSessionTest, StoppingRightAfterResumeIsNotTreatedAsASilentDevice)
{
    // 零帧判据必须按**跨段累计**算，不能按"本轮 start"算。
    //
    // 场景：录一段有声的 → 暂停 → 恢复 → 在设备出首包之前就停止。
    // 真实 WASAPI 的 `start()` 只打开设备就返回、首包要等一个缓冲周期，
    // 所以恢复这一段的计数必然是 0。若拿"这一段 == 0"当判据，一份明明有声音的
    // 录像会被判失败。会话层为此保留了一份**跨段累计**标记 `m_audioEverDelivered`：
    // 只要这一路在任何一段里交过帧，就说明设备是好的，不该在这里判死。
    Harness harness;
    harness.enableAudio();
    harness.config.audio.loopback = false;
    config::HydrocapAudioTrackConfig system{};
    system.enabled = true;
    system.loopback = true;
    system.format = harness.config.audio.format;
    harness.config.audioMixWith = system;
    ASSERT_TRUE(harness.create());

    ASSERT_TRUE(harness.session->start().ok());

    // 第一段：两路都交过帧（start 的预热块）。
    ASSERT_GT(harness.sources.audioSourceAt(0)->emittedFrames(), 0);
    ASSERT_GT(harness.sources.audioSourceAt(1)->emittedFrames(), 0);

    ASSERT_TRUE(harness.session->pause().ok());

    // 恢复后两路都不再自动交帧 —— 模拟"首包还没到"。
    // 必须设在**源**上而不是工厂上：工厂的 setAudioEmitOnStart 只在建源时生效，
    // 源早就建好了，改用它等于什么都没做（踩过：第一版就是这么写的，
    // 反向验证把判据改回"本轮 == 0"照样绿）。
    harness.sources.audioSourceAt(0)->setEmitOnStart(false);
    harness.sources.audioSourceAt(1)->setEmitOnStart(false);
    ASSERT_TRUE(harness.session->resume().ok());

    const auto stopped = harness.session->stop();
    EXPECT_TRUE(stopped.ok())
        << "第一段两路都供过数，只是恢复后这一段还没轮到，不该判成设备不供数。实际错误："
        << std::string(stopped.status().message());
}

TEST(RecordingSessionTest, SingleAudioSourceMeansNoMixer)
{
    // 没配混音就不该造混音器：多造一个会白白多一次重采样与一次内存往返。
    Harness harness;
    harness.enableAudio();
    ASSERT_TRUE(harness.create());

    ASSERT_TRUE(harness.session->start().ok());
    EXPECT_EQ(harness.sources.audioSourceCount(), 1U);
    EXPECT_EQ(harness.encoders.mixerCreated(), 0);
}

TEST(RecordingSessionTest, OutputPathIsStableFromStartToStop)
{
    Harness harness;
    ASSERT_TRUE(harness.create());

    // 契约：start() 之前为空。
    EXPECT_TRUE(harness.session->outputPath().empty());

    ASSERT_TRUE(harness.session->start().ok());
    const std::filesystem::path during = harness.session->outputPath();
    EXPECT_FALSE(during.empty());
    EXPECT_EQ(during.extension(), ".mp4");
    EXPECT_EQ(during.string().find(".part"), std::string::npos)
        << "宿主看到的是成品名，不是录制期的 .part";

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok()) << stopped.status().message();
    // 与 stop() 返回的产物一致：宿主用这个接口显示"正在录到哪个文件"，名字不能两套。
    EXPECT_EQ(stopped.value().outputPath, during);
    EXPECT_EQ(harness.session->outputPath(), during);
}

TEST(RecordingSessionTest, StopFlushesBeforeFinalizeAndClosesEncoder)
{
    Harness harness;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    for (int index = 0; index < 3; ++index) {
        ASSERT_TRUE(harness.emit(index).ok());
    }

    const auto stopped = harness.session->stop();

    // 先看顺序：顺序错了往往连 stop() 的返回值都会变，但只看到"stop 失败"是查不出原因的。
    // 核心断言：video:encode×3 → video:flush → video:close → mux:finalize，顺序不可换。
    const std::size_t flush = harness.indexOf("video:flush");
    const std::size_t finalize = harness.indexOf("mux:finalize");
    const std::size_t close = harness.indexOf("video:close");

    ASSERT_NE(flush, harness.events.size()) << "停止时没有 flush，延迟帧会丢";
    ASSERT_NE(finalize, harness.events.size()) << "停止时没有 finalize，文件不可播";
    EXPECT_LT(flush, close) << "应先 flush 再 close：close 之后编码器就没有参数集可读了";
    EXPECT_LT(close, finalize) << "finalize 必须是最后一步";

    // flush 之前不能再出现 encode：这里用"flush 之后没有 encode"来表达同一件事。
    EXPECT_FALSE(harness.events.occursAfter(flush, "video:encode"))
        << "flush 之后不得再向编码器喂帧";

    ASSERT_TRUE(stopped.ok()) << stopped.status().message();
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Completed);

    EXPECT_EQ(harness.countOf("video:encode"), 3U);
    EXPECT_EQ(harness.countOf("video:flush"), 1U);
    EXPECT_EQ(harness.countOf("mux:abort"), 0U);

    EXPECT_TRUE(harness.muxers.lastMuxer()->finalized());
    EXPECT_FALSE(harness.muxers.lastMuxer()->aborted());
    EXPECT_EQ(harness.muxers.lastMuxer()->packets().size(), 3U);

    // 产物描述与回读一致。
    const auto& result = stopped.value();
    EXPECT_EQ(result.frameCount, 3U);
    EXPECT_EQ(result.outputPath.extension(), ".mp4");
    EXPECT_EQ(result.outputPath.parent_path(), harness.config.output.directory);
    EXPECT_GT(result.duration.count(), 0);

    EXPECT_TRUE(harness.observer.completed());
    EXPECT_EQ(harness.observer.states().back(), HydrocapSessionState::Completed);

    // 再停一次：已完成是终态，不允许"再收一次尾"。
    EXPECT_EQ(harness.session->stop().status().code(), HydrocapErrorCode::FailedPrecondition);
}

TEST(RecordingSessionTest, RejectsFramesAfterFlush)
{
    Harness harness;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    auto* source = harness.sources.lastVideoSource();
    ASSERT_NE(source, nullptr);
    ASSERT_TRUE(harness.emit(0).ok());

    // 抓住采集源手里的 sink：模拟"停止之后还有一个在途调用"。
    port::IHydrocapVideoFrameSink* lateSink = source->sink();
    ASSERT_NE(lateSink, nullptr);

    ASSERT_TRUE(harness.session->stop().ok());
    const std::size_t before = harness.events.size();

    const HydrocapStatus late = lateSink->onVideoFrame(makeFrame(HydrocapMediaTime{100'000'000}));
    EXPECT_EQ(late.code(), HydrocapErrorCode::FailedPrecondition);
    EXPECT_EQ(harness.events.size(), before) << "被拒绝的帧不得进入编码器";
    EXPECT_EQ(harness.encoders.lastVideoEncoder()->encodedFrames(), 1);
    EXPECT_EQ(harness.muxers.lastMuxer()->packets().size(), 1U);
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Completed)
        << "迟到的帧不该把已完成的会话拖回失败";
}

TEST(RecordingSessionTest, FrameInFlightDuringStopIsEncodedNotFailed)
{
    // 真源的采集线程可能在 stop() 生效之前正好把手上那一帧交过来。sink 接口约定要求
    // 采集源把这个拒绝"原样上报"（见 ihydrocapframesink.h），于是会话若"先关闸门、再停源"，
    // 它自己关闸门的动作就会被记成采集线程失败：stop() 走 finishWithError()，
    // 正常收尾变成失败，产物只剩 `.part`。实测 `hydrocap_cli --record` 5 次里 1 次。
    // 修法是把顺序反过来（先停源、再关闸门），这条用例把那段窗口钉死。
    Harness harness;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    auto* source = harness.sources.lastVideoSource();
    ASSERT_NE(source, nullptr);
    ASSERT_TRUE(harness.emit(0).ok());

    // 让替身像真源的 runLoop 那样，把下游拒绝记进 lastError()——要复现的正是这条上报路径。
    source->setRecordSinkErrors(true);
    const HydrocapMediaTime interval = media::frameInterval(kFormat.frameRate);
    source->setStopHook([source, interval] { (void)source->emitFrame(interval); });

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok()) << stopped.status().message();
    EXPECT_EQ(stopped.value().frameCount, 2U) << "停之前已经产生的那一帧必须被编码，不能丢";
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Completed);
    EXPECT_TRUE(harness.muxers.lastMuxer()->finalized());
}

TEST(RecordingSessionTest, ConcurrentFramesAreNeverEncodedAfterFlush)
{
    // 上面两条用例都是"停完了再喂帧"，属于事后检查。真实场景里更危险的是
    // **stop() 执行期间**还有一帧在路上：它可能已经通过了 accepting 判断，
    // 正在等流水线锁。这条用例把那一段时间放大出来：
    // 收尾必须顺序正确（flush 之后没有任何 encode），要么整场录制失败，
    // 绝不允许"flush 之后又写进一包"。
    Harness harness;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    auto* source = harness.sources.lastVideoSource();
    ASSERT_NE(source, nullptr);

    const HydrocapMediaTime interval = media::frameInterval(kFormat.frameRate);
    std::atomic<bool> stopFeeding{false};
    std::thread producer{[&harness, source, interval, &stopFeeding] {
        for (int index = 0; index < 2000 && !stopFeeding.load(std::memory_order_relaxed); ++index) {
            (void)source->emitFrame(interval * index);
        }
    }};

    std::this_thread::sleep_for(std::chrono::milliseconds{5});
    const auto stopped = harness.session->stop();
    stopFeeding.store(true, std::memory_order_relaxed);
    producer.join();

    ASSERT_TRUE(stopped.ok()) << stopped.status().message();
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Completed);
    EXPECT_TRUE(harness.muxers.lastMuxer()->finalized());

    const std::size_t flush = harness.indexOf("video:flush");
    ASSERT_NE(flush, harness.events.size());
    EXPECT_FALSE(harness.events.occursAfter(flush, "video:encode"))
        << "并发收尾时 flush 之后仍有帧被编码：停止序列只在不并发时成立";
}

TEST(RecordingSessionTest, ResumeBeforeAnyPacketStartsTheTimelineAtZero)
{
    // 一包都没写过就暂停再恢复：时间轴还是空白的，首帧该落在 0。
    // 旧算法是"上一帧(0) + 一格"，于是整段录制平白多出 33 ms 的空白。
    Harness harness;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());
    ASSERT_TRUE(harness.session->pause().ok());
    ASSERT_TRUE(harness.session->resume().ok());

    ASSERT_TRUE(harness.sources.lastVideoSource()->emitFrame(HydrocapMediaTime{0}).ok());

    const auto& packets = harness.muxers.lastMuxer()->packets();
    ASSERT_EQ(packets.size(), 1U);
    EXPECT_EQ(packets.front().pts(), HydrocapMediaTime{0})
        << "首帧被推后了：一包未写时没有\"上一帧\"可接，只能从头开始";

    ASSERT_TRUE(harness.session->stop().ok());
}

TEST(RecordingSessionTest, PauseResumeKeepsTimelineMonotonic)
{
    Harness harness;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    const HydrocapMediaTime interval = media::frameInterval(kFormat.frameRate);
    ASSERT_TRUE(harness.sources.lastVideoSource()->emitFrame(HydrocapMediaTime{0}).ok());
    ASSERT_TRUE(harness.sources.lastVideoSource()->emitFrame(interval).ok());
    ASSERT_TRUE(harness.sources.lastVideoSource()->emitFrame(interval * 2).ok());

    ASSERT_TRUE(harness.session->pause().ok());
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Paused);
    EXPECT_EQ(harness.countOf("video:flush"), 0U) << "暂停不能 flush：那会结束这次编码会话";

    ASSERT_TRUE(harness.session->resume().ok());
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Recording);

    // 暂停后采集源的时钟重新对齐，pts 回到 0 附近；会话负责把它接到原来的时间轴上。
    ASSERT_TRUE(harness.sources.lastVideoSource()->emitFrame(HydrocapMediaTime{0}).ok());
    ASSERT_TRUE(harness.sources.lastVideoSource()->emitFrame(interval).ok());

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok());

    const auto& packets = harness.muxers.lastMuxer()->packets();
    ASSERT_EQ(packets.size(), 5U);
    for (std::size_t index = 1; index < packets.size(); ++index) {
        EXPECT_GT(packets[index].pts(), packets[index - 1].pts())
            << "第 " << index << " 个包的 pts 没有前进：暂停把时间轴拉回去了";
    }
    EXPECT_EQ(harness.countOf("video:flush"), 1U) << "整个会话只应在收尾时 flush 一次";
}

TEST(RecordingSessionTest, StartFailsWhenTheFirstAudioBlockIsRejectedDuringPreheat)
{
    // 采集源在 start() 里就把首块交上来，这一块被编码器拒绝（格式不符）：recordError 已经
    // 把会话切到 Failed，而 openPipeline() 自己每一步都是 Ok。此时若照旧
    // transition(Recording)，失败就被"复活"成录制中——start() 报成功、观察者收到
    // Failed → Recording，首个错误要等到 stop() 才露面。
    FirstBlockRejectedSourceFactory sources;
    test::HydrocapFakeEncoderFactory encoders;
    test::HydrocapFakeMuxerFactory muxers;
    session::HydrocapDefaultSessionFactory factory(sources, encoders, muxers);

    config::HydrocapRecordingConfig config;
    config.video.enabled = false;
    config.audio.enabled = true;
    config.audio.format = media::HydrocapAudioFormat{48000, 2, media::HydrocapSampleFormat::S16,
                                                   media::HydrocapChannelLayout::Stereo};
    config.output.directory = std::filesystem::temp_directory_path() / "hydrocap-session-fake";
    config.output.nameTemplate = "fake";
    config.output.container = "mp4";
    config.output.fastStart = true;

    auto created = factory.create(config);
    ASSERT_TRUE(created.ok()) << created.status().message();
    auto session = std::move(created).value();
    RecordingObserver observer;
    session->attach(&observer);

    const HydrocapStatus started = session->start();
    EXPECT_FALSE(started.ok()) << "首块被拒时会话已经是 Failed，start() 不该报成功";
    EXPECT_EQ(started.code(), HydrocapErrorCode::InvalidArgument)
        << "原因要原样透出（编码器给的是无效帧），不能被换成一句笼统的失败";
    EXPECT_EQ(session->state(), HydrocapSessionState::Failed);

    const auto states = observer.states();
    EXPECT_EQ(std::count(states.begin(), states.end(), HydrocapSessionState::Recording), 0)
        << "观察者收到了 Recording：失败被 transition(Recording) 又翻回来了";
    EXPECT_EQ(observer.errors().size(), 1U) << "只该上报首个错误";
}

TEST(RecordingSessionTest, SecondaryStartupFailureDoesNotHideEncoderRootCause)
{
    Harness harness;
    harness.enableAudio();
    harness.config.video.enabled = false;
    FirstBlockRejectedSourceFactory sources;
    sources.failStart = true;
    session::HydrocapDefaultSessionFactory factory(sources, harness.encoders, harness.muxers);
    auto result = factory.create(harness.config);
    ASSERT_TRUE(result.ok());
    auto recording = std::move(result).value();
    recording->attach(&harness.observer);
    EXPECT_EQ(recording->failureSummary().count, 0U);
    const auto started = recording->start();
    EXPECT_EQ(started.code(), HydrocapErrorCode::InvalidArgument);
    const auto failures = recording->failureSummary();
    EXPECT_EQ(failures.count, 2U);
    EXPECT_EQ(failures.stateAtFailure, HydrocapSessionState::Preparing);
    EXPECT_EQ(failures.first.message(), started.message());
    EXPECT_EQ(failures.last.code(), HydrocapErrorCode::DeviceUnavailable);
    EXPECT_EQ(failures.byCode[static_cast<std::size_t>(HydrocapErrorCode::InvalidArgument)], 1U);
    EXPECT_EQ(failures.byCode[static_cast<std::size_t>(HydrocapErrorCode::DeviceUnavailable)], 1U);
    EXPECT_EQ(harness.observer.errors().size(), 1U);
    const auto stopped = recording->stop();
    EXPECT_EQ(stopped.status().message(), started.message());
    EXPECT_EQ(recording->failureSummary().count, 2U);
}

TEST(RecordingSessionTest, FlightHistoryIsBoundedAndExcludesFramesOutsideTheFailureWindow)
{
    session::HydrocapFlightHistory history;
    constexpr auto capacity = session::HydrocapFlightHistory::capacity;
    for (std::size_t i = 0; i <= capacity; ++i) {
        history.begin();
        history.packet(4000);
        history.finish(static_cast<std::int64_t>(i) * 1000, static_cast<std::int64_t>(i), 9000,
                       i == capacity ? HydrocapErrorCode::MuxFailed : HydrocapErrorCode::Ok);
    }
    std::string snapshot;
    const auto end = static_cast<std::int64_t>(capacity) * 1000;
    history.appendTo(snapshot, "video", end);
    EXPECT_EQ(std::count(snapshot.begin(), snapshot.end(), '\n'), static_cast<std::ptrdiff_t>(capacity + 2));
    EXPECT_EQ(snapshot.find("\n1,"), std::string::npos);
    EXPECT_NE(snapshot.find("\n2,"), std::string::npos);
    EXPECT_NE(snapshot.find(",9,4,1,muxFailed\n"), std::string::npos);
    snapshot.clear();
    history.appendTo(snapshot, "video", end + session::HydrocapFlightHistory::windowNs);
    EXPECT_EQ(std::count(snapshot.begin(), snapshot.end(), '\n'), 3);
    EXPECT_NE(snapshot.find("muxFailed"), std::string::npos);
}

TEST(RecordingSessionTest, FlightHistoryOmitsHeaderWhenFailureWindowHasNoSamples)
{
    session::HydrocapFlightHistory history;
    std::string snapshot;
    history.appendTo(snapshot, "video", 0);
    EXPECT_TRUE(snapshot.empty()) << "没有样本时不能输出只有表头的空表";

    history.begin();
    history.packet(1000);
    history.finish(5000, 1, 7000, HydrocapErrorCode::Ok);
    // 样本在 failureNs 之后（relative > 0）与早于窗口（relative < -windowNs）都不算。
    history.appendTo(snapshot, "video", 4999);
    EXPECT_TRUE(snapshot.empty());
    history.appendTo(snapshot, "video", 5000 + session::HydrocapFlightHistory::windowNs + 1);
    EXPECT_TRUE(snapshot.empty());

    history.appendTo(snapshot, "video", 5000);
    EXPECT_NE(snapshot.find("video: frame,relative_us"), std::string::npos);
    EXPECT_NE(snapshot.find("\n1,0,1,7,1,1,ok\n"), std::string::npos);
}

TEST(RecordingSessionTest, PauseRecordsErrorRaisedWhileStoppingSourcesAndNeverPublishesPaused)
{
    Harness harness;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());
    ASSERT_TRUE(harness.emit(0).ok());

    auto* source = harness.sources.lastVideoSource();
    harness.muxers.lastMuxer()->failOnWrite(true);
    // 采集源 stop() 的钩子在 sink 解绑前跑：此刻 pause() 正在 stopSources() 里，
    // 状态仍是 Recording、闸门仍开着，这一帧会真的编码并写盘失败 → recordError。
    source->setStopHook([&harness] { (void)harness.emit(1); });

    const HydrocapStatus paused = harness.session->pause();
    source->setStopHook({});
    EXPECT_FALSE(paused.ok()) << "停源期间已经记录了错误，pause() 不能再报成功";
    EXPECT_EQ(paused.code(), HydrocapErrorCode::MuxFailed);
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Failed)
        << "pause() 把已记录的失败覆盖成了 Paused";

    const auto errors = harness.observer.errors();
    ASSERT_EQ(errors.size(), 1U) << "只该上报首个错误";
    EXPECT_EQ(errors.front().message(), paused.message())
        << "调用方必须拿到 recordError 记下的同一个首错";
    const auto states = harness.observer.states();
    EXPECT_EQ(std::count(states.begin(), states.end(), HydrocapSessionState::Failed), 1);
    EXPECT_EQ(std::count(states.begin(), states.end(), HydrocapSessionState::Paused), 0)
        << "观察者收到 onError/Failed 之后不该再收到 Paused";
}

TEST(RecordingSessionTest, PauseReportsTheStopFailureWithTheSameContextAsTheObserver)
{
    // pause() 停采集失败时，调用方与观察者必须拿到**同一句**说明：只给调用方一句
    // 光秃秃的 "capture device disappeared"，他不知道停在哪一步；两边不一致更糟——
    // 日志里有一条带上下文的、手里却没有，对账时无从下手。
    StopFailingSourceFactory sources;
    test::HydrocapFakeEncoderFactory encoders;
    test::HydrocapFakeMuxerFactory muxers;
    session::HydrocapDefaultSessionFactory factory(sources, encoders, muxers);

    config::HydrocapRecordingConfig config;
    config.video.enabled = true;
    config.video.format = kFormat;
    config.audio.enabled = false;
    config.output.directory = std::filesystem::temp_directory_path() / "hydrocap-session-fake";
    config.output.nameTemplate = "fake";
    config.output.container = "mp4";
    config.output.fastStart = true;

    auto created = factory.create(config);
    ASSERT_TRUE(created.ok()) << created.status().message();
    auto session = std::move(created).value();
    RecordingObserver observer;
    session->attach(&observer);
    ASSERT_TRUE(session->start().ok());

    const HydrocapStatus paused = session->pause();
    ASSERT_FALSE(paused.ok()) << "采集源 stop() 失败，pause() 不该报成功";
    EXPECT_EQ(paused.code(), HydrocapErrorCode::DeviceUnavailable)
        << "错误码要原样透出，不能由会话自己换一个";
    EXPECT_NE(paused.message().find("while pausing the capture sources"), std::string_view::npos)
        << "返回给调用方的状态缺了上下文：只有\"失败了\"，没有\"停在哪一步\"";
    EXPECT_EQ(session->state(), HydrocapSessionState::Failed);

    const auto errors = observer.errors();
    ASSERT_EQ(errors.size(), 1U) << "只该上报首个错误";
    EXPECT_EQ(errors.front().message(), paused.message())
        << "观察者与调用方收到的说明不是同一句，两边对不上账";
    EXPECT_EQ(errors.front().code(), paused.code());

    // 失败态下再 stop()：清掉半成品，同时把同一个原因交回来（别被后续错误盖掉）。
    const auto stopped = session->stop();
    ASSERT_FALSE(stopped.ok());
    EXPECT_EQ(stopped.status().message(), paused.message())
        << "首个错误被盖掉了，真正的原因就再也查不到";
}

TEST(RecordingSessionTest, RebaseUsesTheInputTimelineWhenTheEncoderDelaysPackets)
{
    // 编码器缓存一帧才出包（模拟带重排 / lookahead 的编码器）：帧已经交给它了，
    // 包还没出来，所以"已写出的包数"仍是 0，而"已喂进去的帧数"已经是 1。
    // 如果接续基准取"输出包的 pts"，恢复后的这一帧就会被算到还在编码器里的
    // 那一帧之前，编码器收到非单调输入——表现是恢复后画面卡一下。
    Harness harness;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    auto* encoder = harness.encoders.lastVideoEncoder();
    ASSERT_NE(encoder, nullptr);
    encoder->setPacketDelay(1);

    const HydrocapMediaTime interval = media::frameInterval(kFormat.frameRate);
    ASSERT_TRUE(harness.sources.lastVideoSource()->emitFrame(HydrocapMediaTime{0}).ok());
    EXPECT_TRUE(harness.muxers.lastMuxer()->packets().empty())
        << "延迟模式下这一帧还压在编码器里，不该已经出包";

    ASSERT_TRUE(harness.session->pause().ok());
    ASSERT_TRUE(harness.session->resume().ok());

    // 暂停后采集源时钟重新对齐，pts 回到 0。
    ASSERT_TRUE(harness.sources.lastVideoSource()->emitFrame(HydrocapMediaTime{0}).ok());
    ASSERT_TRUE(harness.session->stop().ok());

    const auto& packets = harness.muxers.lastMuxer()->packets();
    ASSERT_EQ(packets.size(), 2U);
    EXPECT_EQ(packets[0].pts(), HydrocapMediaTime{0});
    EXPECT_EQ(packets[1].pts(), interval)
        << "恢复帧必须接在已交给编码器的那一帧之后；接在 0 会出现两个相同的 pts";
}

TEST(RecordingSessionTest, AudioPacketsDoNotCountAsVideoFrames)
{
    // 接口把 frameCount 写成"视频帧数（纯音频会话为 0）"、fps 写成"实际采集帧率"。
    // 音频包走同一条 routePacket，如果计数还是"每个包 +1"，两个值会同时偏大
    // 两三倍（48 kHz / 1024 采样 ≈ 47 包/秒）。
    Harness harness;
    harness.enableAudio();
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    // 音频轨由 openPipeline 自己 addStream：视频占 0，音频必须是另一条。
    ASSERT_EQ(harness.muxers.lastMuxer()->streams().size(), 2U);

    const HydrocapMediaTime interval = media::frameInterval(kFormat.frameRate);
    for (int index = 0; index < 3; ++index) {
        ASSERT_TRUE(harness.emit(index).ok());
        ASSERT_TRUE(harness.emitAudio(480, interval * index).ok());
    }

    // 4 个音频包（预热一块 + 手动三块）与 3 个视频包都写进了封装器，视频帧只有 3。
    std::size_t videoPackets = 0;
    std::size_t audioPackets = 0;
    for (const auto& packet : harness.muxers.lastMuxer()->packets()) {
        (packet.kind() == media::HydrocapMediaKind::Video ? videoPackets : audioPackets) += 1;
    }
    EXPECT_EQ(videoPackets, 3U);
    EXPECT_GE(audioPackets, 4U);

    const auto stats = harness.session->stats();
    // 容差比"只有帧间隔"时宽一点：视频时间轴带着起始偏移（按音频首块内容起点后移的
    // 那一块），它会算进 fps 的分母。偏移量级是毫秒，30 fps 下约 0.3~0.9。
    EXPECT_NEAR(stats.fps, 30.0, 2.0)
        << "fps 按视频帧算：3 帧覆盖 0.1 s（最后一帧 pts 66.7 ms 加上它自己那一格），"
           "得 30；把音频包算进来会变成 90 以上";
    EXPECT_EQ(stats.frameCount, 3U) << "stats 里的帧数同样只数视频包（CLI --status 的 frames_written）";

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok());
    EXPECT_EQ(stopped.value().frameCount, 3U)
        << "接口承诺的是\"视频帧数\"，音频包不能计入";
}

TEST(RecordingSessionTest, InterleavedAudioPacketsDoNotRewindTheElapsedTime)
{
    // 音视频是两条独立的流，各有自己的时间基与零点，交错写入时"最后写进去的包"
    // 完全可能是音频，而它的 pts 更早。若进度只记一个"最后一个包"，elapsed 会从
    // 66.7 ms 掉回 56.7 ms——进度条和计时器就开始倒退。
    Harness harness;
    harness.enableAudio();
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    const HydrocapMediaTime interval = media::frameInterval(kFormat.frameRate);

    for (int index = 0; index < 3; ++index) {
        ASSERT_TRUE(harness.emit(index).ok());
        if (index > 0) {
            // 音频块比同帧视频早 10 ms，且是后写进去的——正是"后到的包 pts 更小"的场景。
            ASSERT_TRUE(harness.emitAudio(480, interval * index - HydrocapMediaTime{10'000'000}).ok());
        }
    }

    // 最后写入的是音频块（56.7 ms），而视频已经到 66.7 ms。
    const auto& packets = harness.muxers.lastMuxer()->packets();
    ASSERT_GE(packets.size(), 5U);
    ASSERT_EQ(packets.back().kind(), media::HydrocapMediaKind::Audio);
    EXPECT_EQ(packets.back().pts(), interval * 2 - HydrocapMediaTime{10'000'000});

    // 视频整条时间轴带着起始偏移（按音频首块内容起点后移的量），所以期望值从
    // **实际的首个视频包**推，而不是写死 interval*N。偏移本身不是这条用例要验的东西，
    // 但它会让绝对时间戳整体平移。
    HydrocapMediaTime firstVideoPts{-1};
    for (const auto& packet : packets) {
        if (packet.kind() == media::HydrocapMediaKind::Video) {
            firstVideoPts = packet.pts();
            break;
        }
    }
    ASSERT_GE(firstVideoPts.count(), 0) << "没有视频包";
    const HydrocapMediaTime expectedEnd = firstVideoPts + interval * 3;

    const auto stats = harness.session->stats();
    EXPECT_EQ(stats.elapsed, expectedEnd)
        << "elapsed 是\"已录制时长\"，算到最后一帧的**结束**（66.7 + 33.3 = 100 ms）；"
           "被最后写入的音频包覆盖就会倒退成 56.7 + 21 = 77.7 ms";
    EXPECT_NEAR(stats.fps, 30.0, 2.0)
        << "fps 的分子只数视频包，分母必须是视频自己的时间（66.7 ms 加一格 = 100 ms）；"
           "拿被音频拖短的进度当分母会虚高到约 33";

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok());
    EXPECT_EQ(stopped.value().duration, expectedEnd)
        << "产物时长取各流\"最大 pts + 该包时长\"的最大值："
           "视频 66.7+33.3 胜过音频 56.7+21，也才和容器 mvhd 对得上";
}

TEST(RecordingSessionTest, SamePtsPacketDoesNotRewriteTheTailDuration)
{
    // 尾包时长属于"最大 pts 那个包"。采集端在一次时钟重置后完全可能连交两块 pts 相同、
    // 采样数不同的音频；后到那块若也改写时长，尾包时长就取决于到达顺序，elapsed 与
    // result.duration 会随之长短一截——同一段素材两次录制给出两个时长。
    Harness harness;
    harness.enableAudio();
    harness.config.video.enabled = false; // 只看音频自己的账，别让视频把结果盖住
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    // start() 的预热那块已经写下 pts = 0、480 采样（10 ms），它是这条流的首包。
    ASSERT_TRUE(harness.emitAudio(480, HydrocapMediaTime{0}).ok());
    // 同 pts、960 采样（20 ms）：pts 没变大，它不该成为尾包。
    ASSERT_TRUE(harness.emitAudio(960, HydrocapMediaTime{0}).ok());

    EXPECT_EQ(harness.session->stats().elapsed, HydrocapMediaTime{10'000'000})
        << "同 pts 的后到包改写了尾包时长：先到那块的 10 ms 被 20 ms 盖掉了";

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok()) << stopped.status().message();
    EXPECT_EQ(stopped.value().duration, HydrocapMediaTime{10'000'000});
}

TEST(RecordingSessionTest, AudioPacketsGoToTheirOwnStream)
{
    // 编码器填的是**自己的局部编号**（音频编码器的第一路同样是 0），只有单轨时才恰好
    // 等于 addStream() 的返回值。会话若拿视频的索引去改写所有包，AAC 包就会被写进
    // H.264 轨：文件能生成、能播，但没声音。封装器只校验索引在不在范围内，帮不上忙。
    Harness harness;
    harness.enableAudio();
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    for (int index = 0; index < 3; ++index) {
        ASSERT_TRUE(harness.emit(index).ok());
        ASSERT_TRUE(harness.emitAudio(480, media::frameInterval(kFormat.frameRate) * index).ok());
    }

    const auto& packets = harness.muxers.lastMuxer()->packets();

    int videoPackets = 0;
    int audioPackets = 0;
    for (const auto& packet : packets) {
        if (packet.kind() == media::HydrocapMediaKind::Video) {
            EXPECT_EQ(packet.streamIndex(), 0) << "视频包被改到了别的轨";
            ++videoPackets;
        } else if (packet.kind() == media::HydrocapMediaKind::Audio) {
            EXPECT_EQ(packet.streamIndex(), 1) << "音频包被写进了视频轨";
            ++audioPackets;
        } else {
            ADD_FAILURE() << "本用例不该出现别的模态";
        }
    }
    EXPECT_EQ(videoPackets, 3);
    EXPECT_EQ(audioPackets, 4) << "3 块手动推的 + 预热那 1 块";
}

TEST(RecordingSessionTest, PauseResumePutsBothStreamsOnTheSameAnchor)
{
    // 暂停恢复时两路源的 pts 都会回到 0。若各按各的"上一帧 + 一格"接续，
    // 视频与音频就会各自落在不同的位置上——每暂停一次，音画就错开一次。
    // 所以两路必须共用同一个 anchor：暂停时算出的时间轴终点。
    Harness harness;
    harness.enableAudio();
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    const HydrocapMediaTime interval = media::frameInterval(kFormat.frameRate);
    ASSERT_TRUE(harness.emit(0).ok());   // 视频 0
    ASSERT_TRUE(harness.emit(1).ok());   // 视频 33.3
    ASSERT_TRUE(harness.emitAudio(480, HydrocapMediaTime{0}).ok());          // 音频 0
    ASSERT_TRUE(harness.emitAudio(480, HydrocapMediaTime{10'000'000}).ok()); // 音频 10

    ASSERT_TRUE(harness.session->pause().ok());

    // 暂停前的包已经全部写给封装器了（pause 不 flush 编码器，但假编码器逐帧出包）。
    // 记下视频的最后一帧：anchor = 它的 pts + 一帧，所以期望值不能写死 66.7 ms——
    // 起始偏移（视频按音频首块内容起点后移的那一块/几毫秒）会让整条视频时间轴平移。
    const auto& packetsBefore = harness.muxers.lastMuxer()->packets();
    const std::size_t beforeCount = packetsBefore.size();
    HydrocapMediaTime lastPrePauseVideo{-1};
    for (const auto& packet : packetsBefore) {
        if (packet.kind() == media::HydrocapMediaKind::Video) {
            lastPrePauseVideo = packet.pts();
        }
    }
    ASSERT_GE(lastPrePauseVideo.count(), 0) << "暂停前没有视频包";
    const HydrocapMediaTime expected = lastPrePauseVideo + interval;

    ASSERT_TRUE(harness.session->resume().ok());

    // 恢复后两路都从 0 重新开始（源的行为），会话必须把它们接到同一个位置上。
    ASSERT_TRUE(harness.emit(0).ok());
    ASSERT_TRUE(harness.emitAudio(480, HydrocapMediaTime{0}).ok());

    const auto& packets = harness.muxers.lastMuxer()->packets();
    ASSERT_GE(packets.size(), beforeCount + 2U);

    HydrocapMediaTime resumedVideo{-1};
    HydrocapMediaTime resumedAudio{-1};
    for (std::size_t index = beforeCount; index < packets.size(); ++index) {
        const auto& packet = packets[index];
        if (packet.kind() == media::HydrocapMediaKind::Video && resumedVideo.count() < 0) {
            resumedVideo = packet.pts();
        } else if (packet.kind() == media::HydrocapMediaKind::Audio && resumedAudio.count() < 0) {
            resumedAudio = packet.pts();
        }
    }
    ASSERT_GE(resumedVideo.count(), 0) << "恢复之后没有视频包";
    ASSERT_GE(resumedAudio.count(), 0) << "恢复之后没有音频包";
    EXPECT_EQ(resumedVideo, expected) << "视频没有接在暂停前的终点之后";
    EXPECT_EQ(resumedAudio, expected)
        << "音频与视频接到了不同的位置，恢复之后音画就错开了";

    ASSERT_TRUE(harness.session->stop().ok());
}

TEST(RecordingSessionTest, VideoClockIsShiftedByTheAudioFirstBlock)
{
    // 音频先起、等到首块，再起视频。视频的起点（videoOrigin）比音频首块的**内容起点**晚。
    //
    // 首块在 arrival 交付，内容覆盖 [arrival - 一块, arrival]；预热在 arrival 之后立刻
    // 返回、视频紧接着开始。所以视频要后移的量 ≈ **一块**，与设备打开/首块延迟无关：
    // 延迟只决定音频首块多晚出现，而视频也一直等到它出现才开始，两者一起往后走。
    //
    // 假源用 60 ms 启动延迟造出"首块不是立刻到"的场景。旧算法按 start() 返回时刻算，
    // 会把视频后移整整 60 ms（比声音慢 50 ms）；这一条钉住"只按一块平移"。
    Harness harness;
    harness.sources.setAudioStartDelay(std::chrono::milliseconds{60});
    harness.enableAudio();
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    ASSERT_TRUE(harness.emit(0).ok());

    // 音频的首块在 start() 里就交出去了，所以这里不能看 packets.front()，要按模态找。
    HydrocapMediaTime videoPts{-1};
    HydrocapMediaTime audioPts{-1};
    for (const auto& packet : harness.muxers.lastMuxer()->packets()) {
        if (packet.kind() == media::HydrocapMediaKind::Video && videoPts.count() < 0) {
            videoPts = packet.pts();
        } else if (packet.kind() == media::HydrocapMediaKind::Audio && audioPts.count() < 0) {
            audioPts = packet.pts();
        }
    }
    ASSERT_GE(videoPts.count(), 0) << "没有视频包";
    ASSERT_GE(audioPts.count(), 0) << "没有音频包";
    // 一块 = 480 采样 @ 48 kHz = 10 ms；上下界留出调度抖动，但必须明显小于 60 ms。
    EXPECT_GE(videoPts.count(), 5'000'000)
        << "视频首帧没有后移：它应该落在音频首块的内容起点之后";
    EXPECT_LE(videoPts.count(), 40'000'000)
        << "平移量应该只有一块，不是整个设备启动延迟（那会让画面比声音快 50 ms）";
    EXPECT_EQ(audioPts, HydrocapMediaTime{0}) << "音频是主时钟，自己的起点不动";

    ASSERT_TRUE(harness.session->stop().ok());
}

TEST(RecordingSessionTest, VideoOffsetUsesTheFirstAudioArrivalNotItsEncodeTime)
{
    // 预热信号在"编码 + 写盘"之后才放，而视频要等信号返回才开始。所以从音频首块
    // **到达**到视频开始之间隔着这段编码耗时；视频偏移必须把它算进去，否则画面会
    // 比声音提前整整一个编码耗时（真机上 1~3 ms，编码器忙时会更大）。
    Harness harness;
    harness.sources.setAudioStartDelay(std::chrono::milliseconds{10});
    harness.encoders.setAudioEncodeDelay(std::chrono::milliseconds{80});
    harness.enableAudio();
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    ASSERT_TRUE(harness.emit(0).ok());

    HydrocapMediaTime videoPts{-1};
    HydrocapMediaTime audioPts{-1};
    for (const auto& packet : harness.muxers.lastMuxer()->packets()) {
        if (packet.kind() == media::HydrocapMediaKind::Video && videoPts.count() < 0) {
            videoPts = packet.pts();
        } else if (packet.kind() == media::HydrocapMediaKind::Audio && audioPts.count() < 0) {
            audioPts = packet.pts();
        }
    }
    ASSERT_GE(videoPts.count(), 0);
    ASSERT_GE(audioPts.count(), 0);
    // 首块 10 ms + 编码 80 ms ≈ 90 ms。用"处理完"的时刻当音频起点只会得到 10 ms。
    EXPECT_GE(videoPts.count(), 70'000'000)
        << "视频偏移没把首块的编码耗时算进去：画面会比声音提前一个编码耗时";
    EXPECT_LE(videoPts.count(), 200'000'000);
    EXPECT_EQ(audioPts, HydrocapMediaTime{0});

    ASSERT_TRUE(harness.session->stop().ok());
}

TEST(RecordingSessionTest, LateFirstAudioBlockIsShiftedToItsArrivalTime)
{
    // 预热超时（回环静默时常见）之后音频才出第一块：视频已经当主时钟起跑了。
    // 音频源的 pts 0 只是"本路第一块"的约定，不代表它发生在录制零点。不补这一下，
    // 这块声音会被写到文件开头——听感是"声音比画面早几百毫秒甚至几秒"。
    Harness harness;
    harness.sources.setAudioEmitOnStart(false); // 预热会一直等到超时
    harness.enableAudio();
    ASSERT_TRUE(harness.create());

    const auto startBegan = std::chrono::steady_clock::now();
    ASSERT_TRUE(harness.session->start().ok());
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startBegan);
    ASSERT_GE(waited.count(), 250) << "用例前提不成立：预热没有走超时分支";

    // 视频先录一帧（此时视频是主时钟），然后音频才交出它的首块。
    ASSERT_TRUE(harness.emit(0).ok());
    ASSERT_TRUE(harness.emitAudio(480, HydrocapMediaTime{0}).ok());

    HydrocapMediaTime videoPts{-1};
    HydrocapMediaTime audioPts{-1};
    for (const auto& packet : harness.muxers.lastMuxer()->packets()) {
        if (packet.kind() == media::HydrocapMediaKind::Video && videoPts.count() < 0) {
            videoPts = packet.pts();
        } else if (packet.kind() == media::HydrocapMediaKind::Audio && audioPts.count() < 0) {
            audioPts = packet.pts();
        }
    }
    ASSERT_GE(videoPts.count(), 0) << "没有视频包";
    ASSERT_GE(audioPts.count(), 0) << "没有音频包";
    EXPECT_EQ(videoPts, HydrocapMediaTime{0}) << "音频没出数据之前，视频就是主时钟";
    // 音频首块晚到约 300 ms（预热超时）；它的内容结束于到达时刻，所以要落在
    // [到达 - 一块] ≈ 290 ms 之后，而不是 0。
    EXPECT_GE(audioPts.count(), 200'000'000)
        << "晚到的首块还落在 0：它的内容其实发生在几百毫秒之后，声音会整体提前";
    EXPECT_LE(audioPts.count(), 600'000'000) << "平移量不该超过实际等待量太多";

    ASSERT_TRUE(harness.session->stop().ok());
}

TEST(RecordingSessionTest, MixModeAlsoUsesTheAudioBlockAsTheVideoShift)
{
    // 混音路径的预热信号在"混音器接收首块"时就放了，此时还没有任何混合输出，
    // encodeAudioFrame 一次都没跑过。若"一块"的时长只在 encodeAudioFrame 里记，
    // 视频偏移会少算一块（混音录像画面比声音快约 10 ms）。
    Harness harness;
    harness.enableAudio();
    config::HydrocapAudioTrackConfig system{};
    system.enabled = true;
    system.loopback = true;
    system.format = harness.config.audio.format;
    harness.config.audioMixWith = system;
    // 真实设备的首块在 start() 返回之后才到；同步在 start() 里交付的替身会让首块内容
    // 早于录制零点（物理上不可能），偏移会被"不越过音频零点"的夹取吃掉。用 30 ms
    // 延迟把场景拉回真实时序。
    harness.sources.setAudioStartDelay(std::chrono::milliseconds{30});
    ASSERT_TRUE(harness.create());

    const auto startBegan = std::chrono::steady_clock::now();
    ASSERT_TRUE(harness.session->start().ok());
    const auto startCost = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startBegan);
    EXPECT_LT(startCost.count(), 250) << "混音模式的 start() 不该等满预热超时";

    ASSERT_TRUE(harness.emit(0).ok());

    HydrocapMediaTime videoPts{-1};
    for (const auto& packet : harness.muxers.lastMuxer()->packets()) {
        if (packet.kind() == media::HydrocapMediaKind::Video && videoPts.count() < 0) {
            videoPts = packet.pts();
            break;
        }
    }
    ASSERT_GE(videoPts.count(), 0) << "没有视频包";
    EXPECT_GE(videoPts.count(), 5'000'000)
        << "混音路径的视频偏移少算了一块：这里取不到已编码音频的块长";
    EXPECT_LE(videoPts.count(), 40'000'000);

    // 收尾的零帧检查要求两路都交过帧。第二路的首块也被 30 ms 延迟推迟了，测试停得
    // 比它早，这里补一块，免得用例变成"设备没供数"的失败。
    ASSERT_TRUE(harness.sources.audioSourceAt(1)->emitFrames(480, HydrocapMediaTime{0}).ok());

    ASSERT_TRUE(harness.session->stop().ok());
}

TEST(RecordingSessionTest, AudioPreheatTimeoutKeepsTheVideoClockAtZero)
{
    // 回环空闲时设备可能一块都不出（`docs/04` §7 有实测：采集线程在跑、一块没交上来）。
    // 等满 300 ms 之后，那个"起点"背后没有任何音频数据，再按它平移视频，结果就是
    // 文件开头白空 0.3 秒。音频没有首块时，视频就是主时钟。
    Harness harness;
    harness.sources.setAudioEmitOnStart(false); // 预热会一直等到超时
    harness.enableAudio();
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    ASSERT_TRUE(harness.emit(0).ok());

    const auto& packets = harness.muxers.lastMuxer()->packets();
    ASSERT_FALSE(packets.empty());
    ASSERT_EQ(packets.front().kind(), media::HydrocapMediaKind::Video);
    EXPECT_EQ(packets.front().pts(), HydrocapMediaTime{0})
        << "音频一块都没出时仍按 start 返回的时刻平移了视频，文件开头会白空一段";

    ASSERT_TRUE(harness.session->stop().ok());
}

TEST(RecordingSessionTest, StartReturnsOnlyAfterTheFirstAudioBlockIsProcessed)
{
    // 预热信号的含义是"这一段已经处理完（它产生的输出都已落盘）"，不是"这一段到了"。
    // 信号若放在编码之前，start() 会在首块还没处理完时就返回，调用方"start 之后立刻读包表"
    // 就只能靠运气。
    //
    // 这里验的不是"一定有包"：假编码器一块出一包，所以能看见包；真 AAC 要攒满 1024 采样才吐
    // 第一帧（docs/06 §7.3），而设备一块通常 480，start() 返回时音频轨可能还是空的。
    // 看见包就证明编码与写盘都走完了——写盘是同步交接，write() 返回即已落盘。
    //
    // 两个延迟缺一不可：start 延迟让首块由独立线程晚一点交（否则 emitFrames 在
    // 音频源的 start() 里就同步跑完了，两种情况都一样）；编码延迟把"信号放早了"
    // 的窗口拉成 80 ms，让差别从偶发变成必然。
    Harness harness;
    harness.sources.setAudioStartDelay(std::chrono::milliseconds{10});
    harness.encoders.setAudioEncodeDelay(std::chrono::milliseconds{80});
    harness.enableAudio();
    ASSERT_TRUE(harness.create());

    ASSERT_TRUE(harness.session->start().ok());

    // 一帧视频都没 emit：此刻封装器里若有包，只可能是预热那段音频。
    const auto& packets = harness.muxers.lastMuxer()->packets();
    ASSERT_FALSE(packets.empty()) << "start() 返回时首块音频还没处理完：预热信号放早了";
    EXPECT_EQ(packets.front().kind(), media::HydrocapMediaKind::Audio);

    ASSERT_TRUE(harness.session->stop().ok());
}

TEST(RecordingSessionTest, UnregisteredMediaKindIsRejectedInsteadOfRidingTheVideoStream)
{
    // 没有音频轨时的音频包：宁可整场失败，也不能塞进视频轨。
    // 封装器只查索引范围，查不出"这个包进错了轨"，所以这道判断只能由会话来做。
    Harness harness;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    auto* encoder = harness.encoders.lastVideoEncoder();
    ASSERT_NE(encoder, nullptr);
    encoder->setExtraAudioPacketsPerFrame(1);

    const HydrocapStatus written = harness.emit(0);
    EXPECT_FALSE(written.ok());
    EXPECT_EQ(written.code(), HydrocapErrorCode::Internal)
        << "这是会话自己的装配错误（包来自它自己开的编码器，却没有对应的轨），"
           "不是调用方的用法问题，所以不该报 FailedPrecondition";
    EXPECT_NE(written.message().find("audio"), std::string_view::npos)
        << "错误信息要点出是哪条流没注册，否则只看到\"失败\"无从下手";

    for (const auto& packet : harness.muxers.lastMuxer()->packets()) {
        EXPECT_NE(packet.kind(), media::HydrocapMediaKind::Audio)
            << "没有音频轨时，音频包一个都不该进封装器";
    }
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Failed);
}

TEST(RecordingSessionTest, MuxFailureFailsTheSessionAndDropsThePartialFile)
{
    Harness harness;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    harness.muxers.lastMuxer()->failOnWrite(true);

    const HydrocapStatus written = harness.emit(0);
    EXPECT_EQ(written.code(), HydrocapErrorCode::MuxFailed);
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Failed);
    const auto errors = harness.observer.errors();
    ASSERT_EQ(errors.size(), 1U);
    EXPECT_EQ(errors.front().code(), HydrocapErrorCode::MuxFailed);

    // 失败后 stop 只清理并交回首个错误，不"复活"会话。
    const auto stopped = harness.session->stop();
    ASSERT_FALSE(stopped.ok());
    EXPECT_EQ(stopped.status().code(), HydrocapErrorCode::MuxFailed);
    EXPECT_TRUE(harness.muxers.lastMuxer()->aborted());
    EXPECT_FALSE(harness.muxers.lastMuxer()->finalized());
}

TEST(RecordingSessionTest, FinalizeFailureFailsTheSessionAndDiscardsTheFile)
{
    // 与上一条的区别：错在**最后一步**。此时文件已经写满整段画面，只是缺 moov。
    // 会话必须放弃它，而不是把"能打开、不能播"的文件留在磁盘上。
    Harness harness;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());
    ASSERT_TRUE(harness.emit(0).ok());

    harness.muxers.lastMuxer()->failOnFinalize(true);

    const auto stopped = harness.session->stop();
    ASSERT_FALSE(stopped.ok());
    EXPECT_EQ(stopped.status().code(), HydrocapErrorCode::MuxFailed);
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Failed);
    EXPECT_EQ(harness.countOf("mux:finalize"), 0U) << "失败的 finalize 不该记成收尾成功";
    EXPECT_TRUE(harness.muxers.lastMuxer()->aborted()) << "收尾失败必须放弃半成品";
    EXPECT_FALSE(harness.muxers.lastMuxer()->finalized());
}

TEST(RecordingSessionTest, StopDoesNotInterleaveWithResume)
{
    // resume() 先改状态、再启动采集源，中间那一瞬如果被 stop() 插进来，stop() 会跑完
    // 整个收尾，随后 resume() 又把采集源启起来——会话已经 Completed，采集线程却活着。
    // 用假源的 start 钩子把这个窗口固定住：resume() 卡在钩子里时，让 stop() 并发进来。
    Harness harness;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());
    ASSERT_TRUE(harness.session->pause().ok());

    auto* source = harness.sources.lastVideoSource();
    ASSERT_NE(source, nullptr);

    std::mutex gateMutex;
    std::condition_variable gate;
    bool entered = false;
    bool released = false;
    source->setStartHook([&gateMutex, &gate, &entered, &released] {
        std::unique_lock lock(gateMutex);
        entered = true;
        gate.notify_all();
        gate.wait(lock, [&released] { return released; });
    });

    std::thread resumer{[&harness] { (void)harness.session->resume(); }};
    {
        std::unique_lock lock(gateMutex);
        ASSERT_TRUE(gate.wait_for(lock, std::chrono::seconds{5}, [&entered] { return entered; }))
            << "resume() 没有走到采集源的 start()";
    }

    // resume() 此刻停在钩子里，状态已是 Recording、采集源还没起来。放 stop() 进来。
    std::thread stopper{[&harness] { (void)harness.session->stop(); }};
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    {
        std::lock_guard lock(gateMutex);
        released = true;
    }
    gate.notify_all();
    resumer.join();
    stopper.join();

    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Completed);
    EXPECT_FALSE(source->running())
        << "会话已完成，采集源却还绑着 sink：stop() 与 resume() 交错了";
    EXPECT_TRUE(harness.muxers.lastMuxer()->finalized());
}

TEST(RecordingSessionTest, SourceCreationFailureRemovesThePartialFile)
{
    // start() 中途失败是最容易漏掉的一条：封装器已经 open（文件已建）、可能已写头，
    // 然后采集源建不出来。此时必须 abort 掉文件、状态转 Failed，stop() 原样交回原因。
    Harness harness;
    ASSERT_TRUE(harness.create());
    harness.sources.failWith(HydrocapStatus{HydrocapErrorCode::DeviceUnavailable, "no capture device"});

    const HydrocapStatus started = harness.session->start();
    EXPECT_EQ(started.code(), HydrocapErrorCode::DeviceUnavailable);
    EXPECT_NE(started.message().find("no capture device"), std::string_view::npos)
        << "原始错误说明不能被改写成别的";
    EXPECT_NE(started.message().find("video source"), std::string_view::npos)
        << "失败在哪一步要看得出来";
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Failed);

    // 文件是在源之前建的：这条断言保证"失败发生在 open 之后"，否则本用例等于没测。
    ASSERT_NE(harness.indexOf("mux:open"), harness.events.size()) << "封装器没有被打开过";
    EXPECT_TRUE(harness.muxers.lastMuxer()->aborted()) << "已建出来的空壳文件必须放弃";
    EXPECT_FALSE(harness.muxers.lastMuxer()->finalized());

    const auto stopped = harness.session->stop();
    EXPECT_FALSE(stopped.ok());
    EXPECT_EQ(stopped.status().code(), HydrocapErrorCode::DeviceUnavailable);
}

TEST(RecordingSessionTest, StopFromErrorCallbackIsRejectedInsteadOfDeadlocking)
{
    // 回调都在"持着生命周期锁的那段代码"里触发，回调里再调 stop() 就是同一线程重复加锁。
    // 正确后果只有一种：返回 FailedPrecondition，而不是让 GUI 停在 onError 里不动。
    Harness harness;
    ASSERT_TRUE(harness.create());

    ReentrantObserver observer{*harness.session};
    observer.stopOnError(true);
    observer.stopOnFailed(true);
    harness.session->attach(&observer);

    harness.sources.failWith(HydrocapStatus{HydrocapErrorCode::DeviceUnavailable, "no capture device"});
    const HydrocapStatus started = harness.session->start();
    EXPECT_EQ(started.code(), HydrocapErrorCode::DeviceUnavailable);

    ASSERT_EQ(observer.stopCalls(), 2) << "onError 与 onStateChanged(Failed) 都应该被触发";
    EXPECT_EQ(observer.stopStatus().code(), HydrocapErrorCode::FailedPrecondition);
    EXPECT_NE(observer.stopStatus().message().find("callback"), std::string_view::npos)
        << "错误说明要能直接告诉调用方：这是从回调里调的";
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Failed) << "重入被拒不该把状态搞乱";

    // 回调返回之后，同一个调用既是合法的也是必要的：清理并交回首个错误。
    const auto stopped = harness.session->stop();
    EXPECT_EQ(stopped.status().code(), HydrocapErrorCode::DeviceUnavailable);
    EXPECT_TRUE(harness.muxers.lastMuxer()->aborted());
}

TEST(RecordingSessionTest, StopFromCompletedCallbackIsRejectedInsteadOfDeadlocking)
{
    // stop() 在锁内回调 onCompleted(结果)，回调里再 stop() 同样会撞锁。
    Harness harness;
    ASSERT_TRUE(harness.create());

    ReentrantObserver observer{*harness.session};
    observer.stopOnCompleted(true);
    harness.session->attach(&observer);

    ASSERT_TRUE(harness.session->start().ok());
    ASSERT_TRUE(harness.emit(0).ok());

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok()) << stopped.status().message()
                              << "回调里的重入调用不该影响本次收尾的结果";
    EXPECT_EQ(observer.stopCalls(), 1);
    EXPECT_EQ(observer.stopStatus().code(), HydrocapErrorCode::FailedPrecondition);
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Completed);
}

TEST(RecordingSessionTest, ObserverExceptionDuringStartFailureKeepsTheFirstErrorReachable)
{
    // 最容易毁掉"失败后 stop() 交回首个错误"这条承诺的写法：观察者在 onError 里抛。
    // 异常若穿出 recordError，后面的 transition(Failed) 就不会执行：状态停在 Preparing，
    // m_hasError 却已经置位——之后 stop() 只会回一句 "requires an active session"，
    // 真正的失败原因再也没人拿得到。
    Harness harness;
    ASSERT_TRUE(harness.create());
    ThrowingObserver observer;
    observer.throwOnError(true);
    observer.throwOnState(true);
    harness.session->attach(&observer);
    harness.sources.failWith(HydrocapStatus{HydrocapErrorCode::DeviceUnavailable, "no capture device"});

    const HydrocapStatus started = harness.session->start();
    EXPECT_EQ(started.code(), HydrocapErrorCode::DeviceUnavailable)
        << "回调异常不能被当成启动结果交给调用方";
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Failed)
        << "onError 抛异常不能让状态机停在 Preparing";

    const auto stopped = harness.session->stop();
    ASSERT_FALSE(stopped.ok());
    EXPECT_EQ(stopped.status().code(), HydrocapErrorCode::DeviceUnavailable)
        << "首个错误既不能被回调异常覆盖，也不能因为状态没推进而丢掉";
    EXPECT_NE(stopped.status().message().find("no capture device"), std::string_view::npos);
    EXPECT_TRUE(harness.observerThrew()) << "异常应该被记成诊断信息，而不是无声消失";
}

TEST(RecordingSessionTest, ObserverExceptionDoesNotTurnASuccessfulRecordingIntoAFailure)
{
    // 三处回调全部抛：状态通知、错误通知、完成通知。文件该是成品还是成品，
    // stop() 该交出结果还是交出结果——观察者的 bug 不该改写录制结果。
    Harness harness;
    ASSERT_TRUE(harness.create());
    ThrowingObserver observer;
    observer.throwOnState(true);
    observer.throwOnError(true);
    observer.throwOnCompleted(true);
    harness.session->attach(&observer);

    ASSERT_TRUE(harness.session->start().ok());
    for (int index = 0; index < 3; ++index) {
        ASSERT_TRUE(harness.emit(index).ok());
    }
    const auto stopped = harness.session->stop();

    ASSERT_TRUE(stopped.ok()) << stopped.status().message();
    EXPECT_EQ(stopped.value().frameCount, 3U);
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Completed);
    EXPECT_TRUE(harness.muxers.lastMuxer()->finalized()) << "收尾不能被回调异常打断";
    EXPECT_TRUE(harness.observerThrew());
}

TEST(RecordingSessionTest, ObserverExceptionOnTheCaptureThreadDoesNotTerminate)
{
    // 采集线程这条路最狠：异常穿出 acceptFrame 就一路穿出 std::thread 的入口函数，
    // 结果是 std::terminate —— 录制中途整个进程没了，文件也没了。
    Harness harness;
    ASSERT_TRUE(harness.create());
    ThrowingObserver observer;
    observer.throwOnError(true);
    harness.session->attach(&observer);
    ASSERT_TRUE(harness.session->start().ok());

    // 让第一条包写盘失败：encode 返回错误 → acceptFrame → recordError → onError 抛异常。
    harness.muxers.lastMuxer()->failOnWrite(true);

    bool escaped = false;
    std::thread capture{[&harness, &escaped] {
        try {
            (void)harness.emit(0);
        } catch (...) {
            escaped = true; // 走到这里说明会话把观察者的异常漏给了采集线程
        }
    }};
    capture.join();

    EXPECT_FALSE(escaped) << "回调异常穿出了帧入口；真实的采集线程上这就是 std::terminate";
    EXPECT_EQ(harness.session->state(), HydrocapSessionState::Failed)
        << "写盘失败本身仍须让会话失败，挡异常不是吞错误";
    EXPECT_TRUE(harness.observerThrew());
}

TEST(RecordingSessionTest, CallbackGuardOnlyBlocksTheSessionThatIsCalling)
{
    // 守卫是按会话对象判的，不是按线程：A 的回调里停 B 不会撞上同一把锁，
    // 拦它只是把一个安全的操作变成"莫名的 FailedPrecondition"（S6/S7 多会话就会遇到）。
    Harness a;
    Harness b;
    ASSERT_TRUE(a.create());
    ASSERT_TRUE(b.create());
    ASSERT_TRUE(b.session->start().ok());

    CrossSessionObserver observer{*b.session};
    a.session->attach(&observer);

    ASSERT_TRUE(a.session->start().ok());
    EXPECT_TRUE(observer.status().ok())
        << "A 的回调里停 B 被拒了：" << observer.status().message();
    EXPECT_EQ(b.session->state(), HydrocapSessionState::Completed) << "B 应该被正常收尾";
}

TEST(RecordingSessionTest, WritesGoThroughOneWriterThread)
{
    // 封装器的契约是"同一线程按 DTS 交错写"。会话若让两条采集线程各写各的，
    // 在小文件上往往看不出来——只有长录制才会偶发错位，那时候已经没法定位了。
    // 这条用例从**会话**角度钉住它：两路都开，包也必须只被一条线程写进去。
    Harness harness;
    harness.enableAudio();
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    ASSERT_TRUE(harness.emit(0).ok());
    ASSERT_TRUE(harness.emitAudio(480, HydrocapMediaTime{0}).ok());
    ASSERT_TRUE(harness.emit(1).ok());

    ASSERT_TRUE(harness.session->stop().ok());

    // 这个集合是裸 std::set，只有写盘线程往里插。收工之后再读才安全：
    // emit 期间靠 write() 的同步交接还能成立，但"边录边读"没有任何保证，
    // 将来谁照这条用例写一个边录边读的断言就是数据竞争。
    ASSERT_EQ(harness.writeThreads.size(), 1U) << "封装器被不止一条线程写过";
    EXPECT_NE(*harness.writeThreads.begin(), std::this_thread::get_id())
        << "写盘不该发生在调用方线程上——那说明写盘线程被绕过了";
}

TEST(RecordingSessionTest, StopFlushesAndClosesTheAudioEncoderToo)
{
    // 两路编码器都要走完 flush → close，且音频包必须在 finalize 之前全部落盘，
    // 否则最后那 21 ms 声音会被截掉。
    Harness harness;
    harness.enableAudio();
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    ASSERT_TRUE(harness.emit(0).ok());
    ASSERT_TRUE(harness.emitAudio(480, HydrocapMediaTime{0}).ok());

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok()) << stopped.status().message();

    EXPECT_EQ(harness.countOf("audio:flush"), 1U) << "音频编码器没有 flush";
    EXPECT_EQ(harness.countOf("audio:close"), 1U) << "音频编码器没有 close";

    const std::size_t finalize = harness.indexOf("mux:finalize");
    ASSERT_NE(finalize, harness.events.size());
    const std::size_t audioFlush = harness.indexOf("audio:flush");
    ASSERT_NE(audioFlush, harness.events.size()) << "音频编码器没有 flush";
    EXPECT_LT(audioFlush, finalize) << "音频的 flush 必须发生在 finalize 之前";

    // 收尾在 finalize 之后还有一步：把 `.part` 换封装/改名成成品。
    // 顺序不能反——`.part` 只有写完 trailer 才是完整的，提前搬会搬出一个缺尾部数据的文件。
    const std::size_t remux = harness.indexOf("mux:remux");
    ASSERT_NE(remux, harness.events.size()) << "停止序列没有走收尾";
    EXPECT_LT(finalize, remux) << "remux 必须在 finalize 之后";
    EXPECT_EQ(harness.events.back(), "mux:remux") << "收尾必须是最后一步";

    EXPECT_TRUE(harness.muxers.lastMuxer()->finalized());
    EXPECT_FALSE(harness.muxers.lastMuxer()->aborted());
}

TEST(RecordingSessionTest, AudioOnlySessionWritesOneStream)
{
    // 配置允许"只录声音"（validate 只要求至少一路轨道），会话必须照办：
    // 不建视频源、只 addStream 音频，产物一条流、视频帧数为 0。
    Harness harness;
    harness.enableAudio();
    harness.config.video.enabled = false;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());

    EXPECT_EQ(harness.sources.createdVideoSources(), 0) << "视频没启用就不该去建源";
    ASSERT_EQ(harness.muxers.lastMuxer()->streams().size(), 1U);
    EXPECT_EQ(harness.muxers.lastMuxer()->streams().front().kind, media::HydrocapMediaKind::Audio);

    ASSERT_TRUE(harness.emitAudio(480, HydrocapMediaTime{0}).ok());
    ASSERT_TRUE(harness.emitAudio(480, HydrocapMediaTime{10'000'000}).ok());

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok()) << stopped.status().message();
    EXPECT_EQ(stopped.value().frameCount, 0U) << "纯音频会话没有视频帧";
    EXPECT_EQ(harness.session->stats().fps, 0.0);
    EXPECT_EQ(harness.session->stats().frameCount, 0U) << "帧数是视频包数，音频包不能计进去";

    for (const auto& packet : harness.muxers.lastMuxer()->packets()) {
        EXPECT_EQ(packet.kind(), media::HydrocapMediaKind::Audio);
        EXPECT_EQ(packet.streamIndex(), 0);
    }
}

TEST(RecordingSessionTest, StatsDescribeTheEncodedPackets)
{
    Harness harness;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());
    for (int index = 0; index < 4; ++index) {
        ASSERT_TRUE(harness.emit(index).ok());
    }

    const port::HydrocapSessionStats stats = harness.session->stats();
    EXPECT_EQ(stats.bytesWritten, 4U * 32U) << "每个假包 32 字节";
    EXPECT_EQ(stats.frameCount, 4U) << "4 帧就报 4，不按时间轴推算";
    EXPECT_GT(stats.fps, 0.0);
    EXPECT_GT(stats.bitrateKbps, 0.0);
    EXPECT_EQ(stats.droppedFrames, 0U);

    ASSERT_TRUE(harness.session->stop().ok());
}

// D2：录制期间写 `<目标>.part`（容器固定 mkv），停止时换封装成用户要的容器。
// 这一组用替身盯的是"会话有没有按契约做"：路径怎么拼、调了谁、什么时候调、失败怎么办。
// 产物本身能不能播由 tests/session 的 e2e（真编码器 + 真封装器 + 真重封装器）回答。

TEST(RecordingSessionTest, RecordsIntoAPartFileWithMatroska)
{
    Harness harness;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());
    ASSERT_TRUE(harness.emit(0).ok());

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok()) << stopped.status().message();

    const auto* muxer = harness.muxers.lastMuxer();
    ASSERT_NE(muxer, nullptr);
    // 录制期间的容器固定 mkv：mp4 的 moov 在末尾，强杀时整段打不开。
    EXPECT_EQ(muxer->config().container, "mkv");
    // 名字带完整目标名（a.mp4.part），崩溃后能反推该收尾成什么容器。
    EXPECT_EQ(muxer->config().path.string(), stopped.value().outputPath.string() + ".part");
    // `.part` 里是已经录到的东西，放弃时不能删。
    EXPECT_TRUE(muxer->config().keepOnAbort);
}

TEST(RecordingSessionTest, StopRemuxesPartIntoMp4AndDropsIt)
{
    Harness harness;
    harness.muxers.setCreateFileOnOpen(true);
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());
    ASSERT_TRUE(harness.emit(0).ok());

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok()) << stopped.status().message();

    const std::filesystem::path target = stopped.value().outputPath;
    const std::filesystem::path part = std::filesystem::path{target.string() + ".part"};

    const auto& remux = harness.muxers.remuxReport();
    EXPECT_EQ(remux.calls, 1);
    EXPECT_EQ(remux.config.source, part);
    EXPECT_EQ(remux.config.target, target);
    EXPECT_EQ(remux.config.container, "mp4");
    EXPECT_TRUE(remux.config.fastStart) << "配置里的 fastStart 必须传给收尾";

    // keepSegments 默认 false：成功出版之后 `.part` 就不该再占着磁盘。
    EXPECT_FALSE(std::filesystem::exists(part)) << "收尾成功后 .part 应该被删掉";
}

TEST(RecordingSessionTest, KeepSegmentsLeavesThePartInPlace)
{
    Harness harness;
    harness.muxers.setCreateFileOnOpen(true);
    harness.config.output.keepSegments = true;
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());
    ASSERT_TRUE(harness.emit(0).ok());

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok()) << stopped.status().message();

    const std::filesystem::path part =
        std::filesystem::path{stopped.value().outputPath.string() + ".part"};
    EXPECT_TRUE(std::filesystem::exists(part)) << "keepSegments=true 时 .part 必须保留，便于排障";
}

TEST(RecordingSessionTest, RemuxFailureKeepsThePartAndFailsTheStop)
{
    Harness harness;
    harness.muxers.setCreateFileOnOpen(true);
    harness.muxers.setRemuxFailure(true);
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());
    ASSERT_TRUE(harness.emit(0).ok());

    const auto stopped = harness.session->stop();
    EXPECT_FALSE(stopped.ok()) << "收尾失败不能报成功：那会让调用方以为成品已经在了";
    EXPECT_EQ(stopped.status().code(), HydrocapErrorCode::MuxFailed);

    const std::filesystem::path part =
        std::filesystem::path{harness.muxers.lastConfig().path};
    // 唯一的恢复依据必须留着。删掉它等于把"一次失败的收尾"升级成"整段录制丢失"。
    EXPECT_TRUE(std::filesystem::exists(part)) << ".part 是崩溃恢复与事后修复的唯一依据";
}

TEST(RecordingSessionTest, RemuxFailureDoesNotDeleteAFileTheSessionDidNotCreate)
{
    // 真实可达路径：两个会话在同一秒启动、算出同一个成品名，A 先收尾，B 收尾时
    // 重封装器报 AlreadyExists——此时 target 里是 A 的成品，不是 B 的半截文件。
    // 会话层删它是不可逆的数据丢失，而它根本无从判断 "这个文件是不是我建的"。
    Harness harness;
    harness.muxers.setCreateFileOnOpen(true);
    harness.muxers.setRemuxTargetOccupied("someone else's recording");
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());
    ASSERT_TRUE(harness.emit(0).ok());

    const auto stopped = harness.session->stop();
    // ASSERT：下面要读 status()，结果成功时读它是空 variant 访问。
    ASSERT_FALSE(stopped.ok()) << "目标被占用时收尾不该报成功";
    EXPECT_EQ(stopped.status().code(), HydrocapErrorCode::AlreadyExists);

    const std::filesystem::path target = harness.muxers.remuxReport().config.target;
    ASSERT_FALSE(target.empty()) << "重封装器必须被调用过，否则这条用例什么也没验";
    ASSERT_TRUE(std::filesystem::exists(target)) << "会话不许删别人的成品";
    std::ifstream in{target};
    const std::string content{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    EXPECT_EQ(content, "someone else's recording") << "已存在的文件必须一个字节都不动";

    // `.part` 照旧保留：它是这次录制已写内容的唯一载体。
    EXPECT_TRUE(std::filesystem::exists(harness.muxers.lastConfig().path))
        << "收尾失败时 .part 必须保留";
}

TEST(RecordingSessionTest, MkvTargetDoesNotOverwriteAFileThatAppearedMeanwhile)
{
    // mkv 目标的收尾是改名。POSIX 上 rename 会静默覆盖目标，于是"另一个会话在本会话
    // start 之后、stop 之前把同一个成品名写完了"这个窗口就会吃掉别人的文件。
    // 这里在 start 之后手动占上成品名，模拟那个窗口。
    Harness harness;
    harness.muxers.setCreateFileOnOpen(true);
    harness.config.output.container = "mkv";
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());
    ASSERT_TRUE(harness.emit(0).ok());

    const std::filesystem::path part{harness.muxers.lastConfig().path};
    const std::filesystem::path target = part.parent_path() / part.stem();
    {
        std::ofstream existing{target};
        existing << "someone else's recording";
    }

    const auto stopped = harness.session->stop();
    // 用 ASSERT 而不是 EXPECT：后面要读 status()，结果成功时读它等于访问空 variant，
    // 失败信息会变成"bad variant access"，看不出真正的问题是什么。
    ASSERT_FALSE(stopped.ok()) << "成品名已被占用时不该报成功：那意味着别人的文件被换掉了";
    EXPECT_EQ(stopped.status().code(), HydrocapErrorCode::AlreadyExists);

    std::ifstream in{target};
    const std::string content{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    EXPECT_EQ(content, "someone else's recording") << "已有文件必须原样不动";
    EXPECT_TRUE(std::filesystem::exists(part)) << "收尾没成功，.part 必须保留";
}

TEST(RecordingSessionTest, MkvTargetRenamesThePartInsteadOfRemuxing)
{
    Harness harness;
    harness.muxers.setCreateFileOnOpen(true);
    harness.config.output.container = "mkv";
    ASSERT_TRUE(harness.create());
    ASSERT_TRUE(harness.session->start().ok());
    ASSERT_TRUE(harness.emit(0).ok());

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok()) << stopped.status().message();

    // 目标本来就是 mkv：`.part` 已经是成品容器，再做一次流拷贝纯属浪费 IO。
    EXPECT_EQ(harness.muxers.remuxReport().calls, 0) << "mkv 目标不该走 remux";
    EXPECT_TRUE(std::filesystem::exists(stopped.value().outputPath)) << "改名后成品必须存在";
    EXPECT_FALSE(std::filesystem::exists(
        std::filesystem::path{stopped.value().outputPath.string() + ".part"}));
}

TEST(RecordingSessionTest, ComputeLatencyP95ReturnsExpectedQuantile)
{
    EXPECT_EQ(session::computeLatencyP95Ns(nullptr, 0), 0);

    std::array<std::int64_t, 20> unsorted{};
    for (std::size_t i = 0; i < unsorted.size(); ++i) {
        unsorted[i] = static_cast<std::int64_t>((20 - i) * 1'000'000LL); // 20ms..1ms 逆序
    }
    // 20 个样本的 P95 应为第 19 个最小值 = 19 ms。
    EXPECT_EQ(session::computeLatencyP95Ns(unsorted.data(), unsorted.size()), 19'000'000LL);

    std::array<std::int64_t, 100> hundred{};
    for (std::size_t i = 0; i < hundred.size(); ++i) {
        hundred[i] = static_cast<std::int64_t>((i + 1) * 100'000LL);
    }
    EXPECT_EQ(session::computeLatencyP95Ns(hundred.data(), hundred.size()), 9'500'000LL);
}

} // namespace
} // namespace hydrocap
