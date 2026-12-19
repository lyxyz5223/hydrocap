#include "hydrocap/config/hydrocaprecordingconfig.h"
#include "hydrocap/media/hydrocapaudioformat.h"
#include "hydrocap/media/hydrocapcodecparameters.h"
#include "hydrocap/media/hydrocapvideoformat.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

namespace hydrocap {
namespace {

using media::HydrocapAudioFormat;
using media::HydrocapPixelFormat;
using media::HydrocapSampleFormat;
using media::HydrocapVideoFormat;

TEST(VideoFormatTest, PlaneCountMatchesPixelFormat)
{
    HydrocapVideoFormat format{1920, 1080, HydrocapPixelFormat::Bgra, {30, 1}};
    EXPECT_EQ(format.planeCount(), 1U);
    EXPECT_TRUE(format.hasAlpha());

    format.pixelFormat = HydrocapPixelFormat::Nv12;
    EXPECT_EQ(format.planeCount(), 2U);
    EXPECT_FALSE(format.hasAlpha());

    format.pixelFormat = HydrocapPixelFormat::Yuv420p;
    EXPECT_EQ(format.planeCount(), 3U);

    format.pixelFormat = HydrocapPixelFormat::Yuv444p;
    EXPECT_EQ(format.planeCount(), 3U);
}

TEST(VideoFormatTest, ValidityRejectsDegenerateValues)
{
    EXPECT_TRUE((HydrocapVideoFormat{1920, 1080, HydrocapPixelFormat::Bgra, {30, 1}}.valid()));
    EXPECT_FALSE((HydrocapVideoFormat{0, 1080, HydrocapPixelFormat::Bgra, {30, 1}}.valid()));
    EXPECT_FALSE((HydrocapVideoFormat{1920, 0, HydrocapPixelFormat::Bgra, {30, 1}}.valid()));
    EXPECT_FALSE((HydrocapVideoFormat{1920, 1080, HydrocapPixelFormat::Bgra, {0, 1}}.valid()));
    EXPECT_TRUE((HydrocapVideoFormat{1920, 1080, HydrocapPixelFormat::Bgra, {30000, 1001}}.valid()));
}

TEST(VideoFormatTest, EvenDimensionHelper)
{
    EXPECT_TRUE((isEvenDimension(HydrocapVideoFormat{1920, 1080, HydrocapPixelFormat::Bgra, {30, 1}})));
    EXPECT_FALSE((isEvenDimension(HydrocapVideoFormat{1921, 1080, HydrocapPixelFormat::Bgra, {30, 1}})));
}

TEST(AudioFormatTest, ByteAccounting)
{
    HydrocapAudioFormat format{48000, 2, HydrocapSampleFormat::S16, media::HydrocapChannelLayout::Stereo};
    EXPECT_EQ(format.bytesPerSample(), 2U);
    EXPECT_EQ(format.bytesPerFrame(), 4U);
    EXPECT_TRUE(format.valid());

    format.sampleFormat = HydrocapSampleFormat::F32;
    EXPECT_EQ(format.bytesPerSample(), 4U);
    EXPECT_EQ(format.bytesPerFrame(), 8U);

    format.sampleFormat = HydrocapSampleFormat::S24;
    EXPECT_EQ(format.bytesPerSample(), 3U);
}

TEST(AudioFormatTest, RejectsInvalidChannelCount)
{
    HydrocapAudioFormat format{48000, 0, HydrocapSampleFormat::S16, media::HydrocapChannelLayout::Mono};
    EXPECT_FALSE(format.valid());

    format.channels = 2;
    format.sampleRate = 0;
    EXPECT_FALSE(format.valid());
}

TEST(ChannelLayoutTest, ChannelCountMapping)
{
    EXPECT_EQ(media::channelCount(media::HydrocapChannelLayout::Mono), 1);
    EXPECT_EQ(media::channelCount(media::HydrocapChannelLayout::Stereo), 2);
    EXPECT_EQ(media::channelCount(media::HydrocapChannelLayout::Surround51), 6);
    EXPECT_EQ(media::channelCount(media::HydrocapChannelLayout::Surround71), 8);
}

TEST(CodecParametersTest, ValidityDependsOnModality)
{
    media::HydrocapCodecParameters video;
    video.kind = media::HydrocapMediaKind::Video;
    video.codecId = "h264";
    video.videoFormat = HydrocapVideoFormat{1920, 1080, HydrocapPixelFormat::Yuv420p, {30, 1}};
    video.timebase = media::g_millisecondTimebase;
    EXPECT_TRUE(video.valid());

    video.codecId.clear();
    EXPECT_FALSE(video.valid());

    media::HydrocapCodecParameters audio;
    audio.kind = media::HydrocapMediaKind::Audio;
    audio.codecId = "aac";
    audio.audioFormat = HydrocapAudioFormat{48000, 2, HydrocapSampleFormat::F32,
                                           media::HydrocapChannelLayout::Stereo};
    audio.timebase = media::g_millisecondTimebase;
    EXPECT_TRUE(audio.valid());

    audio.audioFormat.sampleRate = 0;
    EXPECT_FALSE(audio.valid());
}

TEST(RecordingConfigTest, AcceptsMinimalValidConfig)
{
    config::HydrocapRecordingConfig cfg;
    cfg.output.directory = std::filesystem::temp_directory_path();
    cfg.video.format = HydrocapVideoFormat{1920, 1080, HydrocapPixelFormat::Bgra, {30, 1}};

    std::string reason;
    EXPECT_TRUE(config::validate(cfg, &reason)) << reason;
}

TEST(RecordingConfigTest, RejectsNoTrack)
{
    config::HydrocapRecordingConfig cfg;
    cfg.output.directory = std::filesystem::temp_directory_path();
    cfg.video.enabled = false;
    cfg.audio.enabled = false;

    std::string reason;
    EXPECT_FALSE(config::validate(cfg, &reason));
    EXPECT_FALSE(reason.empty());
}

TEST(RecordingConfigTest, RejectsEmptyOutputDirectory)
{
    config::HydrocapRecordingConfig cfg;
    std::string reason;
    EXPECT_FALSE(config::validate(cfg, &reason));
    EXPECT_NE(reason.find("目录"), std::string::npos);
}

TEST(RecordingConfigTest, RejectsUnsupportedContainer)
{
    config::HydrocapRecordingConfig cfg;
    cfg.output.directory = std::filesystem::temp_directory_path();
    // 原来填 "avi"；avi 现在已支持，换一个真正不认识的名字当反例。
    cfg.output.container = "3gp";

    std::string reason;
    EXPECT_FALSE(config::validate(cfg, &reason));
    EXPECT_NE(reason.find("mp4"), std::string::npos);
}

TEST(RecordingConfigTest, RejectsInvalidRegionAndVolume)
{
    config::HydrocapRecordingConfig cfg;
    cfg.output.directory = std::filesystem::temp_directory_path();

    cfg.video.regionEnabled = true;
    cfg.video.regionWidth = 0;
    EXPECT_FALSE(config::validate(cfg));

    cfg.video.regionEnabled = false;
    cfg.audio.volume = 3.0;
    EXPECT_FALSE(config::validate(cfg));
}

TEST(RecordingConfigTest, AudioOnlyIsAllowed)
{
    config::HydrocapRecordingConfig cfg;
    cfg.output.directory = std::filesystem::temp_directory_path();
    cfg.video.enabled = false;
    cfg.audio.enabled = true;
    cfg.output.container = "mkv";

    EXPECT_TRUE(config::validate(cfg));
}

} // namespace
} // namespace hydrocap
