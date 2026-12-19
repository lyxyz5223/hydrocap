// 重封装的测试：真实落盘 + 用 libavformat 回读。
//
// 与 testlibavmuxer.cpp 分开的理由：那个文件的辅助函数（TempDir、probe、makePacket）是给它
// 自己那 20 多条生命周期用例服务的，其中一半（faststart 的 box 布局、moov 位置、分片）
// 与重封装无关。为了让 remux 用例复用它们而把那份 800 行的文件拆开，改动的风险大于收益。
// 这里自带一套精简版，只做三件事：造一个文件、搬一次、读回来数包。
//
// 断言的落点：**码流没被解过码**。所以不比字节，也不看像素——只验"流还在、参数一致、
// 包数不变、时间轴单调"。时间戳精度是已知代价（MKV 固定 1/1000），单独一条用例钉住它。

#include "codec/hydrocaplibavvideoencoder.h"
#include "mux/hydrocaplibavmuxer.h"
#include "mux/hydrocaplibavmuxerfactory.h"
#include "mux/hydrocaplibavremuxer.h"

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

#include "hydrocap/media/hydrocapframebuffer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace hydrocap::mux {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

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
               / ("hydrocap_remux_" + std::to_string(static_cast<long long>(ticks)) + "_"
                  + std::to_string(counter));
        std::error_code error;
        fs::remove_all(m_path, error);
        fs::create_directories(m_path);
    }

    ~HydrocapTempDir()
    {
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
    [[nodiscard]] fs::path file(std::string_view name) const { return m_path / std::string(name); }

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
    int timebaseNum{0}; /**< 流时间基分子（容器定的，不是我们声明的）。 */
    int timebaseDen{0}; /**< 流时间基分母。 */
};

/**
 * @brief 回读结果。
 */
struct HydrocapProbeFile {
    bool ok{false};                          /**< 是否成功打开。 */
    std::vector<HydrocapProbeStream> streams;  /**< 流描述。 */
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
HydrocapProbeFile probeFile(const fs::path& path)
{
    HydrocapProbeFile result;

    AVFormatContext* context = nullptr;
    const std::string utf8 = toUtf8(path);
    if (avformat_open_input(&context, utf8.c_str(), nullptr, nullptr) < 0) {
        return result;
    }
    // 不调 find_stream_info：只数包、读流描述，多一次解析不会让断言更真。
    for (unsigned int i = 0; i < context->nb_streams; ++i) {
        const AVStream* stream = context->streams[i];
        const AVCodecParameters* codecpar = stream->codecpar;
        HydrocapProbeStream description;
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
media::HydrocapCodecParameters videoParameters(media::HydrocapTimebase timebase)
{
    media::HydrocapCodecParameters parameters;
    parameters.kind = media::HydrocapMediaKind::Video;
    parameters.codecId = "mpeg4";
    parameters.videoFormat =
        media::HydrocapVideoFormat{320, 240, media::HydrocapPixelFormat::Yuv420p, {30, 1}};
    parameters.timebase = timebase;
    return parameters;
}

/**
 * @brief 造一条音频参数集（AAC-LC 44.1 kHz 立体声）。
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
media::HydrocapEncodedPacket makePacket(media::HydrocapMediaKind kind, int streamIndex, int ptsMicros,
                                      int durationUs, std::size_t size)
{
    auto buffer = media::HydrocapFrameBuffer::allocate(size);
    std::fill_n(buffer->data(), size, std::uint8_t{0x5a});
    return media::HydrocapEncodedPacket{
        kind, streamIndex, buffer, size,
        media::HydrocapMediaTime{std::chrono::microseconds{ptsMicros}},
        media::HydrocapMediaTime{std::chrono::microseconds{ptsMicros}},
        media::HydrocapMediaTime{std::chrono::microseconds{durationUs}},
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
HydrocapStatus writeVideoFile(const fs::path& path, std::string_view container,
                            media::HydrocapTimebase timebase, int frames, int stepMicros)
{
    port::HydrocapMuxerConfig config;
    config.path = path;
    config.container = std::string(container);

    HydrocapLibavMuxer muxer;
    HydrocapStatus status = muxer.open(config);
    if (!status.ok()) {
        return status;
    }
    const HydrocapResult<int> index = muxer.addStream(videoParameters(timebase));
    if (!index.ok()) {
        return index.status();
    }
    status = muxer.writeHeader();
    if (!status.ok()) {
        return status;
    }
    for (int i = 0; i < frames; ++i) {
        status = muxer.writePacket(
            makePacket(media::HydrocapMediaKind::Video, index.value(), i * stepMicros, stepMicros, 128));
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
HydrocapStatus writeAvFile(const fs::path& path)
{
    port::HydrocapMuxerConfig config;
    config.path = path;
    config.container = "mkv";

    HydrocapLibavMuxer muxer;
    HydrocapStatus status = muxer.open(config);
    if (!status.ok()) {
        return status;
    }
    const HydrocapResult<int> video = muxer.addStream(videoParameters(media::g_millisecondTimebase));
    if (!video.ok()) {
        return video.status();
    }
    const HydrocapResult<int> audio = muxer.addStream(audioParameters());
    if (!audio.ok()) {
        return audio.status();
    }
    status = muxer.writeHeader();
    if (!status.ok()) {
        return status;
    }
    for (int i = 0; i < 6; ++i) {
        status = muxer.writePacket(
            makePacket(media::HydrocapMediaKind::Video, video.value(), i * 33'000, 33'000, 128));
        if (!status.ok()) {
            return status;
        }
        status = muxer.writePacket(
            makePacket(media::HydrocapMediaKind::Audio, audio.value(), i * 23'000, 23'000, 512));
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
port::HydrocapRemuxConfig makeRequest(const fs::path& source, const fs::path& target,
                                    std::string container = "mp4")
{
    port::HydrocapRemuxConfig config;
    config.source = source;
    config.target = target;
    config.container = std::move(container);
    config.fastStart = true;
    return config;
}

/**
 * @brief 造一帧有运动的 BGRA 画面：渐变底 + 随时间移动的白色方块。
 * @param[in] format 帧格式，必须是 BGRA。
 * @param[in] index  帧序号，决定方块位置。
 * @return 视频帧。
 * @note 与 tests/codec 里那台编码器用例的素材同款：有运动才有 P 帧，
 *       码流才不是"每帧都是 I 帧"的假货。
 */
media::HydrocapVideoFrame makeMotionFrame(const media::HydrocapVideoFormat& format, int index)
{
    const auto width = static_cast<std::size_t>(format.width);
    const auto height = static_cast<std::size_t>(format.height);
    const std::size_t stride = width * 4;

    auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(stride * height);
    std::uint8_t* pixels = buffer->data();
    for (std::size_t y = 0; y < height; ++y) {
        std::uint8_t* row = pixels + y * stride;
        for (std::size_t x = 0; x < width; ++x) {
            const auto shade = static_cast<std::uint8_t>((x * 255 / width + y * 255 / height) / 2);
            row[x * 4 + 0] = shade; // B
            row[x * 4 + 1] = shade; // G
            row[x * 4 + 2] = shade; // R
            row[x * 4 + 3] = 0xFF;  // A
        }
    }

    // 32x32 的白色方块，每帧右移 8 像素。
    const std::size_t box = 32;
    const std::size_t left = static_cast<std::size_t>(index * 8) % (width - box);
    for (std::size_t y = 40; y < 40 + box; ++y) {
        std::memset(pixels + y * stride + left * 4, 0xFF, box * 4);
    }

    std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = media::HydrocapPlaneView{pixels, static_cast<std::ptrdiff_t>(stride)};
    return media::HydrocapVideoFrame(
        format, media::HydrocapMediaTime{std::chrono::milliseconds{index * 33}}, buffer, planes, 1);
}

/**
 * @brief 把编码包原样写进封装器的包出口。
 */
class HydrocapWritingSink final : public port::IHydrocapPacketSink {
public:
    /**
     * @brief 构造。
     * @param[in] muxer 已写头的封装器。
     */
    explicit HydrocapWritingSink(port::IHydrocapMuxer& muxer)
        : m_muxer(muxer)
    {
    }

    HydrocapStatus onPacket(const media::HydrocapEncodedPacket& packet) override
    {
        return m_muxer.writePacket(packet);
    }

private:
    port::IHydrocapMuxer& m_muxer;
};

/**
 * @brief 用真实编码器写一个只含 H.264 视频轨的 mkv 源文件。
 * @param[in] path   输出路径。
 * @param[in] frames 帧数。
 * @return 成功返回 Ok。
 * @note 必须用真编码器：avi 的 annexb 转换只对 H.264 生效，而 H.264 的
 *       extradata 得是真正的 avcC，假码流造不出来。
 */
HydrocapStatus writeH264File(const fs::path& path, int frames)
{
    const media::HydrocapVideoFormat format{320, 240, media::HydrocapPixelFormat::Bgra, {30, 1}};
    // 只有一路流，addStream 必然返回 0，编码器的 streamIndex 用默认值即可。
    codec::HydrocapLibavVideoEncoder encoder{"h264"};
    port::HydrocapEncoderConfig encoderConfig;
    encoderConfig.zeroLatency = true; // 一帧一包，包数才能和帧数对上
    HydrocapStatus status = encoder.open(format, encoderConfig);
    if (!status.ok()) {
        return status;
    }

    port::HydrocapMuxerConfig muxerConfig;
    muxerConfig.path = path;
    muxerConfig.container = "mkv";
    HydrocapLibavMuxer muxer;
    status = muxer.open(muxerConfig);
    if (!status.ok()) {
        return status;
    }
    const HydrocapResult<int> index = muxer.addStream(encoder.parameters());
    if (!index.ok()) {
        return index.status();
    }
    status = muxer.writeHeader();
    if (!status.ok()) {
        return status;
    }

    HydrocapWritingSink sink{muxer};
    for (int i = 0; i < frames; ++i) {
        status = encoder.encode(makeMotionFrame(format, i), sink);
        if (!status.ok()) {
            return status;
        }
    }
    status = encoder.flush(sink);
    if (!status.ok()) {
        return status;
    }
    return muxer.finalize();
}

/**
 * @brief 写一个"参数集是真的、负载是垃圾"的 H.264 mp4。
 * @param[in] path   输出路径。
 * @param[in] frames 垃圾包个数。
 * @return 成功返回 Ok。
 * @note 用 mp4 而不是 mkv 装垃圾包：matroska 的解复用端会给 H.264 挂解析器，
 *       长度前缀不成立的块在解析阶段就被丢掉，根本到不了重封装；mov 的解复用端
 *       直接交原始包，重封装才能把它送进 h264_mp4toannexb，命中"filter 已分配、
 *       转换包时失败"的那条分支。
 *       参数集来自真编码器，所以 avformat 认它是 H.264。实测 mp4 回读出来的每个
 *       包只剩 1 字节的 access unit，h264_mp4toannexb 解析长度前缀必然失败。
 *       这里必须关掉 faststart：开着时同一条路径会写出 mdat 为空的文件，
 *       解复用端一个包都读不到，用例就退化成"什么都没发生"。
 */
HydrocapStatus writeGarbageH264File(const fs::path& path, int frames)
{
    const media::HydrocapVideoFormat format{320, 240, media::HydrocapPixelFormat::Bgra, {30, 1}};
    codec::HydrocapLibavVideoEncoder encoder{"h264"};
    HydrocapStatus status = encoder.open(format, {});
    if (!status.ok()) {
        return status;
    }

    port::HydrocapMuxerConfig muxerConfig;
    muxerConfig.path = path;
    muxerConfig.container = "mp4";
    muxerConfig.fastStart = false;
    HydrocapLibavMuxer muxer;
    status = muxer.open(muxerConfig);
    if (!status.ok()) {
        return status;
    }
    const HydrocapResult<int> index = muxer.addStream(encoder.parameters());
    if (!index.ok()) {
        return index.status();
    }
    status = muxer.writeHeader();
    if (!status.ok()) {
        return status;
    }
    for (int i = 0; i < frames; ++i) {
        status = muxer.writePacket(
            makePacket(media::HydrocapMediaKind::Video, index.value(), i * 33'000, 33'000, 256));
        if (!status.ok()) {
            return status;
        }
    }
    return muxer.finalize();
}

/**
 * @brief 判断一段字节是否以 annexb 起始码开头。
 * @param[in] data 数据指针，可为空。
 * @param[in] size 字节数。
 * @return true 表示以 00 00 01 或 00 00 00 01 开头。
 */
bool startsWithStartCode(const std::uint8_t* data, std::size_t size)
{
    if (data == nullptr) {
        return false;
    }
    if (size >= 4 && data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1) {
        return true;
    }
    return size >= 3 && data[0] == 0 && data[1] == 0 && data[2] == 1;
}

/**
 * @brief 回读目标 avi 的 H.264 流形态。
 */
struct HydrocapAviProbe {
    bool ok{false};                             /**< 是否成功打开。 */
    std::string codecName;                      /**< 视频流的编码名（FFmpeg 口径）。 */
    std::vector<std::uint8_t> extradata;        /**< 视频流的 extradata。 */
    std::size_t packetCount{0};                 /**< 视频包数。 */
    bool allPacketsAnnexb{true};                /**< 是否每个包都以起始码开头。 */
};

/**
 * @brief 打开目标文件，检查流描述与每个包的起始码。
 * @param[in] path 文件路径。
 * @return 探测结果；打不开时 ok 为 false。
 */
HydrocapAviProbe probeAnnexb(const fs::path& path)
{
    HydrocapAviProbe result;

    AVFormatContext* context = nullptr;
    const std::string utf8 = toUtf8(path);
    if (avformat_open_input(&context, utf8.c_str(), nullptr, nullptr) < 0) {
        return result;
    }
    // 这里要 find_stream_info：avi 的 SPS/PPS 写在 BITMAPINFOHEADER 的扩展字节里，
    // 有些 muxer 会把它们留到探测阶段才补进 codecpar。
    if (avformat_find_stream_info(context, nullptr) < 0) {
        avformat_close_input(&context);
        return result;
    }

    const int index = av_find_best_stream(context, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (index < 0) {
        avformat_close_input(&context);
        return result;
    }

    const AVCodecParameters* codecpar = context->streams[index]->codecpar;
    result.codecName = avcodec_get_name(codecpar->codec_id);
    if (codecpar->extradata != nullptr && codecpar->extradata_size > 0) {
        result.extradata.assign(codecpar->extradata, codecpar->extradata + codecpar->extradata_size);
    }

    AVPacket* packet = av_packet_alloc();
    while (packet != nullptr && av_read_frame(context, packet) >= 0) {
        if (packet->stream_index == index) {
            ++result.packetCount;
            if (!startsWithStartCode(packet->data, static_cast<std::size_t>(packet->size))) {
                result.allPacketsAnnexb = false;
            }
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&context);

    result.ok = true;
    return result;
}

/**
 * @brief 解码一个文件里的视频帧数。
 * @param[in] path 文件路径。
 * @return 解出的帧数；打不开或没有可用的解码器返回 -1。
 */
int decodeFrameCount(const fs::path& path)
{
    AVFormatContext* format = nullptr;
    const std::string utf8 = toUtf8(path);
    if (avformat_open_input(&format, utf8.c_str(), nullptr, nullptr) < 0) {
        return -1;
    }
    if (avformat_find_stream_info(format, nullptr) < 0) {
        avformat_close_input(&format);
        return -1;
    }

    const int index = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (index < 0) {
        avformat_close_input(&format);
        return -1;
    }

    const AVCodec* decoder = avcodec_find_decoder(format->streams[index]->codecpar->codec_id);
    AVCodecContext* codec = decoder != nullptr ? avcodec_alloc_context3(decoder) : nullptr;
    if (codec == nullptr || avcodec_parameters_to_context(codec, format->streams[index]->codecpar) < 0
        || avcodec_open2(codec, decoder, nullptr) < 0) {
        avcodec_free_context(&codec);
        avformat_close_input(&format);
        return -1;
    }

    int frames = 0;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    const auto drain = [&] {
        while (frame != nullptr && avcodec_receive_frame(codec, frame) == 0) {
            ++frames;
            av_frame_unref(frame);
        }
    };
    while (packet != nullptr && av_read_frame(format, packet) >= 0) {
        if (packet->stream_index == index && avcodec_send_packet(codec, packet) >= 0) {
            drain();
        }
        av_packet_unref(packet);
    }
    if (packet != nullptr) {
        avcodec_send_packet(codec, nullptr);
        drain();
    }
    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&codec);
    avformat_close_input(&format);
    return frames;
}

} // namespace

TEST(RemuxTest, MkvToMp4KeepsEveryPacketAndTheSource)
{
    HydrocapTempDir dir;
    const fs::path source = dir.file("a.mp4.part");
    ASSERT_TRUE(writeVideoFile(source, "mkv", media::g_millisecondTimebase, 10, 33'000).ok());

    const auto sourceSize = fs::file_size(source);

    HydrocapLibavRemuxer remuxer;
    const fs::path target = dir.file("a.mp4");
    ASSERT_TRUE(remuxer.remux(makeRequest(source, target)).ok());

    const HydrocapProbeFile probe = probeFile(target);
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
    HydrocapTempDir dir;
    const fs::path source = dir.file("av.mp4.part");
    ASSERT_TRUE(writeAvFile(source).ok());

    HydrocapLibavRemuxer remuxer;
    const fs::path target = dir.file("av.mp4");
    ASSERT_TRUE(remuxer.remux(makeRequest(source, target)).ok());

    const HydrocapProbeFile probe = probeFile(target);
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
    HydrocapTempDir dir;
    const fs::path source = dir.file("r.mp4.part");
    ASSERT_TRUE(writeVideoFile(source, "mkv", media::HydrocapTimebase{1, 1'000'000}, 6, 33'367).ok());

    HydrocapLibavRemuxer remuxer;
    const fs::path target = dir.file("r.mp4");
    ASSERT_TRUE(remuxer.remux(makeRequest(source, target)).ok());

    const HydrocapProbeFile probe = probeFile(target);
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
    HydrocapTempDir dir;
    HydrocapLibavRemuxer remuxer;
    const HydrocapStatus status =
        remuxer.remux(makeRequest(dir.file("nope.mp4.part"), dir.file("out.mp4")));
    EXPECT_EQ(status.code(), HydrocapErrorCode::IoError);
    EXPECT_FALSE(fs::exists(dir.file("out.mp4"))) << "失败不许留下目标文件";
}

TEST(RemuxTest, RejectsExistingTargetInsteadOfOverwriting)
{
    HydrocapTempDir dir;
    const fs::path source = dir.file("a.mp4.part");
    ASSERT_TRUE(writeVideoFile(source, "mkv", media::g_millisecondTimebase, 3, 33'000).ok());

    const fs::path target = dir.file("a.mp4");
    {
        std::ofstream existing{target};
        existing << "user's previous recording";
    }

    HydrocapLibavRemuxer remuxer;
    const HydrocapStatus status = remuxer.remux(makeRequest(source, target));
    EXPECT_EQ(status.code(), HydrocapErrorCode::AlreadyExists);

    // 已存在的文件必须原样不动：覆盖别人的成品是最坏的一种失败。
    std::ifstream in{target};
    const std::string content{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    EXPECT_EQ(content, "user's previous recording");
}

TEST(RemuxTest, RejectsUnknownContainer)
{
    HydrocapTempDir dir;
    const fs::path source = dir.file("a.mp4.part");
    ASSERT_TRUE(writeVideoFile(source, "mkv", media::g_millisecondTimebase, 3, 33'000).ok());

    HydrocapLibavRemuxer remuxer;
    // 原来用 "avi" 当未知容器；avi 现已支持（且 remux 到 avi 会自动加
    // h264_mp4toannexb），换成真正不认识的名字。
    const HydrocapStatus status =
        remuxer.remux(makeRequest(source, dir.file("a.3gp"), "3gp"));
    EXPECT_EQ(status.code(), HydrocapErrorCode::NotSupported);
}

TEST(RemuxTest, RejectsANonMediaSource)
{
    HydrocapTempDir dir;
    const fs::path source = dir.file("junk.part");
    {
        std::ofstream junk{source};
        junk << "this is not a container, it is a note";
    }

    HydrocapLibavRemuxer remuxer;
    const HydrocapStatus status = remuxer.remux(makeRequest(source, dir.file("junk.mp4")));
    // libavformat 认不出格式时返回 Invalid data，归类为 IoError（"这个文件读不了"）。
    EXPECT_EQ(status.code(), HydrocapErrorCode::IoError);
    EXPECT_FALSE(fs::exists(dir.file("junk.mp4")));
}

TEST(RemuxTest, MkvToMkvIsARegularRemux)
{
    // 目标也是 mkv 时，会话层走的是"改名"而不是 remux；但 remux 本身也要能处理这种组合，
    // 事后修复（用户手动指定 mkv 目标）就会走到这条路。
    HydrocapTempDir dir;
    const fs::path source = dir.file("a.mp4.part");
    ASSERT_TRUE(writeVideoFile(source, "mkv", media::g_millisecondTimebase, 4, 33'000).ok());

    HydrocapLibavRemuxer remuxer;
    const fs::path target = dir.file("a.mkv");
    ASSERT_TRUE(remuxer.remux(makeRequest(source, target, "mkv")).ok());

    const HydrocapProbeFile probe = probeFile(target);
    ASSERT_TRUE(probe.ok);
    EXPECT_EQ(probe.streams.size(), 1U);
    EXPECT_EQ(probe.packetPtsMs.size(), 4U);
}

TEST(RemuxTest, FactoryCreatesARemuxer)
{
    HydrocapLibavMuxerFactory factory;
    const HydrocapResult<std::unique_ptr<port::IHydrocapRemuxer>> remuxer = factory.createRemuxer();
    ASSERT_TRUE(remuxer.ok());
    EXPECT_NE(remuxer.value(), nullptr);
}

TEST(RemuxTest, H264ToAviIsAnnexbAndStaysDecodable)
{
    // avi 的 H.264 必须两条腿一起走：包负载过 h264_mp4toannexb，extradata 也转成 annexb。
    // 只做前一半时文件写得出来、ffprobe 也能读，但解不出画面——所以这里不看"能不能打开"，
    // 而是直接解码数帧，并且逐包检查起始码。
    HydrocapTempDir dir;
    const fs::path source = dir.file("h264.mkv");
    const fs::path target = dir.file("h264.avi");
    ASSERT_TRUE(writeH264File(source, 12).ok());

    const HydrocapProbeFile before = probeFile(source);
    ASSERT_TRUE(before.ok) << "源文件自己就读不回来，后面的断言没有意义";
    ASSERT_EQ(before.streams.size(), 1U);
    const auto sourcePackets = before.packetPtsMs.size();
    ASSERT_EQ(sourcePackets, 12U) << "零延迟编码应是一帧一包，否则包数断言没有可比性";

    HydrocapLibavRemuxer remuxer;
    ASSERT_TRUE(remuxer.remux(makeRequest(source, target, "avi")).ok());

    const HydrocapAviProbe after = probeAnnexb(target);
    ASSERT_TRUE(after.ok) << "目标 avi 打不开";
    EXPECT_EQ(after.codecName, "h264") << "重封装不许改编码";

    // extradata 仍是 AVCC（`[1][profile]...[0xE1][len][SPS]`）时，AVI 的解码端会把它
    // 当起始码解析，报 "Invalid NAL unit size"。起始码是这里唯一确定的判据。
    ASSERT_FALSE(after.extradata.empty()) << "没有 SPS/PPS，AVI 的解码端会直接放弃";
    EXPECT_TRUE(startsWithStartCode(after.extradata.data(), after.extradata.size()))
        << "extradata 还是 AVCC 形态，只转了包、没转参数集";

    EXPECT_TRUE(after.allPacketsAnnexb) << "有包没转成 annexb，播放到那一帧就会花";
    EXPECT_EQ(after.packetCount, sourcePackets) << "h264_mp4toannexb 是一进一出，包数必须不变";

    // 最终判据：解出来的帧数与源包数一致。extradata 或负载有一处不对，
    // 解码器要么直接报错，要么在解出关键帧后停住。
    EXPECT_EQ(decodeFrameCount(target), static_cast<int>(sourcePackets))
        << "avi 里的 H.264 解不出完整帧，说明 annexb 转换只做对了表面";
}

TEST(RemuxTest, FilterStageFailureIsReportedAndRemovesTheTarget)
{
    // bsf 的释放分支只能从"filter 已分配之后失败"的路径进去。这里用合法参数集 +
    // 垃圾负载把失败精确地钉在转换包这一步：avformat 认它是 H.264，但回读出来的
    // 包是 1 字节的 access unit，h264_mp4toannexb 必然报错。
    //
    // 说明：泄漏本身在没有内存检测工具时不可断言；本用例钉的是这条分支的外部行为
    // （错误归类、错误信息、目标清理），fail 出口里那三次释放正是这段代码的执行路径。
    HydrocapTempDir dir;
    const fs::path source = dir.file("broken.mp4");
    const fs::path target = dir.file("broken.avi");
    ASSERT_TRUE(writeGarbageH264File(source, 4).ok());

    HydrocapLibavRemuxer remuxer;
    const HydrocapStatus status = remuxer.remux(makeRequest(source, target, "avi"));
    EXPECT_EQ(status.code(), HydrocapErrorCode::MuxFailed);
    EXPECT_NE(std::string(status.message()).find("h264_mp4toannexb"), std::string::npos)
        << "错误信息必须指出是哪个过滤器，否则分不清失败发生在头部还是 bsf：" << status.message();
    EXPECT_FALSE(fs::exists(target)) << "失败必须删掉自己创建的半成品";
}

} // namespace hydrocap::mux
