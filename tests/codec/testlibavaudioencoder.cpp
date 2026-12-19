// 调试开关用 getenv 读环境变量；MSVC 会把 getenv 标成不安全函数，这里只关掉这条噪音。
// 必须写在任何标准库头之前才有效。
#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif

// 音频编码实现的测试。
//
// 三层，与视频编码器测试同构：
//   1. 生命周期契约（contract/audioencodercontract）——与 Fake 共用同一套断言；
//   2. 协商与切分——44.1k / 多声道进、48k / 立体声出；2400 采样必须切成 3 帧而不是丢 352 个；
//   3. 真码流——编码结果经封装器落成 mp4，再用 libavcodec 解码回来，确认"能解、采样率对、
//      声道对、时长对、pts 单调"。只有这一层能证明编码器真的工作。

#include "codec/hydrocaplibavaudioencoder.h"
#include "codec/hydrocaplibavencoderfactory.h"
#include "contract/audioencodercontract.h"
#include "mux/hydrocaplibavmuxer.h"

#include <gtest/gtest.h>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/samplefmt.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include "hydrocap/media/hydrocapframebuffer.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace hydrocap::codec {
namespace {

namespace fs = std::filesystem;

/** @brief 测试用的输入格式：48kHz / 立体声 / 16 位交错。WASAPI 最常见的组合。 */
constexpr media::HydrocapAudioFormat g_testFormat{48000, 2, media::HydrocapSampleFormat::S16,
                                                media::HydrocapChannelLayout::Stereo};

/**
 * @brief 每个用例一个独立临时目录，析构时整棵删掉。
 */
class HydrocapTempDir final {
public:
    HydrocapTempDir()
    {
        static int counter = 0;
        ++counter;
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        m_path = fs::temp_directory_path()
               / ("hydrocap_audio_" + std::to_string(static_cast<long long>(ticks)) + "_"
                  + std::to_string(counter));
        std::error_code error;
        fs::remove_all(m_path, error);
        fs::create_directories(m_path);
    }

    ~HydrocapTempDir()
    {
        // 调试用：设了 HYDROCAP_KEEP_CODEC_ARTIFACTS 就保留产物，方便手工播放/ffprobe。
        if (std::getenv("HYDROCAP_KEEP_CODEC_ARTIFACTS") != nullptr) {
            return;
        }
        std::error_code error;
        fs::remove_all(m_path, error);
    }

    HydrocapTempDir(const HydrocapTempDir&) = delete;
    HydrocapTempDir& operator=(const HydrocapTempDir&) = delete;

    /**
     * @brief 目录下的一个文件路径。
     * @param[in] name 文件名。
     * @return 绝对路径。
     */
    [[nodiscard]] fs::path file(std::string_view name) const
    {
        return m_path / std::string(name);
    }

private:
    fs::path m_path;
};

/**
 * @brief 路径转 UTF-8（Windows 上 libav 按 UTF-8 解路径）。
 * @param[in] path 路径。
 * @return UTF-8 字符串。
 */
std::string toUtf8(const fs::path& path)
{
    const std::u8string utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
}

/**
 * @brief 造一段 440Hz 正弦波（16 位交错立体声）。
 * @param[in] format      格式，必须是 s16 立体声。
 * @param[in] startSample 这段的首个采样序号，用于让波形连续。
 * @param[in] samples     每声道采样数。
 * @return 音频帧。
 * @note 用有内容的信号而不是静音：静音编出来接近空包，无法证明编码器真的在处理数据。
 */
media::HydrocapAudioFrame makeToneFrame(const media::HydrocapAudioFormat& format,
                                      std::int64_t startSample,
                                      std::int64_t samples)
{
    const auto bytes = static_cast<std::size_t>(samples) * format.bytesPerFrame();
    auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(bytes);
    auto* pcm = reinterpret_cast<std::int16_t*>(buffer->data());
    constexpr double pi = 3.14159265358979323846;
    for (std::int64_t i = 0; i < samples; ++i) {
        const double t = static_cast<double>(startSample + i) / static_cast<double>(format.sampleRate);
        const auto value = static_cast<std::int16_t>(12000.0 * std::sin(2.0 * pi * 440.0 * t));
        pcm[i * 2] = value;
        pcm[i * 2 + 1] = value;
    }

    const std::int64_t ptsNs = startSample * 1'000'000'000 / format.sampleRate;
    const std::int64_t durationNs = samples * 1'000'000'000 / format.sampleRate;
    return media::HydrocapAudioFrame(format, media::HydrocapMediaTime{ptsNs}, buffer, samples,
                                   media::HydrocapMediaTime{durationNs});
}

/**
 * @brief 把一段音频的 pts 换成别的值，内容与时长不变。
 * @param[in] frame 原帧。
 * @param[in] pts   新的起始时间戳。
 * @return 换了时间戳的帧（与输入共享同一块只读缓冲）。
 * @note 用来模拟"会话把恢复后的第一块平移到 anchor"：内容连续，时间轴跳了。
 */
media::HydrocapAudioFrame withPts(const media::HydrocapAudioFrame& frame, media::HydrocapMediaTime pts)
{
    return media::HydrocapAudioFrame(frame.format(), pts, frame.buffer(), frame.frameCount(),
                                   frame.duration());
}

/**
 * @brief 把收到的包原样存起来的收集器。
 */
class HydrocapCollectingSink final : public port::IHydrocapPacketSink {
public:
    /**
     * @brief 收集一个包。
     * @param[in] packet 编码包。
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
 * @brief 边收边写进封装器的包出口。
 */
class HydrocapMuxingSink final : public port::IHydrocapPacketSink {
public:
    /**
     * @brief 构造。
     * @param[in] muxer 已写头的封装器。
     */
    explicit HydrocapMuxingSink(port::IHydrocapMuxer& muxer)
        : m_muxer(muxer)
    {
    }

    /**
     * @brief 把一个包写进封装器。
     * @param[in] packet 编码包。
     * @return 封装器的返回值。
     */
    HydrocapStatus onPacket(const media::HydrocapEncodedPacket& packet) override
    {
        ++packets;
        return m_muxer.writePacket(packet);
    }

    int packets{0}; /**< 已写入的包数。 */

private:
    port::IHydrocapMuxer& m_muxer;
};

/**
 * @brief 用解封装器 + 解码器读回来的结果。
 */
struct HydrocapDecodedAudio {
    bool ok{false};                       /**< 是否完整打开并解码。 */
    int streamCount{0};                   /**< 流数。 */
    int codecId{0};                       /**< AVCodecID。 */
    int declaredSampleRate{0};            /**< 流描述里的采样率。 */
    int declaredChannels{0};              /**< 流描述里的通道数。 */
    int packetCount{0};                   /**< 读出的包数。 */
    int decodedFrames{0};                 /**< 成功解码的帧数。 */
    std::int64_t decodedSamples{0};       /**< 解码出的每声道采样总数。 */
    std::vector<std::int64_t> packetPts;  /**< 每个包的 pts（流时间基）。 */
};

/**
 * @brief 用 libavformat + libavcodec 把音频解码一遍。
 * @param[in] path 文件路径。
 * @return 解码统计；打不开时 ok 为 false。
 */
HydrocapDecodedAudio decodeAudioFile(const fs::path& path)
{
    HydrocapDecodedAudio result;

    AVFormatContext* format = nullptr;
    const std::string utf8 = toUtf8(path);
    if (avformat_open_input(&format, utf8.c_str(), nullptr, nullptr) < 0) {
        return result;
    }
    if (avformat_find_stream_info(format, nullptr) < 0) {
        avformat_close_input(&format);
        return result;
    }

    result.streamCount = static_cast<int>(format->nb_streams);
    const int index = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (index < 0) {
        avformat_close_input(&format);
        return result;
    }

    const AVCodecParameters* codecpar = format->streams[index]->codecpar;
    result.codecId = static_cast<int>(codecpar->codec_id);
    result.declaredSampleRate = codecpar->sample_rate;
    result.declaredChannels = codecpar->ch_layout.nb_channels;

    const AVCodec* decoder = avcodec_find_decoder(codecpar->codec_id);
    AVCodecContext* context = decoder != nullptr ? avcodec_alloc_context3(decoder) : nullptr;
    if (context == nullptr || avcodec_parameters_to_context(context, codecpar) < 0
        || avcodec_open2(context, decoder, nullptr) < 0) {
        avcodec_free_context(&context);
        avformat_close_input(&format);
        return result;
    }

    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    while (packet != nullptr && frame != nullptr && av_read_frame(format, packet) >= 0) {
        if (packet->stream_index != index) {
            av_packet_unref(packet);
            continue;
        }
        ++result.packetCount;
        result.packetPts.push_back(packet->pts);

        if (avcodec_send_packet(context, packet) >= 0) {
            while (avcodec_receive_frame(context, frame) >= 0) {
                ++result.decodedFrames;
                result.decodedSamples += frame->nb_samples;
                av_frame_unref(frame);
            }
        }
        av_packet_unref(packet);
    }

    // 送一个空包把解码器里剩下的帧也冲出来，否则末尾几帧会被漏计。
    if (avcodec_send_packet(context, nullptr) >= 0) {
        while (avcodec_receive_frame(context, frame) >= 0) {
            ++result.decodedFrames;
            result.decodedSamples += frame->nb_samples;
            av_frame_unref(frame);
        }
    }

    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&context);
    avformat_close_input(&format);

    result.ok = true;
    return result;
}

} // namespace

// ── 1. 与 Fake 共用同一套生命周期契约 ────────────────────────────────
TEST(HydrocapLibavAudioEncoderTest, SatisfiesAudioEncoderContract)
{
    test::runAudioEncoderContract(
        "HydrocapLibavAudioEncoder", []() -> std::unique_ptr<port::IHydrocapAudioEncoder> {
            return std::make_unique<HydrocapLibavAudioEncoder>("aac");
        },
        g_testFormat);
}

// ── 2. 容器层面的编码标识与参数集 ────────────────────────────────────
TEST(HydrocapLibavAudioEncoderTest, ParametersDescribeAnAacStream)
{
    HydrocapLibavAudioEncoder encoder{"aac"};
    port::HydrocapEncoderConfig config;
    config.bitrateKbps = 128;

    const HydrocapStatus opened = encoder.open(g_testFormat, config);
    ASSERT_TRUE(opened.ok()) << std::string(opened.message()) << " backend="
                             << std::string(encoder.backendName());
    EXPECT_FALSE(encoder.backendName().empty());

    const auto& params = encoder.parameters();
    ASSERT_TRUE(params.valid());
    EXPECT_EQ(params.kind, media::HydrocapMediaKind::Audio);
    EXPECT_EQ(params.codecId, "aac");
    EXPECT_EQ(params.audioFormat.sampleRate, 48000);
    EXPECT_EQ(params.audioFormat.channels, 2);
    EXPECT_EQ(params.timebase.num, 1);
    EXPECT_EQ(params.timebase.den, 1'000'000);

    // AudioSpecificConfig 必须由编码器给出：没有它 mp4 的 esds 建不起来，
    // 播放器只能靠猜采样率与声道。
    EXPECT_FALSE(params.extraData.empty()) << "缺少 AudioSpecificConfig";
}

// ── 3. 设备给什么格式都要能开：44.1k 保持、多声道缩混成立体声 ────────
TEST(HydrocapLibavAudioEncoderTest, NegotiatesUnusualDeviceFormats)
{
    // 44.1kHz 是很多声卡的本命采样率，不该被强行改成 48k。
    {
        media::HydrocapAudioFormat format{44100, 2, media::HydrocapSampleFormat::S16,
                                        media::HydrocapChannelLayout::Stereo};
        HydrocapLibavAudioEncoder encoder;
        ASSERT_TRUE(encoder.open(format, {}).ok());
        EXPECT_EQ(encoder.outputFormat().sampleRate, 44100)
            << "输入采样率被后端支持时不应重采样";
        EXPECT_EQ(encoder.parameters().audioFormat.sampleRate, 44100);
    }

    // 回环设备可能是 5.1：编码器只输出立体声，缩混由重采样器完成，open 不能失败。
    {
        media::HydrocapAudioFormat format{48000, 6, media::HydrocapSampleFormat::F32,
                                        media::HydrocapChannelLayout::Surround51};
        HydrocapLibavAudioEncoder encoder;
        const HydrocapStatus opened = encoder.open(format, {});
        ASSERT_TRUE(opened.ok()) << std::string(opened.message());
        EXPECT_EQ(encoder.outputFormat().channels, 2) << "多声道应收窄为立体声";
        EXPECT_EQ(encoder.outputFormat().sampleFormat, media::HydrocapSampleFormat::F32)
            << "原生 aac 只收 fltp，参数集要如实描述输出格式";
    }
}

// ── 4. 切分：不足一帧的残留必须补零交出，不能丢 ──────────────────────
TEST(HydrocapLibavAudioEncoderTest, SplitsInputIntoEncoderFrames)
{
    HydrocapLibavAudioEncoder encoder;
    ASSERT_TRUE(encoder.open(g_testFormat, {}).ok());

    HydrocapCollectingSink sink;
    constexpr std::int64_t kSamples = 480; // WASAPI 一块约 10ms
    constexpr int kBlocks = 5;             // 2400 采样：2 整帧 + 352 采样残留
    for (int i = 0; i < kBlocks; ++i) {
        ASSERT_TRUE(encoder.encode(makeToneFrame(g_testFormat, i * kSamples, kSamples), sink).ok());
    }
    ASSERT_TRUE(encoder.flush(sink).ok());

    // 2400 = 1024 + 1024 + 352，最后一帧补零到 1024；再加上 AAC 编码器自身的一帧延迟
    // （flush 时吐出），一共 4 包。延迟那一帧是实测行为，不是实现多送了一帧：
    // 下一个用例把产物解回来，采样总数正好是 4 × 1024。
    ASSERT_EQ(sink.packets.size(), 4U)
        << "切分口径变了：3 帧输入 + 1 帧编码延迟；实测原生 aac 输出 4 包";
    for (std::size_t i = 0; i < sink.packets.size(); ++i) {
        const auto& packet = sink.packets[i];
        EXPECT_TRUE(packet.valid());
        EXPECT_EQ(packet.kind(), media::HydrocapMediaKind::Audio);
        EXPECT_EQ(packet.streamIndex(), 0);
        // 第 i 包起点 = i × 1024 采样，一次算清、不逐包累加，避免累积漂移。
        // 取整口径与实现一致：四舍五入（加半个采样率再整除），否则 42666666.67 会被
        // 判成 42666666 而实现给出 42666667，差 1ns 的假红。
        const std::int64_t samples = static_cast<std::int64_t>(i) * 1024;
        const std::int64_t expectedNs = (samples * 1'000'000'000 + 48000 / 2) / 48000;
        EXPECT_EQ(packet.pts().count(), expectedNs) << "第 " << i << " 包的 pts 不对";
        EXPECT_EQ(packet.duration().count(), (1024LL * 1'000'000'000 + 48000 / 2) / 48000);
    }
}

// ── 5. 真码流：编码后写 mp4，再解码回来核对 ──────────────────────────
TEST(HydrocapLibavAudioEncoderTest, EncodedStreamIsDecodableAfterMuxing)
{
    HydrocapTempDir dir;
    const fs::path path = dir.file("audio.mp4");

    HydrocapLibavAudioEncoder encoder;
    const HydrocapStatus opened = encoder.open(g_testFormat, {});
    ASSERT_TRUE(opened.ok()) << std::string(opened.message())
                             << " backend=" << std::string(encoder.backendName());

    mux::HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig muxerConfig;
    muxerConfig.path = path;
    ASSERT_TRUE(muxer.open(muxerConfig).ok());
    const HydrocapResult<int> stream = muxer.addStream(encoder.parameters());
    ASSERT_TRUE(stream.ok()) << std::string(stream.status().message());
    ASSERT_TRUE(muxer.writeHeader().ok());

    HydrocapMuxingSink sink{muxer};
    constexpr int kBlocks = 100;          // 100 × 480 / 48000 = 1 秒
    constexpr std::int64_t kSamples = 480;
    for (int i = 0; i < kBlocks; ++i) {
        ASSERT_TRUE(encoder.encode(makeToneFrame(g_testFormat, i * kSamples, kSamples), sink).ok())
            << "第 " << i << " 块被拒绝";
    }
    ASSERT_TRUE(encoder.flush(sink).ok());
    ASSERT_TRUE(muxer.finalize().ok());

    const HydrocapDecodedAudio decoded = decodeAudioFile(path);
    ASSERT_TRUE(decoded.ok) << "产物打不开：" << path.string();
    ASSERT_GE(decoded.streamCount, 1);
    EXPECT_EQ(decoded.codecId, AV_CODEC_ID_AAC);
    EXPECT_EQ(decoded.declaredSampleRate, 48000);
    EXPECT_EQ(decoded.declaredChannels, 2);
    EXPECT_GT(decoded.packetCount, 0);
    EXPECT_EQ(decoded.decodedFrames, decoded.packetCount) << "AAC 每包都应能独立解出一帧";

    // 1 秒 = 48000 采样 = 46 整帧 + 896 采样残留，收尾补零成第 47 帧；
    // 再加编码器自身的一帧延迟，产物是 48 包 / 48 × 1024 采样。
    // 多出来的这一帧是 AAC 的算法延迟（priming），不是切分吞了数据。
    constexpr int kInputFrames = (100 * 480 + 1023) / 1024;
    EXPECT_EQ(decoded.packetCount, kInputFrames + 1) << "包数与 1 秒 / 1024 采样对不上";
    EXPECT_EQ(decoded.decodedSamples, static_cast<std::int64_t>(kInputFrames + 1) * 1024);
    EXPECT_GE(decoded.decodedSamples, 48000) << "输出比输入短：有音频被吞掉了";
    EXPECT_LE(decoded.decodedSamples, 48000 + 2 * 1024) << "补的静音超过两帧";

    ASSERT_FALSE(decoded.packetPts.empty());
    for (std::size_t i = 1; i < decoded.packetPts.size(); ++i) {
        EXPECT_GE(decoded.packetPts[i], decoded.packetPts[i - 1]) << "pts 必须单调不减";
    }
}

// ── 6. flush 结束本次编码会话 ────────────────────────────────────────
TEST(HydrocapLibavAudioEncoderTest, FlushEndsTheSession)
{
    HydrocapLibavAudioEncoder encoder;
    ASSERT_TRUE(encoder.open(g_testFormat, {}).ok());

    HydrocapCollectingSink sink;
    ASSERT_TRUE(encoder.encode(makeToneFrame(g_testFormat, 0, 480), sink).ok());
    ASSERT_TRUE(encoder.flush(sink).ok());
    const std::size_t packetsAfterFlush = sink.packets.size();

    EXPECT_TRUE(encoder.isOpen());
    EXPECT_TRUE(encoder.isDrained());
    EXPECT_EQ(encoder.encode(makeToneFrame(g_testFormat, 0, 480), sink).code(),
              HydrocapErrorCode::FailedPrecondition);
    EXPECT_EQ(sink.packets.size(), packetsAfterFlush);

    ASSERT_TRUE(encoder.flush(sink).ok());
    EXPECT_EQ(sink.packets.size(), packetsAfterFlush) << "第二次 flush 不该再产出包";
}

// ── 7. 后端探测：本机至少要有一个可用 AAC 编码器 ─────────────────────
TEST(HydrocapLibavAudioEncoderTest, ReportsUsableBackends)
{
    const std::vector<std::string> backends = availableAudioEncoderBackends("aac");
    EXPECT_FALSE(backends.empty())
        << "本机没有任何可用 AAC 编码器，SPEC 里的 FR-B3-1 无法满足（检查 FFmpeg 构建）";
    for (const std::string& name : backends) {
        EXPECT_FALSE(name.empty());
    }
    EXPECT_TRUE(availableAudioEncoderBackends("opus").empty());

    // isSupportedAudioCodec 只查"这个名字认不认识"，不探测本机编进了哪些编码器
    // （见头文件说明）。所以下面断言的是名字表，与 FFmpeg 构建带了哪些编码器无关；
    // "本机能不能真打开"由 availableAudioEncoderBackends 回答，别混着写。
    EXPECT_TRUE(isSupportedAudioCodec(""));
    EXPECT_TRUE(isSupportedAudioCodec("aac"));
    EXPECT_TRUE(isSupportedAudioCodec("mp4a"));
    EXPECT_TRUE(isSupportedAudioCodec("aac_lc"));
    // mp3 是 avi 的唯一音频出口：AVI 装不了 AAC，容器层会把 aac 换过来，
    // 这里若还为假，avi 录制就没有可用的音频编码器了。
    EXPECT_TRUE(isSupportedAudioCodec("mp3"));
    EXPECT_TRUE(isSupportedAudioCodec("libmp3lame"));
    EXPECT_TRUE(isSupportedAudioCodec("pcm"));
    EXPECT_TRUE(isSupportedAudioCodec("pcm_s16le"));
    EXPECT_TRUE(isSupportedAudioCodec("wav"));

    // 认不出来的名字必须为假：不猜、也不悄悄兜底到 aac。
    EXPECT_FALSE(isSupportedAudioCodec("opus"));
    EXPECT_FALSE(isSupportedAudioCodec("amr_nb"));
    EXPECT_FALSE(isSupportedAudioCodec("nonesuch"));
}

// ── 8. 输入 pts 跳变：包时间轴必须跟着跳（暂停恢复靠它才对得上）────────
TEST(HydrocapLibavAudioEncoderTest, FollowsTheInputClockWhenItJumps)
{
    // 会话在暂停恢复后会把音频帧平移到 anchor（两路共用的接续点）。编码器的包 pts 是
    // 自己按包序号推的，若不认这个跳变，输出就仍按"累计采样数"排——平移白做，
    // 音频落回原处，与视频错开一个 anchor 的距离。
    HydrocapLibavAudioEncoder encoder;
    ASSERT_TRUE(encoder.open(g_testFormat, {}).ok());

    HydrocapCollectingSink sink;
    constexpr std::int64_t kBlock = 480; // 10 ms
    ASSERT_TRUE(encoder.encode(makeToneFrame(g_testFormat, 0, kBlock), sink).ok());
    ASSERT_TRUE(encoder.encode(makeToneFrame(g_testFormat, kBlock, kBlock), sink).ok());
    ASSERT_TRUE(sink.packets.empty()) << "960 采样还不满一帧，不该产出包";

    // 第三块跳到 500 ms。FIFO 里压着 960 采样（20 ms 的暂停前残留），
    // 所以包时间轴应从 500 - 20 = 480 ms 起算，而不是继续按 0 起算。
    const auto jumped = withPts(makeToneFrame(g_testFormat, 2 * kBlock, kBlock),
                                media::HydrocapMediaTime{500'000'000});
    ASSERT_TRUE(encoder.encode(jumped, sink).ok());
    ASSERT_TRUE(encoder.flush(sink).ok());

    ASSERT_FALSE(sink.packets.empty()) << "flush 之后一个包都没有";
    EXPECT_EQ(sink.packets.front().pts().count(), 480'000'000)
        << "包时间轴没有跟着输入跳：会话平移出去的那一段被丢掉了";
    EXPECT_EQ(sink.packets.front().duration().count(), 1024LL * 1'000'000'000 / 48000);
    for (const auto& packet : sink.packets) {
        EXPECT_GE(packet.pts().count(), 480'000'000)
            << "还有包落在跳变之前：时间轴被拆成了两段";
    }
}

// ── 9. 输入往回跳：宁可错开也不让 pts 倒退 ────────────────────────────
TEST(HydrocapLibavAudioEncoderTest, NeverRewindsWhenTheInputClockGoesBack)
{
    // 源换了零点却没跟着平移（设备重开、驱动重置）时输入会往回跳。包时间轴倒退会让
    // 封装器报 dts 不单调、整场录制失败；错开一段只是音画有偏差，两害相权取后者。
    HydrocapLibavAudioEncoder encoder;
    ASSERT_TRUE(encoder.open(g_testFormat, {}).ok());

    HydrocapCollectingSink sink;
    constexpr std::int64_t kBlock = 480;
    for (int index = 0; index < 3; ++index) {
        ASSERT_TRUE(
            encoder.encode(makeToneFrame(g_testFormat, index * kBlock, kBlock), sink).ok());
    }

    // 第四块回到 5 ms：比期望的 30 ms 早了 25 ms，超过一帧的阈值，会走 rebase 分支。
    const auto rewound = withPts(makeToneFrame(g_testFormat, 3 * kBlock, kBlock),
                                 media::HydrocapMediaTime{5'000'000});
    ASSERT_TRUE(encoder.encode(rewound, sink).ok());
    // 第五块接着 5 ms 往下走（15 ms），凑够第二帧。
    const auto after = withPts(makeToneFrame(g_testFormat, 4 * kBlock, kBlock),
                               media::HydrocapMediaTime{15'000'000});
    ASSERT_TRUE(encoder.encode(after, sink).ok());
    ASSERT_TRUE(encoder.flush(sink).ok());

    ASSERT_GE(sink.packets.size(), 2U) << "两帧输入至少该出两个包";
    EXPECT_EQ(sink.packets.front().pts().count(), 0)
        << "首包起点被后面的回溯改掉了";
    for (std::size_t i = 1; i < sink.packets.size(); ++i) {
        EXPECT_GT(sink.packets[i].pts().count(), sink.packets[i - 1].pts().count())
            << "输入往回跳时包时间轴倒退了：封装器会报 dts 不单调";
    }
}

} // namespace hydrocap::codec
