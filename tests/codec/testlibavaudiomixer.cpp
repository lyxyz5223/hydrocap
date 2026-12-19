// 混音器的测试。
//
// 这里验的是**对齐 + 相加 + 限幅**这三件事，全部用内存里构造的 PCM，不碰声卡：
//   * 对齐：两路各自从 0 起算，先到的那路定原点，后到的按 pts 落到正确位置；
//   * 相加：同一个时间窗口内的样本逐样本相加，增益各自生效；
//   * 限幅：两路都接近满刻度时钉在 ±1，不溢出成刺耳的噪声。
//
// 为什么不用真设备：真麦克风 + 真回环在 CI 与沙箱里不保证存在，而且"两路差 80 ms"
// 这件事在真设备上无法精确构造。真设备那一条留给真机手动验（见 docs 的混音小节）。

#include "codec/hydrocaplibavaudiomixer.h"

#include <gtest/gtest.h>

#include "hydrocap/media/hydrocapframebuffer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace hydrocap::codec {
namespace {

/**
 * @brief 测试用的输入采样率。
 * @note 故意取与输出一致的 48 kHz：这样"输入样本数"与"输出样本数"一比一，
 *       断言可以直接数样本。跨采样率的换算另有专门用例（见 ResamplingKeepsTheDuration）。
 *       早先用 1 kHz 写过，结果 10 个输入样本只对应 0.2 ms、换算成输出也就 10 个，
 *       而断言期望的是 1:1——量纲搞混了，测的其实不是对齐。
 */
constexpr std::int32_t g_rate = 48000;

/**
 * @brief 构造一段单声道 s16 音频。
 * @param[in] startSample 这段第一个样本的时间轴位置（用来推 pts）。
 * @param[in] count       样本数。
 * @param[in] value       每个样本的值。
 * @return 音频帧。
 */
media::HydrocapAudioFrame makeBlock(std::int64_t startSample, std::int64_t count,
                                  std::int16_t value)
{
    media::HydrocapAudioFormat format;
    format.sampleRate = g_rate;
    format.channels = 1;
    format.sampleFormat = media::HydrocapSampleFormat::S16;
    format.layout = media::HydrocapChannelLayout::Mono;

    auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(
        static_cast<std::size_t>(count) * sizeof(std::int16_t));
    auto* samples = reinterpret_cast<std::int16_t*>(buffer->data());
    std::fill_n(samples, static_cast<std::size_t>(count), value);

    const std::int64_t ptsNs = startSample * 1'000'000'000LL / g_rate;
    return media::HydrocapAudioFrame(format, media::HydrocapMediaTime{ptsNs}, buffer, count);
}

/**
 * @brief 收集混音输出的 sink。
 */
class CollectingSink final : public port::IHydrocapAudioFrameSink {
public:
    HydrocapStatus onAudioFrame(const media::HydrocapAudioFrame& frame) override
    {
        // 输出是立体声：每帧 2 个样本，这里只取**左声道**（两声道在混音器里永远相同，
        // 取一个就够断言）。早先按"一个样本一帧"读，立体声下会只读到前一半数据，
        // 断言看起来"后半段没混进去"，其实是被读串了。
        std::vector<std::int64_t> samples;
        const auto* data = reinterpret_cast<const std::int16_t*>(frame.data());
        const std::size_t channels = frame.format().channels;
        for (std::int64_t i = 0; i < frame.frameCount(); ++i) {
            samples.push_back(data[static_cast<std::size_t>(i) * channels]);
        }
        m_ptsNs.push_back(frame.pts().count());
        m_samples.push_back(std::move(samples));
        return HydrocapStatus{};
    }

    [[nodiscard]] std::size_t blocks() const noexcept { return m_samples.size(); }

    [[nodiscard]] const std::vector<std::int64_t>& samplesAt(std::size_t index) const
    {
        return m_samples.at(index);
    }

    [[nodiscard]] std::int64_t ptsAt(std::size_t index) const { return m_ptsNs.at(index); }

    /**
     * @brief 把到目前为止的所有输出拼成一条。
     */
    [[nodiscard]] std::vector<std::int64_t> flatten() const
    {
        std::vector<std::int64_t> all;
        for (const auto& block : m_samples) {
            all.insert(all.end(), block.begin(), block.end());
        }
        return all;
    }

private:
    std::vector<std::vector<std::int64_t>> m_samples;
    std::vector<std::int64_t> m_ptsNs;
};

/**
 * @brief 单声道上混成立体声时 libswresample 施加的系数。
 * @note 依据：FFmpeg 源码 libswresample/rematrix.c 的 build_matrix()，输入非立体声、
 *       输出立体声时给左右声道各加 M_SQRT1_2；libavutil/mathematics.h 定义
 *       M_SQRT1_2 = 0.70710678118654752440。
 * @note 混音器现在**统一走 swr**（不再有"格式相同就手写复制"的分支），所以所有
 *       mono 输入的期望值都要乘上它。早先 48 kHz 走手写复制、不衰减，
 *       这个系数只出现在 44.1 kHz 那条用例里——现在两条路合并成一条，行为统一了。
 */
constexpr double g_monoToStereo = 0.7071067811865476;

/**
 * @brief 造一个两路混音器（增益都是 1）。
 * @note 默认声明"两路同时开始"。混音器现在要求调用方先给启动时刻才肯输出
 *       （见 setInputStartTimes 的注释：时刻没到齐就不定位、不输出，数据先攒着），
 *       所以凡是"不关心启动差"的用例都得在这里显式声明一次。
 *       需要启动差的用例自己再造 mixer 并传不同时刻。
 */
std::unique_ptr<HydrocapLibavAudioMixer> makeMixer(double firstGain = 1.0,
                                                 double secondGain = 1.0)
{
    std::vector<port::HydrocapMixerInput> inputs;
    inputs.push_back(port::HydrocapMixerInput{firstGain, "a"});
    inputs.push_back(port::HydrocapMixerInput{secondGain, "b"});
    auto mixer = std::make_unique<HydrocapLibavAudioMixer>(std::move(inputs));
    mixer->setInputStartTimes({0, 0});
    return mixer;
}

} // namespace

TEST(LibavAudioMixerTest, OutputFormatIsFixedRegardlessOfInput)
{
    const HydrocapLibavAudioMixer mixer({});

    media::HydrocapAudioFormat mono44;
    mono44.sampleRate = 44100;
    mono44.channels = 1;
    EXPECT_EQ(mixer.outputFormat(mono44).sampleRate, 48000);
    EXPECT_EQ(mixer.outputFormat(mono44).channels, 2);

    media::HydrocapAudioFormat stereo96;
    stereo96.sampleRate = 96000;
    stereo96.channels = 2;
    // 输入怎么变，输出都是同一份：会话层靠这一点把编码器参数写死。
    EXPECT_EQ(mixer.outputFormat(stereo96).sampleRate, 48000);
    EXPECT_EQ(mixer.outputFormat(stereo96).channels, 2);
}

TEST(LibavAudioMixerTest, TwoAlignedBlocksAreSummed)
{
    auto mixer = makeMixer();
    CollectingSink sink;

    // 两路都在时间轴 0 处：第一路 1000，第二路 2000，混出来应该是 3000。
    mixer->setCurrentInput(0);
    ASSERT_TRUE(mixer->process(makeBlock(0, 10, 1000), sink).ok());
    EXPECT_EQ(sink.blocks(), 0U) << "只有一路到齐时不该输出：另一路的样本还没到";

    mixer->setCurrentInput(1);
    ASSERT_TRUE(mixer->process(makeBlock(0, 10, 2000), sink).ok());
    ASSERT_EQ(sink.blocks(), 1U);

    const auto& mixed = sink.samplesAt(0);
    ASSERT_EQ(mixed.size(), 10U);
    // 两路 1000 + 2000 = 3000，再乘单声道上混的 0.7071（见 g_monoToStereo）。
    for (const auto value : mixed) {
        EXPECT_NEAR(static_cast<double>(value), 3000.0 * g_monoToStereo, 40.0);
    }
}

TEST(LibavAudioMixerTest, LateInputIsPlacedByItsTimestampNotByArrivalOrder)
{
    auto mixer = makeMixer();
    CollectingSink sink;

    // 第二路比第一路晚 5 ms（48 kHz 下就是 240 个采样）。两路都从"自己的 0"起算，
    // 但混音器要把第二条摆到时间轴的第 5 个采样上——这正是"两路各自从 0 起算"被消掉的地方。
    constexpr std::int64_t g_lagSamples = 240; // 5 ms @ 48 kHz
    mixer->setCurrentInput(0);
    ASSERT_TRUE(mixer->process(makeBlock(0, g_lagSamples + 20, 1000), sink).ok());

    mixer->setCurrentInput(1);
    ASSERT_TRUE(mixer->process(makeBlock(g_lagSamples, 20, 2000), sink).ok());

    const std::vector<std::int64_t> all = sink.flatten();
    ASSERT_GE(all.size(), static_cast<std::size_t>(g_lagSamples) + 20U);
    // 前 240 个采样只有第一路：1000。
    for (std::int64_t i = 0; i < g_lagSamples; ++i) {
        EXPECT_NEAR(static_cast<double>(all[static_cast<std::size_t>(i)]),
                    1000.0 * g_monoToStereo, 40.0)
            << "sample " << i;
    }
    // 240 之后两路都在：3000。注意第二路只有 20 个样本（到 260 为止）。
    for (std::int64_t i = g_lagSamples; i < g_lagSamples + 20; ++i) {
        EXPECT_NEAR(static_cast<double>(all[static_cast<std::size_t>(i)]),
                    3000.0 * g_monoToStereo, 40.0)
            << "sample " << i;
    }
}

TEST(LibavAudioMixerTest, GainsAreAppliedPerInput)
{
    auto mixer = makeMixer(0.5, 0.25);
    CollectingSink sink;

    mixer->setCurrentInput(0);
    ASSERT_TRUE(mixer->process(makeBlock(0, 8, 8000), sink).ok());
    mixer->setCurrentInput(1);
    ASSERT_TRUE(mixer->process(makeBlock(0, 8, 8000), sink).ok());

    ASSERT_EQ(sink.blocks(), 1U);
    // 8000 × 0.5 + 8000 × 0.25 = 6000，再乘单声道上混的 0.7071。
    for (const auto value : sink.samplesAt(0)) {
        EXPECT_NEAR(static_cast<double>(value), 6000.0 * g_monoToStereo, 60.0);
    }
}

TEST(LibavAudioMixerTest, ZeroGainMutesOneInputButKeepsTheTimeline)
{
    auto mixer = makeMixer(1.0, 0.0);
    CollectingSink sink;

    mixer->setCurrentInput(0);
    ASSERT_TRUE(mixer->process(makeBlock(0, 8, 5000), sink).ok());
    mixer->setCurrentInput(1);
    ASSERT_TRUE(mixer->process(makeBlock(0, 8, 5000), sink).ok());

    ASSERT_EQ(sink.blocks(), 1U);
    for (const auto value : sink.samplesAt(0)) {
        EXPECT_NEAR(static_cast<double>(value), 5000.0 * g_monoToStereo, 40.0);
    }
}

TEST(LibavAudioMixerTest, OvershootIsClippedInsteadOfWrapping)
{
    auto mixer = makeMixer(1.0, 1.0);
    CollectingSink sink;

    // 两路都接近满刻度：相加会超过 ±1。限幅应把它钉在满刻度，而不是溢出回绕
    // （回绕会让一个响亮的正峰变成刺耳的负峰，听感上是"爆音"）。
    mixer->setCurrentInput(0);
    ASSERT_TRUE(mixer->process(makeBlock(0, 8, 30000), sink).ok());
    mixer->setCurrentInput(1);
    ASSERT_TRUE(mixer->process(makeBlock(0, 8, 30000), sink).ok());

    ASSERT_EQ(sink.blocks(), 1U);
    for (const auto value : sink.samplesAt(0)) {
        EXPECT_GT(value, 32000) << "正向溢出应贴在正满刻度，不是回绕成负数";
        EXPECT_LE(value, 32767);
    }
}

TEST(LibavAudioMixerTest, OutputPtsFollowsTheTimeline)
{
    auto mixer = makeMixer();
    CollectingSink sink;

    // 48 kHz 下 4800 个采样正好 100 ms，用它让 pts 能一眼算出来。
    constexpr std::int64_t g_block = 4800;
    mixer->setCurrentInput(0);
    ASSERT_TRUE(mixer->process(makeBlock(0, g_block, 100), sink).ok());
    mixer->setCurrentInput(1);
    ASSERT_TRUE(mixer->process(makeBlock(0, g_block, 100), sink).ok());

    ASSERT_EQ(sink.blocks(), 1U);
    // 第一块就落在原点，pts 应该是 0。
    EXPECT_EQ(sink.ptsAt(0), 0);

    // 两路各再来 4800 个采样：第二块的 pts 应该是 100 ms。
    mixer->setCurrentInput(0);
    ASSERT_TRUE(mixer->process(makeBlock(g_block, g_block, 100), sink).ok());
    mixer->setCurrentInput(1);
    ASSERT_TRUE(mixer->process(makeBlock(g_block, g_block, 100), sink).ok());

    ASSERT_EQ(sink.blocks(), 2U);
    EXPECT_EQ(sink.ptsAt(1), 100'000'000);
}

TEST(LibavAudioMixerTest, MonoInputIsUpmixedToStereo)
{
    auto mixer = makeMixer();
    CollectingSink sink;

    // 输入是单声道，输出必须是 48k/立体声：每个单声道样本复制到左右两个声道。
    mixer->setCurrentInput(0);
    ASSERT_TRUE(mixer->process(makeBlock(0, 10, 1000), sink).ok());
    mixer->setCurrentInput(1);
    ASSERT_TRUE(mixer->process(makeBlock(0, 10, 1000), sink).ok());

    // 换一个能记录格式的 sink 来断言声道数——上面那个只记样本值。
    struct FormatSink final : public port::IHydrocapAudioFrameSink {
        media::HydrocapAudioFormat format{};
        HydrocapStatus onAudioFrame(const media::HydrocapAudioFrame& frame) override
        {
            format = frame.format();
            return HydrocapStatus{};
        }
    } formatSink;

    auto another = makeMixer();
    another->setCurrentInput(0);
    ASSERT_TRUE(another->process(makeBlock(0, 10, 1000), formatSink).ok());
    another->setCurrentInput(1);
    ASSERT_TRUE(another->process(makeBlock(0, 10, 1000), formatSink).ok());
    EXPECT_EQ(formatSink.format.channels, 2);
    EXPECT_EQ(formatSink.format.sampleRate, 48000);
}

TEST(LibavAudioMixerTest, ResamplingKeepsTheDuration)
{
    // 输入 44.1 kHz 单声道，输出固定 48 kHz 立体声。用"时长"作为不变量：
    // 100 ms 的输入应当产出约 100 ms 的输出（4800 个采样），而不是按样本数直接照搬。
    auto mixer = makeMixer();
    CollectingSink sink;

    media::HydrocapAudioFormat in44;
    in44.sampleRate = 44100;
    in44.channels = 1;
    in44.sampleFormat = media::HydrocapSampleFormat::S16;
    in44.layout = media::HydrocapChannelLayout::Mono;

    // 4410 个样本 = 100 ms @ 44.1 kHz。
    constexpr std::int64_t g_inCount = 4410;
    auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(
        static_cast<std::size_t>(g_inCount) * sizeof(std::int16_t));
    auto* samples = reinterpret_cast<std::int16_t*>(buffer->data());
    std::fill_n(samples, static_cast<std::size_t>(g_inCount), std::int16_t{1000});
    const media::HydrocapAudioFrame block(in44, media::HydrocapMediaTime{0}, buffer, g_inCount);

    mixer->setCurrentInput(0);
    ASSERT_TRUE(mixer->process(block, sink).ok());
    mixer->setCurrentInput(1);
    ASSERT_TRUE(mixer->process(block, sink).ok());

    ASSERT_GE(sink.blocks(), 1U);
    const std::vector<std::int64_t> all = sink.flatten();
    // 100 ms 的输出在 48 kHz 下是 4800 个采样。允许 ±2% 的余量：
    // swr 有滤波器延迟，首块不会正好等于理论值。
    EXPECT_GE(all.size(), 4800U * 98 / 100);
    EXPECT_LE(all.size(), 4800U * 102 / 100);

    // 两路都是 1000，混出来应当是 2000——但要乘上"单声道 → 立体声"的 0.7071。
    //
    // 依据：FFmpeg 源码 libswresample/rematrix.c 的 build_matrix() 在
    // "输入非立体声、输出立体声" 时给左右声道各加 M_SQRT1_2；
    // libavutil/mathematics.h 定义 M_SQRT1_2 = 0.70710678118654752440。
    // 所以期望值写死成 2000 × M_SQRT1_2，而不是靠实测值反推。
    // 取稳态区（25%~75%）而不是正中间：FIR 的块首尾各有过渡带。
    const std::size_t from = all.size() / 4;
    const std::size_t to = all.size() * 3 / 4;
    double steadySum = 0.0;
    for (std::size_t i = from; i < to; ++i) {
        steadySum += static_cast<double>(all[i]);
    }
    const double steadyAverage = steadySum / static_cast<double>(to - from);
    EXPECT_NEAR(steadyAverage, 2000.0 * g_monoToStereo, 60.0);
}

TEST(LibavAudioMixerTest, StartTimeDifferenceAlignsTwoZeroBasedInputs)
{
    // P0-2 的回归：两路采集源的 pts 都从 0 起算（真实 WASAPI 源就是这样），
    // 但第二路实际晚启动 50 ms。只靠 pts 对齐会算出偏移 0，两路声音恒错 50 ms。
    // 混音器必须用"启动时刻差"补上这一段。
    std::vector<port::HydrocapMixerInput> inputs;
    inputs.push_back(port::HydrocapMixerInput{1.0, "mic", 0});
    inputs.push_back(port::HydrocapMixerInput{1.0, "system", 50'000'000}); // 晚 50 ms
    HydrocapLibavAudioMixer mixer(std::move(inputs));
    // 构造参数不再算"已声明"：必须显式补一次时刻。这也正是真实链路的样子。
    mixer.setInputStartTimes({0, 50'000'000});
    CollectingSink sink;

    // 两路的首块 pts 都是 0——这正是"只看 pts 就没法对齐"的情形。
    // 每块 4800 个采样 = 100 ms，足够覆盖 50 ms 的启动差并留出重叠区。
    mixer.setCurrentInput(0);
    ASSERT_TRUE(mixer.process(makeBlock(0, 4800, 1000), sink).ok());
    mixer.setCurrentInput(1);
    ASSERT_TRUE(mixer.process(makeBlock(0, 4800, 1000), sink).ok());

    ASSERT_GE(sink.blocks(), 1U);
    const std::vector<std::int64_t> all = sink.flatten();

    // 前 50 ms（48 kHz 下 2400 个采样）只有第一路：值约 1000。
    ASSERT_GT(all.size(), 2400U);
    for (std::size_t i = 0; i < 2400; ++i) {
        EXPECT_NEAR(static_cast<double>(all[i]), 1000.0 * g_monoToStereo, 60.0)
            << "sample " << i;
    }
    // 50 ms 之后两路都在：两路同值 1000 相加，明显高于单路。
    const std::size_t after = all.size() - 100;
    EXPECT_GT(static_cast<double>(all[after]), 1500.0 * g_monoToStereo)
        << "第二路的声音没有落到它启动之后的那个位置（说明启动差没被用上）";
}

TEST(LibavAudioMixerTest, SetInputStartTimesOverridesTheConstructorValue)
{
    // 构造参数里的 startedAtNs 只是预置值，真正生效的是 setInputStartTimes() 补进去的。
    std::vector<port::HydrocapMixerInput> inputs;
    inputs.push_back(port::HydrocapMixerInput{1.0, "a", 0});
    inputs.push_back(port::HydrocapMixerInput{1.0, "b", 0}); // 构造时说"同时开始"
    HydrocapLibavAudioMixer mixer(std::move(inputs));
    mixer.setInputStartTimes({0, 20'000'000}); // 补进去：第二路晚 20 ms
    CollectingSink sink;

    mixer.setCurrentInput(0);
    ASSERT_TRUE(mixer.process(makeBlock(0, 4800, 1000), sink).ok());
    mixer.setCurrentInput(1);
    ASSERT_TRUE(mixer.process(makeBlock(0, 4800, 1000), sink).ok());

    const std::vector<std::int64_t> all = sink.flatten();
    // 20 ms @ 48 kHz = 960 个采样：前 960 个只有第一路。
    ASSERT_GT(all.size(), 960U);
    for (std::size_t i = 0; i < 960; ++i) {
        EXPECT_NEAR(static_cast<double>(all[i]), 1000.0 * g_monoToStereo, 60.0)
            << "sample " << i;
    }
}

TEST(LibavAudioMixerTest, DataArrivingBeforeStartTimesKeepsItsAlignment)
{
    // P0「启动时刻时序」的回归：**先灌数据、后给时刻**，这才是真实链路的顺序。
    //
    // 真实会话层（hydrocaprecordingsession.cpp）做不到接口契约要求的"首块之前给时刻"：
    //   ① start() 第一路音频 → 采集线程立即交付 → 等首块编码完才继续；
    //   ② start() 第二路 → 采集线程同样立即交付（WASAPI 回环通常带预缓冲包）；
    //   ③ 取时刻、setInputStartTimes()。
    // ② 到 ③ 之间是执行时间，不是 0。旧实现里第二路若在这段窗口里交块，它就按
    // startedAtNs(0) - 基准(0) 定位到 cursor = 0，与第一路完全重叠，启动差整段落空；
    // 而且错位数据一旦混出去就再也修不回来。
    //
    // 现在混音器在时刻到齐前只攒数据、不定位、不输出，所以这个顺序必须给出
    // 与"先给时刻再灌数据"完全相同的结果。
    auto mixer = std::make_unique<HydrocapLibavAudioMixer>(
        std::vector<port::HydrocapMixerInput>{
            port::HydrocapMixerInput{1.0, "mic"},
            port::HydrocapMixerInput{1.0, "system"}});
    CollectingSink sink;

    // 两路都先把首块灌进去——此刻混音器还不知道两路各从几点开始。
    mixer->setCurrentInput(0);
    ASSERT_TRUE(mixer->process(makeBlock(0, 4800, 1000), sink).ok());
    mixer->setCurrentInput(1);
    ASSERT_TRUE(mixer->process(makeBlock(0, 4800, 1000), sink).ok());

    // 时刻没到齐，一个样本都不该输出——这是"不定位、不输出"的直接体现。
    EXPECT_EQ(sink.blocks(), 0U)
        << "启动时刻还没给就输出了：错位的数据已经进了编码器，之后补时刻也修不回来";

    // 现在补时刻：第二路晚 50 ms。
    mixer->setInputStartTimes({0, 50'000'000});

    // 再各推一块，把攒下的数据放行。
    mixer->setCurrentInput(0);
    ASSERT_TRUE(mixer->process(makeBlock(4'800, 4'800, 1000), sink).ok());
    mixer->setCurrentInput(1);
    ASSERT_TRUE(mixer->process(makeBlock(4'800, 4'800, 1000), sink).ok());

    ASSERT_GE(sink.blocks(), 1U);
    const std::vector<std::int64_t> all = sink.flatten();

    // 前 50 ms（2400 个采样）只有第一路。
    ASSERT_GT(all.size(), 2400U);
    for (std::size_t i = 0; i < 2400; ++i) {
        EXPECT_NEAR(static_cast<double>(all[i]), 1000.0 * g_monoToStereo, 60.0)
            << "sample " << i << "：启动差丢了，第二路从 0 就开始重叠";
    }
    // 50 ms 之后两路都在，明显更强。
    const std::size_t after = all.size() - 100;
    EXPECT_GT(static_cast<double>(all[after]), 1500.0 * g_monoToStereo)
        << "第二路没有落到它启动之后的那个位置";
}

TEST(LibavAudioMixerTest, MonoUpmixGainIsTheSameAtAnyInputRate)
{
    // P2「两条路径音量不一致」的回归：统一走 swr 之后，同一个单声道源不管采样率是多少，
    // 上混到立体声的增益都必须一致。
    //
    // 背景：早先 44.1k 走 swr（乘 0.7071）、48k 走手写复制（不衰减），同一个麦克风
    // 换个采样率音量就跳 3 dB。现在两条都走 swr，增益必然一致。
    auto measure = [](std::int32_t rate, std::int64_t samples) -> double {
        auto mixer = makeMixer();
        CollectingSink sink;

        media::HydrocapAudioFormat format;
        format.sampleRate = rate;
        format.channels = 1;
        format.sampleFormat = media::HydrocapSampleFormat::S16;
        format.layout = media::HydrocapChannelLayout::Mono;

        auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(
            static_cast<std::size_t>(samples) * sizeof(std::int16_t));
        auto* data = reinterpret_cast<std::int16_t*>(buffer->data());
        std::fill_n(data, static_cast<std::size_t>(samples), std::int16_t{10000});
        const media::HydrocapAudioFrame block(format, media::HydrocapMediaTime{0}, buffer, samples);

        mixer->setCurrentInput(0);
        mixer->process(block, sink);
        mixer->setCurrentInput(1);
        mixer->process(block, sink);
        if (sink.blocks() == 0) {
            return -1.0;
        }
        // 取稳态区的左声道平均值。
        const auto& all = sink.flatten();
        const std::size_t from = all.size() / 4;
        const std::size_t to = all.size() * 3 / 4;
        double sum = 0.0;
        for (std::size_t i = from; i < to; ++i) {
            sum += static_cast<double>(all[i]);
        }
        return sum / static_cast<double>(to - from);
    };

    const double at48 = measure(48000, 4800);
    const double at441 = measure(44100, 4410);
    ASSERT_GT(at48, 0.0);
    ASSERT_GT(at441, 0.0);
    // 两路都是 10000，混出来 20000，再乘上混音/上混的总增益。两条路的增益必须相等。
    EXPECT_NEAR(at48, at441, 120.0)
        << "同一信号在不同采样率下上混的增益必须一致（48k=" << at48 << ", 44.1k=" << at441
        << "）";
}

TEST(LibavAudioMixerTest, RejectsInvalidFrame)
{
    auto mixer = makeMixer();
    CollectingSink sink;
    const media::HydrocapAudioFrame empty(media::HydrocapAudioFormat{}, media::HydrocapMediaTime{0},
                                        nullptr, 0);
    EXPECT_EQ(mixer->process(empty, sink).code(), HydrocapErrorCode::InvalidArgument);
}

TEST(LibavAudioMixerTest, OneSilentInputEventuallyTripsThePendingLimit)
{
    // `pending` 上限（g_maxPendingBytes = 16 MB）的回归。
    //
    // 为什么需要上限：混音器要求**两路都定位**才输出。若一路设备打开成功却一直不交帧，
    // 另一路就会无休止地往里塞——48 kHz 立体声 s16 是 192 KB/s，10 分钟约 115 MB，
    // 直接顶 FR-B1-6 的内存约束，而且不报任何错。
    //
    // 这里只喂第 0 路、一直不给第 1 路，推到超限为止，断言 process() 变成失败。
    // 上限检查发生在"追加之前"，与定位无关，所以不需要先给启动时刻——
    // makeMixer() 已经声明了两路同时开始，攒数据照常进行。
    auto mixer = makeMixer();
    CollectingSink sink;

    // 每块 1 秒（48000 样本 @48 kHz）。输出侧 48k 立体声 s16 = 192 KB/s，
    // 所以约 87 块就该到 16 MB。给到 200 块，留足余量。
    constexpr std::int64_t g_blockSamples = 48000;
    constexpr int g_maxBlocks = 200;

    bool tripped = false;
    HydrocapStatus failure;
    mixer->setCurrentInput(0);
    for (int block = 0; block < g_maxBlocks; ++block) {
        const HydrocapStatus status =
            mixer->process(makeBlock(static_cast<std::int64_t>(block) * g_blockSamples,
                                     g_blockSamples, 1000),
                           sink);
        if (!status.ok()) {
            tripped = true;
            failure = status;
            break;
        }
    }

    ASSERT_TRUE(tripped) << "一直只喂一路，pending 却没有上限：内存会无休止地涨";
    EXPECT_NE(std::string(failure.message()).find("16 MB"), std::string::npos)
        << "错误信息要说清是触到了暂存上限，实际是：" << std::string(failure.message());
    // 消息里要点名是哪一路在攒，否则读日志的人不知道该看哪个设备。
    EXPECT_NE(std::string(failure.message()).find("audio mixer input 0"), std::string::npos)
        << "错误信息要点名是哪一路，实际是：" << std::string(failure.message());
}

TEST(LibavAudioMixerTest, ResetForResumeMakesTheMixerAcceptAZeroBasedRestart)
{
    // 暂停恢复的回归：采集源每次 start() 都从 pts 0 重算，而混音器已经推进到暂停点。
    // 不重置的话 ready = min(两路 available) 里那一路冻在暂停点、ready <= emitted
    // 恒成立 → **恢复之后一个样本都不再输出**，且不报错（声音在暂停点结束、视频继续录）。
    //
    // 关键前提：第一段要让两路都**消费干净**（available == emitted）。只推一小块的话，
    // 两路 pending 里还有大量余量，即使不 reset，第二次推同样的数据也能让 ready 继续涨，
    // 用例就测不出问题（踩过：第一版就是这么写的，"空实现"也照样绿）。
    // 所以每段都用大块推、推到 ready == emitted 才停。
    auto mixer = makeMixer();
    CollectingSink sink;

    // 块 1 秒（48000 样本），一块就是整段，推完即消费干净。
    constexpr std::int64_t g_block = 48000;
    auto pushBoth = [&mixer, &sink](std::int64_t startSample, std::int16_t first,
                                    std::int16_t second) {
        mixer->setCurrentInput(0);
        const HydrocapStatus s0 = mixer->process(makeBlock(startSample, g_block, first), sink);
        mixer->setCurrentInput(1);
        const HydrocapStatus s1 = mixer->process(makeBlock(startSample, g_block, second), sink);
        return s0.ok() && s1.ok();
    };

    // 第一段：推一块，混出 1 秒。
    ASSERT_TRUE(pushBoth(0, 1000, 2000));
    ASSERT_EQ(sink.blocks(), 1U) << "第一段没输出，用例前提不成立";

    // 暂停恢复：重置，两路都从 pts 0 重新开始。
    mixer->resetForResume();
    mixer->setInputStartTimes({0, 0});

    // 恢复后同样推一块。不 reset 的话第一路的 available 会从 48000 起算、
    // 而第二路冻在 48000 —— 两边都停在上一段的末尾，ready 再也上不去。
    ASSERT_TRUE(pushBoth(0, 1000, 2000));
    ASSERT_EQ(sink.blocks(), 2U) << "恢复之后不再输出";

    // 恢复后第二块的 pts 从 0 重新开始：混音器只负责**段内**对齐，
    // 段与段的接续由会话层做（`rebaseIfNeeded` 按暂停点 anchor 把 pts 接上）。
    // reset 之后时间轴归零，正是这个分工要求的样子。
    EXPECT_EQ(sink.ptsAt(1), 0)
        << "reset 之后混音器的时间轴应当从 0 重新开始（接续交给会话层的 rebase）";
}

TEST(LibavAudioMixerTest, FlushEmitsTheTailOneInputStillHolds)
{
    // 收尾时 pending 里剩的尾巴必须交出去。
    //
    // 混音器要两路都到齐才拼一块，所以收尾时总有不足一块的剩余。取 min 的话会永远
    // 停在"较贫的那一路"，剩下的整段丢掉——表现为混音模式下音频比视频短最多一个块周期。
    // flush() 把上限放宽到两路里较丰的那个，缺席的那一路按静音补齐。
    auto mixer = makeMixer();
    CollectingSink sink;

    // 第 0 路交 2 秒，第 1 路只交 1 秒：process 只能推进到 1 秒（min），
    // 第 0 路还剩 1 秒在 pending 里，flush 必须把它交出来。
    mixer->setCurrentInput(0);
    ASSERT_TRUE(mixer->process(makeBlock(0, 96000, 1000), sink).ok());
    mixer->setCurrentInput(1);
    ASSERT_TRUE(mixer->process(makeBlock(0, 48000, 2000), sink).ok());
    const std::size_t beforeFlush = sink.blocks();
    ASSERT_GE(beforeFlush, 1U) << "process 阶段没输出，用例前提不成立";

    ASSERT_TRUE(mixer->flush(sink).ok());
    EXPECT_GT(sink.blocks(), beforeFlush)
        << "flush 没把第 0 路剩下那 1 秒交出去，尾巴被丢掉了";
}

TEST(LibavAudioMixerTest, FlushSplitsALargeTailIntoSeveralFrames)
{
    // 收尾时的尾巴可能很大：第二路"很慢但不是零"时 pending 会攒出好几秒。
    // 一次全塞进一个 HydrocapAudioFrame 交给编码器，既不是它预期的工作单元，
    // 也让下游的内存与延迟统计失真。零帧检查挡不住"慢"这一档，所以必须自己分块。
    auto mixer = makeMixer();
    CollectingSink sink;

    // 第 0 路交 2 秒，第 1 路**一秒都不交**（只交一个采样，让它算"交过"但不推进 ready）。
    // process 能推进的量受 min 限制，所以第 0 路几乎全留在 pending 里，flush 要分块交。
    constexpr std::int64_t g_twoSeconds = 96000;
    mixer->setCurrentInput(0);
    ASSERT_TRUE(mixer->process(makeBlock(0, g_twoSeconds, 1000), sink).ok());
    mixer->setCurrentInput(1);
    ASSERT_TRUE(mixer->process(makeBlock(0, 1, 2000), sink).ok());

    const std::size_t beforeFlush = sink.blocks();
    ASSERT_TRUE(mixer->flush(sink).ok());
    const std::size_t framesFlushed = sink.blocks() - beforeFlush;

    // 约 2 秒的尾巴，按 480 采样一块分，应当是几十块而不是 1 块。
    EXPECT_GT(framesFlushed, 1U) << "flush 把整段尾巴塞进了一个音频帧";

    // 块数对不代表时间轴对：flush 的 pts 是逐块算的
    // （`originNs + (emitted + offset) * 1e9 / sampleRate`），一旦 offset 累加写错、
    // 或者中间丢了一块，块数照样 > 1，但时间轴已经断了。下面两条把这一点锁住。

    // ① 从"上一块（process 输出的那块）"开始，逐块检查 pts 严格等于
    //    "上一块 pts + 上一块时长"。既盖住块间缝隙，也盖住整段的起点偏移——
    //    只看"相邻差"抓不到"全部+7"这种等比偏移，必须从第一块就对绝对值。
    //    （踩过：一版只判相邻差，把 pts 公式整体 +7 照样绿。）
    for (std::size_t i = beforeFlush; i < sink.blocks(); ++i) {
        // CollectingSink **只存左声道**，所以 size() 就是这一块的帧数，不用再除声道数。
        const std::size_t prevFrames = sink.samplesAt(i - 1).size();
        const std::int64_t expected = sink.ptsAt(i - 1) + prevFrames * 1'000'000'000LL / g_rate;
        EXPECT_EQ(sink.ptsAt(i), expected)
            << "第 " << i << " 块的 pts 与上一块不连续：offset 累加错了或丢了块";
    }

    // ② 总帧数必须等于"交出去的全部数据"——第 0 路 2 秒减去 process 已消费的那一点。
    //    只数块数会漏掉"某一块尺寸算小了"这种错误。
    std::size_t totalFrames = 0;
    for (std::size_t i = beforeFlush; i < sink.blocks(); ++i) {
        totalFrames += sink.samplesAt(i).size();
    }
    // process 阶段推进的量受第 1 路的 1 个采样限制，所以 flush 交出的近乎是整 2 秒。
    // 允许 process 已消费掉最多 480 个采样（一块）。
    EXPECT_GE(totalFrames, static_cast<std::size_t>(g_twoSeconds) - 480U)
        << "flush 交出的总帧数少于尾巴应有的量，中间有数据被丢了";
    EXPECT_LE(totalFrames, static_cast<std::size_t>(g_twoSeconds))
        << "flush 交出的总帧数超过了两路剩余量，重复输出了";
}

TEST(LibavAudioMixerTest, ThreeAlignedBlocksAreSummed)
{
    std::vector<port::HydrocapMixerInput> inputs;
    inputs.push_back(port::HydrocapMixerInput{1.0, "a"});
    inputs.push_back(port::HydrocapMixerInput{1.0, "b"});
    inputs.push_back(port::HydrocapMixerInput{1.0, "c"});
    auto mixer = std::make_unique<HydrocapLibavAudioMixer>(std::move(inputs));
    mixer->setInputStartTimes({0, 0, 0});
    CollectingSink sink;

    // 三路都在时间轴 0 处：1000 + 2000 + 3000 = 6000。
    for (std::size_t i = 0; i < 2; ++i) {
        mixer->setCurrentInput(i);
        ASSERT_TRUE(
            mixer->process(makeBlock(0, 10, static_cast<std::int16_t>(1000 * (i + 1))), sink)
                .ok());
    }
    EXPECT_EQ(sink.blocks(), 0U) << "第三路还没到，不该输出";

    mixer->setCurrentInput(2);
    ASSERT_TRUE(mixer->process(makeBlock(0, 10, 3000), sink).ok());
    ASSERT_EQ(sink.blocks(), 1U);

    const auto& mixed = sink.samplesAt(0);
    ASSERT_EQ(mixed.size(), 10U);
    for (const auto value : mixed) {
        EXPECT_NEAR(static_cast<double>(value), 6000.0 * g_monoToStereo, 60.0);
    }
}

TEST(LibavAudioMixerTest, ThreeInputsHonourTheirStartTimes)
{
    std::vector<port::HydrocapMixerInput> inputs;
    inputs.push_back(port::HydrocapMixerInput{1.0, "a"});
    inputs.push_back(port::HydrocapMixerInput{1.0, "b"});
    inputs.push_back(port::HydrocapMixerInput{1.0, "c"});
    auto mixer = std::make_unique<HydrocapLibavAudioMixer>(std::move(inputs));
    // 第 1 路晚 50 ms（2400 采样），第 2 路晚 100 ms（4800 采样）。
    mixer->setInputStartTimes({0, 50'000'000, 100'000'000});
    CollectingSink sink;

    for (std::size_t i = 0; i < 3; ++i) {
        mixer->setCurrentInput(i);
        ASSERT_TRUE(
            mixer->process(makeBlock(0, 4800, static_cast<std::int16_t>(1000 * (i + 1))), sink)
                .ok());
    }
    ASSERT_GE(sink.blocks(), 1U);
    const std::vector<std::int64_t> all = sink.flatten();
    ASSERT_GE(all.size(), 4800U);
    // 前 50 ms 只有第 0 路：1000。
    for (std::size_t i = 0; i < 2400; ++i) {
        EXPECT_NEAR(static_cast<double>(all[i]), 1000.0 * g_monoToStereo, 60.0)
            << "sample " << i;
    }
    // 50 ms 之后第 0 + 第 1 路：3000。第 2 路要到 100 ms 才出现，这里还没到。
    for (std::size_t i = 2400; i < 4800; ++i) {
        EXPECT_NEAR(static_cast<double>(all[i]), 3000.0 * g_monoToStereo, 60.0)
            << "sample " << i;
    }
}

TEST(LibavAudioMixerTest, FlushEmitsTheTailOfTheThirdInputToo)
{
    std::vector<port::HydrocapMixerInput> inputs;
    inputs.push_back(port::HydrocapMixerInput{1.0, "a"});
    inputs.push_back(port::HydrocapMixerInput{1.0, "b"});
    inputs.push_back(port::HydrocapMixerInput{1.0, "c"});
    auto mixer = std::make_unique<HydrocapLibavAudioMixer>(std::move(inputs));
    mixer->setInputStartTimes({0, 0, 0});
    CollectingSink sink;

    // 第 0 路交 2 秒，第 1 路 1 秒，第 2 路只交 1 个采样：process 只能推进 1 个采样
    // （三路 available 的 min），剩下近 2 秒必须由 flush 取 max 交出来。
    constexpr std::int64_t g_twoSeconds = 96000;
    mixer->setCurrentInput(0);
    ASSERT_TRUE(mixer->process(makeBlock(0, g_twoSeconds, 1000), sink).ok());
    mixer->setCurrentInput(1);
    ASSERT_TRUE(mixer->process(makeBlock(0, 48000, 2000), sink).ok());
    mixer->setCurrentInput(2);
    ASSERT_TRUE(mixer->process(makeBlock(0, 1, 3000), sink).ok());

    const std::size_t beforeFlush = sink.blocks();
    ASSERT_TRUE(mixer->flush(sink).ok());
    EXPECT_GT(sink.blocks(), beforeFlush) << "flush 没把第 0 路剩下的尾巴交出去";

    // 交出总量必须等于第 0 路的 2 秒：多一分是重复，少一分是丢数据。
    std::size_t totalFrames = 0;
    for (std::size_t i = 0; i < sink.blocks(); ++i) {
        totalFrames += sink.samplesAt(i).size();
    }
    EXPECT_EQ(totalFrames, static_cast<std::size_t>(g_twoSeconds));
}

TEST(LibavAudioMixerTest, SingleInputProcessesAndFlushesWithoutWaiting)
{
    std::vector<port::HydrocapMixerInput> inputs;
    inputs.push_back(port::HydrocapMixerInput{1.0, "only"});
    auto mixer = std::make_unique<HydrocapLibavAudioMixer>(std::move(inputs));
    mixer->setInputStartTimes({0});
    CollectingSink sink;

    mixer->setCurrentInput(0);
    ASSERT_TRUE(mixer->process(makeBlock(0, 10, 1000), sink).ok());
    ASSERT_EQ(sink.blocks(), 1U) << "单路输入不该等第二路（那会永久死锁）";
    const auto& mixed = sink.samplesAt(0);
    ASSERT_EQ(mixed.size(), 10U);
    for (const auto value : mixed) {
        EXPECT_NEAR(static_cast<double>(value), 1000.0 * g_monoToStereo, 60.0);
    }

    // flush 在单路下也必须安全且不重复输出。
    const std::size_t beforeFlush = sink.blocks();
    ASSERT_TRUE(mixer->flush(sink).ok());
    EXPECT_EQ(sink.blocks(), beforeFlush);
}

TEST(LibavAudioMixerTest, ZeroInputsIsRejectedByProcess)
{
    HydrocapLibavAudioMixer mixer({});
    CollectingSink sink;
    mixer.setCurrentInput(0);
    const HydrocapStatus status = mixer.process(makeBlock(0, 10, 1000), sink);
    EXPECT_FALSE(status.ok()) << "0 路混音器不该假装处理成功";
    EXPECT_EQ(sink.blocks(), 0U);
}

} // namespace hydrocap::codec
