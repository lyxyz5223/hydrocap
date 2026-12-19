// 流水线装配测试：只用抽象接口把"采集 → 编码 → 封装"拼起来。
//
// 这个测试的价值不在覆盖率，而在于它证明了：
//   1) 三个模块之间没有任何直接依赖，只有 IHydrocapVideoFrameSink / IHydrocapPacketSink 两个接缝；
//   2) 谁都不需要读别人的实现就能正确装配（这正是需求里那句"不能出现调用方必须阅读
//      内部逻辑"的可执行证明）；
//   3) 失败能沿链路原样上报，而不是被吞掉或变成崩溃。

#include "fake/fakeencoders.h"
#include "fake/fakemuxer.h"
#include "fake/fakesinks.h"
#include "fake/fakesources.h"

#include <gtest/gtest.h>

#include <vector>

namespace hydrocap {
namespace {

using media::HydrocapAudioFormat;
using media::HydrocapChannelLayout;
using media::HydrocapMediaTime;
using media::HydrocapPixelFormat;
using media::HydrocapSampleFormat;
using media::HydrocapVideoFormat;

constexpr HydrocapVideoFormat kVideoFormat{1280, 720, HydrocapPixelFormat::Bgra, {30, 1}};

/**
 * @brief 一台装配好的"录制机"：封装器就绪，视频/音频两路编码器已打开。
 */
struct Rig {
    test::HydrocapFakeMuxer muxer;
    test::HydrocapFakeVideoEncoder videoEncoder;
    test::HydrocapFakeAudioEncoder audioEncoder;
    int videoStream{-1};
    int audioStream{-1};
};

TEST(PipelineFlowTest, VideoFramesReachMuxerInOrder)
{
    Rig rig;
    ASSERT_TRUE(
        rig.muxer
            .open(port::HydrocapMuxerConfig{std::filesystem::temp_directory_path() / "fake.mp4",
                                          "mp4", true, false})
            .ok());
    ASSERT_TRUE(rig.videoEncoder.open(kVideoFormat, port::HydrocapEncoderConfig{}).ok());

    auto stream = rig.muxer.addStream(rig.videoEncoder.parameters());
    ASSERT_TRUE(stream.ok());
    rig.videoStream = stream.value();
    ASSERT_TRUE(rig.muxer.writeHeader().ok());

    test::HydrocapPacketToMuxerSink packets{rig.muxer};
    test::HydrocapVideoEncodeStage stage{rig.videoEncoder, packets};

    test::HydrocapFakeVideoSource source{kVideoFormat};
    ASSERT_TRUE(source.start(stage).ok());

    const std::vector<HydrocapMediaTime> pts{HydrocapMediaTime{0}, HydrocapMediaTime{33'000'000},
                                           HydrocapMediaTime{66'000'000}};
    for (const auto t : pts) {
        ASSERT_TRUE(source.emitFrame(t).ok());
    }
    ASSERT_TRUE(source.stop().ok());

    ASSERT_TRUE(rig.videoEncoder.flush(packets).ok());
    rig.videoEncoder.close();
    ASSERT_TRUE(rig.muxer.finalize().ok());

    const auto& received = rig.muxer.packets();
    ASSERT_EQ(received.size(), pts.size());
    for (std::size_t i = 0; i < pts.size(); ++i) {
        EXPECT_EQ(received[i].pts(), pts[i]);
        EXPECT_EQ(received[i].streamIndex(), rig.videoStream);
        EXPECT_EQ(received[i].kind(), media::HydrocapMediaKind::Video);
        EXPECT_TRUE(received[i].valid());
    }
    EXPECT_TRUE(rig.muxer.finalized());
}

TEST(PipelineFlowTest, AudioPathIsIndependentFromVideoPath)
{
    Rig rig;
    ASSERT_TRUE(
        rig.muxer.open(port::HydrocapMuxerConfig{std::filesystem::temp_directory_path() / "fake.mp4"})
            .ok());

    const HydrocapAudioFormat audioFormat{48000, 2, HydrocapSampleFormat::F32,
                                         HydrocapChannelLayout::Stereo};
    ASSERT_TRUE(rig.videoEncoder.open(kVideoFormat, port::HydrocapEncoderConfig{}).ok());
    ASSERT_TRUE(rig.audioEncoder.open(audioFormat, port::HydrocapEncoderConfig{}).ok());

    auto v = rig.muxer.addStream(rig.videoEncoder.parameters());
    auto a = rig.muxer.addStream(rig.audioEncoder.parameters());
    ASSERT_TRUE(v.ok());
    ASSERT_TRUE(a.ok());
    ASSERT_TRUE(rig.muxer.writeHeader().ok());

    test::HydrocapPacketToMuxerSink packets{rig.muxer};
    test::HydrocapVideoEncodeStage videoStage{rig.videoEncoder, packets};
    test::HydrocapAudioEncodeStage audioStage{rig.audioEncoder, packets};

    test::HydrocapFakeVideoSource videoSource{kVideoFormat};
    test::HydrocapFakeAudioSource audioSource{audioFormat};
    // 这条用例手工拼链，没有会话的预热逻辑；关掉"start 自动出一块"才能精确控制包数。
    audioSource.setEmitOnStart(false);
    ASSERT_TRUE(videoSource.start(videoStage).ok());
    ASSERT_TRUE(audioSource.start(audioStage).ok());

    ASSERT_TRUE(videoSource.emitFrame(HydrocapMediaTime{0}).ok());
    ASSERT_TRUE(audioSource.emitFrames(480, HydrocapMediaTime{0}).ok());
    ASSERT_TRUE(audioSource.emitFrames(480, HydrocapMediaTime{10'000'000}).ok());

    ASSERT_TRUE(rig.muxer.finalize().ok());

    ASSERT_EQ(rig.muxer.streams().size(), 2U);
    EXPECT_EQ(rig.muxer.streams()[0].kind, media::HydrocapMediaKind::Video);
    EXPECT_EQ(rig.muxer.streams()[1].kind, media::HydrocapMediaKind::Audio);
    EXPECT_EQ(rig.muxer.packets().size(), 3U);
}

TEST(PipelineFlowTest, SourceRejectsDoubleStart)
{
    test::HydrocapFakeVideoSource source{kVideoFormat};
    test::HydrocapFakeVideoEncoder encoder;
    test::HydrocapFakeMuxer muxer;
    ASSERT_TRUE(
        muxer.open(port::HydrocapMuxerConfig{std::filesystem::temp_directory_path() / "fake.mp4"})
            .ok());
    ASSERT_TRUE(encoder.open(kVideoFormat, port::HydrocapEncoderConfig{}).ok());
    ASSERT_TRUE(muxer.addStream(encoder.parameters()).ok());
    ASSERT_TRUE(muxer.writeHeader().ok());

    test::HydrocapPacketToMuxerSink packets{muxer};
    test::HydrocapVideoEncodeStage stage{encoder, packets};

    ASSERT_TRUE(source.start(stage).ok());
    const HydrocapStatus second = source.start(stage);
    EXPECT_EQ(second.code(), HydrocapErrorCode::FailedPrecondition);
}

TEST(PipelineFlowTest, MuxFailurePropagatesBackToProducer)
{
    Rig rig;
    ASSERT_TRUE(
        rig.muxer.open(port::HydrocapMuxerConfig{std::filesystem::temp_directory_path() / "fake.mp4"})
            .ok());
    ASSERT_TRUE(rig.videoEncoder.open(kVideoFormat, port::HydrocapEncoderConfig{}).ok());
    ASSERT_TRUE(rig.muxer.addStream(rig.videoEncoder.parameters()).ok());
    ASSERT_TRUE(rig.muxer.writeHeader().ok());

    test::HydrocapPacketToMuxerSink packets{rig.muxer};
    test::HydrocapVideoEncodeStage stage{rig.videoEncoder, packets};
    test::HydrocapFakeVideoSource source{kVideoFormat};
    ASSERT_TRUE(source.start(stage).ok());

    rig.muxer.failOnWrite(true);
    const HydrocapStatus status = source.emitFrame(HydrocapMediaTime{0});

    EXPECT_FALSE(status.ok());
    // 封装层的错误原样穿到采集端，不丢、不转义
    EXPECT_EQ(status.code(), HydrocapErrorCode::MuxFailed);
    EXPECT_TRUE(rig.muxer.packets().empty());
}

TEST(PipelineFlowTest, EncoderRejectsFrameBeforeOpen)
{
    test::HydrocapFakeVideoEncoder encoder;
    test::HydrocapFakeMuxer muxer;
    test::HydrocapPacketToMuxerSink packets{muxer};

    test::HydrocapFakeVideoSource source{kVideoFormat};
    test::HydrocapVideoEncodeStage stage{encoder, packets};
    ASSERT_TRUE(source.start(stage).ok());

    const HydrocapStatus status = source.emitFrame(HydrocapMediaTime{0});
    EXPECT_EQ(status.code(), HydrocapErrorCode::FailedPrecondition);
}

} // namespace
} // namespace hydrocap
