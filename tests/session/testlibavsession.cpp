// 会话的端到端验证：假采集源 + 真编码器 + 真封装器。
//
// 采集源用假的，是因为"能不能抓屏"由 docs/04 的采集测试与 tools/snapshot 负责；
// 这一条要证明的是会话编排本身：装配顺序对、停止序列对、产物真的能播。
//
// 断言方式是用 libavformat 把文件读回来（流数、编码、分辨率、包数、时长），
// 而不是跑 ffprobe 进程比对文本——后者会因为 FFmpeg 版本不同而假红。

#include "codec/hydrocaplibavencoderfactory.h"
#include "fake/fakesession.h"
#include "mux/hydrocaplibavmuxerfactory.h"
#include "session/hydrocapdefaultsessionfactory.h"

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
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace hydrocap {
namespace {

using media::HydrocapMediaTime;
using media::HydrocapPixelFormat;
using media::HydrocapVideoFormat;

constexpr HydrocapVideoFormat kFormat{320, 240, HydrocapPixelFormat::Bgra, {30, 1}};

/**
 * @brief 一条流的回读结果。
 */
struct HydrocapStreamProbe {
    int codecId{0};             /**< AVCodecID。 */
    int width{0};               /**< 视频宽。 */
    int height{0};              /**< 视频高。 */
    int sampleRate{0};          /**< 音频采样率。 */
    int channels{0};            /**< 音频声道数。 */
    int packetCount{0};         /**< 读出的包数。 */
    double firstPtsMs{0.0};     /**< 首包 pts，已换算成毫秒。 */
    double lastPtsMs{0.0};      /**< 末包 pts，已换算成毫秒。 */
    std::vector<double> ptsMs;  /**< 每个包的 pts（毫秒，按读出的顺序）。暂停恢复这类用例要看"某一段之后"的起点。 */
};

/**
 * @brief 回读结果。
 */
struct HydrocapProbe {
    bool ok{false};               /**< 是否成功打开并读完。 */
    int streamCount{0};           /**< 流数。 */
    int codecId{0};               /**< 首条流的 AVCodecID。 */
    int width{0};                 /**< 首条流的宽。 */
    int height{0};                /**< 首条流的高。 */
    int packetCount{0};           /**< 读出的总包数。 */
    std::int64_t durationMs{0};   /**< 容器时长。 */
    std::vector<HydrocapStreamProbe> streams; /**< 每条流各自的读数，索引即流索引。 */
};

/**
 * @brief 把一条流的时间戳换算成毫秒。
 * @param[in] value    原生时间戳。
 * @param[in] timebase 该流的时间基。
 * @return 毫秒数。
 */
double toMilliseconds(std::int64_t value, AVRational timebase)
{
    if (value == AV_NOPTS_VALUE) {
        return 0.0;
    }
    return static_cast<double>(value) * av_q2d(timebase) * 1000.0;
}

/**
 * @brief 取一条流里第一个不早于阈值的包 pts。
 * @param[in] stream      回读出的流。
 * @param[in] thresholdMs 阈值（毫秒）。
 * @return 毫秒数；没有这样的包时返回 -1。
 */
double firstPtsAtLeast(const HydrocapStreamProbe& stream, double thresholdMs)
{
    for (const double ptsMs : stream.ptsMs) {
        if (ptsMs >= thresholdMs) {
            return ptsMs;
        }
    }
    return -1.0;
}

/**
 * @brief 找一条流里最大的相邻 pts 间隔——时间轴上那个"洞"。
 * @param[in]  stream 回读出的流。
 * @param[out] gapMs  间隔大小（毫秒）。
 * @return 洞之后那个包的 pts（毫秒）；包数不足两个时返回 -1。
 * @note 暂停在时间轴上就是一次跳变：接上了，洞就在 anchor 处；没接上，这条流根本
 *       不会有洞（包按累计采样排，间距恒定）——这正是"认不认输入 pts"的判据。
 */
double largestGapEnd(const HydrocapStreamProbe& stream, double& gapMs)
{
    gapMs = 0.0;
    if (stream.ptsMs.size() < 2) {
        return -1.0;
    }
    double best = -1.0;
    double bestGap = 0.0;
    for (std::size_t index = 1; index < stream.ptsMs.size(); ++index) {
        const double gap = stream.ptsMs[index] - stream.ptsMs[index - 1];
        if (gap > bestGap) {
            bestGap = gap;
            best = stream.ptsMs[index];
        }
    }
    gapMs = bestGap;
    return best;
}

/**
 * @brief 用 libavformat 把文件读一遍。
 * @param[in] path 文件路径。
 * @return 回读结果；打不开时 ok 为 false。
 */
HydrocapProbe probe(const std::filesystem::path& path)
{
    HydrocapProbe result;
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
    result.streams.resize(context->nb_streams);
    for (unsigned index = 0; index < context->nb_streams; ++index) {
        const AVCodecParameters* parameters = context->streams[index]->codecpar;
        auto& stream = result.streams[index];
        stream.codecId = static_cast<int>(parameters->codec_id);
        stream.width = parameters->width;
        stream.height = parameters->height;
        stream.sampleRate = parameters->sample_rate;
        stream.channels = parameters->ch_layout.nb_channels;
        stream.firstPtsMs = 0.0;
        stream.lastPtsMs = 0.0;
    }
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
        const auto streamIndex = static_cast<std::size_t>(packet->stream_index);
        if (streamIndex < result.streams.size()) {
            auto& stream = result.streams[streamIndex];
            const double ptsMs =
                toMilliseconds(packet->pts, context->streams[packet->stream_index]->time_base);
            if (stream.packetCount == 0) {
                stream.firstPtsMs = ptsMs;
            }
            stream.lastPtsMs = ptsMs;
            stream.ptsMs.push_back(ptsMs);
            ++stream.packetCount;
        }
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

    /**
     * @brief 打开音频轨：48 kHz / 立体声 / s16，与假音频源的默认格式一致。
     */
    void enableAudio()
    {
        config.audio.enabled = true;
        config.audio.loopback = true;
        config.audio.format = media::HydrocapAudioFormat{48000, 2, media::HydrocapSampleFormat::S16,
                                                       media::HydrocapChannelLayout::Stereo};
    }

    test::HydrocapFakeSourceFactory sources;
    codec::HydrocapLibavEncoderFactory encoders;
    mux::HydrocapLibavMuxerFactory muxers;
    session::HydrocapDefaultSessionFactory factory;
    config::HydrocapRecordingConfig config;
    std::unique_ptr<port::IHydrocapRecordingSession> session;
    HydrocapStatus lastError;
};

TEST(LibavSessionTest, ProducesAPlayableFile)
{
    LibavHarness harness{std::filesystem::temp_directory_path() / "hydrocap-session-e2e"};
    ASSERT_TRUE(harness.create());

    const HydrocapStatus started = harness.session->start();
    if (started.code() == HydrocapErrorCode::NotSupported) {
        GTEST_SKIP() << "本机没有可用的 H.264 编码器：" << started.message();
    }
    ASSERT_TRUE(started.ok()) << started.message();

    const HydrocapMediaTime interval = media::frameInterval(kFormat.frameRate);
    for (int index = 0; index < 15; ++index) {
        ASSERT_TRUE(harness.sources.lastVideoSource()->emitFrame(interval * index).ok());
    }

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok()) << stopped.status().message();

    const auto& result = stopped.value();
    ASSERT_TRUE(std::filesystem::exists(result.outputPath));
    EXPECT_GT(result.bytes, 1000U) << "只有文件头没有帧数据时不可能有几千字节";
    EXPECT_EQ(result.frameCount, 15U);

    const HydrocapProbe readBack = probe(result.outputPath);
    ASSERT_TRUE(readBack.ok) << "产物打不开：finalize 没写对？";
    EXPECT_EQ(readBack.streamCount, 1);
    EXPECT_EQ(readBack.codecId, static_cast<int>(AV_CODEC_ID_H264));
    EXPECT_EQ(readBack.width, kFormat.width);
    EXPECT_EQ(readBack.height, kFormat.height);
    EXPECT_EQ(readBack.packetCount, 15) << "flush 必须把延迟帧全部逼出来";
    EXPECT_GT(readBack.durationMs, 300) << "15 帧 @30fps 应接近 500ms";
}

TEST(LibavSessionTest, WritesVideoAndAudioIntoSeparateStreamsOfOneFile)
{
    // S5 的验收：音画同文件。这条用例把整条链路真跑一遍——假采集源、真 H.264、真 AAC、
    // 真 mp4 封装器——再从产物里读回两条流，确认：
    //   * 两条流都在 moov 里（说明两路都真的写了包，不是空的 trak）；
    //   * 音频那一条是 AAC，参数（采样率 / 声道）与协商结果一致；
    //   * 两路的起点都在 0 附近（音频是主时钟，视频不后移）。
    LibavHarness harness{std::filesystem::temp_directory_path() / "hydrocap-session-e2e-av"};
    harness.enableAudio();
    ASSERT_TRUE(harness.create());

    const HydrocapStatus started = harness.session->start();
    if (started.code() == HydrocapErrorCode::NotSupported) {
        GTEST_SKIP() << "本机没有可用的编码器：" << started.message();
    }
    ASSERT_TRUE(started.ok()) << started.message();

    // 视频：15 帧 @30fps = 500 ms。音频：每块 10 ms，推到 500 ms（首块由 start 预热给出）。
    const HydrocapMediaTime interval = media::frameInterval(kFormat.frameRate);
    for (int index = 0; index < 15; ++index) {
        ASSERT_TRUE(harness.sources.lastVideoSource()->emitFrame(interval * index).ok());
    }
    for (int block = 1; block < 50; ++block) {
        ASSERT_TRUE(harness.sources.lastAudioSource()
                        ->emitFrames(480, HydrocapMediaTime{block * 10'000'000LL})
                        .ok());
    }

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok()) << stopped.status().message();

    const HydrocapProbe readBack = probe(stopped.value().outputPath);
    ASSERT_TRUE(readBack.ok) << "产物打不开";
    ASSERT_EQ(readBack.streamCount, 2) << "音画必须在同一个文件里，各占一条流";

    const bool videoFirst = readBack.streams[0].codecId == static_cast<int>(AV_CODEC_ID_H264);
    const std::size_t videoIndex = videoFirst ? 0U : 1U;
    const std::size_t audioIndex = videoFirst ? 1U : 0U;

    const auto& video = readBack.streams[videoIndex];
    const auto& audio = readBack.streams[audioIndex];
    EXPECT_EQ(video.codecId, static_cast<int>(AV_CODEC_ID_H264));
    EXPECT_EQ(audio.codecId, static_cast<int>(AV_CODEC_ID_AAC));
    EXPECT_EQ(audio.sampleRate, 48000);
    EXPECT_EQ(audio.channels, 2);

    EXPECT_EQ(video.packetCount, 15) << "flush 必须把延迟帧全部逼出来";
    EXPECT_GT(audio.packetCount, 20) << "500 ms 的 AAC 至少二十几个包（1024 采样 ≈ 21.3 ms）";

    // 同步：两路第一包都落在 0 附近。这里量的是"文件里的起点"，不是播放时的抖动；
    // 允许 100 ms 是 S5 的验收口径，实测远小于它。
    EXPECT_NEAR(video.firstPtsMs, 0.0, 100.0);
    EXPECT_NEAR(audio.firstPtsMs, 0.0, 100.0);

    // 两路的末尾也要大致齐：视频 15 帧覆盖 500 ms，音频推到 500 ms。
    EXPECT_NEAR(video.lastPtsMs, 466.0, 60.0);
    EXPECT_GT(audio.lastPtsMs, 400.0);
    EXPECT_LT(std::abs(video.lastPtsMs - audio.lastPtsMs), 100.0)
        << "头尾都对不上的话，偏差会随录制时长线性放大";
}

TEST(LibavSessionTest, PauseResumeKeepsBothRealStreamsOnTheSameAnchor)
{
    // 会话层的 PauseResumePutsBothStreamsOnTheSameAnchor 用的是假编码器：它把输入 pts
    // 原样透传，所以"两路共用 anchor"在那儿必然成立。真 AAC 的包 pts 由编码器自己按
    // 累计采样推导，只认"输入时钟跳变"——这一条才是那个组合的真验证。
    LibavHarness harness{std::filesystem::temp_directory_path() / "hydrocap-session-e2e-pause"};
    harness.enableAudio();
    ASSERT_TRUE(harness.create());

    const HydrocapStatus started = harness.session->start();
    if (started.code() == HydrocapErrorCode::NotSupported) {
        GTEST_SKIP() << "本机没有可用的编码器：" << started.message();
    }
    ASSERT_TRUE(started.ok()) << started.message();

    const HydrocapMediaTime interval = media::frameInterval(kFormat.frameRate);
    // 第一段：8 帧视频（0..233 ms）+ 15 块音频（0..140 ms）。
    // anchor 取两路"最后一帧 pts + 时长"的最大值 = 233.3 + 33.3 = 266.7 ms。
    for (int index = 0; index < 8; ++index) {
        ASSERT_TRUE(harness.sources.lastVideoSource()->emitFrame(interval * index).ok());
    }
    for (int block = 1; block < 15; ++block) {
        ASSERT_TRUE(harness.sources.lastAudioSource()
                        ->emitFrames(480, HydrocapMediaTime{block * 10'000'000LL})
                        .ok());
    }

    ASSERT_TRUE(harness.session->pause().ok());
    ASSERT_TRUE(harness.session->resume().ok());

    // 恢复后两路源都从 0 重新开始，会话负责把它们接到同一个 anchor 上。
    for (int index = 0; index < 5; ++index) {
        ASSERT_TRUE(harness.sources.lastVideoSource()->emitFrame(interval * index).ok());
    }
    for (int block = 0; block < 10; ++block) {
        ASSERT_TRUE(harness.sources.lastAudioSource()
                        ->emitFrames(480, HydrocapMediaTime{block * 10'000'000LL})
                        .ok());
    }

    const auto stopped = harness.session->stop();
    ASSERT_TRUE(stopped.ok()) << stopped.status().message();

    const HydrocapProbe readBack = probe(stopped.value().outputPath);
    ASSERT_TRUE(readBack.ok) << "产物打不开";
    ASSERT_EQ(readBack.streamCount, 2);

    const bool videoFirst = readBack.streams[0].codecId == static_cast<int>(AV_CODEC_ID_H264);
    const auto& video = readBack.streams[videoFirst ? 0U : 1U];
    const auto& audio = readBack.streams[videoFirst ? 1U : 0U];

    // 暂停前的包都早于 250 ms（视频最晚 233 ms、音频最晚 149 ms），
    // 所以 250 ms 之后视频的第一个包就是"恢复后的首包"。
    const double resumedVideoMs = firstPtsAtLeast(video, 250.0);
    ASSERT_GE(resumedVideoMs, 0.0) << "恢复之后没有视频包";
    EXPECT_NEAR(resumedVideoMs, 266.7, 5.0) << "视频没有接在暂停前的终点之后";

    // 音频要看的不是"250 ms 之后的第一个包"（那只是个更晚的连续包），而是它在暂停处
    // 有没有留下洞：认了输入 pts 的跳变，时间轴就会从 149 ms 直接跳到 anchor；
    // 没认，包仍按累计采样排，间距恒定 21.3 ms，暂停在音频时间轴上完全看不出来。
    double audioGapMs = 0.0;
    const double resumedAudioMs = largestGapEnd(audio, audioGapMs);
    ASSERT_GE(resumedAudioMs, 0.0) << "音频包不足两个，读回来的东西不对";
    EXPECT_GT(audioGapMs, 100.0)
        << "音频时间轴上没有出现暂停造成的空档（最大间隔只有 " << audioGapMs
        << " ms）：包又按累计采样排了，输入 pts 的跳变没被认";
    EXPECT_LT(std::abs(resumedVideoMs - resumedAudioMs), 25.0)
        << "恢复点上两路错开了：视频 " << resumedVideoMs << " ms、音频 " << resumedAudioMs
        << " ms。超过一帧 AAC（21.3 ms）就说明音频被接到了别的位置";
}

TEST(LibavSessionTest, SecondRecordingDoesNotOverwriteTheFirst){
    LibavHarness harness{std::filesystem::temp_directory_path() / "hydrocap-session-e2e-twice"};

    std::filesystem::path firstPath;
    for (int round = 0; round < 2; ++round) {
        ASSERT_TRUE(harness.create());
        const HydrocapStatus started = harness.session->start();
        if (started.code() == HydrocapErrorCode::NotSupported) {
            GTEST_SKIP() << "本机没有可用的 H.264 编码器：" << started.message();
        }
        ASSERT_TRUE(started.ok()) << started.message();

        const HydrocapMediaTime interval = media::frameInterval(kFormat.frameRate);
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
    test::HydrocapFakeSourceFactory sources;
    test::HydrocapFakeEncoderFactory encoders;
    test::HydrocapFakeMuxerFactory muxers;
    session::HydrocapDefaultSessionFactory factory{sources, encoders, muxers};

    config::HydrocapRecordingConfig config;
    config.video.format = kFormat;
    config.audio.enabled = false;
    config.output.directory = std::filesystem::temp_directory_path() / "hydrocap-session-e2e-abort";
    config.output.nameTemplate = "abort";

    auto created = factory.create(config);
    ASSERT_TRUE(created.ok());
    auto session = std::move(created).value();
    ASSERT_TRUE(session->start().ok());

    muxers.lastMuxer()->failOnWrite(true);
    EXPECT_EQ(sources.lastVideoSource()->emitFrame(HydrocapMediaTime{0}).code(),
              HydrocapErrorCode::MuxFailed);

    EXPECT_FALSE(session->stop().ok());
    EXPECT_TRUE(muxers.lastMuxer()->aborted());
}

} // namespace
} // namespace hydrocap
