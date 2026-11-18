// 会话的端到端验证：假采集源 + 真编码器 + 真封装器。
//
// 采集源用假的，是因为"能不能抓屏"由 docs/04 的采集测试与 tools/snapshot 负责；
// 这一条要证明的是会话编排本身：装配顺序对、停止序列对、产物真的能播。
//
// 断言方式是用 libavformat 把文件读回来（流数、编码、分辨率、包数、时长），
// 而不是跑 ffprobe 进程比对文本——后者会因为 FFmpeg 版本不同而假红。

#include "codec/wpsreclibavencoderfactory.h"
#include "fake/fakesession.h"
#include "mux/wpsreclibavmuxerfactory.h"
#include "session/wpsrecdefaultsessionfactory.h"

#include <gtest/gtest.h>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>

namespace wpsrec {
namespace {

using media::WpsRecMediaTime;
using media::WpsRecPixelFormat;
using media::WpsRecVideoFormat;

constexpr WpsRecVideoFormat kFormat{320, 240, WpsRecPixelFormat::Bgra, {30, 1}};

/**
 * @brief 回读结果。
 */
struct WpsRecProbe {
    bool ok{false};               /**< 是否成功打开并读完。 */
    int streamCount{0};           /**< 流数。 */
    int codecId{0};               /**< 首条流的 AVCodecID。 */
    int width{0};                 /**< 首条流的宽。 */
    int height{0};                /**< 首条流的高。 */
    int packetCount{0};           /**< 读出的包数。 */
    std::int64_t durationMs{0};   /**< 容器时长。 */
};

/**
 * @brief 用 libavformat 把文件读一遍。
 * @param[in] path 文件路径。
 * @return 回读结果；打不开时 ok 为 false。
 */
WpsRecProbe probe(const std::filesystem::path& path)
{
    WpsRecProbe result;
    AVFormatContext* context = nullptr;
    // Windows 上 avio 按 UTF-8 解析路径，中文目录直接传 ANSI 会打不开。
    const std::u8string wide = path.u8string();
    const std::string utf8{reinterpret_cast<const char*>(wide.data()), wide.size()};
    if (avformat_open_input(&context, utf8.c_str(), nullptr, nullptr) < 0) {
        return result;
    }
    const auto close = [](AVFormatContext* ctx) { avformat_close_input(&ctx); };
    std::unique_ptr<AVFormatContext, decltype(close)> guard{context, close};

    if (avformat_find_stream_info(context, nullptr) < 0) {
        return result;
    }

    result.streamCount = static_cast<int>(context->nb_streams);
    if (context->nb_streams > 0) {
        const AVCodecParameters* parameters = context->streams[0]->codecpar;
        result.codecId = static_cast<int>(parameters->codec_id);
        result.width = parameters->width;
        result.height = parameters->height;
    }
    if (context->duration > 0) {
        result.durationMs = context->duration / (AV_TIME_BASE / 1000);
    }

    AVPacket* packet = av_packet_alloc();
    if (packet == nullptr) {
        return result;
    }
    while (av_read_frame(context, packet) >= 0) {
        ++result.packetCount;
        av_packet_unref(packet);
    }
    av_packet_free(&packet);

    result.ok = true;
    return result;
}

/**
 * @brief 一次端到端装配：假采集源 + 真编码器 + 真封装器。
 */
class LibavHarness {
public:
    explicit LibavHarness(std::filesystem::path directory)
        : factory(sources, encoders, muxers)
    {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
        std::filesystem::create_directories(directory, error);

        config.video.enabled = true;
        config.video.format = kFormat;
        config.video.encoder.bitrateKbps = 1200;
        config.audio.enabled = false;
        config.output.directory = std::move(directory);
        config.output.nameTemplate = "e2e";
        config.output.container = "mp4";
        config.output.fastStart = true;
    }

    bool create()
    {
        auto created = factory.create(config);
        if (!created.ok()) {
            lastError = created.status();
            return false;
        }
        session = std::move(created).value();
        return true;
    }

    test::WpsRecFakeSourceFactory sources;
    codec::WpsRecLibavEncoderFactory encoders;
    mux::WpsRecLibavMuxerFactory muxers;
    session::WpsRecDefaultSessionFactory factory;
    config::WpsRecRecordingConfig config;
    std::unique_ptr<port::IWpsRecRecordingSession> session;
    WpsRecStatus lastError;
};

TEST(LibavSessionTest, ProducesAPlayableFile)
{
    LibavHarness harness{std::filesystem::temp_directory_path() / "wpsrec-session-e2e"};
    ASSERT_TRUE(harness.create());

    const WpsRecStatus started = harness.session->start();
    if (started.code() == WpsRecErrorCode::NotSupported) {
        GTEST_SKIP() << "本机没有可用的 H.264 编码器：" << started.message();
    }
    ASSERT_TRUE(started.ok()) << started.message();

    const WpsRecMediaTime interval = media::frameInterval(kFormat.frameRate);
    for (int index = 0; index < 15; ++index) {
        ASSERT_TRUE(harness.sources.lastVideoSource()->emitFrame(interval * index).ok());
    }

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok()) << stopped.status().message();

    const auto& result = stopped.value();
    ASSERT_TRUE(std::filesystem::exists(result.outputPath));
    EXPECT_GT(result.bytes, 1000U) << "只有文件头没有帧数据时不可能有几千字节";
    EXPECT_EQ(result.frameCount, 15U);

    const WpsRecProbe readBack = probe(result.outputPath);
    ASSERT_TRUE(readBack.ok) << "产物打不开：finalize 没写对？";
    EXPECT_EQ(readBack.streamCount, 1);
    EXPECT_EQ(readBack.codecId, static_cast<int>(AV_CODEC_ID_H264));
    EXPECT_EQ(readBack.width, kFormat.width);
    EXPECT_EQ(readBack.height, kFormat.height);
    EXPECT_EQ(readBack.packetCount, 15) << "flush 必须把延迟帧全部逼出来";
    EXPECT_GT(readBack.durationMs, 300) << "15 帧 @30fps 应接近 500ms";
}

TEST(LibavSessionTest, SecondRecordingDoesNotOverwriteTheFirst)
{
    LibavHarness harness{std::filesystem::temp_directory_path() / "wpsrec-session-e2e-twice"};

    std::filesystem::path firstPath;
    for (int round = 0; round < 2; ++round) {
        ASSERT_TRUE(harness.create());
        const WpsRecStatus started = harness.session->start();
        if (started.code() == WpsRecErrorCode::NotSupported) {
            GTEST_SKIP() << "本机没有可用的 H.264 编码器：" << started.message();
        }
        ASSERT_TRUE(started.ok()) << started.message();

        const WpsRecMediaTime interval = media::frameInterval(kFormat.frameRate);
        for (int index = 0; index < 5; ++index) {
            ASSERT_TRUE(harness.sources.lastVideoSource()->emitFrame(interval * index).ok());
        }
        const auto stopped = harness.session->stop();
        ASSERT_TRUE(stopped.ok()) << stopped.status().message();

        if (round == 0) {
            firstPath = stopped.value().outputPath;
        } else {
            EXPECT_NE(stopped.value().outputPath, firstPath) << "同一秒内连录两次不得覆盖";
            EXPECT_TRUE(std::filesystem::exists(firstPath)) << "第一段素材被删掉了";
        }
    }
}

TEST(LibavSessionTest, StopRemovesThePartialFileWhenFinalizeCannotHappen)
{
    // 这条用例防的是"失败后留下一个不能播的 mp4"：会话在失败路径上必须 abort()。
    // 用假封装器观察 abort 的调用，比在真机上制造磁盘满要可靠得多。
    test::WpsRecFakeSourceFactory sources;
    test::WpsRecFakeEncoderFactory encoders;
    test::WpsRecFakeMuxerFactory muxers;
    session::WpsRecDefaultSessionFactory factory{sources, encoders, muxers};

    config::WpsRecRecordingConfig config;
    config.video.format = kFormat;
    config.audio.enabled = false;
    config.output.directory = std::filesystem::temp_directory_path() / "wpsrec-session-e2e-abort";
    config.output.nameTemplate = "abort";

    auto created = factory.create(config);
    ASSERT_TRUE(created.ok());
    auto session = std::move(created).value();
    ASSERT_TRUE(session->start().ok());

    muxers.lastMuxer()->failOnWrite(true);
    EXPECT_EQ(sources.lastVideoSource()->emitFrame(WpsRecMediaTime{0}).code(),
              WpsRecErrorCode::MuxFailed);

    EXPECT_FALSE(session->stop().ok());
    EXPECT_TRUE(muxers.lastMuxer()->aborted());
}

} // namespace
} // namespace wpsrec
