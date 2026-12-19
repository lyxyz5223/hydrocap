// 调试开关用 getenv 读环境变量；MSVC 会把 getenv 标成不安全函数，这里只关掉这条噪音。
#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif

// libavformat 封装实现的测试。
//
// 两层：
//   1. 生命周期契约（contract/muxercontract）——与 Fake 共用同一套断言；
//   2. 真实落盘 + 回读——用 libavformat 自己把文件读回来，验证容器里真的有那些包、
//      时间戳有没有被时间基换算弄歪、faststart 的 moov 是不是真的在前面。
//
// 回读而不是比对字节：容器里 box 的顺序、填充、版本号都可能随 FFmpeg 版本变化，
// 断言"解码器能读回 N 个包、pts 单调"才是我们真正想要的语义。

#include "contract/muxercontract.h"
#include "mux/hydrocaplibavmuxer.h"
#include "mux/hydrocaplibavmuxerfactory.h"

#include <gtest/gtest.h>

#include <chrono>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include "hydrocap/media/hydrocapframebuffer.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace hydrocap::mux {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

/**
 * @brief 每次用例一个独立临时目录，析构时整棵删掉。
 */
class HydrocapTempDir final {
public:
    HydrocapTempDir()
    {
        static int counter = 0;
        ++counter;
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        m_path = fs::temp_directory_path()
               / ("hydrocap_mux_" + std::to_string(static_cast<long long>(ticks)) + "_"
                  + std::to_string(counter));
        std::error_code error;
        fs::remove_all(m_path, error);
        fs::create_directories(m_path);
    }

    ~HydrocapTempDir()
    {
        // 调试用：设 HYDROCAP_KEEP_MUX_ARTIFACTS 后保留产物，方便手工 ffprobe 检查。
        if (std::getenv("HYDROCAP_KEEP_MUX_ARTIFACTS") != nullptr) {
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
     * @return 拼接后的绝对路径。
     */
    [[nodiscard]] fs::path file(std::string_view name) const
    {
        return m_path / std::string(name);
    }

    /**
     * @brief 目录本身。
     * @return 绝对路径。
     */
    [[nodiscard]] const fs::path& path() const noexcept { return m_path; }

private:
    fs::path m_path;
};

/**
 * @brief 回读出来的一条流。
 */
struct HydrocapProbeStream {
    int type{0};        /**< AVMEDIA_TYPE_*。 */
    int width{0};       /**< 视频宽。 */
    int height{0};      /**< 视频高。 */
    int sampleRate{0};  /**< 音频采样率。 */
    int channels{0};    /**< 音频声道数。 */
    int timebaseNum{0}; /**< 流时间基分子（容器自己定的，不是我们声明的）。 */
    int timebaseDen{0}; /**< 流时间基分母。 */
};

/**
 * @brief 回读结果。
 */
struct HydrocapProbeFile {
    bool ok{false};                     /**< 是否成功打开并读完。 */
    std::vector<HydrocapProbeStream> streams; /**< 流描述。 */
    std::vector<int> packetSizes;       /**< 每个包的字节数。 */
    std::vector<std::int64_t> packetPts;/**< 每个包的 pts（源流时间基）。 */
    int keyPackets{0};                  /**< 带关键帧标志的包数。 */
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
 * @brief 用 libavformat 把刚写完的文件读回来。
 * @param[in] path 文件路径。
 * @return 流描述与包列表；打不开时 ok 为 false。
 */
HydrocapProbeFile probeFile(const fs::path& path)
{
    HydrocapProbeFile result;

    AVFormatContext* context = nullptr;
    const std::string utf8 = toUtf8(path);
    if (avformat_open_input(&context, utf8.c_str(), nullptr, nullptr) < 0) {
        return result;
    }

    for (unsigned int i = 0; i < context->nb_streams; ++i) {
        const AVCodecParameters* codecpar = context->streams[i]->codecpar;
        HydrocapProbeStream stream;
        stream.type = static_cast<int>(codecpar->codec_type);
        stream.width = codecpar->width;
        stream.height = codecpar->height;
        stream.sampleRate = codecpar->sample_rate;
        stream.channels = codecpar->ch_layout.nb_channels;
        stream.timebaseNum = context->streams[i]->time_base.num;
        stream.timebaseDen = context->streams[i]->time_base.den;
        result.streams.push_back(stream);
    }

    AVPacket* packet = av_packet_alloc();
    while (packet != nullptr && av_read_frame(context, packet) >= 0) {
        result.packetSizes.push_back(packet->size);
        result.packetPts.push_back(packet->pts);
        if ((packet->flags & AV_PKT_FLAG_KEY) != 0) {
            ++result.keyPackets;
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&context);

    result.ok = true;
    return result;
}

/**
 * @brief 把文件整个读进内存（测试里的文件只有几十 KB）。
 * @param[in] path 文件路径。
 * @return 字节序列；读不到时为空。
 */
std::vector<char> readAll(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::vector<char>{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

/**
 * @brief 在文件内容里找第一个出现的 box 标签。
 * @param[in] data 文件内容。
 * @param[in] tag  四字节标签，例如 "moov"。
 * @return 偏移量；找不到返回 nullopt。
 */
std::optional<std::size_t> findTag(const std::vector<char>& data, std::string_view tag)
{
    const auto it = std::search(data.begin(), data.end(), tag.begin(), tag.end());
    if (it == data.end()) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(std::distance(data.begin(), it));
}

/**
 * @brief 读大端 16 位无符号整数。
 * @param[in] data   文件内容。
 * @param[in] offset 偏移。
 * @return 数值；越界返回 0。
 */
int readBigEndianU16(const std::vector<char>& data, std::size_t offset)
{
    if (offset + 2 > data.size()) {
        return 0;
    }
    const auto high = static_cast<unsigned char>(data[offset]);
    const auto low = static_cast<unsigned char>(data[offset + 1]);
    return (high << 8) | low;
}

/**
 * @brief 从 mp4 的 stsd 里读第一个视频 sample entry 的宽高。
 * @param[in] data 整个文件的内容。
 * @return 宽高；结构不对时返回 nullopt。
 * @note 为什么不用解封装器读宽高：round-trip 用例写的是**假码流**（只验证容器机制），
 *       mpeg4 解析器解析失败后会把宽高清零。而 sample entry 里的宽高正是封装器从
 *       codecpar 抄过去的那一份（ISO/IEC 14496-12 的 VisualSampleEntry 固定布局），
 *       验证它才是在验证"交给封装器的参数有没有落进容器"。
 */
std::optional<std::pair<int, int>> readVisualSampleEntrySize(const std::vector<char>& data)
{
    const std::optional<std::size_t> tag = findTag(data, "stsd");
    if (!tag.has_value()) {
        return std::nullopt;
    }
    // stsd 是 FullBox：8 字节 box 头 + 1 字节版本 + 3 字节 flags + 4 字节 entry_count
    const std::size_t entry = *tag - 4 + 16;
    // VisualSampleEntry：8 字节 box 头 + 6 reserved + 2 data_reference_index
    //                   + 2 pre_defined + 2 reserved + 12 pre_defined = 宽高在 +32
    if (entry + 36 > data.size()) {
        return std::nullopt;
    }
    return std::make_pair(readBigEndianU16(data, entry + 32), readBigEndianU16(data, entry + 34));
}

/**
 * @brief 造一条视频参数集。
 * @param[in] codecId 编码名，默认 mpeg4。
 * @param[in] timebase 声明的流时间基。
 * @return 参数集。
 */
media::HydrocapCodecParameters videoParameters(std::string codecId = "mpeg4",
                                             media::HydrocapTimebase timebase = media::g_millisecondTimebase)
{
    media::HydrocapCodecParameters parameters;
    parameters.kind = media::HydrocapMediaKind::Video;
    parameters.codecId = std::move(codecId);
    parameters.videoFormat =
        media::HydrocapVideoFormat{320, 240, media::HydrocapPixelFormat::Yuv420p, {30, 1}};
    parameters.timebase = timebase;
    return parameters;
}

/**
 * @brief 造一条音频参数集（AAC-LC 44.1kHz 立体声）。
 * @return 参数集，extraData 为合法的 AudioSpecificConfig。
 */
media::HydrocapCodecParameters audioParameters()
{
    media::HydrocapCodecParameters parameters;
    parameters.kind = media::HydrocapMediaKind::Audio;
    parameters.codecId = "aac";
    parameters.audioFormat =
        media::HydrocapAudioFormat{44100, 2, media::HydrocapSampleFormat::S16,
                                 media::HydrocapChannelLayout::Stereo};
    // 0x12 0x10 = AAC-LC / 44100Hz / 2ch，播放器按它就够建流。
    parameters.extraData = {std::byte{0x12}, std::byte{0x10}};
    parameters.timebase = media::g_millisecondTimebase;
    return parameters;
}

/**
 * @brief 造一个编码包。
 * @param[in] streamIndex 目标流索引。
 * @param[in] ptsMs       显示时间戳（毫秒）。
 * @param[in] dtsMs       解码时间戳（毫秒）。
 * @param[in] durationMs  时长（毫秒）。
 * @param[in] key         是否关键帧。
 * @param[in] size        负载字节数。
 * @return 编码包。
 */
media::HydrocapEncodedPacket makePacket(int streamIndex, int ptsMs, int dtsMs, int durationMs,
                                      bool key, std::size_t size = 128)
{
    auto buffer = media::HydrocapFrameBuffer::allocate(size);
    std::fill_n(buffer->data(), size, std::uint8_t{0x5a});
    return media::HydrocapEncodedPacket{media::HydrocapMediaKind::Video, streamIndex, buffer, size,
                                      media::HydrocapMediaTime{std::chrono::milliseconds{ptsMs}},
                                      media::HydrocapMediaTime{std::chrono::milliseconds{dtsMs}},
                                      media::HydrocapMediaTime{std::chrono::milliseconds{durationMs}},
                                      key};
}

/**
 * @brief 造一个音频编码包。
 * @param[in] streamIndex 目标流索引。
 * @param[in] ptsMs       显示时间戳（毫秒）。
 * @param[in] durationMs  时长（毫秒），AAC 一帧约 23ms。
 * @return 编码包。
 */
media::HydrocapEncodedPacket makeAudioPacket(int streamIndex, int ptsMs, int durationMs)
{
    constexpr std::size_t size = 512;
    auto buffer = media::HydrocapFrameBuffer::allocate(size);
    std::fill_n(buffer->data(), size, std::uint8_t{0x11});
    return media::HydrocapEncodedPacket{media::HydrocapMediaKind::Audio, streamIndex, buffer, size,
                                      media::HydrocapMediaTime{std::chrono::milliseconds{ptsMs}},
                                      media::HydrocapMediaTime{std::chrono::milliseconds{ptsMs}},
                                      media::HydrocapMediaTime{std::chrono::milliseconds{durationMs}},
                                      true};
}

/**
 * @brief 在临时目录里按给定容器写 5 个视频包。
 * @param[in] path      输出路径。
 * @param[in] container 容器名。
 * @return 每个包写入的状态；全成功时为空。
 * @note 这是各用例共用的"干净的一次录制"，避免每个用例重复 20 行样板。
 */
HydrocapStatus writeFivePacketFile(const fs::path& path, std::string_view container,
                                 media::HydrocapTimebase timebase = media::g_millisecondTimebase,
                                 bool fastStart = true, bool fragmented = false)
{
    port::HydrocapMuxerConfig config;
    config.path = path;
    config.container = std::string(container);
    config.fastStart = fastStart;
    config.fragmented = fragmented;

    HydrocapLibavMuxer muxer;
    HydrocapStatus status = muxer.open(config);
    if (!status.ok()) {
        return status;
    }

    const HydrocapResult<int> index = muxer.addStream(videoParameters("mpeg4", timebase));
    if (!index.ok()) {
        return index.status();
    }

    status = muxer.writeHeader();
    if (!status.ok()) {
        return status;
    }

    for (int i = 0; i < 5; ++i) {
        status = muxer.writePacket(makePacket(index.value(), i * 33, i * 33, 33, i == 0));
        if (!status.ok()) {
            return status;
        }
    }
    return muxer.finalize();
}

// ───────────────────────────── 生命周期契约 ─────────────────────────────

TEST(HydrocapLibavMuxerContractTest, SatisfiesMuxerLifecycleContract)
{
    HydrocapTempDir dir;
    test::runMuxerLifecycleContract(
        "HydrocapLibavMuxer", [] { return std::unique_ptr<port::IHydrocapMuxer>{std::make_unique<HydrocapLibavMuxer>()}; },
        dir.file("contract.mp4"));
}

// ───────────────────────────── 参数与顺序 ─────────────────────────────

TEST(HydrocapLibavMuxerTest, OpenRejectsEmptyPath)
{
    HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig config;
    config.container = "mp4";

    EXPECT_EQ(muxer.open(config).code(), HydrocapErrorCode::InvalidArgument);
}

TEST(HydrocapLibavMuxerTest, FlushesPeriodicallyInsteadOfEveryPacket)
{
    // 磁盘满时最糟的形态不是"写包失败"，而是包全被 AVIO 缓冲住、直到 finalize 的
    // av_write_trailer 才报 ENOSPC。那时用户已经录了很久，看到错误却是在点停止之后。
    // 但也不需要每包 flush：500 ms 一次足够让错误在录制过程中暴露出来。
    HydrocapTempDir dir;
    HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig config;
    config.path = dir.file("flush.mp4");
    config.container = "mp4";

    ASSERT_TRUE(muxer.open(config).ok());
    EXPECT_EQ(muxer.periodicFlushIntervalForTest(), std::chrono::milliseconds(500))
        << "录制期间必须周期 flush，否则写盘错误会被 32 KiB AVIO 缓冲拖到 finalize";
    muxer.abort();
}

TEST(HydrocapLibavMuxerTest, OpenRejectsUnsupportedContainer)
{
    HydrocapTempDir dir;
    HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig config;
    // 用真正不认识的名字。原来填 "avi"，那是只支持 mp4/mkv 时的写法；
    // avi 现在已支持，拿它当反例这条用例会恒失败。
    config.path = dir.file("out.3gp");
    config.container = "3gp";

    EXPECT_EQ(muxer.open(config).code(), HydrocapErrorCode::NotSupported);
    EXPECT_FALSE(fs::exists(config.path)) << "参数不支持时不应该留下任何文件";
}

TEST(HydrocapLibavMuxerTest, OpenInMissingDirectoryReturnsIoError)
{
    HydrocapTempDir dir;
    HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig config;
    config.path = dir.path() / "no-such-subdir" / "out.mp4";
    config.container = "mp4";

    EXPECT_EQ(muxer.open(config).code(), HydrocapErrorCode::IoError);
}

TEST(HydrocapLibavMuxerTest, AddStreamRejectsUnknownCodec)
{
    HydrocapTempDir dir;
    HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig config;
    config.path = dir.file("out.mp4");

    ASSERT_TRUE(muxer.open(config).ok());
    const HydrocapResult<int> result = muxer.addStream(videoParameters("not-a-real-codec"));
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), HydrocapErrorCode::NotSupported);
}

TEST(HydrocapLibavMuxerTest, AddStreamRejectsCodecKindMismatch)
{
    HydrocapTempDir dir;
    HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig config;
    config.path = dir.file("out.mp4");

    ASSERT_TRUE(muxer.open(config).ok());

    media::HydrocapCodecParameters parameters = videoParameters("h264");
    parameters.kind = media::HydrocapMediaKind::Audio; // h264 不是音频编码
    const HydrocapResult<int> result = muxer.addStream(parameters);
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), HydrocapErrorCode::InvalidArgument);
}

TEST(HydrocapLibavMuxerTest, WritePacketRejectsEmptyPayload)
{
    HydrocapTempDir dir;
    HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig config;
    config.path = dir.file("out.mp4");

    ASSERT_TRUE(muxer.open(config).ok());
    const HydrocapResult<int> index = muxer.addStream(videoParameters());
    ASSERT_TRUE(index.ok());
    ASSERT_TRUE(muxer.writeHeader().ok());

    const media::HydrocapEncodedPacket empty{media::HydrocapMediaKind::Video, index.value(), nullptr, 0,
                                           media::HydrocapMediaTime{0}, media::HydrocapMediaTime{0},
                                           media::HydrocapMediaTime{0}, false};
    EXPECT_EQ(muxer.writePacket(empty).code(), HydrocapErrorCode::InvalidArgument);
}

TEST(HydrocapLibavMuxerTest, WritePacketRejectsDtsAfterPts)
{
    HydrocapTempDir dir;
    HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig config;
    config.path = dir.file("out.mp4");

    ASSERT_TRUE(muxer.open(config).ok());
    const HydrocapResult<int> index = muxer.addStream(videoParameters());
    ASSERT_TRUE(index.ok());
    ASSERT_TRUE(muxer.writeHeader().ok());

    // dts 晚于 pts 意味着"还没解码就要显示"，封装层必须拒绝而不是把负的
    // composition offset 写进容器。
    EXPECT_EQ(muxer.writePacket(makePacket(index.value(), 0, 33, 33, true)).code(),
              HydrocapErrorCode::InvalidArgument);
}

TEST(HydrocapLibavMuxerTest, WriteHeaderTwiceReturnsFailedPrecondition)
{
    HydrocapTempDir dir;
    HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig config;
    config.path = dir.file("out.mp4");

    ASSERT_TRUE(muxer.open(config).ok());
    ASSERT_TRUE(muxer.addStream(videoParameters()).ok());
    ASSERT_TRUE(muxer.writeHeader().ok());
    EXPECT_EQ(muxer.writeHeader().code(), HydrocapErrorCode::FailedPrecondition);
}

// ───────────────────────────── 落盘与回读 ─────────────────────────────

TEST(HydrocapLibavMuxerTest, Mp4RoundTripPreservesPacketsAndTimestamps)
{
    HydrocapTempDir dir;
    const fs::path path = dir.file("roundtrip.mp4");
    const HydrocapStatus written = writeFivePacketFile(path, "mp4");
    ASSERT_TRUE(written.ok()) << written.message();
    ASSERT_TRUE(fs::exists(path));
    EXPECT_GT(fs::file_size(path), 0U);

    const HydrocapProbeFile probe = probeFile(path);
    ASSERT_TRUE(probe.ok);
    ASSERT_EQ(probe.streams.size(), 1U);
    EXPECT_EQ(probe.streams[0].type, AVMEDIA_TYPE_VIDEO);

    const std::optional<std::pair<int, int>> frameSize = readVisualSampleEntrySize(readAll(path));
    ASSERT_TRUE(frameSize.has_value());
    EXPECT_EQ(frameSize->first, 320) << "封装器必须把 codecpar 的宽写进 sample entry";
    EXPECT_EQ(frameSize->second, 240);

    ASSERT_EQ(probe.packetSizes.size(), 5U);
    for (const int size : probe.packetSizes) {
        EXPECT_EQ(size, 128);
    }

    // 容器会自己挑时间基（mp4 常见 1/16000、mkv 固定 1/1000），所以不能拿 tick 数
    // 直接比毫秒——必须按"流自己的时间基"换算回时间。这正是本工程内部统一用纳秒的意义。
    const media::HydrocapTimebase timebase{probe.streams[0].timebaseNum, probe.streams[0].timebaseDen};
    ASSERT_TRUE(timebase.valid());
    EXPECT_EQ(probe.packetPts.front(), 0);
    for (std::size_t i = 1; i < probe.packetPts.size(); ++i) {
        EXPECT_GT(probe.packetPts[i], probe.packetPts[i - 1]) << "pts 必须严格递增";
    }
    // 输入是 0/33/66/99/132ms，回读换算回时间后应当还是这些值（允许 1ms 取整误差）。
    for (std::size_t i = 0; i < probe.packetPts.size(); ++i) {
        const auto time = media::fromTicks(probe.packetPts[i], timebase);
        const double milliseconds = std::chrono::duration<double, std::milli>(time).count();
        EXPECT_NEAR(milliseconds, static_cast<double>(i * 33), 1.0);
    }
    EXPECT_EQ(probe.keyPackets, 1) << "只有第一帧是关键帧";
}

TEST(HydrocapLibavMuxerTest, FastStartPutsMoovBeforeMdat)
{
    HydrocapTempDir dir;
    const fs::path path = dir.file("faststart.mp4");
    const HydrocapStatus written = writeFivePacketFile(path, "mp4", media::g_millisecondTimebase, true);
    ASSERT_TRUE(written.ok()) << written.message();

    const std::vector<char> data = readAll(path);
    const std::optional<std::size_t> moov = findTag(data, "moov");
    const std::optional<std::size_t> mdat = findTag(data, "mdat");
    ASSERT_TRUE(moov.has_value());
    ASSERT_TRUE(mdat.has_value());
    EXPECT_LT(*moov, *mdat) << "fastStart 要求 moov 在 mdat 之前，否则要下完才能播";
}

TEST(HydrocapLibavMuxerTest, WithoutFastStartMoovFollowsMdat)
{
    HydrocapTempDir dir;
    const fs::path path = dir.file("plain.mp4");
    const HydrocapStatus written = writeFivePacketFile(path, "mp4", media::g_millisecondTimebase, false);
    ASSERT_TRUE(written.ok()) << written.message();

    const std::vector<char> data = readAll(path);
    const std::optional<std::size_t> moov = findTag(data, "moov");
    const std::optional<std::size_t> mdat = findTag(data, "mdat");
    ASSERT_TRUE(moov.has_value());
    ASSERT_TRUE(mdat.has_value());
    EXPECT_GT(*moov, *mdat) << "关掉 fastStart 时 moov 应留在文件尾（写完再回填）";
}

TEST(HydrocapLibavMuxerTest, FragmentedMp4EmitsMovieFragments)
{
    HydrocapTempDir dir;
    const fs::path path = dir.file("fragmented.mp4");
    const HydrocapStatus written = writeFivePacketFile(path, "mp4", media::g_millisecondTimebase, false, true);
    ASSERT_TRUE(written.ok()) << written.message();

    const std::vector<char> data = readAll(path);
    EXPECT_TRUE(findTag(data, "moof").has_value()) << "分片 MP4 必须写出 moof";
    EXPECT_TRUE(findTag(data, "moov").has_value());

    const HydrocapProbeFile probe = probeFile(path);
    ASSERT_TRUE(probe.ok);
    EXPECT_EQ(probe.packetSizes.size(), 5U) << "分片写出的包同样能被读回";
}

TEST(HydrocapLibavMuxerTest, MatroskaRoundTripAndTimebaseConversion)
{
    HydrocapTempDir dir;
    const fs::path path = dir.file("roundtrip.mkv");
    // 故意用一个 1/90000 的声明时间基：matroska 收尾时会把它改成 1/1000，
    // 如果实现缓存了"声明的时间基"而不是每次读流的当前时间基，这里的 pts 会整体错位。
    const HydrocapStatus written = writeFivePacketFile(path, "mkv", media::HydrocapTimebase{1, 90000});
    ASSERT_TRUE(written.ok()) << written.message();

    const HydrocapProbeFile probe = probeFile(path);
    ASSERT_TRUE(probe.ok);
    ASSERT_EQ(probe.streams.size(), 1U);
    EXPECT_EQ(probe.streams[0].type, AVMEDIA_TYPE_VIDEO);
    ASSERT_EQ(probe.packetSizes.size(), 5U);

    const media::HydrocapTimebase timebase{probe.streams[0].timebaseNum, probe.streams[0].timebaseDen};
    ASSERT_TRUE(timebase.valid());
    EXPECT_EQ(probe.packetPts.front(), 0);
    for (std::size_t i = 0; i < probe.packetPts.size(); ++i) {
        const auto time = media::fromTicks(probe.packetPts[i], timebase);
        const double milliseconds = std::chrono::duration<double, std::milli>(time).count();
        EXPECT_NEAR(milliseconds, static_cast<double>(i * 33), 2.0);
    }
}

TEST(HydrocapLibavMuxerTest, AudioStreamDescribesSampleRateAndChannels)
{
    HydrocapTempDir dir;
    const fs::path path = dir.file("audio.mp4");

    HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig config;
    config.path = path;
    ASSERT_TRUE(muxer.open(config).ok());
    const HydrocapResult<int> audioIndex = muxer.addStream(audioParameters());
    ASSERT_TRUE(audioIndex.ok());
    ASSERT_TRUE(muxer.writeHeader().ok());
    // 必须真写一个包：mp4 的 moov 只为"有采样数据的轨道"写 trak，
    // 一条只有声明、没有包的音轨读回来会整条消失（见 EmptyTrackIsNotWrittenToMoov）。
    ASSERT_TRUE(muxer.writePacket(makeAudioPacket(audioIndex.value(), 0, 23)).ok());
    ASSERT_TRUE(muxer.finalize().ok());

    const HydrocapProbeFile probe = probeFile(path);
    ASSERT_TRUE(probe.ok);
    ASSERT_EQ(probe.streams.size(), 1U);
    EXPECT_EQ(probe.streams[0].type, AVMEDIA_TYPE_AUDIO);
    EXPECT_EQ(probe.streams[0].sampleRate, 44100);
    EXPECT_EQ(probe.streams[0].channels, 2);
}

TEST(HydrocapLibavMuxerTest, VideoAndAudioShareOneContainer)
{
    HydrocapTempDir dir;
    const fs::path path = dir.file("av.mp4");

    HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig config;
    config.path = path;
    ASSERT_TRUE(muxer.open(config).ok());

    const HydrocapResult<int> video = muxer.addStream(videoParameters());
    ASSERT_TRUE(video.ok());
    const HydrocapResult<int> audio = muxer.addStream(audioParameters());
    ASSERT_TRUE(audio.ok());
    EXPECT_NE(video.value(), audio.value()) << "两条流不能拿到同一个索引";

    ASSERT_TRUE(muxer.writeHeader().ok());
    ASSERT_TRUE(muxer.writePacket(makePacket(video.value(), 0, 0, 33, true)).ok());
    ASSERT_TRUE(muxer.writePacket(makeAudioPacket(audio.value(), 0, 23)).ok());
    ASSERT_TRUE(muxer.finalize().ok());

    const HydrocapProbeFile probe = probeFile(path);
    ASSERT_TRUE(probe.ok);
    ASSERT_EQ(probe.streams.size(), 2U);
    EXPECT_EQ(probe.streams[0].type, AVMEDIA_TYPE_VIDEO);
    EXPECT_EQ(probe.streams[1].type, AVMEDIA_TYPE_AUDIO);
}

TEST(HydrocapLibavMuxerTest, EmptyTrackIsNotWrittenToMoov)
{
    // 这条用例记录的是一个真实行为，不是缺陷：mp4 的 moov 只为"有采样数据"的轨道写
    // trak，所以"加了流但一个包都没写"的产物读回来是 0 条流（文件本身仍然可打开）。
    // 会话层的责任由此明确：每路至少要写一个包——音频预热正好保证了这一点。
    HydrocapTempDir dir;
    const fs::path path = dir.file("empty.mp4");

    HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig config;
    config.path = path;
    ASSERT_TRUE(muxer.open(config).ok());
    ASSERT_TRUE(muxer.addStream(videoParameters()).ok());
    ASSERT_TRUE(muxer.writeHeader().ok());
    ASSERT_TRUE(muxer.finalize().ok());

    const HydrocapProbeFile probe = probeFile(path);
    ASSERT_TRUE(probe.ok) << "空容器仍然是一个合法的 mp4，能被解封装器打开";
    EXPECT_TRUE(probe.streams.empty());
    EXPECT_TRUE(probe.packetSizes.empty());
}

// ───────────────────────────── 收尾与放弃 ─────────────────────────────

TEST(HydrocapLibavMuxerTest, AbortRemovesHalfWrittenFile)
{
    HydrocapTempDir dir;
    const fs::path path = dir.file("aborted.mp4");

    HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig config;
    config.path = path;

    ASSERT_TRUE(muxer.open(config).ok());
    ASSERT_TRUE(muxer.addStream(videoParameters()).ok());
    ASSERT_TRUE(muxer.writeHeader().ok());
    ASSERT_TRUE(fs::exists(path));

    muxer.abort();
    EXPECT_FALSE(fs::exists(path)) << "没有 moov 的 mp4 既不能播也不能续写，留着只会误导用户";

    muxer.abort(); // 幂等
    EXPECT_EQ(muxer.writePacket(makePacket(0, 0, 0, 33, true)).code(),
              HydrocapErrorCode::FailedPrecondition);
}

TEST(HydrocapLibavMuxerTest, AbortAfterFinalizeKeepsFinishedFile)
{
    HydrocapTempDir dir;
    const fs::path path = dir.file("kept.mp4");

    HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig config;
    config.path = path;
    ASSERT_TRUE(muxer.open(config).ok());
    ASSERT_TRUE(muxer.addStream(videoParameters()).ok());
    ASSERT_TRUE(muxer.writeHeader().ok());
    ASSERT_TRUE(muxer.finalize().ok());

    muxer.abort();
    EXPECT_TRUE(fs::exists(path)) << "已 finalize 的成品不能被 abort 删掉";
}

TEST(HydrocapLibavMuxerTest, AbortRemovesFileWhenTrailerFails)
{
    HydrocapTempDir dir;
    const fs::path path = dir.file("trailer_failed.mp4");

    HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig config;
    config.path = path;
    ASSERT_TRUE(muxer.open(config).ok());
    ASSERT_TRUE(muxer.addStream(videoParameters()).ok());
    ASSERT_TRUE(muxer.writeHeader().ok());
    ASSERT_TRUE(muxer.writePacket(makePacket(0, 0, 0, 33, true)).ok());

    // trailer 失败没有别的办法复现：只读属性无效（faststart 的第二遍写的是 open 时就
    // 建好的写句柄，改文件属性也拦不住）、NUL 设备与满盘也不会让 av_write_trailer 报错。
    // 所以用编译期只对测试可见的开关跳过 av_write_trailer —— 留下的是同一个产物状态：
    // 有 ftyp、有 mdat、没有 moov，播放器打不开。
    muxer.failTrailerForTest();

    const HydrocapStatus finalized = muxer.finalize();
    ASSERT_FALSE(finalized.ok()) << "注入没生效，本用例等于没测";
    EXPECT_EQ(finalized.code(), HydrocapErrorCode::MuxFailed);
    ASSERT_TRUE(fs::exists(path)) << "trailer 没写成功的文件此刻还在磁盘上";

    muxer.abort();
    EXPECT_FALSE(fs::exists(path))
        << "trailer 写失败的文件必须被删掉：它既不能播也不能续写，留着只会让人以为录成功了";
}

TEST(HydrocapLibavMuxerTest, TrailerFailureInjectionDoesNotLeakIntoTheNextOpen)
{
    // 注入标志必须在 open() 里清，而不是只在 finalize() 里清一次：
    // 设了却没能走到 finalize（这里用"没写头就 abort"模拟 writeHeader 先失败）时，
    // 标志会留到下一次，让一个健康的录制莫名失败一回。
    HydrocapTempDir dir;
    HydrocapLibavMuxer muxer;

    port::HydrocapMuxerConfig first;
    first.path = dir.file("injected_but_unused.mp4");
    ASSERT_TRUE(muxer.open(first).ok());
    ASSERT_TRUE(muxer.addStream(videoParameters()).ok());
    muxer.failTrailerForTest(); // 设了，但下面不调 finalize
    muxer.abort();

    port::HydrocapMuxerConfig second;
    second.path = dir.file("healthy.mp4");
    ASSERT_TRUE(muxer.open(second).ok()) << "abort 之后同一个对象必须能开新文件";
    ASSERT_TRUE(muxer.addStream(videoParameters()).ok());
    ASSERT_TRUE(muxer.writeHeader().ok());
    ASSERT_TRUE(muxer.writePacket(makePacket(0, 0, 0, 33, true)).ok());

    const HydrocapStatus finalized = muxer.finalize();
    EXPECT_TRUE(finalized.ok())
        << "上一轮没用掉的注入标志漏到了这一轮，健康文件被误判成写尾失败：" << finalized.message();
    ASSERT_TRUE(fs::exists(second.path));

    muxer.abort();
    EXPECT_TRUE(fs::exists(second.path)) << "写尾成功的文件是成品，abort 不得删";
}

// ───────────────────────────── 工厂 ─────────────────────────────

TEST(HydrocapLibavMuxerFactoryTest, RejectsUnsupportedContainer)
{
    HydrocapLibavMuxerFactory factory;
    port::HydrocapMuxerConfig config;
    config.path = "whatever.3gp";
    config.container = "3gp";

    const auto result = factory.createMuxer(config);
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), HydrocapErrorCode::NotSupported);
}

TEST(HydrocapLibavMuxerFactoryTest, RejectsEmptyPath)
{
    HydrocapLibavMuxerFactory factory;
    port::HydrocapMuxerConfig config;
    config.container = "mp4";

    const auto result = factory.createMuxer(config);
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), HydrocapErrorCode::InvalidArgument);
}

TEST(HydrocapLibavMuxerFactoryTest, CreatesUnopenedMuxer)
{
    HydrocapTempDir dir;
    HydrocapLibavMuxerFactory factory;
    port::HydrocapMuxerConfig config;
    config.path = dir.file("from-factory.mp4");

    auto result = factory.createMuxer(config);
    ASSERT_TRUE(result.ok());
    ASSERT_NE(result.value(), nullptr);
    // 工厂不碰磁盘：文件在 open() 时才出现。
    EXPECT_FALSE(fs::exists(config.path));
    EXPECT_EQ(result.value()->writeHeader().code(), HydrocapErrorCode::FailedPrecondition);
}

} // namespace
} // namespace hydrocap::mux
