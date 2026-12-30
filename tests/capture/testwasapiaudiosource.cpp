// WASAPI 音频采集源的行为测试。
//
// 这一组用例会真的打开设备，因此分两类：
//   * 不依赖设备的（stop 幂等、未启动就 stop）—— 永远跑；
//   * 需要设备的 —— 拿不到设备时 GTEST_SKIP，而不是红：没有声卡的构建机上，
//     "这个功能没被测到"和"这个功能坏了"是两件事，不该混成同一个信号。
//
// 回环还有第二种"没测到"：系统没有播放时部分驱动干脆不出包。这时采集线程仍在 running()，
// 却一块数据都收不到——那是设备行为，不是实现坏了，同样跳过（silentLoopbackRatherThanFailure）。
//
// 默认录系统回环而不是麦克风：回环不需要麦克风权限，无人值守的构建机上也能跑；但构建机上没人
// 放声音，回环多半一块都不出包，于是这批设备用例会全部跳过——那里的绿灯不代表测过了。

#include "capture/hydrocapsteadyclock.h"
#include "capture/hydrocapwasapiaudiosource.h"
#include "capture/hydrocapwindowssourcefactory.h"

#include "hydrocap/config/hydrocaprecordingconfig.h"
#include "hydrocap/media/hydrocapaudioframe.h"
#include "hydrocap/port/ihydrocapmediasource.h"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hydrocap {
namespace {

/**
 * @brief 一帧音频的关键信息，只留断言需要的字段。
 * @note 不保存 HydrocapAudioFrame 本身：它持有共享缓冲，攒一屋子帧等于攒一屋子 PCM。
 */
struct FrameSnapshot {
    media::HydrocapMediaTime pts{0}; /**< 起始时间戳。 */
    std::int64_t frameCount{0};    /**< 每声道采样数。 */
    std::size_t byteSize{0};       /**< 交错数据字节数。 */
    std::int32_t sampleRate{0};    /**< 采样率。 */
    std::uint16_t channels{0};     /**< 通道数。 */
};

/**
 * @brief 收集音频帧的出口。
 */
class CollectingAudioSink final : public port::IHydrocapAudioFrameSink {
public:
    HydrocapStatus onAudioFrame(const media::HydrocapAudioFrame& frame) override
    {
        std::lock_guard lock(m_mutex);
        m_frames.push_back(FrameSnapshot{frame.pts(), frame.frameCount(), frame.byteSize(),
                                         frame.format().sampleRate, frame.format().channels});
        m_signal.notify_all();
        return HydrocapStatus{};
    }

    /**
     * @brief 等到至少 count 帧。
     * @param[in] count   目标帧数。
     * @param[in] timeout 最长等待时间。
     * @return true 表示等到了。
     */
    bool waitFor(std::size_t count, std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(m_mutex);
        return m_signal.wait_for(lock, timeout, [this, count] { return m_frames.size() >= count; });
    }

    /** @brief 已收帧数的快照。 @return 帧数。 */
    [[nodiscard]] std::size_t count() const
    {
        std::lock_guard lock(m_mutex);
        return m_frames.size();
    }

    /** @brief 已收帧的快照。 @return 按到达顺序排列的帧。 */
    [[nodiscard]] std::vector<FrameSnapshot> frames() const
    {
        std::lock_guard lock(m_mutex);
        return m_frames;
    }

private:
    mutable std::mutex m_mutex;           /**< 保护 m_frames。 */
    std::condition_variable m_signal;     /**< 有新帧时通知。 */
    std::vector<FrameSnapshot> m_frames;  /**< 收到的帧。 */
};

/**
 * @brief 一批帧的采样数合计。
 * @param[in] frames 帧快照。
 * @return 每声道采样数之和。
 */
std::int64_t totalFrameCount(const std::vector<FrameSnapshot>& frames)
{
    std::int64_t total = 0;
    for (const FrameSnapshot& frame : frames) {
        total += frame.frameCount;
    }
    return total;
}

/**
 * @brief "一块都没收到"时该跳过而不是判红的说明。
 * @note 回环录的是渲染端的混音缓冲，系统没有播放时部分驱动不出包。这条与实现无关，
 *       但反过来也是 `docs/04` §7 记的待办：pts 只由自己的累计采样数推导，
 *       设备真的停顿/丢包时时间轴会静默偏移。
 */
constexpr const char* g_silentLoopbackNote =
    "1.5 秒内一块音频都没收到，但采集线程仍然 running()：这台机器的回环在无播放时不出包，"
    "不是实现坏了。放点声音再跑就能测到；相关的风险见 docs/04 §7。";

/**
 * @brief 收到少量块但没攒够时补的说明。
 * @note 跳过判据只挡"一块都没有"。窗口内响过一声（收到 1~2 块）后归静音，会走到失败断言，
 *       根因相同但信号是红。没有把判据放宽成"没攒够就跳过"，因为那样吞吐下降这类真回归
 *       也会被静默吞掉；见 docs/04 §8.5。
 */
constexpr const char* g_partialSilenceHint =
    "；若窗口内只响过一声就归静音，也是设备行为，重跑即可";

/**
 * @brief 判断"没收到包"是不是因为回环处于静默期。
 * @param[in] frames       收到的帧，用来判空。
 * @param[in] stillRunning stop() 之前读到的 running()。
 * @return true 表示应当 GTEST_SKIP 而不是判红。
 * @note 必须在 stop() 之前取 running()：stop() 之后它恒为 false，判据就失效了。
 */
bool silentLoopbackRatherThanFailure(const std::vector<FrameSnapshot>& frames, bool stillRunning)
{
    return frames.empty() && stillRunning;
}

/**
 * @brief 造一个采集源。
 * @param[in] loopback true 表示录系统回环。
 * @return 工厂造出的源；失败时携带错误。
 */
HydrocapResult<std::unique_ptr<port::IHydrocapAudioSource>> makeSource(bool loopback,
                                                                   std::string deviceId = {})
{
    static auto clock = capture::createSteadyClock();
    static auto factory = capture::createWin32SourceFactory(*clock);

    config::HydrocapAudioTrackConfig config;
    config.enabled = true;
    config.loopback = loopback;
    config.deviceId = std::move(deviceId);
    return factory->createAudioSource(config);
}

TEST(WasapiAudioSourceTest, StopBeforeStartIsHarmless)
{
    auto created = makeSource(true);
    ASSERT_TRUE(created.ok()) << std::string(created.status().message());
    auto source = std::move(created).value();

    EXPECT_FALSE(source->running());
    EXPECT_TRUE(source->stop().ok()) << "stop() 必须幂等：收尾路径可能重复调用";
    EXPECT_FALSE(source->running());
}

TEST(WasapiAudioSourceTest, ReportsItsDirection)
{
    auto created = makeSource(true);
    ASSERT_TRUE(created.ok()) << std::string(created.status().message());
    auto source = std::move(created).value();

    ASSERT_EQ(source->kind(), media::HydrocapMediaKind::Audio);
    EXPECT_NE(source->sourceId().find("loopback"), std::string_view::npos)
        << "sourceId 要能看出录的是回环还是麦克风，排障时第一眼看的就是它";
}

TEST(WasapiAudioSourceTest, ReportsDirectionAndDefaultsBeforeStart)
{
    // 接口约定"先读能力再决定参数"，所以回环标志在 start 之前就必须是对的；
    // 采样率/通道数那时还是默认值，这是头文件里写明的。
    auto loopback = makeSource(true);
    ASSERT_TRUE(loopback.ok()) << std::string(loopback.status().message());
    auto loopbackSource = std::move(loopback).value();
    const port::HydrocapAudioSourceCaps loopbackCaps = loopbackSource->capabilities();
    EXPECT_TRUE(loopbackCaps.isLoopback) << "回环源在 start 之前就报成非回环，调用方会按麦克风的参数去配";
    EXPECT_EQ(loopbackCaps.nativeSampleRate, 48000);
    EXPECT_EQ(loopbackCaps.nativeChannels, 2);
    EXPECT_FALSE(loopbackCaps.exclusiveModeRequired);

    auto microphone = makeSource(false);
    ASSERT_TRUE(microphone.ok()) << std::string(microphone.status().message());
    auto microphoneSource = std::move(microphone).value();
    EXPECT_FALSE(microphoneSource->capabilities().isLoopback)
        << "麦克风方向不能在 start 之前报成回环";
}

TEST(WasapiAudioSourceTest, DeliversAMonotonicContiguousTimeline)
{
    auto created = makeSource(true);
    ASSERT_TRUE(created.ok()) << std::string(created.status().message());
    auto source = std::move(created).value();

    CollectingAudioSink sink;
    const HydrocapStatus started = source->start(sink);
    if (!started.ok()) {
        GTEST_SKIP() << "没有可用的回环设备：" << started.message();
    }
    ASSERT_TRUE(source->running());

    const bool enough = sink.waitFor(5, std::chrono::milliseconds{1500});
    const bool stillRunning = source->running(); // stop() 之后恒为 false，判据要在这里取
    EXPECT_TRUE(source->stop().ok());
    const std::vector<FrameSnapshot> frames = sink.frames(); // stop 之后再取，拿到的才是全集

    if (silentLoopbackRatherThanFailure(frames, stillRunning)) {
        GTEST_SKIP() << g_silentLoopbackNote;
    }
    ASSERT_TRUE(enough) << "1.5 秒内没收到 5 块音频；实际收到 " << frames.size() << g_partialSilenceHint;
    ASSERT_GE(frames.size(), 5U);

    const media::HydrocapAudioFormat format = source->format();
    EXPECT_TRUE(format.valid()) << "start() 返回成功之后就必须能读到设备格式";
    EXPECT_FALSE(source->running());

    std::int64_t expectedFrames = 0; // 累计采样数，pts 的唯一来源
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const FrameSnapshot& frame = frames[index];
        EXPECT_GT(frame.frameCount, 0);
        EXPECT_EQ(frame.sampleRate, format.sampleRate);
        EXPECT_EQ(frame.channels, format.channels);
        EXPECT_EQ(frame.byteSize,
                  static_cast<std::size_t>(frame.frameCount) * format.bytesPerFrame());

        // pts 由累计采样数算出，所以相邻两块的间隔必须正好等于前一块的采样数。
        // 差一点就说明 pts 是"按块数"或"按墙钟"算的，音画会慢慢漂移。
        // 期望值必须用和实现同一套整数公式：按块用浮点算再累加，最多会差 (块数-1) ns，
        // 48 kHz / 480 帧恰好整除时看不出来，44.1 kHz / 448 帧的设备上就会偶发红。
        const std::int64_t expectedPtsNs =
            expectedFrames * 1'000'000'000LL / static_cast<std::int64_t>(frame.sampleRate);
        EXPECT_EQ(frame.pts.count(), expectedPtsNs)
            << "第 " << index << " 块的 pts 与累计采样数对不上";
        expectedFrames += frame.frameCount;
    }
}

TEST(WasapiAudioSourceTest, StopStopsDeliveringFrames)
{
    auto created = makeSource(true);
    ASSERT_TRUE(created.ok()) << std::string(created.status().message());
    auto source = std::move(created).value();

    CollectingAudioSink sink;
    const HydrocapStatus started = source->start(sink);
    if (!started.ok()) {
        GTEST_SKIP() << "没有可用的回环设备：" << started.message();
    }

    const bool enough = sink.waitFor(2, std::chrono::milliseconds{1500});
    const bool stillRunning = source->running();
    ASSERT_TRUE(source->stop().ok());
    const std::vector<FrameSnapshot> frames = sink.frames(); // stop 之后再取，拿到的才是全集

    if (silentLoopbackRatherThanFailure(frames, stillRunning)) {
        GTEST_SKIP() << g_silentLoopbackNote;
    }
    ASSERT_TRUE(enough) << "1.5 秒内没收到 2 块音频；实际收到 " << frames.size() << g_partialSilenceHint;

    const std::size_t afterStop = sink.count();
    std::this_thread::sleep_for(std::chrono::milliseconds{120});
    EXPECT_EQ(sink.count(), afterStop)
        << "stop() 返回之后不许再有 onAudioFrame：调用方要能安全销毁 sink";
}

TEST(WasapiAudioSourceTest, EmittedFrameCountMatchesEachRun)
{
    // 计数在每交付一块之后整块覆写，所以"start 之后、第一块到达之前读到上一次的值"
    // 这个窗口在这里测不了（窗口长度取决于设备，断言会随机红）。
    // 这条用例钉的是另一件事：计数必须是**本次运行**交付的采样数，不能跨运行累加。
    auto created = makeSource(true);
    ASSERT_TRUE(created.ok()) << std::string(created.status().message());
    auto source = std::move(created).value();

    // 帧计数不在端口接口上，只有具体类型才有；这里就是要测具体实现的计数行为。
    auto* concrete = dynamic_cast<capture::HydrocapWasapiAudioSource*>(source.get());
    ASSERT_NE(concrete, nullptr) << "工厂造出来的不是 WASAPI 采集源";

    CollectingAudioSink first;
    const HydrocapStatus started = concrete->start(first);
    if (!started.ok()) {
        GTEST_SKIP() << "没有可用的回环设备：" << started.message();
    }
    ASSERT_TRUE(concrete->running()) << "start() 返回成功之后 running() 必须已经是 true";
    const bool enough = first.waitFor(2, std::chrono::milliseconds{1500});
    const bool stillRunning = concrete->running();
    ASSERT_TRUE(concrete->stop().ok());
    // 帧快照必须在 stop() 之后取：先取再 stop 的话，这中间还能再进一块，
    // 计数（stop 之后才稳定）就会比快照多出一块，用例随机红。
    const std::vector<FrameSnapshot> firstSnapshot = first.frames();

    if (silentLoopbackRatherThanFailure(firstSnapshot, stillRunning)) {
        GTEST_SKIP() << g_silentLoopbackNote;
    }
    ASSERT_TRUE(enough) << "第一轮 1.5 秒内没收到 2 块音频；实际收到 " << firstSnapshot.size() << g_partialSilenceHint;

    const std::int64_t firstFrames = totalFrameCount(firstSnapshot);
    EXPECT_GT(firstFrames, 0);
    EXPECT_EQ(concrete->emittedFrames(), firstFrames) << "计数与真正交付的采样数必须是同一个数";

    CollectingAudioSink second;
    ASSERT_TRUE(concrete->start(second).ok());
    const bool enoughSecond = second.waitFor(2, std::chrono::milliseconds{1500});
    const bool stillRunningSecond = concrete->running();
    ASSERT_TRUE(concrete->stop().ok());
    const std::vector<FrameSnapshot> secondSnapshot = second.frames();

    if (silentLoopbackRatherThanFailure(secondSnapshot, stillRunningSecond)) {
        GTEST_SKIP() << g_silentLoopbackNote;
    }
    ASSERT_TRUE(enoughSecond) << "第二轮 1.5 秒内没收到 2 块音频；实际收到 " << secondSnapshot.size() << g_partialSilenceHint;

    const std::int64_t secondFrames = totalFrameCount(secondSnapshot);
    EXPECT_GT(secondFrames, 0);
    EXPECT_EQ(concrete->emittedFrames(), secondFrames)
        << "计数必须是本次运行交付的采样数：pts 每次 start 都从 0 算，"
        << "计数把上一次的 " << firstFrames << " 帧也算进来就会和 pts 越差越远";
}

TEST(WasapiAudioSourceTest, RejectsAnUnknownDeviceOnlyAtStart)
{
    // 构造阶段不碰设备：入口常常先按配置把对象建好，真正 start 才发生在用户点了录制之后。
    // 如果构造就失败，GUI 连"配置有误"和"设备被拔了"都分不清。
    auto created = makeSource(true, "no-such-device-id");
    ASSERT_TRUE(created.ok()) << std::string(created.status().message());
    auto source = std::move(created).value();

    CollectingAudioSink sink;
    const HydrocapStatus started = source->start(sink);
    EXPECT_FALSE(started.ok());
    EXPECT_FALSE(source->running()) << "start() 失败后不能留下 half-running 状态";
    EXPECT_EQ(started.code(), HydrocapErrorCode::InvalidArgument)
        << "实际错误码：" << static_cast<int>(started.code())
        << "，消息：" << started.message();
}

TEST(WasapiAudioSourceTest, StartStopCycleCanBeRepeated)
{
    auto created = makeSource(true);
    ASSERT_TRUE(created.ok()) << std::string(created.status().message());
    auto source = std::move(created).value();

    CollectingAudioSink first;
    const HydrocapStatus started = source->start(first);
    if (!started.ok()) {
        GTEST_SKIP() << "没有可用的回环设备：" << started.message();
    }

    const HydrocapStatus second = source->start(first);
    EXPECT_EQ(second.code(), HydrocapErrorCode::FailedPrecondition)
        << "已经在跑的时候再 start，必须被拒而不是开出第二条采集线程";
    EXPECT_TRUE(source->stop().ok());

    CollectingAudioSink again;
    EXPECT_TRUE(source->start(again).ok()) << "stop 之后要能重新 start（S6 分段录制会用到）";
    EXPECT_TRUE(source->stop().ok());
}

TEST(WasapiAudioSourceTest, PrepareResolvesTheDeviceFormatBeforeStart)
{
    // 会话建流时必须在 start() 之前拿到真实格式：编码器与封装器的流描述都按它定。
    auto created = makeSource(true);
    ASSERT_TRUE(created.ok()) << std::string(created.status().message());
    auto source = std::move(created).value();

    EXPECT_FALSE(source->running());
    const HydrocapStatus prepared = source->prepare();
    if (!prepared.ok()) {
        GTEST_SKIP() << "没有可用的回环设备：" << prepared.message();
    }

    EXPECT_FALSE(source->running()) << "prepare() 只协商格式，不能把源点成运行中";
    const media::HydrocapAudioFormat format = source->format();
    EXPECT_TRUE(format.valid()) << "prepare() 成功之后 format() 必须是设备真实格式";
    EXPECT_NE(format.sampleRate, 0);

    const port::HydrocapAudioSourceCaps caps = source->capabilities();
    EXPECT_EQ(caps.nativeSampleRate, format.sampleRate)
        << "能力里的原生采样率要和 format() 一起跟上";
    EXPECT_EQ(caps.nativeChannels, format.channels)
        << "能力里的原生通道数要和 format() 一起跟上";

    EXPECT_TRUE(source->prepare().ok()) << "prepare() 必须幂等";
    EXPECT_EQ(source->format(), format) << "重复 prepare 不能改变已经报出的格式";
    EXPECT_FALSE(source->running());
}

TEST(WasapiAudioSourceTest, PrepareRejectsAnUnknownDevice)
{
    // 与 start() 同一条错误映射：设备 id 写错属于参数问题，不能报成"设备不可用"。
    auto created = makeSource(true, "no-such-device-id");
    ASSERT_TRUE(created.ok()) << std::string(created.status().message());
    auto source = std::move(created).value();

    const HydrocapStatus prepared = source->prepare();
    EXPECT_FALSE(prepared.ok());
    EXPECT_EQ(prepared.code(), HydrocapErrorCode::InvalidArgument)
        << "实际错误码：" << static_cast<int>(prepared.code())
        << "，消息：" << prepared.message();
    EXPECT_FALSE(source->running()) << "prepare() 失败不能留下半个运行状态";
}

TEST(WasapiAudioSourceTest, FramesAfterPrepareMatchThePreparedFormat)
{
    // 这条用例钉的正是"编码器按 prepare 的格式打开，采集回来的却是别的格式"这个缺陷：
    // 先 prepare 记下格式，再 start，交给 sink 的每一块都必须与它一致。
    auto created = makeSource(true);
    ASSERT_TRUE(created.ok()) << std::string(created.status().message());
    auto source = std::move(created).value();

    const HydrocapStatus prepared = source->prepare();
    if (!prepared.ok()) {
        GTEST_SKIP() << "没有可用的回环设备：" << prepared.message();
    }
    const media::HydrocapAudioFormat preparedFormat = source->format();

    CollectingAudioSink sink;
    const HydrocapStatus started = source->start(sink);
    if (!started.ok()) {
        GTEST_SKIP() << "没有可用的回环设备：" << started.message();
    }

    const bool enough = sink.waitFor(2, std::chrono::milliseconds{1500});
    const bool stillRunning = source->running();
    EXPECT_TRUE(source->stop().ok());
    const std::vector<FrameSnapshot> frames = sink.frames();

    if (silentLoopbackRatherThanFailure(frames, stillRunning)) {
        GTEST_SKIP() << g_silentLoopbackNote;
    }
    ASSERT_TRUE(enough) << "1.5 秒内没收到 2 块音频；实际收到 " << frames.size() << g_partialSilenceHint;

    EXPECT_EQ(source->format(), preparedFormat) << "start() 不能把 prepare() 报出的格式改掉";
    for (const FrameSnapshot& frame : frames) {
        EXPECT_EQ(frame.sampleRate, preparedFormat.sampleRate)
            << "采集到的采样率与 prepare() 报出的不一致，编码器会拒掉每一块";
        EXPECT_EQ(frame.channels, preparedFormat.channels)
            << "采集到的通道数与 prepare() 报出的不一致，编码器会拒掉每一块";
    }
}

TEST(WasapiAudioSourceTest, ComputeWasapiGapFramesHandlesDriftThresholdAndLongGaps)
{
    using capture::computeWasapiGapFrames;

    // 低于 20 ms 阈值不补零，防止正常缓冲抖动触发静音注入。
    EXPECT_EQ(computeWasapiGapFrames(480, 29'000'000LL, 48000), 0);
    // 负抖动（已交付领先于观察时间）不补零。
    EXPECT_EQ(computeWasapiGapFrames(4800, 50'000'000LL, 48000), 0);
    // 刚好 20 ms 缺口：48 kHz 下为 960 采样帧。
    EXPECT_EQ(computeWasapiGapFrames(480, 30'000'000LL, 48000), 960);
    // 30 秒回环静默缺口：48 kHz 下准确补齐 1,440,000 采样帧。
    EXPECT_EQ(computeWasapiGapFrames(4800, 30'100'000'000LL, 48000), 1'440'000);
    // 超长时间录制（10 小时）不发生 int64 乘法溢出。
    const std::int64_t tenHoursFrames = 10LL * 3600LL * 48000LL;
    const std::int64_t tenHoursPlusHalfSecNs = (10LL * 3600LL) * 1'000'000'000LL + 500'000'000LL;
    EXPECT_EQ(computeWasapiGapFrames(tenHoursFrames, tenHoursPlusHalfSecNs, 48000), 24000);
    // 非法输入防御。
    EXPECT_EQ(computeWasapiGapFrames(0, 1'000'000'000LL, 0), 0);
    EXPECT_EQ(computeWasapiGapFrames(-1, 1'000'000'000LL, 48000), 0);
}

} // namespace
} // namespace hydrocap
