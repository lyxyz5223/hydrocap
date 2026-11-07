#include "contract/videoencodercontract.h"

#include <gtest/gtest.h>

#include <array>
#include <vector>

namespace wpsrec::test {
namespace {

/**
 * @brief 把收到的包原样存起来的收集器。
 */
class WpsRecCollectingPacketSink final : public port::IWpsRecPacketSink {
public:
    /**
     * @brief 收集一个包。
     * @param[in] packet 编码包，被拷贝进列表。
     * @return 恒为 ok。
     */
    WpsRecStatus onPacket(const media::WpsRecEncodedPacket& packet) override
    {
        packets.push_back(packet);
        return WpsRecStatus{};
    }

    std::vector<media::WpsRecEncodedPacket> packets; /**< 已收到的包。 */
};

/**
 * @brief 造一帧只满足结构合法性、内容无意义的视频帧。
 * @param[in] format 帧格式。
 * @param[in] pts    时间戳。
 * @return 构造好的帧。
 */
media::WpsRecVideoFrame makeFrame(const media::WpsRecVideoFormat& format,
                                   media::WpsRecMediaTime pts)
{
    auto buffer = media::WpsRecFrameBuffer::allocate(1024);
    std::array<media::WpsRecPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = media::WpsRecPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(format.width * 4)};
    return media::WpsRecVideoFrame(format, pts, buffer, planes, 1);
}

} // namespace

void runVideoEncoderContract(const std::string& label,
                                const WpsRecVideoEncoderFactory& factory,
                                const media::WpsRecVideoFormat& format)
{
    SCOPED_TRACE(label);

    // ── 1. 未打开时是"关闭"状态，且拒绝工作而不是崩溃 ────────────────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);
        EXPECT_FALSE(encoder->isOpen());
        EXPECT_EQ(encoder->kind(), media::WpsRecMediaKind::Video);
        EXPECT_FALSE(encoder->codecId().empty());

        WpsRecCollectingPacketSink sink;
        auto frame = makeFrame(format, media::WpsRecMediaTime{0});
        const WpsRecStatus status = encoder->encode(frame, sink);
        EXPECT_EQ(status.code(), WpsRecErrorCode::FailedPrecondition)
            << "未 open 就 encode 必须返回 failedPrecondition";
        EXPECT_TRUE(sink.packets.empty());
    }

    // ── 2. 参数不合法必须被拒绝，且不留下半开状态 ────────────────────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);
        const media::WpsRecVideoFormat bad{0, 0, media::WpsRecPixelFormat::Bgra, {0, 1}};
        const WpsRecStatus status = encoder->open(bad, port::WpsRecEncoderConfig{});
        EXPECT_EQ(status.code(), WpsRecErrorCode::InvalidArgument);
        EXPECT_FALSE(encoder->isOpen());
    }

    // ── 3. 正常打开后参数集可用，且能被封装器直接使用 ────────────────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);

        port::WpsRecEncoderConfig config;
        config.bitrateKbps = 4000;
        config.preset = "veryfast";
        config.zeroLatency = true;

        ASSERT_TRUE(encoder->open(format, config).ok());
        EXPECT_TRUE(encoder->isOpen());

        const auto& params = encoder->parameters();
        EXPECT_TRUE(params.valid()) << "open 成功后 parameters() 必须自洽";
        EXPECT_EQ(params.kind, media::WpsRecMediaKind::Video);
        EXPECT_FALSE(params.codecId.empty());
        EXPECT_TRUE(params.timebase.valid());

        // 重复 open 是调用方 bug，必须显式报错而不是静默重置
        const WpsRecStatus again = encoder->open(format, config);
        EXPECT_EQ(again.code(), WpsRecErrorCode::AlreadyExists);
    }

    // ── 4. encode 一帧至少产出一个包，pts 与输入一致、不倒退 ─────────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);
        ASSERT_TRUE(encoder->open(format, port::WpsRecEncoderConfig{}).ok());

        WpsRecCollectingPacketSink sink;
        std::vector<media::WpsRecMediaTime> inputs;
        for (int i = 0; i < 5; ++i) {
            const media::WpsRecMediaTime pts{static_cast<std::int64_t>(i) * 33'000'000};
            inputs.push_back(pts);
            ASSERT_TRUE(encoder->encode(makeFrame(format, pts), sink).ok())
                << "合法帧不应被拒绝";
        }

        ASSERT_FALSE(sink.packets.empty());
        media::WpsRecMediaTime previous{-1'000'000'000};
        for (const auto& packet : sink.packets) {
            EXPECT_TRUE(packet.valid());
            EXPECT_EQ(packet.kind(), media::WpsRecMediaKind::Video);
            EXPECT_GE(packet.pts().count(), previous.count()) << "pts 必须单调不减";
            previous = packet.pts();
        }
        EXPECT_EQ(sink.packets.front().pts(), inputs.front());
    }

    // ── 5. flush 不关闭编码器，可以重复调用 ──────────────────────────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);
        ASSERT_TRUE(encoder->open(format, port::WpsRecEncoderConfig{}).ok());

        WpsRecCollectingPacketSink sink;
        ASSERT_TRUE(encoder->flush(sink).ok());
        EXPECT_TRUE(encoder->isOpen()) << "flush 之后仍应可继续编码";
        ASSERT_TRUE(encoder->flush(sink).ok());
    }

    // ── 6. close 幂等；关闭后回到初始状态 ────────────────────────────
    {
        auto encoder = factory();
        ASSERT_NE(encoder, nullptr);
        ASSERT_TRUE(encoder->open(format, port::WpsRecEncoderConfig{}).ok());
        encoder->close();
        EXPECT_FALSE(encoder->isOpen());
        encoder->close(); // 幂等：不崩、不抛

        WpsRecCollectingPacketSink sink;
        auto frame = makeFrame(format, media::WpsRecMediaTime{0});
        EXPECT_EQ(encoder->encode(frame, sink).code(), WpsRecErrorCode::FailedPrecondition);
    }
}

} // namespace wpsrec::test
