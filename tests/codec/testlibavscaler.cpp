// 缩放处理器的测试。
//
// 三层：
//   1. 纯逻辑——目标尺寸与像素格式的映射、"尺寸相同就直通"；
//   2. 真像素——造一块 BGRA，缩放后逐点检查尺寸/颜色，确认 sws 真的干活了；
//   3. 端到端——缩放后的帧喂给真编码器经封装器落成 mp4，回读的流尺寸必须等于目标尺寸。
//
// 第 3 层是"FR-B2-3 分辨率可配置"能被证实的最小证据：前两层只说明 processor 自己没问题，
// 不说"产物分辨率真的变了"。

#include "codec/hydrocaplibavscaler.h"
#include "codec/hydrocaplibavvideoencoder.h"
#include "mux/hydrocaplibavmuxer.h"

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
#include "hydrocap/media/hydrocapvideoformat.h"
#include "hydrocap/media/hydrocapvideoframe.h"
#include "hydrocap/port/ihydrocapframesink.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace hydrocap::codec {
namespace {

/**
 * @brief 收集处理器输出的 sink。
 */
class CollectingSink final : public port::IHydrocapVideoFrameSink {
public:
    HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
    {
        m_buffers.push_back(frame.buffer());
        m_formats.push_back(frame.format());
        return HydrocapStatus{};
    }

    [[nodiscard]] std::size_t count() const noexcept { return m_buffers.size(); }

    [[nodiscard]] const media::HydrocapVideoFormat& formatAt(std::size_t index) const
    {
        return m_formats.at(index);
    }

    [[nodiscard]] const std::shared_ptr<const media::HydrocapFrameBuffer>& bufferAt(
        std::size_t index) const
    {
        return m_buffers.at(index);
    }

private:
    std::vector<std::shared_ptr<const media::HydrocapFrameBuffer>> m_buffers;
    std::vector<media::HydrocapVideoFormat> m_formats;
};

/**
 * @brief 造一帧纯色 BGRA。
 * @param[in] width  宽。
 * @param[in] height 高。
 * @param[in] bgra   颜色（B/G/R/A 顺序）。
 * @return 帧对象；内存自持有。
 */
media::HydrocapVideoFrame makeSolidFrame(std::int32_t width, std::int32_t height,
                                       std::array<std::uint8_t, 4> bgra)
{
    const std::size_t rowBytes = static_cast<std::size_t>(width) * 4;
    auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(
        rowBytes * static_cast<std::size_t>(height));
    std::uint8_t* pixels = buffer->data();
    for (std::int32_t y = 0; y < height; ++y) {
        for (std::int32_t x = 0; x < width; ++x) {
            std::uint8_t* pixel = pixels + static_cast<std::size_t>(y) * rowBytes
                + static_cast<std::size_t>(x) * 4;
            pixel[0] = bgra[0];
            pixel[1] = bgra[1];
            pixel[2] = bgra[2];
            pixel[3] = bgra[3];
        }
    }

    const media::HydrocapVideoFormat format{width, height, media::HydrocapPixelFormat::Bgra, {30, 1}};
    std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = media::HydrocapPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(rowBytes)};
    return media::HydrocapVideoFrame(format, media::HydrocapMediaTime{0}, buffer, planes, 1,
                                   media::HydrocapMediaTime{33'333'333});
}

/**
 * @brief 取某点的像素（BGRA）。
 */
std::array<std::uint8_t, 4> pixelAt(const media::HydrocapFrameBuffer& buffer, std::int32_t width,
                                    std::int32_t x, std::int32_t y)
{
    const std::size_t rowBytes = static_cast<std::size_t>(width) * 4;
    const std::uint8_t* pixel =
        buffer.data() + static_cast<std::size_t>(y) * rowBytes + static_cast<std::size_t>(x) * 4;
    return {pixel[0], pixel[1], pixel[2], pixel[3]};
}

} // namespace

TEST(LibavScalerTest, OutputFormatOnlyChangesTheSize)
{
    HydrocapLibavScaler scaler(640, 360);
    const media::HydrocapVideoFormat input{1920, 1080, media::HydrocapPixelFormat::Bgra, {30, 1}};

    const media::HydrocapVideoFormat output = scaler.outputFormat(input);
    EXPECT_EQ(output.width, 640);
    EXPECT_EQ(output.height, 360);
    // 像素格式与帧率不该被缩放改掉：下游编码器是按它们打开上下文的。
    EXPECT_EQ(output.pixelFormat, media::HydrocapPixelFormat::Bgra);
    EXPECT_EQ(output.frameRate, input.frameRate);
}

TEST(LibavScalerTest, ShrinkingProducesTheRequestedSizeAndKeepsTheColour)
{
    HydrocapLibavScaler scaler(64, 36);
    CollectingSink sink;

    const media::HydrocapVideoFrame input = makeSolidFrame(192, 108, {0x20, 0x80, 0xF0, 0xFF});
    const HydrocapStatus status = scaler.process(input, sink);
    ASSERT_TRUE(status.ok()) << status.message();

    ASSERT_EQ(sink.count(), 1U);
    EXPECT_EQ(sink.formatAt(0).width, 64);
    EXPECT_EQ(sink.formatAt(0).height, 36);

    // 紧凑排列：每行 64 × 4 字节，总字节数刚好等于 64 × 36 × 4。
    ASSERT_NE(sink.bufferAt(0), nullptr);
    EXPECT_EQ(sink.bufferAt(0)->size(), 64U * 36U * 4U);

    // 纯色缩完还是纯色。允许 ±2 的误差：sws 的双线性插值在边界上会做定点舍入。
    for (const auto coordinate : {std::pair{0, 0}, std::pair{31, 18}, std::pair{63, 35}}) {
        const auto pixel = pixelAt(*sink.bufferAt(0), 64, coordinate.first, coordinate.second);
        EXPECT_NEAR(pixel[0], 0x20, 2);
        EXPECT_NEAR(pixel[1], 0x80, 2);
        EXPECT_NEAR(pixel[2], 0xF0, 2);
        EXPECT_EQ(pixel[3], 0xFF) << "alpha 不该被缩放改掉";
    }
}

TEST(LibavScalerTest, SameSizeIsPassedThroughWithoutCopying)
{
    HydrocapLibavScaler scaler(80, 45);
    CollectingSink sink;

    const media::HydrocapVideoFrame input = makeSolidFrame(80, 45, {1, 2, 3, 4});
    ASSERT_TRUE(scaler.process(input, sink).ok());

    ASSERT_EQ(sink.count(), 1U);
    // 直通：输出缓冲就是输入那一块，没有多复制一份。
    EXPECT_EQ(sink.bufferAt(0).get(), input.buffer().get());
}

TEST(LibavScalerTest, RejectsInvalidTargetAndInvalidFrame)
{
    HydrocapLibavScaler invalid(0, 100);
    CollectingSink sink;
    const media::HydrocapVideoFrame frame = makeSolidFrame(32, 18, {0, 0, 0, 0xFF});
    EXPECT_EQ(invalid.process(frame, sink).code(), HydrocapErrorCode::InvalidArgument);

    HydrocapLibavScaler valid(32, 18);
    const media::HydrocapVideoFrame empty(
        media::HydrocapVideoFormat{32, 18, media::HydrocapPixelFormat::Bgra, {30, 1}},
        media::HydrocapMediaTime{0}, nullptr, {}, 1, media::HydrocapMediaTime{0});
    EXPECT_EQ(valid.process(empty, sink).code(), HydrocapErrorCode::InvalidArgument);
}

TEST(LibavScalerTest, RejectsMultiPlaneAndThreeByteFormats)
{
    // P0-3 的回归：只处理 4 字节单平面格式。
    // Nv12/Yuv420P 是多平面（缺色度目标平面会写出错数据），Rgb24 是 3 字节
    // （按 4 字节算 stride 会让下游整幅错位）。这三种都必须明确拒绝，
    // 而不是"悄悄产出坏数据"。
    HydrocapLibavScaler scaler(64, 36);
    CollectingSink sink;

    for (const auto format : {media::HydrocapPixelFormat::Nv12, media::HydrocapPixelFormat::Yuv420p,
                              media::HydrocapPixelFormat::Rgb24, media::HydrocapPixelFormat::Yuv444p}) {
        // 按该格式的**真实平面数**构造，让帧通过 valid() 检查——不这样做的话
        // 会先命中 "invalid frame" 分支，测不到"格式被拒"这件事本身。
        const media::HydrocapVideoFormat source{128, 72, format, {30, 1}};
        const std::size_t bytes = 128U * 72U * 4U;
        auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(bytes);
        std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
        for (std::size_t i = 0; i < source.planeCount(); ++i) {
            planes[i] = media::HydrocapPlaneView{buffer->data(), 128};
        }
        const media::HydrocapVideoFrame frame(source, media::HydrocapMediaTime{0}, buffer, planes,
                                            source.planeCount(), media::HydrocapMediaTime{0});
        ASSERT_TRUE(frame.valid()) << media::toString(format) << " 的测试帧应当构造合法";

        const HydrocapStatus status = scaler.process(frame, sink);
        EXPECT_EQ(status.code(), HydrocapErrorCode::NotSupported)
            << "格式 " << media::toString(format) << " 应当被拒绝";
    }
    // 一个都不该被真正处理。
    EXPECT_EQ(sink.count(), 0U);
}

TEST(LibavScalerTest, ScaledFramesEncodeToTheTargetResolution)
{
    // 端到端：源尺寸 320×180 → 缩放成 160×90 → 真编码器 → 封装落盘 → 回读容器。
    // 断言容器里那条流的尺寸就是 160×90，而不是"打开编码器时的源尺寸"。
    const std::filesystem::path output =
        std::filesystem::temp_directory_path() / "hydrocap-scaler-test.mp4";
    std::error_code ignored;
    std::filesystem::remove(output, ignored);
    std::filesystem::create_directories(output.parent_path(), ignored);

    HydrocapLibavScaler scaler(160, 90);
    const media::HydrocapVideoFormat source{320, 180, media::HydrocapPixelFormat::Bgra, {30, 1}};

    port::HydrocapMuxerConfig muxerConfig;
    muxerConfig.path = output;
    muxerConfig.container = "mp4";
    muxerConfig.fastStart = false;
    mux::HydrocapLibavMuxer muxer;
    ASSERT_TRUE(muxer.open(muxerConfig).ok());

    HydrocapLibavVideoEncoder encoder;
    // 按**缩放之后**的格式打开：这正是会话层做的事（见 openPipeline 的注释）。
    ASSERT_TRUE(encoder.open(scaler.outputFormat(source), port::HydrocapEncoderConfig{}).ok());

    auto stream = muxer.addStream(encoder.parameters());
    ASSERT_TRUE(stream.ok()) << stream.status().message();
    const int streamIndex = stream.value();
    ASSERT_TRUE(muxer.writeHeader().ok());

    // 编码器的下游：把包改写成本封装器的流索引再写进去。
    struct PacketSink final : public port::IHydrocapPacketSink {
        port::IHydrocapMuxer& targetMuxer;
        int index;
        HydrocapStatus onPacket(const media::HydrocapEncodedPacket& packet) override
        {
            const media::HydrocapEncodedPacket rewritten(packet.kind(), index, packet.buffer(),
                                                       packet.size(), packet.pts(), packet.dts(),
                                                       packet.duration(), packet.keyframe());
            return targetMuxer.writePacket(rewritten);
        }

        PacketSink(port::IHydrocapMuxer& mux, int stream) : targetMuxer(mux), index(stream) {}
    } packets{muxer, streamIndex};

    // 处理器的下游：缩好的帧直接进编码器。两个接口模态不同，中间必须有这一层。
    struct EncodeSink final : public port::IHydrocapVideoFrameSink {
        HydrocapLibavVideoEncoder& targetEncoder;
        port::IHydrocapPacketSink& packets;
        HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
        {
            return targetEncoder.encode(frame, packets);
        }

        EncodeSink(HydrocapLibavVideoEncoder& enc, port::IHydrocapPacketSink& sink)
            : targetEncoder(enc), packets(sink) {}
    } encodeSink{encoder, packets};

    constexpr int g_frameCount = 10;
    const std::size_t rowBytes = 320U * 4U;
    for (int i = 0; i < g_frameCount; ++i) {
        auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(rowBytes * 180U);
        std::memset(buffer->data(), 0x40 + i * 8, buffer->size());
        std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
        planes[0] = media::HydrocapPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(rowBytes)};
        const media::HydrocapVideoFrame frame(
            source, media::HydrocapMediaTime{static_cast<std::int64_t>(i) * 33'333'333}, buffer,
            planes, 1, media::HydrocapMediaTime{33'333'333});
        const HydrocapStatus status = scaler.process(frame, encodeSink);
        ASSERT_TRUE(status.ok()) << "frame " << i << ": " << status.message();
    }
    ASSERT_TRUE(encoder.flush(packets).ok());
    ASSERT_TRUE(muxer.finalize().ok());

    // 回读：容器里那条流的尺寸必须是目标尺寸，而不是源尺寸。
    AVFormatContext* input = nullptr;
    const std::string path = output.string();
    ASSERT_GE(avformat_open_input(&input, path.c_str(), nullptr, nullptr), 0);
    ASSERT_GE(avformat_find_stream_info(input, nullptr), 0);
    ASSERT_GE(input->nb_streams, 1U);
    EXPECT_EQ(input->streams[0]->codecpar->width, 160);
    EXPECT_EQ(input->streams[0]->codecpar->height, 90);
    avformat_close_input(&input);

    std::filesystem::remove(output, ignored);
}


} // namespace hydrocap::codec
