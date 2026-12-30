// 调试开关用 getenv 读环境变量；MSVC 会把 getenv 标成不安全函数，这里只关掉这条噪音。
#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif

// 视频编码实现的测试。
//
// 三层：
//   1. 生命周期契约（contract/videoencodercontract）——与 Fake 共用同一套断言；
//   2. 参数与拒绝分支——奇数尺寸、格式不符、关闭后编码；
//   3. 真码流验证——把编码结果经封装器落成 mp4，再用 libavcodec 解码回来，
//      确认"能解、尺寸对、帧数对、pts 单调"。这一层才是"编码器真的工作"的证据，
//      前两层只能证明它按接口说话。
//
// 之所以不用 ffprobe 进程：断言的是语义（解码帧数、尺寸），不是某版本的命令行输出格式。

#include "codec/hydrocaplibavencoderfactory.h"
#include "codec/hydrocaplibavvideoencoder.h"
#include "codec/hydrocappackettiming.h"
#include "contract/videoencodercontract.h"
#include "mux/hydrocaplibavmuxer.h"

#include <gtest/gtest.h>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/pixfmt.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include "hydrocap/media/hydrocapframebuffer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace hydrocap::codec {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

/** @brief 测试用的视频格式：小尺寸、BGRA、30fps。 */
constexpr media::HydrocapVideoFormat g_testFormat{320, 240, media::HydrocapPixelFormat::Bgra, {30, 1}};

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
               / ("hydrocap_codec_" + std::to_string(static_cast<long long>(ticks)) + "_"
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
 * @brief 造一帧有内容的 BGRA 画面：渐变底 + 随时间移动的白色方块。
 * @param[in] format 帧格式，必须是 BGRA。
 * @param[in] index  帧序号，决定方块位置。
 * @return 视频帧。
 * @note 内容不是随便糊的：有运动才有 P 帧，编码器才会真的产生帧间预测，
 *       "每帧都是 I 帧"那种假成功就骗不过解码回读。
 */
media::HydrocapVideoFrame makeMovingFrame(const media::HydrocapVideoFormat& format, int index)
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
            row[x * 4 + 0] = shade;            // B
            row[x * 4 + 1] = shade;            // G
            row[x * 4 + 2] = shade;            // R
            row[x * 4 + 3] = 0xFF;             // A
        }
    }

    // 32x32 的白色方块，每帧右移 8 像素，4 秒一循环。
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
struct HydrocapDecodedFile {
    bool ok{false};                        /**< 是否完整打开并解码。 */
    int streamCount{0};                    /**< 流数。 */
    int codecId{0};                        /**< AVCodecID。 */
    int declaredWidth{0};                  /**< 流描述里的宽。 */
    int declaredHeight{0};                 /**< 流描述里的高。 */
    int packetCount{0};                    /**< 读出的包数。 */
    int decodedFrames{0};                  /**< 成功解码的帧数。 */
    int firstFrameWidth{0};                /**< 首帧实际宽。 */
    int firstFrameHeight{0};               /**< 首帧实际高。 */
    int firstFramePixFmt{-1};              /**< 首帧实际像素格式（AVPixelFormat）。 */
    std::vector<std::int64_t> packetPts;   /**< 每个包的 pts（流时间基）。 */
};

/**
 * @brief 用 libavformat + libavcodec 把文件解码一遍。
 * @param[in] path 文件路径。
 * @return 解码统计；打不开时 ok 为 false。
 */
HydrocapDecodedFile decodeFile(const fs::path& path)
{
    HydrocapDecodedFile result;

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
    const int index = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (index < 0) {
        avformat_close_input(&format);
        return result;
    }

    const AVCodecParameters* codecpar = format->streams[index]->codecpar;
    result.codecId = static_cast<int>(codecpar->codec_id);
    result.declaredWidth = codecpar->width;
    result.declaredHeight = codecpar->height;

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
                if (result.decodedFrames == 0) {
                    result.firstFrameWidth = frame->width;
                    result.firstFrameHeight = frame->height;
                    result.firstFramePixFmt = frame->format;
                }
                ++result.decodedFrames;
                av_frame_unref(frame);
            }
        }
        av_packet_unref(packet);
    }

    // 送一个空包把解码器里剩下的帧也冲出来，否则末尾几帧会被漏计。
    if (avcodec_send_packet(context, nullptr) >= 0) {
        while (avcodec_receive_frame(context, frame) >= 0) {
            if (result.decodedFrames == 0) {
                result.firstFrameWidth = frame->width;
                result.firstFrameHeight = frame->height;
                result.firstFramePixFmt = frame->format;
            }
            ++result.decodedFrames;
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

/**
 * @brief 按默认参数开一台编码器。
 * @param[in] format 输入格式。
 * @param[in] config 编码参数。
 * @return 已打开的编码器指针（测试里断言用）。
 */
std::unique_ptr<HydrocapLibavVideoEncoder> openEncoder(const media::HydrocapVideoFormat& format,
                                                    const port::HydrocapEncoderConfig& config = {})
{
    auto encoder = std::make_unique<HydrocapLibavVideoEncoder>("h264");
    const HydrocapStatus status = encoder->open(format, config);
    if (!status.ok()) {
        ADD_FAILURE() << "编码器打不开：" << std::string(status.message());
        return nullptr;
    }
    return encoder;
}

} // namespace

// ── 1. 与 Fake 共用同一套生命周期契约 ────────────────────────────────
TEST(HydrocapLibavVideoEncoderTest, FastStartDecisionFollowsFrameRateAndPixelRate)
{
    // 准备时长是用户直接感受得到的：qsv/mf 的初始化在本机 1.2 s 起，还要开两次；
    // 30fps 的普通录屏用软件后端几十毫秒就能开始。判据只看目标帧率与像素率，
    // 不看机器上装了什么——真正的可用性仍由 open() 的探测决定。
    const auto format = [](int width, int height, int num, int den = 1) {
        return media::HydrocapVideoFormat{width, height, media::HydrocapPixelFormat::Bgra,
                                        media::HydrocapRational{num, den}};
    };

    EXPECT_TRUE(preferFastStartBackend(format(1280, 720, 30)));
    EXPECT_TRUE(preferFastStartBackend(format(1920, 1080, 30)));
    EXPECT_TRUE(preferFastStartBackend(format(3072, 1920, 30)))
        << "本机实测 libopenh264 在 3072x1920@30 有 29.3 fps，够用";
    EXPECT_TRUE(preferFastStartBackend(format(1280, 720, 30000, 1001)))
        << "29.97 fps 也是 30fps 档，不能因为不是整除就退回硬件";
    EXPECT_FALSE(preferFastStartBackend(format(1280, 720, 60)))
        << "60fps 需要硬件编码器的吞吐，值得先付初始化成本";
    EXPECT_FALSE(preferFastStartBackend(format(1920, 1080, 60)));
    EXPECT_FALSE(preferFastStartBackend(format(3840, 2160, 30)))
        << "超出实测的软件吞吐上限，保守交给硬件；30fps 本身并不是选硬件的理由";
    EXPECT_TRUE(preferFastStartBackend(media::HydrocapVideoFormat{}))
        << "帧率未知时先试快的软件后端，而不是先等硬件初始化";
}

TEST(HydrocapLibavVideoEncoderTest, BackendOrderFollowsTheExplicitPreference)
{
    // 显式偏好只返回同类后端：选了 software 却退回硬件，等于把用户的选择改掉；
    // 一个都打不开时由 open() 报 NotSupported（错误里带 preference）。
    const auto format = [](int width, int height, int num, int den = 1) {
        return media::HydrocapVideoFormat{width, height, media::HydrocapPixelFormat::Bgra,
                                        media::HydrocapRational{num, den}};
    };
    const auto software = videoEncoderBackendOrder(
        "h264", port::HydrocapEncoderPreference::Software, format(1280, 720, 30));
    ASSERT_EQ(software.size(), 2U);
    EXPECT_EQ(software[0], "libx264");
    EXPECT_EQ(software[1], "libopenh264");

    const auto hardware = videoEncoderBackendOrder(
        "h264", port::HydrocapEncoderPreference::Hardware, format(1280, 720, 60));
    ASSERT_EQ(hardware.size(), 4U);
    EXPECT_EQ(hardware[0], "h264_nvenc");
    EXPECT_EQ(hardware[1], "h264_qsv");
    EXPECT_EQ(hardware[2], "h264_amf");
    EXPECT_EQ(hardware[3], "h264_mf");

    // Auto 仍按负载选，但**不是**只给同类：它是"软件优先 + 硬件兜底"的完整顺序，
    // 与显式 software/hardware 的纯列表不是一回事。
    const auto autoSixty = videoEncoderBackendOrder(
        "h264", port::HydrocapEncoderPreference::Auto, format(1280, 720, 60));
    EXPECT_EQ(autoSixty, (std::vector<std::string_view>{"h264_nvenc", "h264_qsv", "h264_amf",
                                                        "h264_mf", "libx264", "libopenh264"}));
    const auto autoThirty = videoEncoderBackendOrder(
        "h264", port::HydrocapEncoderPreference::Auto, format(1280, 720, 30));
    EXPECT_EQ(autoThirty, (std::vector<std::string_view>{"libx264", "libopenh264", "h264_qsv",
                                                         "h264_nvenc", "h264_amf", "h264_mf"}));

    // 别名与 hevc 也要按同一套规则；未知编码返回空（交给 open 报 NotSupported）。
    const auto hevcSoftware = videoEncoderBackendOrder(
        "h265", port::HydrocapEncoderPreference::Software, format(1280, 720, 30));
    ASSERT_EQ(hevcSoftware.size(), 1U);
    EXPECT_EQ(hevcSoftware[0], "libx265");
    EXPECT_TRUE(videoEncoderBackendOrder("vp8", port::HydrocapEncoderPreference::Auto,
                                         format(320, 180, 30))
                    .empty());
}

TEST(HydrocapLibavVideoEncoderTest, SatisfiesVideoEncoderContract)
{
    test::runVideoEncoderContract(
        "HydrocapLibavVideoEncoder", []() -> std::unique_ptr<port::IHydrocapVideoEncoder> {
            return std::make_unique<HydrocapLibavVideoEncoder>("h264");
        },
        g_testFormat);
}

// ── 2. 容器层面的编码标识与参数集 ────────────────────────────────────
TEST(HydrocapLibavVideoEncoderTest, ParametersDescribeAnH264Stream)
{
    auto encoder = openEncoder(g_testFormat);
    ASSERT_NE(encoder, nullptr);

    // codecId() 是给封装器查 codec_id 用的，必须是 "h264" 而不是实际后端名
    EXPECT_EQ(std::string(encoder->codecId()), "h264");
    EXPECT_FALSE(encoder->backendName().empty()) << "必须记录真实选中的后端，排障全靠它";

    const media::HydrocapCodecParameters& parameters = encoder->parameters();
    EXPECT_TRUE(parameters.valid());
    EXPECT_EQ(parameters.kind, media::HydrocapMediaKind::Video);
    EXPECT_EQ(parameters.codecId, "h264");
    EXPECT_EQ(parameters.videoFormat.width, g_testFormat.width);
    EXPECT_EQ(parameters.videoFormat.height, g_testFormat.height);
    // 像素格式刻意不在这里断言成字面量：实现从协商后的 context->pix_fmt 反查，
    // 拿常量断言常量等于没测。真正的证据在 EncodedStreamIsDecodableAfterMuxing 里，
    // 由解码出来的帧格式独立佐证。
    // 花括号里带逗号不能直接塞进 gtest 宏（宏按逗号切参数），先落成具名常量。
    constexpr media::HydrocapTimebase kEncoderTimebase{1, 1'000'000};
    EXPECT_EQ(parameters.timebase, kEncoderTimebase);
    EXPECT_FALSE(parameters.extraData.empty()) << "SPS/PPS 应在 open 阶段就可用（GLOBAL_HEADER）";
}

// ── 3. 非法参数被拒绝，且不留半开状态 ────────────────────────────────
TEST(HydrocapLibavVideoEncoderTest, RejectsOddDimensions)
{
    HydrocapLibavVideoEncoder encoder;
    const media::HydrocapVideoFormat odd{321, 240, media::HydrocapPixelFormat::Bgra, {30, 1}};
    const HydrocapStatus status = encoder.open(odd, {});
    EXPECT_EQ(status.code(), HydrocapErrorCode::InvalidArgument);
    EXPECT_FALSE(status.message().empty());
    EXPECT_FALSE(encoder.isOpen());

    const media::HydrocapVideoFormat oddHeight{320, 241, media::HydrocapPixelFormat::Bgra, {30, 1}};
    EXPECT_EQ(encoder.open(oddHeight, {}).code(), HydrocapErrorCode::InvalidArgument);
    EXPECT_FALSE(encoder.isOpen());
}

TEST(HydrocapLibavVideoEncoderTest, RejectsUnknownCodecName)
{
    HydrocapLibavVideoEncoder encoder{"vp8"};
    EXPECT_EQ(encoder.open(g_testFormat, {}).code(), HydrocapErrorCode::NotSupported);
    EXPECT_FALSE(encoder.isOpen());
    EXPECT_FALSE(isSupportedVideoCodec("vp8"));
}

// ── 4. 帧格式与 open 时声明的不一致必须被拒绝 ─────────────────────────
TEST(HydrocapLibavVideoEncoderTest, RejectsFrameWithDifferentFormat)
{
    auto encoder = openEncoder(g_testFormat);
    ASSERT_NE(encoder, nullptr);
    HydrocapCollectingSink sink;

    // 造一帧结构完整、但像素格式不同的视频帧（YUV420P 三平面）
    const media::HydrocapVideoFormat yuvFormat{
        g_testFormat.width, g_testFormat.height, media::HydrocapPixelFormat::Yuv420p, {30, 1}};
    const std::size_t ySize =
        static_cast<std::size_t>(yuvFormat.width) * static_cast<std::size_t>(yuvFormat.height);
    auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(ySize * 3 / 2);
    std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = media::HydrocapPlaneView{buffer->data(), yuvFormat.width};
    planes[1] = media::HydrocapPlaneView{buffer->data() + ySize, yuvFormat.width / 2};
    planes[2] = media::HydrocapPlaneView{buffer->data() + ySize + ySize / 4, yuvFormat.width / 2};
    const media::HydrocapVideoFrame frame{yuvFormat, media::HydrocapMediaTime{0}, buffer, planes, 3};

    const HydrocapStatus status = encoder->encode(frame, sink);
    EXPECT_EQ(status.code(), HydrocapErrorCode::InvalidArgument);
    EXPECT_TRUE(sink.packets.empty());
    EXPECT_TRUE(encoder->isOpen()) << "拒绝一帧不应把编码器关掉";
}

// ── 5. 真码流：编码 → 封装 → 解码回读 ────────────────────────────────
TEST(HydrocapLibavVideoEncoderTest, EncodedStreamIsDecodableAfterMuxing)
{
    HydrocapTempDir dir;
    const fs::path path = dir.file("encoded.mp4");

    port::HydrocapEncoderConfig config;
    config.bitrateKbps = 1200;
    config.zeroLatency = true; // 不要 B 帧：包数应与帧数一一对应，便于断言

    auto encoder = std::make_unique<HydrocapLibavVideoEncoder>("h264");
    const HydrocapStatus opened = encoder->open(g_testFormat, config);
    ASSERT_TRUE(opened.ok()) << std::string(opened.message()) << " backend="
                             << std::string(encoder->backendName());

    mux::HydrocapLibavMuxer muxer;
    port::HydrocapMuxerConfig muxerConfig;
    muxerConfig.path = path;
    ASSERT_TRUE(muxer.open(muxerConfig).ok());
    const HydrocapResult<int> stream = muxer.addStream(encoder->parameters());
    ASSERT_TRUE(stream.ok()) << std::string(stream.status().message());
    ASSERT_TRUE(muxer.writeHeader().ok());

    HydrocapMuxingSink sink{muxer};
    constexpr int frameCount = 10;
    for (int i = 0; i < frameCount; ++i) {
        ASSERT_TRUE(encoder->encode(makeMovingFrame(g_testFormat, i), sink).ok())
            << "第 " << i << " 帧被拒绝";
    }
    ASSERT_TRUE(encoder->flush(sink).ok());
    ASSERT_TRUE(muxer.finalize().ok());

    const HydrocapDecodedFile decoded = decodeFile(path);
    ASSERT_TRUE(decoded.ok);
    ASSERT_EQ(decoded.streamCount, 1);
    EXPECT_EQ(decoded.codecId, AV_CODEC_ID_H264);
    EXPECT_EQ(decoded.declaredWidth, g_testFormat.width);
    EXPECT_EQ(decoded.declaredHeight, g_testFormat.height);
    EXPECT_EQ(decoded.packetCount, frameCount) << "每个输入帧应产出一个包";
    EXPECT_EQ(decoded.decodedFrames, frameCount) << "解码回来的帧数必须与输入一致";
    EXPECT_EQ(decoded.firstFrameWidth, g_testFormat.width);
    EXPECT_EQ(decoded.firstFrameHeight, g_testFormat.height);
    EXPECT_EQ(sink.packets, frameCount);

    // 参数集描述的必须是编码输出，而不是 open() 时的 BGRA 输入。NV12 与 YUV420P
    // 在码流里是同一个采样格式（chroma_format_idc = 1），只差内存排布，两者都算合格。
    const media::HydrocapPixelFormat declared = encoder->parameters().videoFormat.pixelFormat;
    EXPECT_TRUE(declared == media::HydrocapPixelFormat::Yuv420p
                || declared == media::HydrocapPixelFormat::Nv12)
        << "参数集声明的像素格式是 " << std::string(media::toString(declared))
        << "，说明它照抄了输入而不是描述输出";

    // 解码器吐出来的帧格式是这条码流的独立证据：8bit 4:2:0 必然解成 YUV420P。
    EXPECT_EQ(decoded.firstFramePixFmt, AV_PIX_FMT_YUV420P)
        << "解码回来的不是 8bit 4:2:0，说明声明的像素格式与真实码流不符";

    ASSERT_FALSE(decoded.packetPts.empty());
    for (std::size_t i = 1; i < decoded.packetPts.size(); ++i) {
        EXPECT_GE(decoded.packetPts[i], decoded.packetPts[i - 1]) << "pts 必须单调不减";
    }
}

// ── 6. flush 把延迟帧冲出来，并结束本次编码会话 ──────────────────────
TEST(HydrocapLibavVideoEncoderTest, FlushDrainsEverythingAndEndsTheSession)
{
    auto encoder = openEncoder(g_testFormat);
    ASSERT_NE(encoder, nullptr);

    HydrocapCollectingSink sink;
    constexpr int frameCount = 3;
    for (int i = 0; i < frameCount; ++i) {
        ASSERT_TRUE(encoder->encode(makeMovingFrame(g_testFormat, i), sink).ok());
    }
    ASSERT_TRUE(encoder->flush(sink).ok());
    EXPECT_EQ(sink.packets.size(), static_cast<std::size_t>(frameCount))
        << "延迟编码器攒的帧必须在 flush 时全部交出";
    EXPECT_TRUE(encoder->isOpen()) << "flush 不改变打开状态";

    // 重复 flush 是允许的（接口约定可以多次调用）
    ASSERT_TRUE(encoder->flush(sink).ok());

    // 但会话已经结束：继续喂帧要明确报错，而不是静默丢数据
    HydrocapCollectingSink after;
    EXPECT_EQ(encoder->encode(makeMovingFrame(g_testFormat, 3), after).code(),
              HydrocapErrorCode::FailedPrecondition);

    // 分段续录的正确姿势是新开一台编码器，且首帧必须是可独立解码的关键帧
    auto next = openEncoder(g_testFormat);
    ASSERT_NE(next, nullptr);
    HydrocapCollectingSink nextSink;
    ASSERT_TRUE(next->encode(makeMovingFrame(g_testFormat, 0), nextSink).ok());
    ASSERT_TRUE(next->flush(nextSink).ok());
    ASSERT_FALSE(nextSink.packets.empty());
    EXPECT_TRUE(nextSink.packets.front().keyframe()) << "新编码器的首帧必须是 IDR，否则拼接点会花屏";
}

// ── 7. close 幂等，关闭后拒绝工作 ────────────────────────────────────
TEST(HydrocapLibavVideoEncoderTest, CloseIsIdempotentAndRejectsWork)
{
    auto encoder = openEncoder(g_testFormat);
    ASSERT_NE(encoder, nullptr);
    encoder->close();
    EXPECT_FALSE(encoder->isOpen());
    EXPECT_TRUE(encoder->backendName().empty());
    EXPECT_FALSE(encoder->parameters().valid());
    encoder->close(); // 幂等：不崩、不抛

    HydrocapCollectingSink sink;
    EXPECT_EQ(encoder->encode(makeMovingFrame(g_testFormat, 0), sink).code(),
              HydrocapErrorCode::FailedPrecondition);
    EXPECT_EQ(encoder->flush(sink).code(), HydrocapErrorCode::FailedPrecondition);
}

// ── 8. 后端探测：本机至少要有一个可用的 H.264 编码器 ─────────────────
TEST(HydrocapLibavVideoEncoderTest, ReportsUsableBackends)
{
    const std::vector<std::string> backends = availableVideoEncoderBackends("h264");
    EXPECT_FALSE(backends.empty())
        << "本机没有任何可用 H.264 编码器，SPEC 里的 FR-B2 无法满足（检查 FFmpeg 构建）";
    for (const std::string& name : backends) {
        EXPECT_FALSE(name.empty());
    }
    EXPECT_TRUE(availableVideoEncoderBackends("vp8").empty());
}

// ── 9. 工厂：名字不认识就报 NotSupported，认识的给出对应编码器 ──────
TEST(HydrocapLibavEncoderFactoryTest, CreatesEncodersForKnownCodecs)
{
    HydrocapLibavEncoderFactory factory;

    const HydrocapResult<std::unique_ptr<port::IHydrocapVideoEncoder>> video =
        factory.createVideoEncoder("");
    ASSERT_TRUE(video.ok());
    ASSERT_NE(video.value(), nullptr);
    EXPECT_FALSE(video.value()->isOpen());
    EXPECT_EQ(std::string(video.value()->codecId()), "h264");

    EXPECT_EQ(factory.createVideoEncoder("vp8").status().code(), HydrocapErrorCode::NotSupported);

    // 音频编码器已落地（S5-2）：名字对了就该拿到实例，名字不认识才报 NotSupported。
    const HydrocapResult<std::unique_ptr<port::IHydrocapAudioEncoder>> audio =
        factory.createAudioEncoder("aac");
    ASSERT_TRUE(audio.ok()) << std::string(audio.status().message());
    ASSERT_NE(audio.value(), nullptr);
    EXPECT_FALSE(audio.value()->isOpen());
    EXPECT_EQ(std::string(audio.value()->codecId()), "aac");
    EXPECT_EQ(factory.createAudioEncoder("opus").status().code(), HydrocapErrorCode::NotSupported);
}

// ── 10. 探测必须恢复调用方的全局日志级别 ─────────────────────────────
TEST(HydrocapLibavVideoEncoderTest, BackendProbeRestoresAvLogLevel)
{
    const int before = av_log_get_level();
    const std::vector<std::string> backends = availableVideoEncoderBackends("h264");
    EXPECT_FALSE(backends.empty());
    EXPECT_EQ(av_log_get_level(), before)
        << "探测期间可以静默，但结束后必须原样恢复——不能悄悄改掉调用方的全局设置";
}

// ── 11. HEVC：别名与工厂的确定性行为（不依赖本机装没装 hevc 编码器）──
TEST(HydrocapLibavVideoEncoderTest, HevcAliasesAreRecognized)
{
    for (const std::string_view alias : {"hevc", "h265", "hvc1"}) {
        EXPECT_TRUE(isSupportedVideoCodec(alias)) << "别名未识别：" << std::string(alias);
    }

    HydrocapLibavEncoderFactory factory;
    const HydrocapResult<std::unique_ptr<port::IHydrocapVideoEncoder>> hevc =
        factory.createVideoEncoder("h265");
    ASSERT_TRUE(hevc.ok()) << std::string(hevc.status().message());
    ASSERT_NE(hevc.value(), nullptr);
    EXPECT_EQ(std::string(hevc.value()->codecId()), "hevc")
        << "工厂产物必须携带规范化后的标识，而不是调用方写的别名";
    EXPECT_FALSE(hevc.value()->isOpen());
}

// ── 12. HEVC：打不开时要给出完整候选列表，打得开也要如实回报 ─────────
TEST(HydrocapLibavVideoEncoderTest, HevcOpenReportsCandidatesEitherWay)
{
    HydrocapLibavVideoEncoder encoder{"hevc"};
    const HydrocapStatus opened = encoder.open(g_testFormat, {});

    // 本机可能装也可能没装 HEVC 编码器（例如只缺 HEVC Video Extensions 的 hevc_mf），
    // 所以这里不断言某一侧，而是断言两种结果都"说得清楚"。
    if (opened.ok()) {
        EXPECT_FALSE(encoder.backendName().empty());
        EXPECT_EQ(encoder.parameters().codecId, "hevc");
    } else {
        EXPECT_EQ(opened.code(), HydrocapErrorCode::NotSupported);
        EXPECT_NE(std::string(opened.message()).find("tried ["), std::string::npos)
            << "失败信息必须列出尝试过的后端，否则排障无从下手：" << opened.message();
        // 候选表里每个名字都应出现在消息中
        for (const std::string_view name : {"hevc_nvenc", "hevc_qsv", "hevc_amf", "hevc_mf"}) {
            EXPECT_NE(std::string(opened.message()).find(name), std::string::npos)
                << "候选后端缺失：" << std::string(name);
        }
    }
}

// ── 13. 探测口径：能 open 但编不动的后端不算可用 ─────────────────────
TEST(HydrocapLibavVideoEncoderTest, RejectsBackendsThatCannotEncode)
{
    // hevc_mf 在本机就是反例：avcodec_open2 成功，但送第一帧即失败。
    // 之前"只试开不试编"的探测会把它报成可用，等到首帧才炸。
    // 这里用"探测结果必须能被真实 open 复现"来表达这条口径：
    // 报可用的后端，open 必须成功；报不可用的，open 必须是 NotSupported。
    const std::vector<std::string> usable = availableVideoEncoderBackends("hevc");

    HydrocapLibavVideoEncoder encoder{"hevc"};
    const HydrocapStatus opened = encoder.open(g_testFormat, {});

    if (usable.empty()) {
        EXPECT_FALSE(opened.ok()) << "探测说没有可用后端，open 却成功了";
    } else {
        EXPECT_TRUE(opened.ok()) << "探测说 " << usable.front() << " 可用，open 却失败了";
        EXPECT_EQ(std::string(encoder.backendName()), usable.front())
            << "open 选中的后端必须与探测列出的首个候选一致";
    }
}

// ── 14. 缺 pts 的兜底：按"上一包 + 间隔"补，绝不写 0 ──────────────
TEST(HydrocapLibavVideoEncoderTest, PacketPtsFallbackKeepsTheTimelineMonotonic)
{
    // 现有三个后端都没丢过 pts，这条分支端到端不可达，所以策略抽成了纯函数
    // （codec/hydrocappackettiming.h）在这里逐档钉住。逐档的意思是：优先级顺序
    // 写反了也必须红——只断言"最后不是 0"会让错误实现照样通过。
    constexpr std::int64_t interval = 512; // 30fps 在 1/15360 时间基下一格的 tick

    // 1) 编码器给了 pts：原样采用。哪怕它比上一包小也不修正——兜底代码替编码器
    //    "修"时间轴，会把真实的不单调掩盖成一次静默跳帧。
    EXPECT_EQ(resolvePacketPts(std::int64_t{777}, std::int64_t{1024}, interval, std::int64_t{2048}),
              777);

    // 2) 编码器没给、但有上一包：必须用上一包 + 间隔，**不是**输入帧的 pts。
    //    重试/补帧时输入帧 pts 可能与上一包倒挂，用它就会再次触发不单调。
    EXPECT_EQ(resolvePacketPts(std::nullopt, std::int64_t{1024}, interval, std::int64_t{0}),
              1024 + interval);

    // 3) 首包（还没有上一包）：退回输入帧的 pts。分段续录从非零起点开始，
    //    写 0 会把整条时间轴拉回零点。
    EXPECT_EQ(resolvePacketPts(std::nullopt, std::nullopt, interval, std::int64_t{15360}), 15360);

    // 4) 首包且输入帧 pts 恰好是 0：0 是合法时间戳，不是缺失。
    EXPECT_EQ(resolvePacketPts(std::nullopt, std::nullopt, interval, std::int64_t{0}), 0);

    // 5) 三档全缺才允许落到 0（防御性最后一级，正常路径不可达）。
    EXPECT_EQ(resolvePacketPts(std::nullopt, std::nullopt, interval, std::nullopt), 0);

    // 6) 连着补两包必须严格前进：第二包以第一包为"上一包"，间隔要真的累加。
    const std::int64_t first = resolvePacketPts(std::nullopt, std::nullopt, interval, std::int64_t{0});
    const std::int64_t second = resolvePacketPts(std::nullopt, first, interval, std::nullopt);
    EXPECT_GT(second, first);
}

// ── 15. 通用兜底（docs/06 §9 C1）：按 AVCodecID 发现白名单外后端且尊重偏好 ──
TEST(HydrocapLibavVideoEncoderTest, GenericFallbackResolvesRegisteredEncoderAndRespectsPreference)
{
    // 已知编码（h264）在 Auto 下应能通过 avcodec_find_encoder(AV_CODEC_ID_H264) 解析出已注册编码器；
    // 不支持的编码（vp8）与显式相反偏好不会越界返回。
    const std::string_view autoH264 =
        genericVideoEncoderFallback("h264", port::HydrocapEncoderPreference::Auto);
    EXPECT_FALSE(autoH264.empty()) << "FFmpeg 构建应至少注册一个 H.264 编码器作为通用兜底";
    EXPECT_EQ(genericVideoEncoderFallback("", port::HydrocapEncoderPreference::Auto), autoH264);
    EXPECT_TRUE(genericVideoEncoderFallback("vp8", port::HydrocapEncoderPreference::Auto).empty());

    const std::string_view swH264 =
        genericVideoEncoderFallback("h264", port::HydrocapEncoderPreference::Software);
    const std::string_view hwH264 =
        genericVideoEncoderFallback("h264", port::HydrocapEncoderPreference::Hardware);
    // 同一个默认注册编码器要么是软件、要么是硬件，不能同时满足两个互斥偏好。
    EXPECT_FALSE(!swH264.empty() && !hwH264.empty());
    EXPECT_TRUE(swH264 == autoH264 || hwH264 == autoH264);
}

} // namespace hydrocap::codec
