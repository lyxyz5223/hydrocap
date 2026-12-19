#include "contract/audioencodercontract.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

namespace hydrocap::test {
namespace {

/**
 * @brief 把收到的包原样存起来的收集器。
 */
class HydrocapCollectingAudioSink final : public port::IHydrocapPacketSink {
public:
    /**
     * @brief 收集一个包。
     * @param[in] packet 编码包，被拷贝进列表。
     * @return 恒为 ok。
     */
    HydrocapStatus onPacket(const media::HydrocapEncodedPacket& packet) override
    {
        packets.push_back(packet);
        return HydrocapStatus{};
    }

    std::vector<media::HydrocapEncodedPacket> packets; /**< 已收到的包。 */
};

/**
 * @brief 造一段静音 PCM。
 * @param[in] format  帧格式。
 * @param[in] pts     起始时间戳。
 * @param[in] samples 每声道采样数。
 * @return 构造好的音频帧。
 * @note 内容全是 0，但缓冲区容量严格按 samples × bytesPerFrame 给：真实编码器会按
 *       nb_samples 读满，少给一个字节就是越界。
 */
media::HydrocapAudioFrame makeFrame(const media::HydrocapAudioFormat& format,
                                  media::HydrocapMediaTime pts,
                                  std::int64_t samples)
{
    const auto bytes = static_cast<std::size_t>(samples) * format.bytesPerFrame();
    auto buffer = media::HydrocapFrameBuffer::allocate(bytes);
    const auto duration = media::HydrocapMediaTime{static_cast<std::int64_t>(
        1'000'000'000.0 * static_cast<double>(samples) / static_cast<double>(format.sampleRate))};
    return media::HydrocapAudioFrame(format, pts, buffer, samples, duration);
}

/** @brief 契约允许的时长误差：一个 AAC 帧（1024 采样）在 48k 下约 21ms，留一倍余量。 */
constexpr std::int64_t g_toleranceNs = 50'000'000;

} // namespace

void runAudioEncoderContract(const std::string& label,
                             const HydrocapAudioEncoderFactory& factory,
                             const media::HydrocapAudioFormat& format)
{
    SCOPED_TRACE(label);

    // ── 1. 未打开时是"关闭"状态，且拒绝工作而不是崩溃 ────────────────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);
        EXPECT_FALSE(encoder->isOpen());
        EXPECT_FALSE(encoder->isDrained()) << "未 open 时不应报告已冲刷";
        EXPECT_EQ(encoder->kind(), media::HydrocapMediaKind::Audio);
        EXPECT_FALSE(encoder->codecId().empty());

        HydrocapCollectingAudioSink sink;
        const HydrocapStatus status = encoder->encode(makeFrame(format, media::HydrocapMediaTime{0}, 480), sink);
        EXPECT_EQ(status.code(), HydrocapErrorCode::FailedPrecondition)
            << "未 open 就 encode 必须返回 failedPrecondition";
        EXPECT_TRUE(sink.packets.empty());
    }

    // ── 2. 参数不合法必须被拒绝，且不留下半开状态 ────────────────────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);

        media::HydrocapAudioFormat noRate = format;
        noRate.sampleRate = 0;
        EXPECT_EQ(encoder->open(noRate, port::HydrocapEncoderConfig{}).code(),
                  HydrocapErrorCode::InvalidArgument);
        EXPECT_FALSE(encoder->isOpen());

        media::HydrocapAudioFormat tooManyChannels = format;
        tooManyChannels.channels = 9;
        EXPECT_EQ(encoder->open(tooManyChannels, port::HydrocapEncoderConfig{}).code(),
                  HydrocapErrorCode::InvalidArgument);
        EXPECT_FALSE(encoder->isOpen()) << "被拒绝的 open 不得留下半开状态";
    }

    // ── 3. 正常打开后参数集可用，且能被封装器直接使用 ────────────────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);

        port::HydrocapEncoderConfig config;
        config.bitrateKbps = 128;

        ASSERT_TRUE(encoder->open(format, config).ok());
        EXPECT_TRUE(encoder->isOpen());

        const auto& params = encoder->parameters();
        EXPECT_TRUE(params.valid()) << "open 成功后 parameters() 必须自洽";
        EXPECT_EQ(params.kind, media::HydrocapMediaKind::Audio);
        EXPECT_FALSE(params.codecId.empty());
        EXPECT_TRUE(params.timebase.valid());
        EXPECT_GT(params.audioFormat.sampleRate, 0);
        EXPECT_GT(params.audioFormat.channels, 0);

        // 重复 open 是调用方 bug，必须显式报错而不是静默重置
        EXPECT_EQ(encoder->open(format, config).code(), HydrocapErrorCode::AlreadyExists);
    }

    // ── 4. 切分语义：输完、冲刷后时长不丢，pts 单调且落在输入时间轴上 ──
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);
        ASSERT_TRUE(encoder->open(format, port::HydrocapEncoderConfig{}).ok());

        constexpr int kSegments = 5;
        constexpr std::int64_t kSamplesPerSegment = 480; // 48k 下正好 10ms，凑不满一个 AAC 帧
        const auto segmentDuration = media::HydrocapMediaTime{
            static_cast<std::int64_t>(1'000'000'000.0 * static_cast<double>(kSamplesPerSegment)
                                      / static_cast<double>(format.sampleRate))};

        HydrocapCollectingAudioSink sink;
        for (int i = 0; i < kSegments; ++i) {
            const auto pts = segmentDuration * i;
            ASSERT_TRUE(encoder->encode(makeFrame(format, pts, kSamplesPerSegment), sink).ok())
                << "合法帧不应被拒绝";
        }

        // 输入总量凑不满编码器帧长时，残留数据只能在 flush 时交出，
        // 所以"一包都没有"不能算通过——冲刷之后必须给出结果。
        ASSERT_TRUE(encoder->flush(sink).ok());
        ASSERT_FALSE(sink.packets.empty())
            << "全部输入被吞掉：切分实现没有把缓冲里的数据交出来";

        const std::int64_t inputNs = segmentDuration.count() * kSegments;
        media::HydrocapMediaTime previous{-1'000'000'000};
        for (const auto& packet : sink.packets) {
            EXPECT_TRUE(packet.valid());
            EXPECT_EQ(packet.kind(), media::HydrocapMediaKind::Audio);
            EXPECT_GE(packet.pts().count(), previous.count()) << "pts 必须单调不减";
            previous = packet.pts();
        }

        EXPECT_EQ(sink.packets.front().pts(), media::HydrocapMediaTime{0})
            << "首包必须从输入时间轴起点开始，不能被编码器内部帧序号顶替";

        const auto& last = sink.packets.back();
        const std::int64_t outputNs =
            (last.pts() + last.duration()).count() - sink.packets.front().pts().count();
        // 下界是"不许变短"：定长帧编码器收尾补零、再加上可能的编码延迟，只会让产物变长。
        // 丢掉最后那点残留会立刻违背它——这正是 2400 采样喂进去时该被抓住的行为。
        EXPECT_GE(outputNs, inputNs - 5'000'000)
            << "输出比输入短：切分或收尾吞掉了音频数据";
        EXPECT_LE(outputNs, inputNs + g_toleranceNs)
            << "输出比输入长太多：收尾补了过多静音";
    }

    // ── 5. 帧格式必须与 open 时声明的一致，否则拒绝而不是静默接受 ──────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);
        ASSERT_TRUE(encoder->open(format, port::HydrocapEncoderConfig{}).ok());

        // 中途换采样率会让下游收到与流描述不符的音频，必须由编码器拒绝。
        media::HydrocapAudioFormat other = format;
        other.sampleRate = format.sampleRate == 44100 ? 48000 : 44100;

        HydrocapCollectingAudioSink sink;
        EXPECT_EQ(encoder->encode(makeFrame(other, media::HydrocapMediaTime{0}, 480), sink).code(),
                  HydrocapErrorCode::InvalidArgument)
            << "与 open() 不一致的帧格式必须返回 invalidArgument";
        EXPECT_TRUE(sink.packets.empty());
    }

    // ── 6. flush 结束本次编码会话：仍 open、可重复 flush，但不能再 encode ──
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);
        ASSERT_TRUE(encoder->open(format, port::HydrocapEncoderConfig{}).ok());

        HydrocapCollectingAudioSink sink;
        ASSERT_FALSE(encoder->isDrained()) << "刚 open 的编码器不应报告已冲刷";
        ASSERT_TRUE(encoder->flush(sink).ok());
        EXPECT_TRUE(encoder->isOpen()) << "flush 只结束编码会话，不释放资源";
        EXPECT_TRUE(encoder->isDrained()) << "flush 之后 isDrained() 必须为 true，"
                                             "否则调用方只能靠撞 FailedPrecondition 才发现会话结束";
        EXPECT_TRUE(encoder->parameters().valid()) << "flush 之后参数集仍须可读（收尾建流要用）";

        const std::size_t packetsAfterFlush = sink.packets.size();
        EXPECT_EQ(encoder->encode(makeFrame(format, media::HydrocapMediaTime{0}, 480), sink).code(),
                  HydrocapErrorCode::FailedPrecondition)
            << "flush 之后 encode 必须返回 failedPrecondition，而不是静默吞帧或崩溃";
        EXPECT_EQ(sink.packets.size(), packetsAfterFlush) << "被拒绝的帧不得产出任何包";

        // 可重复调用：第二次起不产出包，但仍返回 ok（收尾流程可能重入）
        ASSERT_TRUE(encoder->flush(sink).ok());
        EXPECT_EQ(sink.packets.size(), packetsAfterFlush);
    }

    // ── 7. close 幂等；关闭后回到初始状态 ────────────────────────────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);
        ASSERT_TRUE(encoder->open(format, port::HydrocapEncoderConfig{}).ok());
        encoder->close();
        EXPECT_FALSE(encoder->isOpen());
        EXPECT_FALSE(encoder->isDrained()) << "close 之后应回到初始状态";
        encoder->close(); // 幂等：不崩、不抛

        HydrocapCollectingAudioSink sink;
        EXPECT_EQ(encoder->encode(makeFrame(format, media::HydrocapMediaTime{0}, 480), sink).code(),
                  HydrocapErrorCode::FailedPrecondition);
    }
}

} // namespace hydrocap::test
