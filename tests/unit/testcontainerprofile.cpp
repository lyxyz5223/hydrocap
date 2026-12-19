/**
 * @file testcontainerprofile.cpp
 * @brief 容器能力表、扩展名解析、抓取方式解析的单元测试。
 */

#include "hydrocap/config/hydrocaprecordingconfig.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <set>
#include <string>

namespace hydrocap::config {
namespace {

TEST(ContainerProfileTest, TableIsWellFormed)
{
    std::set<std::string> names;
    std::set<std::string> extensions;
    for (const HydrocapContainerProfile* const* item = allContainers(); *item != nullptr; ++item) {
        const HydrocapContainerProfile& profile = **item;
        // 名字与扩展名都不能重复：重复说明有两行在抢同一个入口。
        EXPECT_TRUE(names.insert(profile.name).second) << "重复的容器名：" << profile.name;
        EXPECT_TRUE(extensions.insert(profile.extension).second)
            << "重复的扩展名：" << profile.extension;
        ASSERT_NE(profile.extension, nullptr);
        EXPECT_EQ(profile.extension[0], '.') << profile.name;
        // 至少要能存点什么。
        EXPECT_TRUE(profile.acceptsVideo || profile.acceptsAudio) << profile.name;
        if (profile.acceptsVideo) {
            ASSERT_NE(profile.videoCodecs, nullptr) << profile.name;
            EXPECT_NE(profile.videoCodecs[0], nullptr) << profile.name << " 没有任何视频编码";
        }
        if (profile.acceptsAudio) {
            ASSERT_NE(profile.audioCodecs, nullptr) << profile.name;
            EXPECT_NE(profile.audioCodecs[0], nullptr) << profile.name << " 没有任何音频编码";
        }
    }
}

TEST(ContainerProfileTest, FindContainerMatchesTable)
{
    for (const HydrocapContainerProfile* const* item = allContainers(); *item != nullptr; ++item) {
        EXPECT_EQ(findContainer((*item)->name), *item);
    }
    EXPECT_EQ(findContainer("3gp"), nullptr);
    EXPECT_EQ(findContainer(""), nullptr);
}

TEST(ContainerProfileTest, ExtensionLookupIsCaseInsensitive)
{
    EXPECT_EQ(containerFromExtension(".MP4"), "mp4");
    EXPECT_EQ(containerFromExtension(".Mkv"), "mkv");
    EXPECT_EQ(containerFromExtension(".WAV"), "wav");
    // 不带点、未知、空串都返回空。
    EXPECT_TRUE(containerFromExtension("mp4").empty());
    EXPECT_TRUE(containerFromExtension(".3gp").empty());
    EXPECT_TRUE(containerFromExtension("").empty());
}

TEST(ContainerProfileTest, WavHasNoVideoStream)
{
    const auto* wav = findContainer("wav");
    ASSERT_NE(wav, nullptr);
    EXPECT_FALSE(wav->acceptsVideo);
    EXPECT_TRUE(wav->acceptsAudio);
    EXPECT_FALSE(containerAcceptsVideoCodec(*wav, "h264"));
    EXPECT_TRUE(containerAcceptsAudioCodec(*wav, "pcm_s16le"));
    EXPECT_FALSE(containerAcceptsAudioCodec(*wav, "aac"));
}

TEST(ContainerProfileTest, AviRejectsAac)
{
    // AVI 的音频流头里没有 AudioSpecificConfig 的位置，装不了 AAC。
    // 这是本表存在的核心理由之一，单独钉一条。
    const auto* avi = findContainer("avi");
    ASSERT_NE(avi, nullptr);
    EXPECT_FALSE(containerAcceptsAudioCodec(*avi, "aac"));
    EXPECT_TRUE(containerAcceptsAudioCodec(*avi, "mp3"));
    EXPECT_TRUE(containerAcceptsVideoCodec(*avi, "h264"));
}

TEST(ContainerProfileTest, ResolveAudioCodecKeepsSupportedChoice)
{
    const auto* mp4 = findContainer("mp4");
    ASSERT_NE(mp4, nullptr);
    std::string rejected;
    EXPECT_EQ(resolveAudioCodecForContainer(*mp4, "aac", rejected), "aac");
    EXPECT_TRUE(rejected.empty());
    EXPECT_EQ(resolveAudioCodecForContainer(*mp4, "", rejected), mp4->audioCodecs[0]);
    EXPECT_TRUE(rejected.empty());
}

TEST(ContainerProfileTest, ResolveAudioCodecSubstitutesUnsupported)
{
    const auto* avi = findContainer("avi");
    ASSERT_NE(avi, nullptr);
    std::string rejected;
    // 用户要 aac，avi 不支持 → 换成 avi 的第一个音频编码，并把 aac 记进 rejected，
    // 调用方靠它提示用户（不能静默替换）。
    EXPECT_EQ(resolveAudioCodecForContainer(*avi, "aac", rejected), "mp3");
    EXPECT_EQ(rejected, "aac");
}

TEST(ContainerProfileTest, ValidateAcceptsAllTableContainers)
{
    for (const HydrocapContainerProfile* const* item = allContainers(); *item != nullptr; ++item) {
        HydrocapRecordingConfig config;
        config.output.directory = std::filesystem::path{"."};
        config.output.container = (*item)->name;
        config.video.enabled = (*item)->acceptsVideo;
        config.audio.enabled = (*item)->acceptsAudio;
        config.video.format.width = 1280;
        config.video.format.height = 720;
        std::string reason;
        EXPECT_TRUE(validate(config, &reason)) << (*item)->name << ": " << reason;
    }
}

TEST(ContainerProfileTest, ValidateRejectsVideoIntoWav)
{
    HydrocapRecordingConfig config;
    config.output.directory = std::filesystem::path{"."};
    config.output.container = "wav";
    config.video.enabled = true;
    config.video.format.width = 1280;
    config.video.format.height = 720;
    config.audio.enabled = true;
    std::string reason;
    EXPECT_FALSE(validate(config, &reason));
    EXPECT_FALSE(reason.empty());
}

TEST(ContainerProfileTest, ValidateErrorListsAllFormats)
{
    HydrocapRecordingConfig config;
    config.output.directory = std::filesystem::path{"."};
    config.output.container = "3gp";
    std::string reason;
    EXPECT_FALSE(validate(config, &reason));
    // 报错清单与表同源：表里每个容器名都要出现在提示里。
    for (const HydrocapContainerProfile* const* item = allContainers(); *item != nullptr; ++item) {
        EXPECT_NE(reason.find((*item)->name), std::string::npos) << (*item)->name;
    }
}

TEST(CaptureBackendTest, ParseAcceptsKnownNames)
{
    HydrocapCaptureBackend backend{HydrocapCaptureBackend::Gdi};
    EXPECT_TRUE(parseCaptureBackend("auto", backend));
    EXPECT_EQ(backend, HydrocapCaptureBackend::Auto);
    EXPECT_TRUE(parseCaptureBackend("GDI", backend));
    EXPECT_EQ(backend, HydrocapCaptureBackend::Gdi);
    EXPECT_TRUE(parseCaptureBackend("DxGi", backend));
    EXPECT_EQ(backend, HydrocapCaptureBackend::Dxgi);
    // "dda" 是 Desktop Duplication 的另一种写法。
    EXPECT_TRUE(parseCaptureBackend("dda", backend));
    EXPECT_EQ(backend, HydrocapCaptureBackend::Dxgi);
    EXPECT_TRUE(parseCaptureBackend("WGC", backend));
    EXPECT_EQ(backend, HydrocapCaptureBackend::Wgc);
    // "graphicscapture" 是 WGC 的全称写法。
    EXPECT_TRUE(parseCaptureBackend("graphicscapture", backend));
    EXPECT_EQ(backend, HydrocapCaptureBackend::Wgc);
    EXPECT_TRUE(parseCaptureBackend("", backend));
    EXPECT_EQ(backend, HydrocapCaptureBackend::Auto);
}

TEST(CaptureBackendTest, ParseRejectsUnknownNames)
{
    HydrocapCaptureBackend backend{HydrocapCaptureBackend::Auto};
    EXPECT_FALSE(parseCaptureBackend("vulkan", backend));
    // 近似但不认识的写法也要拒：不能因为前缀像就猜成某个后端。
    EXPECT_FALSE(parseCaptureBackend("wgcc", backend));
    EXPECT_FALSE(parseCaptureBackend("wgc ", backend));
}

TEST(CaptureBackendTest, NamesRoundTripWithParser)
{
    for (const HydrocapCaptureBackend expected : {HydrocapCaptureBackend::Auto,
                                               HydrocapCaptureBackend::Gdi,
                                               HydrocapCaptureBackend::Dxgi,
                                               HydrocapCaptureBackend::Wgc}) {
        HydrocapCaptureBackend parsed{};
        ASSERT_TRUE(parseCaptureBackend(captureBackendName(expected), parsed));
        EXPECT_EQ(parsed, expected) << captureBackendName(expected);
    }
}

} // namespace
} // namespace hydrocap::config
