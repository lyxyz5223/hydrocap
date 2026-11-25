// 重封装的测试：真实落盘 + 用 libavformat 回读。
//
// 与 testlibavmuxer.cpp 分开的理由：那个文件的辅助函数（TempDir、probe、makePacket）是给它
// 自己那 20 多条生命周期用例服务的，其中一半（faststart 的 box 布局、moov 位置、分片）
// 与重封装无关。为了让 remux 用例复用它们而把那份 800 行的文件拆开，改动的风险大于收益。
// 这里自带一套精简版，只做三件事：造一个文件、搬一次、读回来数包。
//
// 断言的落点：**码流没被解过码**。所以不比字节，也不看像素——只验"流还在、参数一致、
// 包数不变、时间轴单调"。时间戳精度是已知代价（MKV 固定 1/1000），单独一条用例钉住它。

#include "mux/wpsreclibavmuxer.h"
#include "mux/wpsreclibavmuxerfactory.h"
#include "mux/wpsreclibavremuxer.h"

#include <gtest/gtest.h>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include "wpsrec/media/wpsrecframebuffer.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace wpsrec::mux {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

/**
 * @brief 每个用例一个独立临时目录，析构时整棵删掉。
 */
class WpsRecTempDir final {
public:
    WpsRecTempDir()
    {
        static int counter = 0;
        ++counter;
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        m_path = fs::temp_directory_path()
               / ("wpsrec_remux_" + std::to_string(static_cast<long long>(ticks)) + "_"
                  + std::to_string(counter));
        std::error_code error;
        fs::remove_all(m_path, error);
        fs::create_directories(m_path);
    }

    ~WpsRecTempDir()
    {
        std::error_code error;
        fs::remove_all(m_path, error);
    }

    WpsRecTempDir(const WpsRecTempDir&) = delete;
    WpsRecTempDir& operator=(const WpsRecTempDir&) = delete;

    /**
     * @brief 目录下的一个文件路径。
     * @param[in] name 文件名。
     * @return 拼接后的绝对路径。
     */
    [[nodiscard]] fs::path file(std::string_view name) const { return m_path / std::string(name); }

private:
    fs::path m_path;
};

/**
 * @brief 回读出来的一条流。
 */
struct WpsRecProbeStream {
    int type{0};        /**< AVMEDIA_TYPE_*。 */
    int width{0};       /**< 视频宽。 */
    int height{0};      /**< 视频高。 */
    int sampleRate{0};  /**< 音频采样率。 */
    int channels{0};    /**< 音频声道数。 */
    int timebaseNum{0}; /**< 流时间基分子（容器定的，不是我们声明的）。 */
    int timebaseDen{0}; /**< 流时间基分母。 */
};

/**
 * @brief 回读结果。
 */
struct WpsRecProbeFile {
    bool ok{false};                          /**< 是否成功打开。 */
    std::vector<WpsRecProbeStream> streams;  /**< 流描述。 */
    std::vector<int> packetStreamIndexes;    /**< 每个包属于哪条流。 */
    std::vector<std::int64_t> packetPtsMs;   /**< 每个包的 pts，已换算成毫秒。 */
    std::size_t packetBytes{0};              /**< 所有包的负载字节合计。 */
};

/**
 * @brief 路径转 UTF-8。
 * @param[in] path 文件路径。
 * @return UTF-8 字符串。
 */
std::string toUtf8(const fs::path& path)
{
    const std::u8string utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
}

/**
 * @brief 用 libavformat 把文件读回来。
 * @param[in] path 文件路径。
 * @return 流描述与包列表；打不开时 ok 为 false。
 */
WpsRecProbeFile probeFile(const fs::path& path)
{
    WpsRecProbeFile result;

    AVFormatContext* context = nullptr;
    const std::string utf8 = toUtf8(path);
    if (avformat_open_input(&context, utf8.c_str(), nullptr, nullptr) < 0) {
        return result;
    }
    // 不调 find_stream_info：只数包、读流描述，多一次解析不会让断言更真。
    for (unsigned int i = 0; i < context->nb_streams; ++i) {
        const AVStream* stream = context->streams[i];
        const AVCodecParameters* codecpar = stream->codecpar;
        WpsRecProbeStream description;
        description.type = static_cast<int>(codecpar->codec_type);
        description.width = codecpar->width;
        description.height = codecpar->height;
        description.sampleRate = codecpar->sample_rate;
        description.channels = codecpar->ch_layout.nb_channels;
        description.timebaseNum = stream->time_base.num;
        description.timebaseDen = stream->time_base.den;
        result.streams.push_back(description);
    }

    AVPacket* packet = av_packet_alloc();
    while (packet != nullptr && av_read_frame(context, packet) >= 0) {
        const AVStream* stream =
            packet->stream_index >= 0
                ? context->streams[static_cast<unsigned>(packet->stream_index)]
                : context->streams[0];
        // 统一换成毫秒：不同容器给的 timebase 差得很远（mp4 常见 1/16000 或 1/1000000，
        // mkv 固定 1/1000），比 tick 数等于在比容器实现细节。
        const std::int64_t ptsMs = stream->time_base.den > 0
            ? static_cast<std::int64_t>(packet->pts) * 1000 * stream->time_base.num
                / stream->time_base.den
            : 0;
        result.packetStreamIndexes.push_back(packet->stream_index);
        result.packetPtsMs.push_back(ptsMs);
        result.packetBytes += static_cast<std::size_t>(packet->size);
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&context);

    result.ok = true;
    return result;
}

/**
 * @brief 造一条视频参数集。
 * @param[in] timebase 声明的流时间基。
 * @return 参数集。
 */
media::WpsRecCodecParameters videoParameters(media::WpsRecTimebase timebase)
{
    media::WpsRecCodecParameters parameters;
    parameters.kind = media::WpsRecMediaKind::Video;
    parameters.codecId = "mpeg4";
    parameters.videoFormat =
        media::WpsRecVideoFormat{320, 240, media::WpsRecPixelFormat::Yuv420p, {30, 1}};
    parameters.timebase = timebase;
    return parameters;
}

/**
 * @brief 造一条音频参数集（AAC-LC 44.1 kHz 立体声）。
 * @return 参数集，extraData 为合法的 AudioSpecificConfig。
 */
media::WpsRecCodecParameters audioParameters()
{
    media::WpsRecCodecParameters parameters;
    parameters.kind = media::WpsRecMediaKind::Audio;
    parameters.codecId = "aac";
    parameters.audioFormat =
        media::WpsRecAudioFormat{44100, 2, media::WpsRecSampleFormat::S16,
                                 media::WpsRecChannelLayout::Stereo};
    parameters.extraData = {std::byte{0x12}, std::byte{0x10}};
    parameters.timebase = media::g_millisecondTimebase;
    return parameters;
}

/**
 * @brief 造一个编码包。
 * @param[in] kind        媒体模态。
 * @param[in] streamIndex 目标流索引。
 * @param[in] ptsMicros   pts（微秒）。
 * @param[in] durationUs  时长（微秒）。
 * @param[in] size        负载字节数。
 * @return 编码包。
 * @note 时间戳用微秒而不是毫秒：29.97 fps 的帧间隔是 33367 µs，用毫秒整数表达不了，
 *       而那正是"MKV 把时间基压到 1/1000 之后会怎样"唯一值得测的点。
 */
media::WpsRecEncodedPacket makePacket(media::WpsRecMediaKind kind, int streamIndex, int ptsMicros,
                                      int durationUs, std::size_t size)
{
    auto buffer = media::WpsRecFrameBuffer::allocate(size);
    std::fill_n(buffer->data(), size, std::uint8_t{0x5a});
    return media::WpsRecEncodedPacket{
        kind, streamIndex, buffer, size,
        media::WpsRecMediaTime{std::chrono::microseconds{ptsMicros}},
        media::WpsRecMediaTime{std::chrono::microseconds{ptsMicros}},
        media::WpsRecMediaTime{std::chrono::microseconds{durationUs}},
        true};
}

/**
 * @brief 写一个只有视频轨的源文件。
 * @param[in] path       输出路径。
 * @param[in] container  容器名。
 * @param[in] timebase   声明的流时间基。
 * @param[in] frames     帧数。
 * @param[in] stepMicros 帧间隔（微秒）。
 * @return 成功返回 Ok。
 */
WpsRecStatus writeVideoFile(const fs::path& path, std::string_view container,
                            media::WpsRecTimebase timebase, int frames, int stepMicros)
{
    port::WpsRecMuxerConfig config;
    config.path = path;
    config.container = std::string(container);

    WpsRecLibavMuxer muxer;
    WpsRecStatus status = muxer.open(config);
    if (!status.ok()) {
        return status;
    }
    const WpsRecResult<int> index = muxer.addStream(videoParameters(timebase));
    if (!index.ok()) {
        return index.status();
    }
    status = muxer.writeHeader();
    if (!status.ok()) {
        return status;
    }
    for (int i = 0; i < frames; ++i) {
        status = muxer.writePacket(
            makePacket(media::WpsRecMediaKind::Video, index.value(), i * stepMicros, stepMicros, 128));
        if (!status.ok()) {
            return status;
        }
    }
    return muxer.finalize();
}

/**
 * @brief 写一个音视频双轨的源文件。
 * @param[in] path 输出路径。
 * @return 成功返回 Ok。
 */
WpsRecStatus writeAvFile(const fs::path& path)
{
    port::WpsRecMuxerConfig config;
    config.path = path;
    config.container = "mkv";

    WpsRecLibavMuxer muxer;
    WpsRecStatus status = muxer.open(config);
    if (!status.ok()) {
        return status;
    }
    const WpsRecResult<int> video = muxer.addStream(videoParameters(media::g_millisecondTimebase));
    if (!video.ok()) {
        return video.status();
    }
    const WpsRecResult<int> audio = muxer.addStream(audioParameters());
    if (!audio.ok()) {
        return audio.status();
    }
    status = muxer.writeHeader();
    if (!status.ok()) {
        return status;
    }
    for (int i = 0; i < 6; ++i) {
        status = muxer.writePacket(
            makePacket(media::WpsRecMediaKind::Video, video.value(), i * 33'000, 33'000, 128));
        if (!status.ok()) {
            return status;
        }
        status = muxer.writePacket(
            makePacket(media::WpsRecMediaKind::Audio, audio.value(), i * 23'000, 23'000, 512));
        if (!status.ok()) {
            return status;
        }
    }
    return muxer.finalize();
}

/**
 * @brief 造一个请求。
 * @param[in] source    源文件。
 * @param[in] target    目标文件。
 * @param[in] container 目标容器。
 * @return 请求。
 */
port::WpsRecRemuxConfig makeRequest(const fs::path& source, const fs::path& target,
                                    std::string container = "mp4")
{
    port::WpsRecRemuxConfig config;
    config.source = source;
    config.target = target;
    config.container = std::move(container);
    config.fastStart = true;
    return config;
}

} // namespace

TEST(RemuxTest, MkvToMp4KeepsEveryPacketAndTheSource)
{
    WpsRecTempDir dir;
    const fs::path source = dir.file("a.mp4.part");
    ASSERT_TRUE(writeVideoFile(source, "mkv", media::g_millisecondTimebase, 10, 33'000).ok());

    const auto sourceSize = fs::file_size(source);

    WpsRecLibavRemuxer remuxer;
    const fs::path target = dir.file("a.mp4");
    ASSERT_TRUE(remuxer.remux(makeRequest(source, target)).ok());

    const WpsRecProbeFile probe = probeFile(target);
    ASSERT_TRUE(probe.ok);
    ASSERT_EQ(probe.streams.size(), 1U);
    EXPECT_EQ(probe.streams[0].type, AVMEDIA_TYPE_VIDEO);
    // 宽高不在这里断言：假码流没有真实的 SPS，解封装器解析失败后会把宽高清零，
    // 而这与"封装器有没有把参数写进容器"是两件事。那条由 testlibavmuxer.cpp 的
    // 字节级用例（直接读 mp4 的 sample entry）覆盖。
    // 包数不变是"流拷贝"最直接的证据：重编码不会保持这个数（B 帧重排还会改 pts）。
    EXPECT_EQ(probe.packetPtsMs.size(), 10U);
    // 时间轴单调不减，且首包从 0 开始。
    EXPECT_EQ(probe.packetPtsMs.front(), 0);
    EXPECT_TRUE(std::is_sorted(probe.packetPtsMs.begin(), probe.packetPtsMs.end()));

    // 源必须还在且一个字节没变：它是崩溃恢复的唯一依据，重封装只许读。
    ASSERT_TRUE(fs::exists(source));
    EXPECT_EQ(fs::file_size(source), sourceSize);
}

TEST(RemuxTest, KeepsBothTracksWithTheirParameters)
{
    WpsRecTempDir dir;
    const fs::path source = dir.file("av.mp4.part");
    ASSERT_TRUE(writeAvFile(source).ok());

    WpsRecLibavRemuxer remuxer;
    const fs::path target = dir.file("av.mp4");
    ASSERT_TRUE(remuxer.remux(makeRequest(source, target)).ok());

    const WpsRecProbeFile probe = probeFile(target);
    ASSERT_TRUE(probe.ok);
    ASSERT_EQ(probe.streams.size(), 2U);

    // 顺序按源的流顺序（视频在前），不是"随便找一条"：掉换顺序会让
    // stream_index 的映射整体错位，表现是声音进了视频轨。
    EXPECT_EQ(probe.streams[0].type, AVMEDIA_TYPE_VIDEO);
    EXPECT_EQ(probe.streams[1].type, AVMEDIA_TYPE_AUDIO);
    EXPECT_EQ(probe.streams[1].sampleRate, 44100);
    EXPECT_EQ(probe.streams[1].channels, 2);
    EXPECT_EQ(probe.packetPtsMs.size(), 12U);
}

TEST(RemuxTest, MillisecondRoundingIsTheOnlyTimelineCost)
{
    // D2 的已知代价，钉在这里防止将来误以为"无损"也包括时间戳。
    // 源用 1/1'000'000 的时间基写 29.97 fps（33367 µs 一帧），进 MKV 时被压到 1/1000，
    // 再 remux 出来的间隔只能是 33 或 34 毫秒。偏差有界（<0.5 ms）且不累积。
    WpsRecTempDir dir;
    const fs::path source = dir.file("r.mp4.part");
    ASSERT_TRUE(writeVideoFile(source, "mkv", media::WpsRecTimebase{1, 1'000'000}, 6, 33'367).ok());

    WpsRecLibavRemuxer remuxer;
    const fs::path target = dir.file("r.mp4");
    ASSERT_TRUE(remuxer.remux(makeRequest(source, target)).ok());

    const WpsRecProbeFile probe = probeFile(target);
    ASSERT_TRUE(probe.ok);
    ASSERT_EQ(probe.packetPtsMs.size(), 6U);
    // 每帧都必须落在真实时间的 ±0.5 ms 内：33.367 ms 四舍五入到整数毫秒的最大误差就是
    // 0.5 ms，这也是接口头与 docs/02 D2 对外承诺的那个上界。
    // 容差放宽到 1 ms 就等于没验——0.9 ms 的偏差会照样绿，而"有界且不累积"正是这条代价的
    // 全部内容；真要放宽，得先改承诺。
    for (std::size_t i = 0; i < probe.packetPtsMs.size(); ++i) {
        const double exact = static_cast<double>(i) * 33.367;
        const double offset = static_cast<double>(probe.packetPtsMs[i]) - exact;
        const double deviation = offset < 0 ? -offset : offset;
        EXPECT_LT(deviation, 0.5)
            << "第 " << i << " 帧的时间戳偏离 " << deviation << " ms，超过承诺的 0.5 ms";
    }
}

TEST(RemuxTest, RejectsMissingSource)
{
    WpsRecTempDir dir;
    WpsRecLibavRemuxer remuxer;
    const WpsRecStatus status =
        remuxer.remux(makeRequest(dir.file("nope.mp4.part"), dir.file("out.mp4")));
    EXPECT_EQ(status.code(), WpsRecErrorCode::IoError);
    EXPECT_FALSE(fs::exists(dir.file("out.mp4"))) << "失败不许留下目标文件";
}

TEST(RemuxTest, RejectsExistingTargetInsteadOfOverwriting)
{
    WpsRecTempDir dir;
    const fs::path source = dir.file("a.mp4.part");
    ASSERT_TRUE(writeVideoFile(source, "mkv", media::g_millisecondTimebase, 3, 33'000).ok());

    const fs::path target = dir.file("a.mp4");
    {
        std::ofstream existing{target};
        existing << "user's previous recording";
    }

    WpsRecLibavRemuxer remuxer;
    const WpsRecStatus status = remuxer.remux(makeRequest(source, target));
    EXPECT_EQ(status.code(), WpsRecErrorCode::AlreadyExists);

    // 已存在的文件必须原样不动：覆盖别人的成品是最坏的一种失败。
    std::ifstream in{target};
    const std::string content{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    EXPECT_EQ(content, "user's previous recording");
}

TEST(RemuxTest, RejectsUnknownContainer)
{
    WpsRecTempDir dir;
    const fs::path source = dir.file("a.mp4.part");
    ASSERT_TRUE(writeVideoFile(source, "mkv", media::g_millisecondTimebase, 3, 33'000).ok());

    WpsRecLibavRemuxer remuxer;
    const WpsRecStatus status =
        remuxer.remux(makeRequest(source, dir.file("a.avi"), "avi"));
    EXPECT_EQ(status.code(), WpsRecErrorCode::NotSupported);
}

TEST(RemuxTest, RejectsANonMediaSource)
{
    WpsRecTempDir dir;
    const fs::path source = dir.file("junk.part");
    {
        std::ofstream junk{source};
        junk << "this is not a container, it is a note";
    }

    WpsRecLibavRemuxer remuxer;
    const WpsRecStatus status = remuxer.remux(makeRequest(source, dir.file("junk.mp4")));
    // libavformat 认不出格式时返回 Invalid data，归类为 IoError（"这个文件读不了"）。
    EXPECT_EQ(status.code(), WpsRecErrorCode::IoError);
    EXPECT_FALSE(fs::exists(dir.file("junk.mp4")));
}

TEST(RemuxTest, MkvToMkvIsARegularRemux)
{
    // 目标也是 mkv 时，会话层走的是"改名"而不是 remux；但 remux 本身也要能处理这种组合，
    // 事后修复（用户手动指定 mkv 目标）就会走到这条路。
    WpsRecTempDir dir;
    const fs::path source = dir.file("a.mp4.part");
    ASSERT_TRUE(writeVideoFile(source, "mkv", media::g_millisecondTimebase, 4, 33'000).ok());

    WpsRecLibavRemuxer remuxer;
    const fs::path target = dir.file("a.mkv");
    ASSERT_TRUE(remuxer.remux(makeRequest(source, target, "mkv")).ok());

    const WpsRecProbeFile probe = probeFile(target);
    ASSERT_TRUE(probe.ok);
    EXPECT_EQ(probe.streams.size(), 1U);
    EXPECT_EQ(probe.packetPtsMs.size(), 4U);
}

TEST(RemuxTest, FactoryCreatesARemuxer)
{
    WpsRecLibavMuxerFactory factory;
    const WpsRecResult<std::unique_ptr<port::IWpsRecRemuxer>> remuxer = factory.createRemuxer();
    ASSERT_TRUE(remuxer.ok());
    EXPECT_NE(remuxer.value(), nullptr);
}

} // namespace wpsrec::mux
