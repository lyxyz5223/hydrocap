#include "contract/videoencodercontract.h"

#include <gtest/gtest.h>

#include <array>
#include <vector>

namespace hydrocap::test {
namespace {

/**
 * @brief 把收到的包原样存起来的收集器。
 */
class HydrocapCollectingPacketSink final : public port::IHydrocapPacketSink {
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
 * @brief 造一帧内容无意义、但内存足够的视频帧。
 * @param[in] format 帧格式，必须是打包格式（1 个平面）。
 * @param[in] pts    时间戳。
 * @return 构造好的帧。
 * @note 缓冲区按 stride x 高度分配，而不是给个固定的小尺寸：契约要能跑在真实编码器上，
 *       而真实编码器会老老实实按 stride 读满每一行——只给 1KB 会直接越界读。
 */
media::HydrocapVideoFrame makeFrame(const media::HydrocapVideoFormat& format,
                                   media::HydrocapMediaTime pts)
{
    const auto stride = static_cast<std::ptrdiff_t>(format.width) * 4;
    const auto bytes = static_cast<std::size_t>(stride) * static_cast<std::size_t>(format.height);
    auto buffer = media::HydrocapFrameBuffer::allocate(bytes);
    std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = media::HydrocapPlaneView{buffer->data(), stride};
    return media::HydrocapVideoFrame(format, pts, buffer, planes, 1);
}

} // namespace

void runVideoEncoderContract(const std::string& label,
                                const HydrocapVideoEncoderFactory& factory,
                                const media::HydrocapVideoFormat& format)
{
    SCOPED_TRACE(label);

    // ── 1. 未打开时是"关闭"状态，且拒绝工作而不是崩溃 ────────────────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);
        EXPECT_FALSE(encoder->isOpen());
        EXPECT_FALSE(encoder->isDrained()) << "未 open 时不应报告已冲刷";
        EXPECT_EQ(encoder->kind(), media::HydrocapMediaKind::Video);
        EXPECT_FALSE(encoder->codecId().empty());

        HydrocapCollectingPacketSink sink;
        auto frame = makeFrame(format, media::HydrocapMediaTime{0});
        const HydrocapStatus status = encoder->encode(frame, sink);
        EXPECT_EQ(status.code(), HydrocapErrorCode::FailedPrecondition)
            << "未 open 就 encode 必须返回 failedPrecondition";
        EXPECT_TRUE(sink.packets.empty());
    }

    // ── 2. 参数不合法必须被拒绝，且不留下半开状态 ────────────────────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);
        const media::HydrocapVideoFormat bad{0, 0, media::HydrocapPixelFormat::Bgra, {0, 1}};
        const HydrocapStatus status = encoder->open(bad, port::HydrocapEncoderConfig{});
        EXPECT_EQ(status.code(), HydrocapErrorCode::InvalidArgument);
        EXPECT_FALSE(encoder->isOpen());
    }

    // ── 3. 正常打开后参数集可用，且能被封装器直接使用 ────────────────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);

        port::HydrocapEncoderConfig config;
        config.bitrateKbps = 4000;
        config.preset = "veryfast";
        config.zeroLatency = true;

        ASSERT_TRUE(encoder->open(format, config).ok());
        EXPECT_TRUE(encoder->isOpen());

        const auto& params = encoder->parameters();
        EXPECT_TRUE(params.valid()) << "open 成功后 parameters() 必须自洽";
        EXPECT_EQ(params.kind, media::HydrocapMediaKind::Video);
        EXPECT_FALSE(params.codecId.empty());
        EXPECT_TRUE(params.timebase.valid());

        // 重复 open 是调用方 bug，必须显式报错而不是静默重置
        const HydrocapStatus again = encoder->open(format, config);
        EXPECT_EQ(again.code(), HydrocapErrorCode::AlreadyExists);
    }

    // ── 4. encode 一帧至少产出一个包，pts 与输入一致、不倒退 ─────────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);
        ASSERT_TRUE(encoder->open(format, port::HydrocapEncoderConfig{}).ok());

        HydrocapCollectingPacketSink sink;
        std::vector<media::HydrocapMediaTime> inputs;
        for (int i = 0; i < 5; ++i) {
            const media::HydrocapMediaTime pts{static_cast<std::int64_t>(i) * 33'000'000};
            inputs.push_back(pts);
            ASSERT_TRUE(encoder->encode(makeFrame(format, pts), sink).ok())
                << "合法帧不应被拒绝";
        }

        // 延迟编码器（MediaFoundation 这类后端）会攒帧，接口明确允许 encode 产出 0 个包，
        // 所以这里先冲刷，再断言"一帧都不许丢"——延迟只该影响时机，不该影响结果。
        ASSERT_TRUE(encoder->flush(sink).ok());
        ASSERT_EQ(sink.packets.size(), 5U)
            << "5 帧输入必须产出 5 个包；少了的帧就是被实现吞掉了";
        media::HydrocapMediaTime previous{-1'000'000'000};
        for (const auto& packet : sink.packets) {
            EXPECT_TRUE(packet.valid());
            EXPECT_EQ(packet.kind(), media::HydrocapMediaKind::Video);
            EXPECT_GE(packet.pts().count(), previous.count()) << "pts 必须单调不减";
            previous = packet.pts();
        }
        EXPECT_EQ(sink.packets.front().pts(), inputs.front());
    }

    // ── 5. 帧格式必须与 open 时声明的一致，否则拒绝而不是静默接受 ──────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);
        ASSERT_TRUE(encoder->open(format, port::HydrocapEncoderConfig{}).ok());

        // 宽度差 2：中途换分辨率会让下游收到与流描述不符的画面，必须由编码器拒绝。
        media::HydrocapVideoFormat other = format;
        other.width = format.width + 2;

        HydrocapCollectingPacketSink sink;
        EXPECT_EQ(encoder->encode(makeFrame(other, media::HydrocapMediaTime{0}), sink).code(),
                  HydrocapErrorCode::InvalidArgument)
            << "与 open() 不一致的帧格式必须返回 invalidArgument";
        EXPECT_TRUE(sink.packets.empty());
    }

    // ── 6. flush 结束本次编码会话：仍 open、可重复 flush，但不能再 encode ──
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);
        ASSERT_TRUE(encoder->open(format, port::HydrocapEncoderConfig{}).ok());

        HydrocapCollectingPacketSink sink;
        ASSERT_FALSE(encoder->isDrained()) << "刚 open 的编码器不应报告已冲刷";
        ASSERT_TRUE(encoder->flush(sink).ok());
        EXPECT_TRUE(encoder->isOpen()) << "flush 只结束编码会话，不释放资源";
        EXPECT_TRUE(encoder->isDrained()) << "flush 之后 isDrained() 必须为 true，"
                                             "否则调用方只能靠撞 FailedPrecondition 才发现会话结束";
        EXPECT_TRUE(encoder->parameters().valid()) << "flush 之后参数集仍须可读（收尾建流要用）";

        const std::size_t packetsAfterFlush = sink.packets.size();
        auto frame = makeFrame(format, media::HydrocapMediaTime{0});
        EXPECT_EQ(encoder->encode(frame, sink).code(), HydrocapErrorCode::FailedPrecondition)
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

        HydrocapCollectingPacketSink sink;
        auto frame = makeFrame(format, media::HydrocapMediaTime{0});
        EXPECT_EQ(encoder->encode(frame, sink).code(), HydrocapErrorCode::FailedPrecondition);
    }
}

} // namespace hydrocap::test
