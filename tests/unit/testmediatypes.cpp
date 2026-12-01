#include "wpsrec/config/wpsrecrecordingconfig.h"
#include "wpsrec/media/wpsrecaudioformat.h"
#include "wpsrec/media/wpsreccodecparameters.h"
#include "wpsrec/media/wpsrecvideoformat.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

namespace wpsrec {
namespace {

using media::WpsRecAudioFormat;
using media::WpsRecPixelFormat;
using media::WpsRecSampleFormat;
using media::WpsRecVideoFormat;

TEST(VideoFormatTest, PlaneCountMatchesPixelFormat)
{
    WpsRecVideoFormat format{1920, 1080, WpsRecPixelFormat::Bgra, {30, 1}};
    EXPECT_EQ(format.planeCount(), 1U);
    EXPECT_TRUE(format.hasAlpha());

    format.pixelFormat = WpsRecPixelFormat::Nv12;
    EXPECT_EQ(format.planeCount(), 2U);
    EXPECT_FALSE(format.hasAlpha());

    format.pixelFormat = WpsRecPixelFormat::Yuv420p;
    EXPECT_EQ(format.planeCount(), 3U);

    format.pixelFormat = WpsRecPixelFormat::Yuv444p;
    EXPECT_EQ(format.planeCount(), 3U);
}

TEST(VideoFormatTest, ValidityRejectsDegenerateValues)
{
    EXPECT_TRUE((WpsRecVideoFormat{1920, 1080, WpsRecPixelFormat::Bgra, {30, 1}}.valid()));
    EXPECT_FALSE((WpsRecVideoFormat{0, 1080, WpsRecPixelFormat::Bgra, {30, 1}}.valid()));
    EXPECT_FALSE((WpsRecVideoFormat{1920, 0, WpsRecPixelFormat::Bgra, {30, 1}}.valid()));
    EXPECT_FALSE((WpsRecVideoFormat{1920, 1080, WpsRecPixelFormat::Bgra, {0, 1}}.valid()));
    EXPECT_TRUE((WpsRecVideoFormat{1920, 1080, WpsRecPixelFormat::Bgra, {30000, 1001}}.valid()));
}

TEST(VideoFormatTest, EvenDimensionHelper)
{
    EXPECT_TRUE((isEvenDimension(WpsRecVideoFormat{1920, 1080, WpsRecPixelFormat::Bgra, {30, 1}})));
    EXPECT_FALSE((isEvenDimension(WpsRecVideoFormat{1921, 1080, WpsRecPixelFormat::Bgra, {30, 1}})));
}

TEST(AudioFormatTest, ByteAccounting)
{
    WpsRecAudioFormat format{48000, 2, WpsRecSampleFormat::S16, media::WpsRecChannelLayout::Stereo};
    EXPECT_EQ(format.bytesPerSample(), 2U);
    EXPECT_EQ(format.bytesPerFrame(), 4U);
    EXPECT_TRUE(format.valid());

    format.sampleFormat = WpsRecSampleFormat::F32;
    EXPECT_EQ(format.bytesPerSample(), 4U);
    EXPECT_EQ(format.bytesPerFrame(), 8U);

    format.sampleFormat = WpsRecSampleFormat::S24;
    EXPECT_EQ(format.bytesPerSample(), 3U);
}

TEST(AudioFormatTest, RejectsInvalidChannelCount)
{
    WpsRecAudioFormat format{48000, 0, WpsRecSampleFormat::S16, media::WpsRecChannelLayout::Mono};
    EXPECT_FALSE(format.valid());

    format.channels = 2;
    format.sampleRate = 0;
    EXPECT_FALSE(format.valid());
}

TEST(ChannelLayoutTest, ChannelCountMapping)
{
    EXPECT_EQ(media::channelCount(media::WpsRecChannelLayout::Mono), 1);
    EXPECT_EQ(media::channelCount(media::WpsRecChannelLayout::Stereo), 2);
    EXPECT_EQ(media::channelCount(media::WpsRecChannelLayout::Surround51), 6);
    EXPECT_EQ(media::channelCount(media::WpsRecChannelLayout::Surround71), 8);
}

TEST(CodecParametersTest, ValidityDependsOnModality)
{
    media::WpsRecCodecParameters video;
    video.kind = media::WpsRecMediaKind::Video;
    video.codecId = "h264";
    video.videoFormat = WpsRecVideoFormat{1920, 1080, WpsRecPixelFormat::Yuv420p, {30, 1}};
    video.timebase = media::g_millisecondTimebase;
    EXPECT_TRUE(video.valid());

    video.codecId.clear();
    EXPECT_FALSE(video.valid());

    media::WpsRecCodecParameters audio;
    audio.kind = media::WpsRecMediaKind::Audio;
    audio.codecId = "aac";
    audio.audioFormat = WpsRecAudioFormat{48000, 2, WpsRecSampleFormat::F32,
                                           media::WpsRecChannelLayout::Stereo};
    audio.timebase = media::g_millisecondTimebase;
    EXPECT_TRUE(audio.valid());

    audio.audioFormat.sampleRate = 0;
    EXPECT_FALSE(audio.valid());
}

TEST(RecordingConfigTest, AcceptsMinimalValidConfig)
{
    config::WpsRecRecordingConfig cfg;
    cfg.output.directory = std::filesystem::temp_directory_path();
    cfg.video.format = WpsRecVideoFormat{1920, 1080, WpsRecPixelFormat::Bgra, {30, 1}};

    std::string reason;
    EXPECT_TRUE(config::validate(cfg, &reason)) << reason;
}

TEST(RecordingConfigTest, RejectsNoTrack)
{
    config::WpsRecRecordingConfig cfg;
    cfg.output.directory = std::filesystem::temp_directory_path();
    cfg.video.enabled = false;
    cfg.audio.enabled = false;

    std::string reason;
    EXPECT_FALSE(config::validate(cfg, &reason));
    EXPECT_FALSE(reason.empty());
}

TEST(RecordingConfigTest, RejectsEmptyOutputDirectory)
{
    config::WpsRecRecordingConfig cfg;
    std::string reason;
    EXPECT_FALSE(config::validate(cfg, &reason));
    EXPECT_NE(reason.find("目录"), std::string::npos);
}

TEST(RecordingConfigTest, RejectsUnsupportedContainer)
{
    config::WpsRecRecordingConfig cfg;
    cfg.output.directory = std::filesystem::temp_directory_path();
    // 原来填 "avi"；avi 现在已支持，换一个真正不认识的名字当反例。
    cfg.output.container = "3gp";

    std::string reason;
    EXPECT_FALSE(config::validate(cfg, &reason));
    EXPECT_NE(reason.find("mp4"), std::string::npos);
}

TEST(RecordingConfigTest, RejectsInvalidRegionAndVolume)
{
    config::WpsRecRecordingConfig cfg;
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
    config::WpsRecRecordingConfig cfg;
    cfg.output.directory = std::filesystem::temp_directory_path();
    cfg.video.enabled = false;
    cfg.audio.enabled = true;
    cfg.output.container = "mkv";

    EXPECT_TRUE(config::validate(cfg));
}

} // namespace
} // namespace wpsrec
