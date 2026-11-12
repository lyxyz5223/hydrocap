#include "contract/muxercontract.h"

#include "wpsrec/media/wpsrecframebuffer.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <string>

namespace wpsrec::test {
namespace {

using namespace std::chrono_literals;

/**
 * @brief 契约用的视频参数集。
 * @return 一条自洽的 mpeg4 流描述（mpeg4 不需要 extradata，Fake 与真实实现都能接受）。
 */
media::WpsRecCodecParameters contractParameters()
{
    media::WpsRecCodecParameters parameters;
    parameters.kind = media::WpsRecMediaKind::Video;
    parameters.codecId = "mpeg4";
    parameters.videoFormat =
        media::WpsRecVideoFormat{160, 120, media::WpsRecPixelFormat::Yuv420p, {30, 1}};
    parameters.timebase = media::g_millisecondTimebase;
    return parameters;
}

/**
 * @brief 契约用的编码包。
 * @param[in] streamIndex 目标流索引。
 * @return 一个大小合法、dts == pts 的包。
 */
media::WpsRecEncodedPacket contractPacket(int streamIndex)
{
    constexpr std::size_t size = 64;
    auto buffer = media::WpsRecFrameBuffer::allocate(size);
    std::fill_n(buffer->data(), size, std::uint8_t{0x5a});
    return media::WpsRecEncodedPacket{media::WpsRecMediaKind::Video, streamIndex, buffer, size,
                                      media::WpsRecMediaTime{0}, media::WpsRecMediaTime{0},
                                      media::WpsRecMediaTime{33ms}, true};
}

/**
 * @brief 把 addStream 的结果压成错误码，避免测试里写 if。
 * @param[in] muxer  待测封装器。
 * @param[in] params 参数集。
 * @return Ok 或失败码。
 */
WpsRecErrorCode addStreamCode(port::IWpsRecMuxer& muxer,
                              const media::WpsRecCodecParameters& params)
{
    const WpsRecResult<int> result = muxer.addStream(params);
    return result.ok() ? WpsRecErrorCode::Ok : result.status().code();
}

} // namespace

void runMuxerLifecycleContract(std::string_view label, const WpsRecMuxerFactoryFn& factory,
                               const std::filesystem::path& outputPath)
{
    SCOPED_TRACE(::testing::Message() << "muxer contract: " << label);

    port::WpsRecMuxerConfig config;
    config.path = outputPath;
    config.container = "mp4";
    config.fastStart = true;

    // ① 未 open 时，任何写操作都必须被挡住——而不是写到一个不存在的上下文里。
    {
        const auto muxer = factory();
        ASSERT_NE(muxer, nullptr);
        EXPECT_EQ(addStreamCode(*muxer, contractParameters()), WpsRecErrorCode::FailedPrecondition);
        EXPECT_EQ(muxer->writeHeader().code(), WpsRecErrorCode::FailedPrecondition);
        EXPECT_EQ(muxer->writePacket(contractPacket(0)).code(), WpsRecErrorCode::FailedPrecondition);
        EXPECT_EQ(muxer->finalize().code(), WpsRecErrorCode::FailedPrecondition);
    }

    // ② 重复 open 必须报 AlreadyExists；abort 幂等。
    {
        const auto muxer = factory();
        ASSERT_TRUE(muxer->open(config).ok());
        EXPECT_EQ(muxer->open(config).code(), WpsRecErrorCode::AlreadyExists);
        muxer->abort();
        muxer->abort();
    }

    // ③ 没有任何流就写头，等于写一个空容器：拒绝。
    {
        const auto muxer = factory();
        ASSERT_TRUE(muxer->open(config).ok());
        EXPECT_EQ(muxer->writeHeader().code(), WpsRecErrorCode::FailedPrecondition);
        muxer->abort();
    }

    // ④ 正常顺序与"顺序错了"的分支。
    {
        const auto muxer = factory();
        ASSERT_TRUE(muxer->open(config).ok());

        media::WpsRecCodecParameters invalid = contractParameters();
        invalid.videoFormat.width = 0; // 结构性自检不过
        EXPECT_EQ(addStreamCode(*muxer, invalid), WpsRecErrorCode::InvalidArgument);
        EXPECT_EQ(addStreamCode(*muxer, contractParameters()), WpsRecErrorCode::Ok);

        EXPECT_EQ(muxer->writeHeader().code(), WpsRecErrorCode::Ok);

        // 写头之后流表就固定了：再加流会让已写出的容器描述对不上。
        EXPECT_EQ(addStreamCode(*muxer, contractParameters()), WpsRecErrorCode::FailedPrecondition);

        // 越界索引必须被挡住，否则会写到别人的流上。
        EXPECT_EQ(muxer->writePacket(contractPacket(7)).code(), WpsRecErrorCode::InvalidArgument);
        EXPECT_EQ(muxer->writePacket(contractPacket(0)).code(), WpsRecErrorCode::Ok);

        EXPECT_EQ(muxer->finalize().code(), WpsRecErrorCode::Ok);

        // 收尾之后只读：再写包会破坏已经写好的索引表。
        EXPECT_EQ(muxer->writePacket(contractPacket(0)).code(), WpsRecErrorCode::FailedPrecondition);
        EXPECT_EQ(muxer->finalize().code(), WpsRecErrorCode::FailedPrecondition);

        muxer->abort(); // 已 finalize，调用它只释放句柄
    }
}

} // namespace wpsrec::test
