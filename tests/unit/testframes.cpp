#include "wpsrec/media/wpsrecaudioframe.h"
#include "wpsrec/media/wpsrecencodedpacket.h"
#include "wpsrec/media/wpsrecvideoframe.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <memory>

namespace wpsrec::media {
namespace {

WpsRecVideoFrame makeVideoFrame(WpsRecVideoFormat format, WpsRecMediaTime pts)
{
    const auto stride = static_cast<std::size_t>(format.width) * 4U;
    auto buffer = WpsRecFrameBuffer::allocate(stride * static_cast<std::size_t>(format.height));
    std::memset(buffer->data(), 0x7F, buffer->size());

    std::array<WpsRecPlaneView, g_maxVideoPlanes> planes{};
    planes[0] = WpsRecPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(stride)};
    return WpsRecVideoFrame(format, pts, buffer, planes, 1, frameInterval(format.frameRate));
}

WpsRecAudioFrame makeAudioFrame(WpsRecAudioFormat format, std::int64_t frames,
                                  WpsRecMediaTime pts)
{
    auto buffer = WpsRecFrameBuffer::allocate(static_cast<std::size_t>(frames)
                                              * format.bytesPerFrame());
    return WpsRecAudioFrame(format, pts, buffer, frames);
}

TEST(VideoFrameTest, CarriesFormatTimestampAndPlanes)
{
    const WpsRecVideoFormat format{640, 480, WpsRecPixelFormat::Bgra, {30, 1}};
    const auto frame = makeVideoFrame(format, WpsRecMediaTime{33'000'000});

    ASSERT_TRUE(frame.valid());
    EXPECT_EQ(frame.format().width, 640);
    EXPECT_EQ(frame.pts(), WpsRecMediaTime{33'000'000});
    ASSERT_EQ(frame.planes().size(), 1U);
    EXPECT_EQ(frame.planes()[0].stride, 640 * 4);
    EXPECT_NE(frame.planes()[0].data, nullptr);
}

TEST(VideoFrameTest, RejectsPlaneCountMismatch)
{
    const WpsRecVideoFormat format{640, 480, WpsRecPixelFormat::Yuv420p, {30, 1}}; // 需要 3 个平面
    auto buffer = WpsRecFrameBuffer::allocate(1024);
    std::array<WpsRecPlaneView, g_maxVideoPlanes> planes{};
    planes[0] = WpsRecPlaneView{buffer->data(), 640};

    const WpsRecVideoFrame frame(format, WpsRecMediaTime{0}, buffer, planes, 1);
    EXPECT_FALSE(frame.valid());
}

TEST(VideoFrameTest, FrameKeepsBufferAliveAfterProducerReleasesIt)
{
    const WpsRecVideoFormat format{320, 240, WpsRecPixelFormat::Bgra, {30, 1}};
    auto frame = std::make_shared<WpsRecVideoFrame>(makeVideoFrame(format, WpsRecMediaTime{0}));

    // 关键契约：帧是"自持有"的，copy 一份给下游后，生产者可以直接释放自己的引用。
    const WpsRecVideoFrame copy = *frame;
    frame.reset();

    const auto bytes = copy.buffer();
    ASSERT_NE(bytes, nullptr);
    EXPECT_EQ(bytes->data()[0], 0x7F);
    EXPECT_GE(bytes.use_count(), 1);
}

TEST(AudioFrameTest, ByteSizeAndDurationFromSamples)
{
    const WpsRecAudioFormat format{48000, 2, WpsRecSampleFormat::S16,
                                   WpsRecChannelLayout::Stereo};
    const auto frame = makeAudioFrame(format, 480, WpsRecMediaTime{0});

    ASSERT_TRUE(frame.valid());
    EXPECT_EQ(frame.frameCount(), 480);
    EXPECT_EQ(frame.byteSize(), 480U * 4U);
    EXPECT_EQ(frame.durationFromSamples(), WpsRecMediaTime{10'000'000}); // 480/48000 = 10ms
}

TEST(AudioFrameTest, RejectsBufferTooSmall)
{
    const WpsRecAudioFormat format{48000, 2, WpsRecSampleFormat::S16,
                                   WpsRecChannelLayout::Stereo};
    auto buffer = WpsRecFrameBuffer::allocate(16); // 只够 4 个采样帧
    const WpsRecAudioFrame frame(format, WpsRecMediaTime{0}, buffer, 100);
    EXPECT_FALSE(frame.valid());
}

TEST(EncodedPacketTest, BytesViewRespectsUsedSize)
{
    auto buffer = WpsRecFrameBuffer::allocate(64);
    std::memset(buffer->data(), 0x11, buffer->size());

    const WpsRecEncodedPacket packet(WpsRecMediaKind::Video, 0, buffer, 32, WpsRecMediaTime{10},
                                     WpsRecMediaTime{10}, WpsRecMediaTime{33}, true);

    ASSERT_TRUE(packet.valid());
    EXPECT_EQ(packet.bytes().size(), 32U);
    EXPECT_TRUE(packet.keyframe());
    EXPECT_EQ(packet.kind(), WpsRecMediaKind::Video);
}

TEST(EncodedPacketTest, RejectsDtsAfterPts)
{
    auto buffer = WpsRecFrameBuffer::allocate(8);
    const WpsRecEncodedPacket packet(WpsRecMediaKind::Video, 0, buffer, 8, WpsRecMediaTime{0},
                                     WpsRecMediaTime{10}, WpsRecMediaTime{33}, true);
    EXPECT_FALSE(packet.valid());
}

// 抓屏这类"整帧覆写"的路径用未初始化分配：省掉一次大块清零，但也意味着
// 分配出来的内容不可预期。这里只钉住契约（非空、长度正确、可整块写），
// 不假设内容为 0——那正是它与 allocate() 的区别。
TEST(FrameBufferTest, UninitializedAllocationIsWritableAndSized)
{
    constexpr std::size_t bytes = 1920U * 1080U * 4U;
    auto buffer = WpsRecFrameBuffer::allocateUninitialized(bytes);

    ASSERT_NE(buffer, nullptr);
    EXPECT_EQ(buffer->size(), bytes);
    ASSERT_NE(buffer->data(), nullptr);

    std::memset(buffer->data(), 0xAB, buffer->size());
    EXPECT_EQ(buffer->data()[0], 0xAB);
    EXPECT_EQ(buffer->data()[bytes - 1], 0xAB);
}

TEST(FrameBufferTest, DefaultAllocationIsZeroFilled)
{
    auto buffer = WpsRecFrameBuffer::allocate(64);
    ASSERT_NE(buffer, nullptr);
    for (std::size_t index = 0; index < buffer->size(); ++index) {
        EXPECT_EQ(buffer->data()[index], 0) << "默认分配必须清零，便于定位没写到的区域";
    }
}

} // namespace
} // namespace wpsrec::media
