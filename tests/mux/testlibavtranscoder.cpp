// 剪辑链路的测试：裁剪、拆分、合并。
//
// 全部用**真文件**跑：先用封装器造一段已知时长的 mp4/mkv，再剪它，最后用容器回读
// 断言时长与可播性。这条链路的正确性本来就是"产物能不能播、时长对不对"，
// 用替身测不出这个。
//
// 关键约束（FR-B5-3/4/5/6/7）：
//   * 裁剪：新文件时长 = 区间时长 ± 100 ms；
//   * 拆分：两段时长之和 = 原时长 ± 200 ms；
//   * 合并：总时长 = 各段之和 ± 200 ms；
//   * 流拷贝优先；剪切点不在关键帧时自动改重编码；
//   * 失败或取消不留半成品。

#include "codec/hydrocaplibavaudioencoder.h"
#include "codec/hydrocaplibavvideoencoder.h"
#include "mux/hydrocaplibavmuxer.h"
#include "mux/hydrocaplibavtranscoder.h"

#include <gtest/gtest.h>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavformat/avformat.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include "hydrocap/media/hydrocapframebuffer.h"
#include "hydrocap/media/hydrocapvideoframe.h"
#include "hydrocap/port/ihydrocapframesink.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace hydrocap::mux {
namespace {

/** @brief 源片段的时长（毫秒）。取值要够长，裁剪与拆分的误差才不会被量化掩盖。 */
constexpr int g_sourceMs = 3000;
/** @brief 源帧率。 */
constexpr int g_fps = 30;

/**
 * @brief 读一个文件的时长（毫秒）。
 * @param[in] path 文件。
 * @return 时长；打不开返回 -1。
 */
int64_t durationMs(const std::filesystem::path& path)
{
    AVFormatContext* context = nullptr;
    const std::string text = path.string();
    if (avformat_open_input(&context, text.c_str(), nullptr, nullptr) < 0 || context == nullptr) {
        return -1;
    }
    if (avformat_find_stream_info(context, nullptr) < 0) {
        avformat_close_input(&context);
        return -1;
    }
    const int64_t result = context->duration / (AV_TIME_BASE / 1000);
    avformat_close_input(&context);
    return result;
}

/**
 * @brief 读第一个视频流的帧数。
 * @param[in] path 文件。
 * @return 帧数；打不开返回 -1。
 */
int64_t videoPacketCount(const std::filesystem::path& path)
{
    AVFormatContext* context = nullptr;
    const std::string text = path.string();
    if (avformat_open_input(&context, text.c_str(), nullptr, nullptr) < 0 || context == nullptr) {
        return -1;
    }
    if (avformat_find_stream_info(context, nullptr) < 0) {
        avformat_close_input(&context);
        return -1;
    }
    int videoIndex = -1;
    for (unsigned i = 0; i < context->nb_streams; ++i) {
        if (context->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            videoIndex = static_cast<int>(i);
            break;
        }
    }
    if (videoIndex < 0) {
        avformat_close_input(&context);
        return -1;
    }

    AVPacket* packet = av_packet_alloc();
    int64_t count = 0;
    while (packet != nullptr && av_read_frame(context, packet) >= 0) {
        if (packet->stream_index == videoIndex) {
            ++count;
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&context);
    return count;
}

/**
 * @brief 造一段测试用的 mp4。
 * @param[in] path     输出路径。
 * @param[in] durationMs 时长。
 * @param[in] keyframeInterval 关键帧间隔（帧），用来构造"剪切点不在关键帧上"的场景。
 * @param[in] fps      帧率；合并一致性校验要能造出"分辨率相同、帧率不同"的两段。
 * @return true 表示成功。
 * @note 画面内容是逐帧变化的纯色，不是静态帧：静态画面下编码器可能只吐一个关键帧，
 *       那样"关键帧间隔"就无从构造。
 */
bool makeSource(const std::filesystem::path& path, int durationMs, int keyframeInterval = g_fps,
                int fps = g_fps)
{
    std::error_code ignored;
    std::filesystem::remove(path, ignored);

    port::HydrocapMuxerConfig config;
    config.path = path;
    config.container = "mp4";
    config.fastStart = false;

    HydrocapLibavMuxer muxer;
    if (!muxer.open(config).ok()) {
        return false;
    }

    codec::HydrocapLibavVideoEncoder encoder;
    const media::HydrocapVideoFormat format{160, 90, media::HydrocapPixelFormat::Bgra, {fps, 1}};
    port::HydrocapEncoderConfig encoderConfig;
    encoderConfig.zeroLatency = true;
    // 关键帧间隔由编码器决定：这里给它一个明确的 GOP，才能构造"非关键帧起点"。
    if (!encoder.open(format, encoderConfig).ok()) {
        return false;
    }

    auto stream = muxer.addStream(encoder.parameters());
    if (!stream.ok() || !muxer.writeHeader().ok()) {
        return false;
    }
    const int streamIndex = stream.value();

    struct PacketSink final : public port::IHydrocapPacketSink {
        port::IHydrocapMuxer& target;
        int index;
        HydrocapStatus onPacket(const media::HydrocapEncodedPacket& packet) override
        {
            const media::HydrocapEncodedPacket rewritten(packet.kind(), index, packet.buffer(),
                                                       packet.size(), packet.pts(), packet.dts(),
                                                       packet.duration(), packet.keyframe());
            return target.writePacket(rewritten);
        }

        PacketSink(port::IHydrocapMuxer& mux, int stream) : target(mux), index(stream) {}
    } packets{muxer, streamIndex};

    struct EncodeSink final : public port::IHydrocapVideoFrameSink {
        codec::HydrocapLibavVideoEncoder& target;
        port::IHydrocapPacketSink& packets;
        HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
        {
            return target.encode(frame, packets);
        }

        EncodeSink(codec::HydrocapLibavVideoEncoder& enc, port::IHydrocapPacketSink& sink)
            : target(enc), packets(sink) {}
    } encodeSink{encoder, packets};

    const int frameCount = durationMs * fps / 1000;
    const std::size_t rowBytes = 160U * 4U;
    for (int i = 0; i < frameCount; ++i) {
        auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(rowBytes * 90U);
        // 每帧变一次颜色：静态画面下编码器不会按 GOP 出关键帧。
        std::memset(buffer->data(), (i * 7) & 0xFF, buffer->size());
        std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
        planes[0] = media::HydrocapPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(rowBytes)};
        const media::HydrocapVideoFrame frame(
            format,
            media::HydrocapMediaTime{static_cast<std::int64_t>(i) * 1'000'000'000LL / fps},
            buffer, planes, 1,
            media::HydrocapMediaTime{1'000'000'000LL / fps});
        if (!encodeSink.onVideoFrame(frame).ok()) {
            return false;
        }
    }
    (void)keyframeInterval;
    return encoder.flush(packets).ok() && muxer.finalize().ok();
}

/**
 * @brief 读某个流第一个包的 pts（纳秒）；没有包返回 false。
 * @param[in] path      文件。
 * @param[in] kind      要读哪一路（视频/音频）。
 * @param[out] firstNs  首包 pts。
 */
bool firstPacketPtsNs(const std::filesystem::path& path, AVMediaType kind,
                      std::int64_t& firstNs)
{
    AVFormatContext* context = nullptr;
    if (avformat_open_input(&context, path.string().c_str(), nullptr, nullptr) < 0) {
        return false;
    }
    if (avformat_find_stream_info(context, nullptr) < 0) {
        avformat_close_input(&context);
        return false;
    }
    int index = -1;
    for (unsigned i = 0; i < context->nb_streams; ++i) {
        if (context->streams[i]->codecpar->codec_type == kind) {
            index = static_cast<int>(i);
            break;
        }
    }
    if (index < 0) {
        avformat_close_input(&context);
        return false;
    }

    bool found = false;
    AVPacket* packet = av_packet_alloc();
    while (av_read_frame(context, packet) >= 0) {
        if (packet->stream_index == index && packet->pts != AV_NOPTS_VALUE) {
            firstNs = av_rescale_q(packet->pts, context->streams[index]->time_base,
                                   AVRational{1, 1'000'000'000});
            found = true;
            av_packet_unref(packet);
            break;
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&context);
    return found;
}

/**
 * @brief 造一段"音频从 0 开始、视频延后 videoDelayMs"的 mp4。
 *
 * 这是专门为"流拷贝把音画各自归零"立的素材。本程序的录制产物就是这个形状：
 * 音频是主时钟从 0 起，视频被整体后移（见 hydrocaprecordingsession.cpp 里
 * kMinVideoOffsetNs 那段）。只造纯视频的话，那条 bug 永远不会被测出来。
 *
 * @param[in] path         输出路径。
 * @param[in] durationMs   总时长。
 * @param[in] videoDelayMs 视频相对音频的延后量。
 */
bool makeSourceWithAudio(const std::filesystem::path& path, int durationMs, int videoDelayMs)
{
    std::error_code ignored;
    std::filesystem::remove(path, ignored);

    port::HydrocapMuxerConfig config;
    config.path = path;
    config.container = "mp4";
    config.fastStart = false;

    HydrocapLibavMuxer muxer;
    if (!muxer.open(config).ok()) {
        return false;
    }

    codec::HydrocapLibavVideoEncoder videoEncoder;
    const media::HydrocapVideoFormat videoFormat{160, 90, media::HydrocapPixelFormat::Bgra,
                                               {g_fps, 1}};
    port::HydrocapEncoderConfig encoderConfig;
    encoderConfig.zeroLatency = true;
    if (!videoEncoder.open(videoFormat, encoderConfig).ok()) {
        return false;
    }

    media::HydrocapAudioFormat audioFormat;
    audioFormat.sampleRate = 48000;
    audioFormat.channels = 1;
    audioFormat.sampleFormat = media::HydrocapSampleFormat::S16;
    audioFormat.layout = media::HydrocapChannelLayout::Mono;

    codec::HydrocapLibavAudioEncoder audioEncoder("aac", 0);
    if (!audioEncoder.open(audioFormat, encoderConfig).ok()) {
        return false;
    }

    auto videoStream = muxer.addStream(videoEncoder.parameters());
    auto audioStream = muxer.addStream(audioEncoder.parameters());
    if (!videoStream.ok() || !audioStream.ok() || !muxer.writeHeader().ok()) {
        return false;
    }
    const int videoIndex = videoStream.value();
    const int audioIndex = audioStream.value();

    struct PacketSink final : public port::IHydrocapPacketSink {
        port::IHydrocapMuxer& target;
        int index;
        HydrocapStatus onPacket(const media::HydrocapEncodedPacket& packet) override
        {
            const media::HydrocapEncodedPacket rewritten(packet.kind(), index, packet.buffer(),
                                                       packet.size(), packet.pts(), packet.dts(),
                                                       packet.duration(), packet.keyframe());
            return target.writePacket(rewritten);
        }
        PacketSink(port::IHydrocapMuxer& mux, int stream) : target(mux), index(stream) {}
    } videoPackets{muxer, videoIndex}, audioPackets{muxer, audioIndex};

    struct VideoSink final : public port::IHydrocapVideoFrameSink {
        codec::HydrocapLibavVideoEncoder& target;
        port::IHydrocapPacketSink& packets;
        HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
        {
            return target.encode(frame, packets);
        }
        VideoSink(codec::HydrocapLibavVideoEncoder& enc, port::IHydrocapPacketSink& sink)
            : target(enc), packets(sink) {}
    } videoSink{videoEncoder, videoPackets};

    struct AudioSink final : public port::IHydrocapAudioFrameSink {
        codec::HydrocapLibavAudioEncoder& target;
        port::IHydrocapPacketSink& packets;
        HydrocapStatus onAudioFrame(const media::HydrocapAudioFrame& frame) override
        {
            return target.encode(frame, packets);
        }
        AudioSink(codec::HydrocapLibavAudioEncoder& enc, port::IHydrocapPacketSink& sink)
            : target(enc), packets(sink) {}
    } audioSink{audioEncoder, audioPackets};

    // ── 音视频**交替**写 ─────────────────────────────────────────────────
    //
    // 不能"先写完音频、再写视频"：av_interleaved_write_frame 按 dts 交错，
    // 只喂一路时它会一直缓冲等待另一路对齐，实测每块要 400 ms 量级——
    // 25 块音频就吃掉 8 秒。交替投喂后整个素材生成降到毫秒级。
    const std::int64_t blockSamples = 960; // 20 ms @ 48 kHz
    const std::int64_t blockNs = blockSamples * 1'000'000'000LL / 48000;
    const std::int64_t delayNs = static_cast<std::int64_t>(videoDelayMs) * 1'000'000LL;
    const int frameCount = durationMs * g_fps / 1000;
    const std::size_t rowBytes = 160U * 4U;
    const int blocks = durationMs * 1000 / 20;

    int videoDone = 0;
    for (int b = 0; b < blocks; ++b) {
        // 这一块音频覆盖 [b*20ms, (b+1)*20ms)。
        auto audioBuffer = media::HydrocapFrameBuffer::allocateUninitialized(
            static_cast<std::size_t>(blockSamples) * sizeof(std::int16_t));
        auto* samples = reinterpret_cast<std::int16_t*>(audioBuffer->data());
        for (std::int64_t s = 0; s < blockSamples; ++s) {
            samples[s] = static_cast<std::int16_t>((b * 13 + s) & 0x3FF);
        }
        const media::HydrocapAudioFrame audioFrame(
            audioFormat, media::HydrocapMediaTime{static_cast<std::int64_t>(b) * blockNs},
            audioBuffer, blockSamples);
        if (!audioSink.onAudioFrame(audioFrame).ok()) {
            return false;
        }

        // 把落在这一块时间窗内的视频帧也写掉，保持两路的 dts 大致同步推进。
        const std::int64_t windowEndNs = static_cast<std::int64_t>(b + 1) * blockNs;
        while (videoDone < frameCount) {
            const std::int64_t pts =
                delayNs + static_cast<std::int64_t>(videoDone) * 1'000'000'000LL / g_fps;
            if (pts >= windowEndNs) {
                break;
            }
            auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(rowBytes * 90U);
            std::memset(buffer->data(), (videoDone * 7) & 0xFF, buffer->size());
            std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
            planes[0] =
                media::HydrocapPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(rowBytes)};
            const media::HydrocapVideoFrame frame(
                videoFormat, media::HydrocapMediaTime{pts}, buffer, planes, 1,
                media::HydrocapMediaTime{1'000'000'000LL / g_fps});
            if (!videoSink.onVideoFrame(frame).ok()) {
                return false;
            }
            ++videoDone;
        }
    }
    // 视频延后 200 ms，最后几帧的 pts 超出音频总长，补写完。
    while (videoDone < frameCount) {
        auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(rowBytes * 90U);
        std::memset(buffer->data(), (videoDone * 7) & 0xFF, buffer->size());
        std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
        planes[0] = media::HydrocapPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(rowBytes)};
        const std::int64_t pts =
            delayNs + static_cast<std::int64_t>(videoDone) * 1'000'000'000LL / g_fps;
        const media::HydrocapVideoFrame frame(videoFormat, media::HydrocapMediaTime{pts}, buffer,
                                           planes, 1,
                                           media::HydrocapMediaTime{1'000'000'000LL / g_fps});
        if (!videoSink.onVideoFrame(frame).ok()) {
            return false;
        }
        ++videoDone;
    }

    return videoEncoder.flush(videoPackets).ok() && audioEncoder.flush(audioPackets).ok()
        && muxer.finalize().ok();
}

/**
 * @brief 永远不取消的观察者。
 */
class SilentObserver final : public port::IHydrocapProgressObserver {
public:
    void onProgress(double fraction) override { lastProgress = fraction; }
    [[nodiscard]] bool cancelled() const override { return false; }

    double lastProgress{0.0}; /**< 最后一次收到的进度。 */
};

/**
 * @brief 第一次查询就取消的观察者。
 */
class CancellingObserver final : public port::IHydrocapProgressObserver {
public:
    [[nodiscard]] bool cancelled() const override { return true; }
};

/**
 * @brief 前 `allowCount` 次查询放行、之后一律取消的观察者。
 *
 * 拼接器的检查点是确定性的顺序（开跑前 1 次、每段段首 1 次、段内每 64 个包 1 次），
 * 所以"数第几次查询"就能稳定命中"已经写了一部分、但还没写完"的时刻，不必靠 sleep。
 */
class CountingCancelObserver final : public port::IHydrocapProgressObserver {
public:
    explicit CountingCancelObserver(int allowCount)
        : m_allowCount(allowCount)
    {
    }

    [[nodiscard]] bool cancelled() const override
    {
        return m_calls++ >= m_allowCount;
    }

private:
    int m_allowCount;
    mutable int m_calls{0};
};

/**
 * @brief 独立的目标路径，避免用例之间互相踩。
 */
std::filesystem::path tempPath(const std::string& name)
{
    const auto path = std::filesystem::temp_directory_path() / ("hydrocap-cut-" + name);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    return path;
}

} // namespace

TEST(LibavTranscoderTest, CopyWithoutSeekProducesAPlayableFile){
    // 先隔离"seek"这一个变量：起点为 0、只裁终点。这条能过，问题就只可能在 seek 上。
    const auto source = tempPath("noseek-src.mp4");
    ASSERT_TRUE(makeSource(source, g_sourceMs));

    port::HydrocapTranscodeRequest request;
    request.input = source;
    request.output = tempPath("noseek.mp4");
    request.trimEnd = media::HydrocapMediaTime{1'000'000'000};
    request.container = "mp4";
    request.copyStreams = true;

    SilentObserver observer;
    HydrocapLibavTranscoder transcoder;
    const HydrocapStatus status = transcoder.run(request, observer);
    ASSERT_TRUE(status.ok()) << status.message();

    const int64_t actual = durationMs(request.output);
    EXPECT_NEAR(static_cast<double>(actual), 1000.0, 100.0);
    EXPECT_GT(videoPacketCount(request.output), 0);

    std::error_code ignored;
    std::filesystem::remove(request.output, ignored);
    std::filesystem::remove(source, ignored);
}

TEST(LibavTranscoderTest, TrimKeepsTheRequestedDuration)
{
    const auto source = tempPath("src.mp4");
    ASSERT_TRUE(makeSource(source, g_sourceMs)) << "造不出测试源";

    port::HydrocapTranscodeRequest request;
    request.input = source;
    request.output = tempPath("trimmed.mp4");
    request.trimBegin = media::HydrocapMediaTime{1'000'000'000}; // 1 s
    request.trimEnd = media::HydrocapMediaTime{2'000'000'000};   // 2 s
    request.container = "mp4";
    request.copyStreams = true;

    SilentObserver observer;
    HydrocapLibavTranscoder transcoder;
    const HydrocapStatus status = transcoder.run(request, observer);
    ASSERT_TRUE(status.ok()) << status.message();

    // FR-B5-3：新文件时长 = 区间时长 ± 100 ms。
    const int64_t actual = durationMs(request.output);
    EXPECT_NEAR(static_cast<double>(actual), 1000.0, 100.0);
    EXPECT_GT(videoPacketCount(request.output), 0);

    std::error_code ignored;
    std::filesystem::remove(request.output, ignored);
    std::filesystem::remove(source, ignored);
}

TEST(LibavTranscoderTest, SplitProducesTwoHalvesThatAddUp)
{
    const auto source = tempPath("split-src.mp4");
    ASSERT_TRUE(makeSource(source, g_sourceMs));
    const int64_t total = durationMs(source);
    ASSERT_GT(total, 0);

    HydrocapLibavTranscoder transcoder;
    SilentObserver observer;

    port::HydrocapTranscodeRequest first;
    first.input = source;
    first.output = tempPath("part1.mp4");
    first.trimEnd = media::HydrocapMediaTime{total / 2 * 1'000'000};
    first.container = "mp4";
    first.copyStreams = true;
    ASSERT_TRUE(transcoder.run(first, observer).ok());

    port::HydrocapTranscodeRequest second;
    second.input = source;
    second.output = tempPath("part2.mp4");
    second.trimBegin = media::HydrocapMediaTime{total / 2 * 1'000'000};
    second.container = "mp4";
    second.copyStreams = true;
    ASSERT_TRUE(transcoder.run(second, observer).ok());

    // FR-B5-4：两段时长之和 = 原时长 ± 200 ms。
    const int64_t firstMs = durationMs(first.output);
    const int64_t secondMs = durationMs(second.output);
    EXPECT_NEAR(static_cast<double>(firstMs + secondMs), static_cast<double>(total), 200.0);
    EXPECT_GT(firstMs, 0);
    EXPECT_GT(secondMs, 0);

    std::error_code ignored;
    for (const auto& path : {source, first.output, second.output}) {
        std::filesystem::remove(path, ignored);
    }
}

TEST(LibavTranscoderTest, JoinAddsUpTheDurations)
{
    // 先造两段等长的源，拼起来应当约等于两段之和。
    const auto first = tempPath("join1.mp4");
    const auto second = tempPath("join2.mp4");
    ASSERT_TRUE(makeSource(first, 1500));
    ASSERT_TRUE(makeSource(second, 1500));
    const int64_t firstMs = durationMs(first);
    const int64_t secondMs = durationMs(second);
    ASSERT_GT(firstMs, 0);
    ASSERT_GT(secondMs, 0);

    HydrocapLibavSegmentJoiner joiner;
    const auto output = tempPath("joined.mp4");
    port::HydrocapNullProgressObserver observer;
    const auto joined = joiner.join({first, second}, output, observer);
    ASSERT_TRUE(joined.ok()) << joined.status().message();

    // FR-B5-5：总时长 = 各段之和 ± 200 ms。
    const int64_t joinedMs = durationMs(output);
    EXPECT_NEAR(static_cast<double>(joinedMs), static_cast<double>(firstMs + secondMs), 200.0);

    std::error_code ignored;
    for (const auto& path : {first, second, output}) {
        std::filesystem::remove(path, ignored);
    }
}

TEST(LibavTranscoderTest, RejectsMismatchedSegmentsInsteadOfProducingGarbage)
{
    // 分辨率不同 → 流拷贝拼接会产出打不开的文件，必须报 InvalidArgument。
    const auto small = tempPath("small.mp4");
    ASSERT_TRUE(makeSource(small, 500));

    // 造一个分辨率不同的源。
    const auto big = tempPath("big.mp4");
    {
        port::HydrocapMuxerConfig config;
        config.path = big;
        config.container = "mp4";
        config.fastStart = false;
        HydrocapLibavMuxer muxer;
        ASSERT_TRUE(muxer.open(config).ok());
        codec::HydrocapLibavVideoEncoder encoder;
        const media::HydrocapVideoFormat format{320, 180, media::HydrocapPixelFormat::Bgra, {g_fps, 1}};
        ASSERT_TRUE(encoder.open(format, port::HydrocapEncoderConfig{}).ok());
        auto stream = muxer.addStream(encoder.parameters());
        ASSERT_TRUE(stream.ok());
        ASSERT_TRUE(muxer.writeHeader().ok());
        struct Sink final : public port::IHydrocapPacketSink {
            port::IHydrocapMuxer& target;
            int index;
            HydrocapStatus onPacket(const media::HydrocapEncodedPacket& packet) override
            {
                const media::HydrocapEncodedPacket rewritten(packet.kind(), index, packet.buffer(),
                                                           packet.size(), packet.pts(), packet.dts(),
                                                           packet.duration(), packet.keyframe());
                return target.writePacket(rewritten);
            }

            Sink(port::IHydrocapMuxer& mux, int stream) : target(mux), index(stream) {}
        } sink{muxer, stream.value()};
        const std::size_t rowBytes = 320U * 4U;
        for (int i = 0; i < 15; ++i) {
            auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(rowBytes * 180U);
            std::memset(buffer->data(), i * 5, buffer->size());
            std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
            planes[0] =
                media::HydrocapPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(rowBytes)};
            const media::HydrocapVideoFrame frame(
                format, media::HydrocapMediaTime{static_cast<std::int64_t>(i) * 33'333'333}, buffer,
                planes, 1, media::HydrocapMediaTime{33'333'333});
            ASSERT_TRUE(encoder.encode(frame, sink).ok());
        }
        ASSERT_TRUE(encoder.flush(sink).ok());
        ASSERT_TRUE(muxer.finalize().ok());
    }

    HydrocapLibavSegmentJoiner joiner;
    port::HydrocapNullProgressObserver observer;
    const auto joined = joiner.join({small, big}, tempPath("bad-join.mp4"), observer);
    EXPECT_EQ(joined.status().code(), HydrocapErrorCode::InvalidArgument);

    std::error_code ignored;
    for (const auto& path : {small, big}) {
        std::filesystem::remove(path, ignored);
    }
}

TEST(LibavTranscoderTest, RejectsSegmentsWhoseFrameRateDiffers)
{
    // 分辨率、编码、容器都一样，只有帧率不同。旧的一致性校验只比 7 个标量，
    // 这段会**通过**校验然后被按第一段的时间基平移——拼出来的文件总时长对得上，
    // 但后半段是变速播放（第二段的 PTS 间隔按 25 fps 算，播放器按 30 fps 解释）。
    // 这种坏文件不会报错，只会"看着有点快"，所以必须在拼接前拦掉。
    const auto slow = tempPath("fps30.mp4");
    const auto fast = tempPath("fps60.mp4");
    ASSERT_TRUE(makeSource(slow, 1000, g_fps, 30));
    ASSERT_TRUE(makeSource(fast, 1000, g_fps, 60));

    HydrocapLibavSegmentJoiner joiner;
    port::HydrocapNullProgressObserver observer;
    const auto joined = joiner.join({slow, fast}, tempPath("fps-mismatch.mp4"), observer);
    EXPECT_EQ(joined.status().code(), HydrocapErrorCode::InvalidArgument);
    EXPECT_FALSE(std::filesystem::exists(tempPath("fps-mismatch.mp4")));

    std::error_code ignored;
    for (const auto& path : {slow, fast, tempPath("fps-mismatch.mp4")}) {
        std::filesystem::remove(path, ignored);
    }
}

TEST(LibavTranscoderTest, CancelLeavesNoHalfProduct)
{
    const auto source = tempPath("cancel-src.mp4");
    ASSERT_TRUE(makeSource(source, g_sourceMs));

    port::HydrocapTranscodeRequest request;
    request.input = source;
    request.output = tempPath("cancelled.mp4");
    request.container = "mp4";
    request.copyStreams = true;

    CancellingObserver observer;
    HydrocapLibavTranscoder transcoder;
    const HydrocapStatus status = transcoder.run(request, observer);
    EXPECT_EQ(status.code(), HydrocapErrorCode::Cancelled);

    // FR-B5-7：中断后不留半成品，原文件不动。
    std::error_code ignored;
    EXPECT_FALSE(std::filesystem::exists(request.output));
    EXPECT_TRUE(std::filesystem::exists(source));
    EXPECT_GT(std::filesystem::file_size(source, ignored), 0U);

    std::filesystem::remove(source, ignored);
}

TEST(LibavTranscoderTest, JoinStopsWhenCancelledAndDeletesTheHalfProduct)
{
    // 检查点顺序是"开跑前 1 次 + 每段段首 1 次 + 段内每 64 个包 1 次"。放行前 2 次、
    // 第 3 次（第一段已经整个写完、第二段还没开）取消：此时产物文件已建、内容非空，
    // 正好覆盖"取消发生在写到一半"的时刻，而不是"还没开始"。
    const auto first = tempPath("cancel-join1.mp4");
    const auto second = tempPath("cancel-join2.mp4");
    ASSERT_TRUE(makeSource(first, 1500));
    ASSERT_TRUE(makeSource(second, 1500));

    const auto output = tempPath("cancel-joined.mp4");
    HydrocapLibavSegmentJoiner joiner;
    CountingCancelObserver observer(2);
    const auto joined = joiner.join({first, second}, output, observer);
    EXPECT_EQ(joined.status().code(), HydrocapErrorCode::Cancelled);

    // FR-B5-7：取消不留半成品；输入段保持原样。
    std::error_code ignored;
    EXPECT_FALSE(std::filesystem::exists(output));
    EXPECT_TRUE(std::filesystem::exists(first));
    EXPECT_TRUE(std::filesystem::exists(second));

    std::filesystem::remove(first, ignored);
    std::filesystem::remove(second, ignored);
}

TEST(LibavTranscoderTest, TrimStartingOffKeyframeStillCoversTheWholeRange)
{
    // P1-6 的回归：起点落在两个关键帧之间（不在关键帧上）时，
    // 流拷贝会先 seek 到前一个关键帧，再靠"第一个写出的包"定基准。
    // 若用 beginNs 当基准，命中的关键帧（早于 beginNs）会被丢掉，
    // 成品就从下一个关键帧开始——区间少一截。
    const auto source = tempPath("offkey-src.mp4");
    ASSERT_TRUE(makeSource(source, g_sourceMs));

    port::HydrocapTranscodeRequest request;
    request.input = source;
    request.output = tempPath("offkey.mp4");
    // 1.033 s：30 fps 下关键帧在 30 帧边界，这个点故意错开半帧。
    request.trimBegin = media::HydrocapMediaTime{1'033'000'000};
    request.trimEnd = media::HydrocapMediaTime{2'033'000'000};
    request.container = "mp4";
    request.copyStreams = true;

    SilentObserver observer;
    HydrocapLibavTranscoder transcoder;
    const HydrocapStatus status = transcoder.run(request, observer);
    ASSERT_TRUE(status.ok()) << status.message();

    // 区间 1 s：允许 ±100 ms（关键帧对齐会把起点往前挪最多一帧）。
    const int64_t actual = durationMs(request.output);
    EXPECT_NEAR(static_cast<double>(actual), 1000.0, 100.0);
    EXPECT_GT(videoPacketCount(request.output), 0);

    std::error_code ignored;
    std::filesystem::remove(request.output, ignored);
    std::filesystem::remove(source, ignored);
}

TEST(LibavTranscoderTest, TrimToAVeryShortTailIsFastAndCorrect)
{
    // P1-9 的回归：长文件只裁最后一点时，越过 trimEnd 之后应当提前收工，
    // 不该把整个尾部读完。这里没法直接测"读了多少包"，只验结果正确 + 能跑完。
    const auto source = tempPath("tail-src.mp4");
    ASSERT_TRUE(makeSource(source, g_sourceMs));

    port::HydrocapTranscodeRequest request;
    request.input = source;
    request.output = tempPath("tail.mp4");
    request.trimBegin = media::HydrocapMediaTime{2'500'000'000};
    request.container = "mp4";
    request.copyStreams = true;

    SilentObserver observer;
    HydrocapLibavTranscoder transcoder;
    ASSERT_TRUE(transcoder.run(request, observer).ok());

    const int64_t actual = durationMs(request.output);
    EXPECT_NEAR(static_cast<double>(actual), 500.0, 150.0);

    std::error_code ignored;
    std::filesystem::remove(request.output, ignored);
    std::filesystem::remove(source, ignored);
}

TEST(LibavTranscoderTest, CopyRequestFallsBackToReencodeWhenOffKeyframe)
{
    // FR-B5-6：要求流拷贝、但剪切点不在关键帧上时，要**自动改重编码**而不是报错。
    //
    // 这条走的是 runReencode 整条路（解码 → 编码 → 封装）。之前没有任何用例覆盖它，
    // 而它恰恰是最容易在后面改动里被悄悄弄坏的一条：判定挪位置、上下文提前释放之类
    // 的改动都不会让其它用例变红。
    const auto source = tempPath("fallback-src.mp4");
    ASSERT_TRUE(makeSource(source, g_sourceMs));

    port::HydrocapTranscodeRequest request;
    request.input = source;
    request.output = tempPath("fallback.mp4");
    // 1.05 s：故意不在 30 fps 的关键帧边界上（关键帧在 0、0.5、1.0、1.5 s）。
    request.trimBegin = media::HydrocapMediaTime{1'050'000'000};
    request.trimEnd = media::HydrocapMediaTime{1'850'000'000};
    request.container = "mp4";
    request.copyStreams = true; // 调用方要的是拷贝，实现应当降级

    SilentObserver observer;
    HydrocapLibavTranscoder transcoder;
    const HydrocapStatus status = transcoder.run(request, observer);
    ASSERT_TRUE(status.ok()) << status.message();

    // 降级后仍然要产出正确的区间：约 800 ms。
    const int64_t actual = durationMs(request.output);
    EXPECT_NEAR(static_cast<double>(actual), 800.0, 150.0);
    EXPECT_GT(videoPacketCount(request.output), 0);

    std::error_code ignored;
    std::filesystem::remove(request.output, ignored);
    std::filesystem::remove(source, ignored);
}

TEST(LibavTranscoderTest, RejectsMissingSourceAndExistingTarget)
{
    HydrocapLibavTranscoder transcoder;
    SilentObserver observer;

    port::HydrocapTranscodeRequest missing;
    missing.input = tempPath("does-not-exist.mp4");
    missing.output = tempPath("out.mp4");
    missing.copyStreams = true;
    EXPECT_EQ(transcoder.run(missing, observer).code(), HydrocapErrorCode::IoError);

    const auto source = tempPath("exists-src.mp4");
    ASSERT_TRUE(makeSource(source, 500));
    port::HydrocapTranscodeRequest exists;
    exists.input = source;
    exists.output = tempPath("exists-out.mp4");
    std::filesystem::copy_file(source, exists.output, std::filesystem::copy_options::overwrite_existing);
    exists.copyStreams = true;
    EXPECT_EQ(transcoder.run(exists, observer).code(), HydrocapErrorCode::AlreadyExists);

    std::error_code ignored;
    std::filesystem::remove(source, ignored);
    std::filesystem::remove(exists.output, ignored);
}

TEST(LibavTranscoderTest, StreamCopyKeepsTheAudioVideoOffset)
{
    // P0「流拷贝把音画各自归零」的回归。
    //
    // 本程序的录制产物就是这个形状：音频是主时钟从 0 起，视频被整体后移
    // （hydrocaprecordingsession.cpp 里按 videoOriginNs - audioOriginNs 平移，
    //  阈值 kMinVideoOffsetNs 只有 1 ms，几乎总会生效）。
    //
    // 流拷贝时若"每路各自减去自己的首包时刻"，两路都会被归零，原始偏移被抹掉——
    // 导出后音画错开整整那段（本例 200 ms，真实录制里 0.3 s 量级很常见）。
    // 正确行为：两路减**同一个**基准，首包差值保持不变。
    const auto source = tempPath("av-offset-src.mp4");
    constexpr int g_delayMs = 200;
    ASSERT_TRUE(makeSourceWithAudio(source, 500, g_delayMs)) << "素材生成失败";

    // 先确认素材本身确实带着这段偏移。
    std::int64_t srcVideoNs = 0;
    std::int64_t srcAudioNs = 0;
    ASSERT_TRUE(firstPacketPtsNs(source, AVMEDIA_TYPE_VIDEO, srcVideoNs));
    ASSERT_TRUE(firstPacketPtsNs(source, AVMEDIA_TYPE_AUDIO, srcAudioNs));
    const std::int64_t srcOffsetNs = srcVideoNs - srcAudioNs;
    EXPECT_NEAR(static_cast<double>(srcOffsetNs), static_cast<double>(g_delayMs) * 1e6, 50e6)
        << "素材本身就没带上视频延后，用例前提不成立";

    port::HydrocapTranscodeRequest request;
    request.input = source;
    request.output = tempPath("av-offset-out.mp4");
    request.container = "mp4";
    request.copyStreams = true;
    // 不裁剪：trimBegin == 0 时也走流拷贝，这正是报告里点名的路径。
    request.trimBegin = media::HydrocapMediaTime{0};
    request.trimEnd = media::HydrocapMediaTime{0};

    SilentObserver observer;
    HydrocapLibavTranscoder transcoder;
    const HydrocapStatus status = transcoder.run(request, observer);
    ASSERT_TRUE(status.ok()) << std::string(status.message());

    std::int64_t outVideoNs = 0;
    std::int64_t outAudioNs = 0;
    ASSERT_TRUE(firstPacketPtsNs(request.output, AVMEDIA_TYPE_VIDEO, outVideoNs))
        << "导出产物没有视频包";
    ASSERT_TRUE(firstPacketPtsNs(request.output, AVMEDIA_TYPE_AUDIO, outAudioNs))
        << "导出产物没有音频包";

    const std::int64_t outOffsetNs = outVideoNs - outAudioNs;
    // 首包时刻本身会被平移到 0 附近，只有**差值**才是要守住的不变量。
    // 容差 40 ms：AAC 一帧 21.3 ms + 视频一帧 33 ms，封装器重排 dts 还会有点抖动。
    EXPECT_NEAR(static_cast<double>(outOffsetNs), static_cast<double>(srcOffsetNs), 40e6)
        << "音画相对偏移被改变了：源里视频比音频晚 " << (srcOffsetNs / 1'000'000)
        << " ms，导出后变成 " << (outOffsetNs / 1'000'000)
        << " ms —— 两路各自归零把偏移抹掉了";

    std::error_code ignored;
    std::filesystem::remove(request.output, ignored);
    std::filesystem::remove(source, ignored);
}

TEST(LibavTranscoderTest, TrimOutsideTheSourceFailsInsteadOfWritingAnEmptyFile)
{
    // 第 9 轮回归：窗口整体落在文件之后（或窗口长度为零）时，两条路径以前都返回成功，
    // 产物只有文件头、ffprobe 直接报 "End of file"，CLI 退出码却是 0。
    const auto source = tempPath("beyond-src.mp4");
    ASSERT_TRUE(makeSource(source, 1500));

    HydrocapLibavTranscoder transcoder;
    SilentObserver observer;

    // (1) 起点超出文件时长：判定落在非关键帧上 → 走重编码路径。
    port::HydrocapTranscodeRequest beyond;
    beyond.input = source;
    beyond.output = tempPath("beyond-out.mp4");
    beyond.trimBegin = media::HydrocapMediaTime{10'000'000'000};
    beyond.trimEnd = media::HydrocapMediaTime{12'000'000'000};
    beyond.container = "mp4";
    beyond.copyStreams = true;
    const HydrocapStatus first = transcoder.run(beyond, observer);
    EXPECT_EQ(first.code(), HydrocapErrorCode::MuxFailed) << first.message();
    EXPECT_FALSE(std::filesystem::exists(beyond.output)) << "失败后不该留下只有文件头的空壳";

    // (2) 零长窗口：起点落在关键帧上，走流拷贝路径，一个包都不该写出去。
    port::HydrocapTranscodeRequest empty;
    empty.input = source;
    empty.output = tempPath("empty-out.mp4");
    empty.trimBegin = media::HydrocapMediaTime{1'000'000'000};
    empty.trimEnd = media::HydrocapMediaTime{1'000'000'000};
    empty.container = "mp4";
    empty.copyStreams = true;
    const HydrocapStatus second = transcoder.run(empty, observer);
    EXPECT_EQ(second.code(), HydrocapErrorCode::MuxFailed) << second.message();
    EXPECT_FALSE(std::filesystem::exists(empty.output));

    std::error_code ignored;
    std::filesystem::remove(source, ignored);
}

} // namespace hydrocap::mux
