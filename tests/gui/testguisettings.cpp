/**
 * @file testguisettings.cpp
 * @brief 参数面板取值 → 录制配置的映射。
 *
 * 这一层被单独抽出来就是为了能这样测：映射写错时产出的文件是静音的、录错屏的，
 * 而界面上一切正常。这里逐条钉住"选了哪个就写哪个"，尤其是音频那三种模式与区域的开关。
 *
 * 不需要 QApplication：`HydrocapRecordingSettings` 只用到 QString / QRect 这些值类型。
 */

#include "gui/hydrocapsettings.h"

#include <QString>

#include <gtest/gtest.h>

#include <cstddef>
#include <string>

namespace {

using hydrocap::gui::HydrocapAudioMode;
using hydrocap::gui::HydrocapRecordingSettings;

/**
 * @brief 一份能通过 validate() 的基线配置。
 * @return 设置对象；各用例只改自己关心的那几项。
 */
HydrocapRecordingSettings baselineSettings()
{
    HydrocapRecordingSettings settings;
    settings.videoDeviceId = QStringLiteral("monitor:0");
    settings.regionEnabled = false;
    settings.frameRate = 30;
    settings.quality = 23;
    settings.drawCursor = true;
    settings.audioMode = HydrocapAudioMode::None;
    settings.volume = 1.0;
    settings.directory = QStringLiteral("D:/Videos/hydrocap");
    settings.nameTemplate = QStringLiteral("hydrocap_{date}_{time}");
    settings.container = QStringLiteral("mp4");
    settings.countdownSeconds = 0;
    return settings;
}

// ── 音频 ────────────────────────────────────────────────────────────

TEST(HydrocapGuiSettings, QueueMemoryLimitZeroKeepsFramesFirst)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.queueMemoryLimitMb = 0;
    EXPECT_EQ(settings.toConfig().video.queueMemoryLimitBytes, 0u)
        << "0 表示不按字节限队，只按帧数";

    settings.queueMemoryLimitMb = 512;
    EXPECT_EQ(settings.toConfig().video.queueMemoryLimitBytes, 512ull * 1024ull * 1024ull);
}

TEST(HydrocapGuiSettings, AudioNoneTurnsTheWholeTrackOff)
{
    const auto config = baselineSettings().toConfig();

    // 关了就是整条轨道关掉：留一个 enabled 的默认轨道会产出无声文件。
    EXPECT_FALSE(config.audio.enabled);
    EXPECT_FALSE(config.audio.loopback);
}

TEST(HydrocapGuiSettings, MicrophoneUsesCaptureNotLoopback)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.audioMode = HydrocapAudioMode::Microphone;
    settings.audioDeviceId = QStringLiteral("{0.0.1.00000000}.{mic}");
    settings.volume = 1.5;

    const auto config = settings.toConfig();

    EXPECT_TRUE(config.audio.enabled);
    EXPECT_FALSE(config.audio.loopback) << "麦克风不能走系统回环";
    EXPECT_EQ(config.audio.deviceId, std::string("{0.0.1.00000000}.{mic}"));
    EXPECT_DOUBLE_EQ(config.audio.volume, 1.5);
}

TEST(HydrocapGuiSettings, SystemAudioSetsLoopback)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.audioMode = HydrocapAudioMode::System;

    const auto config = settings.toConfig();

    EXPECT_TRUE(config.audio.enabled);
    EXPECT_TRUE(config.audio.loopback) << "系统声音必须走回环端点";
}

TEST(HydrocapGuiSettings, VolumeIsClampedToTheSupportedRange)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.audioMode = HydrocapAudioMode::Microphone;

    settings.volume = 3.0;
    EXPECT_DOUBLE_EQ(settings.toConfig().audio.volume, 2.0);

    settings.volume = -1.0;
    EXPECT_DOUBLE_EQ(settings.toConfig().audio.volume, 0.0);
}

TEST(HydrocapGuiSettings, MixModePutsTheMicrophoneFirstAndTheLoopbackSecond)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.audioMode = HydrocapAudioMode::Mix;
    settings.audioDeviceId = QStringLiteral("{0.0.1.00000000}.{mic}");
    settings.audioDeviceId2 = QStringLiteral("{0.0.0.00000000}.{speaker}");

    const auto config = settings.toConfig();

    // 混音 = 两路相加成一条轨：第一路麦克风（不走回环），第二路系统回环。
    // 方向反了 validate() 会拒（"混音的两路必须一路麦克风、一路系统声音"），
    // 但那时已经是点"开始"的错，用户看不出是哪个下拉选错了。
    EXPECT_TRUE(config.audio.enabled);
    EXPECT_FALSE(config.audio.loopback) << "混音的第一路必须是麦克风";
    EXPECT_EQ(config.audio.deviceId, std::string("{0.0.1.00000000}.{mic}"));

    ASSERT_TRUE(config.isMixedAudio()) << "混音必须真的写出 audioMixWith";
    EXPECT_TRUE(config.audioMixWith->enabled);
    EXPECT_TRUE(config.audioMixWith->loopback) << "第二路必须是系统回环";
    EXPECT_EQ(config.audioMixWith->deviceId, std::string("{0.0.0.00000000}.{speaker}"));
    // 第二路的 format 留默认值也必须合法，否则 validate() 直接拒。
    EXPECT_TRUE(config.audioMixWith->format.valid());
    std::string reason;
    EXPECT_TRUE(hydrocap::config::validate(config, &reason)) << reason;
}

TEST(HydrocapGuiSettings, MixModeLeavesTheSecondDeviceEmptyForTheDefaultOutput)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.audioMode = HydrocapAudioMode::Mix;
    // 不选第二路设备：空 id 由会话层解析成"默认系统输出"。
    settings.audioDeviceId2.clear();

    const auto config = settings.toConfig();

    ASSERT_TRUE(config.isMixedAudio());
    EXPECT_TRUE(config.audioMixWith->deviceId.empty());
}

TEST(HydrocapGuiSettings, MixModeUsesTheSameGainForBothTracks)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.audioMode = HydrocapAudioMode::Mix;
    // 面板只有一个增益滑条：两路用同一个值，免得"调小了一路还是很响"。
    settings.volume = 3.0;

    const auto config = settings.toConfig();

    ASSERT_TRUE(config.isMixedAudio());
    EXPECT_DOUBLE_EQ(config.audio.volume, 2.0);
    EXPECT_DOUBLE_EQ(config.audioMixWith->volume, 2.0) << "第二路也得裁到 [0,2]";
}

TEST(HydrocapGuiSettings, NonMixModesDoNotCarryAMixTrack)
{
    for (const auto mode : {HydrocapAudioMode::None, HydrocapAudioMode::Microphone,
                            HydrocapAudioMode::System}) {
        HydrocapRecordingSettings settings = baselineSettings();
        settings.audioMode = mode;
        // 切回单路后残留的第二路取值不能漏进配置。
        settings.audioDeviceId2 = QStringLiteral("{0.0.0.00000000}.{speaker}");

        EXPECT_FALSE(settings.toConfig().isMixedAudio())
            << "非混音模式不该带 audioMixWith，模式序号 " << static_cast<int>(mode);
    }
}

// ── 区域 ────────────────────────────────────────────────────────────

TEST(HydrocapGuiSettings, RegionIsOnlyWrittenWhenItHasAPositiveSize)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.regionEnabled = true;
    settings.region = QRect(100, 200, 0, 0); // 勾了但没框

    // 口径：勾了区域却没给出有效矩形 → 按"没有区域"处理（采集层回落整屏），
    // 而不是拼一个 regionWidth=0 的配置让 validate() 去拒。
    EXPECT_FALSE(settings.toConfig().video.regionEnabled);
    EXPECT_EQ(settings.toConfig().video.regionWidth, 0);
}

TEST(HydrocapGuiSettings, RegionKeepsPhysicalCoordinates)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.videoDeviceId.clear(); // 区域是绝对坐标，不该同时带设备
    settings.regionEnabled = true;
    settings.region = QRect(-1920, 40, 1280, 720);

    const auto video = settings.toConfig().video;

    ASSERT_TRUE(video.regionEnabled);
    EXPECT_EQ(video.regionX, -1920);
    EXPECT_EQ(video.regionY, 40);
    EXPECT_EQ(video.regionWidth, 1280);
    EXPECT_EQ(video.regionHeight, 720);
}

// ── 码率与画质 ──────────────────────────────────────────────────────

TEST(HydrocapGuiSettings, QualityModeIgnoresTheBitrateField)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.quality = 18;
    settings.bitrateKbps = 12000;

    const auto encoder = settings.toConfig().video.encoder;

    EXPECT_EQ(encoder.quality, 18);
    EXPECT_EQ(encoder.bitrateKbps, 0u) << "质量模式下码率字段必须清零，否则实现可能两者都读";
}

TEST(HydrocapGuiSettings, ZeroQualityFallsBackToBitrateMode)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.quality = 0;
    settings.bitrateKbps = 6000;

    const auto encoder = settings.toConfig().video.encoder;

    EXPECT_EQ(encoder.quality, 0);
    EXPECT_EQ(encoder.bitrateKbps, 6000u);
}

TEST(HydrocapGuiSettings, EncoderPreferenceReachesTheEncoderConfig)
{
    // 编码方式是显式选择：界面选了软件/硬件，就要原样进 open()，不能在这里被
    // 某个"自动"规则改回去——否则用户点"硬件"却还是软件编码，查不出原因。
    HydrocapRecordingSettings settings = baselineSettings();
    for (const auto preference : {hydrocap::port::HydrocapEncoderPreference::Auto,
                                  hydrocap::port::HydrocapEncoderPreference::Software,
                                  hydrocap::port::HydrocapEncoderPreference::Hardware}) {
        settings.encoderPreference = preference;
        EXPECT_EQ(settings.toConfig().video.encoder.preference, preference);
    }
}

TEST(HydrocapGuiSettings, ResolutionChangesOnlyTheEncoderTarget)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.resolutionWidth = 1920;
    settings.resolutionHeight = 1080;

    const auto config = settings.toConfig();
    EXPECT_EQ(config.video.format.width, 1920);
    EXPECT_EQ(config.video.format.height, 1080);
    EXPECT_FALSE(config.video.regionEnabled) << "分辨率不是区域裁切";

    // 非法/单边为 0 时按原始尺寸，不拼一个 validate() 会拒的配置。
    settings.resolutionWidth = 1921;
    EXPECT_EQ(settings.toConfig().video.format.width, 0);
    settings.resolutionWidth = 0;
    settings.resolutionHeight = 0;
    EXPECT_EQ(settings.toConfig().video.format.width, 0);
    EXPECT_EQ(settings.toConfig().video.format.height, 0);
}

// ── 输出 ────────────────────────────────────────────────────────────

TEST(HydrocapGuiSettings, EmptyTemplateFallsBackToTheDefault)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.nameTemplate = QStringLiteral("   ");

    EXPECT_EQ(settings.toConfig().output.nameTemplate,
              hydrocap::gui::defaultNameTemplate().toStdString());
}

TEST(HydrocapGuiSettings, UnknownContainerFallsBackToMp4)
{
    HydrocapRecordingSettings settings = baselineSettings();
    // 原来用的是 "avi"；avi 现在已是合法容器，换一个真正不认识的名字。
    settings.container = QStringLiteral("3gp");

    EXPECT_EQ(settings.toConfig().output.container, std::string("mp4"));
}

TEST(HydrocapGuiSettings, ContainerMkvIsPreserved)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.container = QStringLiteral("mkv");

    EXPECT_EQ(settings.toConfig().output.container, std::string("mkv"));
}

// ── 整体 ────────────────────────────────────────────────────────────

TEST(HydrocapGuiSettings, BaselineConfigPassesValidation)
{
    std::string reason;
    EXPECT_TRUE(hydrocap::config::validate(baselineSettings().toConfig(), &reason)) << reason;
}

TEST(HydrocapGuiSettings, RegionConfigPassesValidation)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.regionEnabled = true;
    settings.region = QRect(0, 0, 1280, 720);

    std::string reason;
    EXPECT_TRUE(hydrocap::config::validate(settings.toConfig(), &reason)) << reason;
}

TEST(HydrocapGuiSettings, FrameRateSurvivesAsARational)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.frameRate = 60;

    const auto rate = settings.toConfig().video.format.frameRate;

    EXPECT_EQ(rate.num, 60);
    EXPECT_EQ(rate.den, 1);
}

// ── 画质档位表 ────────────────────────────────────────────────────────
//
// 窗口建下拉项、配置回填时反查、store 校验读入值，三处都从 `g_qualityLevels` 取。
// 这些断言就是钉住这张表本身：序号与 CRF 的对应关系一旦走样，界面上写着"标准"、
// 文件里写的是另一档的 CRF，而且不会报任何错。

TEST(HydrocapGuiSettings, QualityLevelsComeFromOneTable)
{
    constexpr std::size_t levelCount = hydrocap::gui::g_qualityLevels.size();
    for (std::size_t level = 0; level < levelCount; ++level) {
        const int crf = hydrocap::gui::g_qualityLevels[level];
        EXPECT_EQ(hydrocap::gui::qualityLevelForCrf(crf), static_cast<int>(level))
            << "CRF " << crf << " 反查不到自己的档位";
        EXPECT_TRUE(hydrocap::gui::isKnownQualityCrf(crf));
    }

    // 档位的取值是产品口径（高质量 / 标准 / 小体积 / 自定义），改动会改变产出文件的体积。
    EXPECT_EQ(hydrocap::gui::g_qualityLevels[0], 18);
    EXPECT_EQ(hydrocap::gui::g_qualityLevels[1], 23);
    EXPECT_EQ(hydrocap::gui::g_qualityLevels[2], 28);
    EXPECT_EQ(hydrocap::gui::g_qualityLevels[3], 0) << "0 表示'自定义码率'";

    // 默认档落在"标准"上，与面板初值、配置文件缺项时的口径一致。
    EXPECT_EQ(hydrocap::gui::g_qualityLevels[hydrocap::gui::g_defaultQualityLevel], 23);

    // 表里没有的 CRF：store 据此落回默认档，反查退回"自定义码率"。
    EXPECT_FALSE(hydrocap::gui::isKnownQualityCrf(20));
    EXPECT_EQ(hydrocap::gui::qualityLevelForCrf(20), hydrocap::gui::g_customQualityLevel);
    EXPECT_EQ(hydrocap::gui::qualityLevelForCrf(-1), hydrocap::gui::g_customQualityLevel);
}

TEST(HydrocapGuiSettings, WindowTargetWinsOverRegionAndScreen)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.videoDeviceId = QStringLiteral("monitor:1");
    settings.regionEnabled = true;
    settings.region = QRect(10, 10, 320, 240);
    settings.windowId = QStringLiteral("1234567");

    const auto config = settings.toConfig();
    EXPECT_EQ(config.video.windowId, "1234567") << "窗口必须原样进入配置";
    // 与采集工厂同一口径：windowId 非空时以它为准，区域与显示器都不再生效。
    // 这里不要求 toConfig() 去清空 regionEnabled——两个目标同时写着不会出错，
    // 但"以谁为准"只能有一处规定，就是这里和采集工厂的这两行。
    EXPECT_TRUE(hydrocap::config::validate(config, nullptr)) << "窗口目标也要能过校验";
}

TEST(HydrocapGuiSettings, ClickHighlightIsBoundedByThePanelRange)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.clickHighlight = true;
    settings.clickHighlightRadius = 100000;
    settings.clickHighlightDurationMs = 0;

    const auto config = settings.toConfig();
    EXPECT_EQ(config.video.clickHighlightRadius, 400u) << "超出的半径要裁到上限";
    EXPECT_EQ(config.video.clickHighlightDurationMs, 50u) << "0 之类会让光圈画不出来，裁到下限";
}

TEST(HydrocapGuiSettings, ClickHighlightColorsReachTheConfigAsChannels)
{
    // 两种颜色各自落到自己的三个通道上，且互不串位：主色是环，阴影色是衬在环背后的
    // 那一层，swap 了以后在深色背景上整圈会看不见（两层都用同一个颜色）。
    HydrocapRecordingSettings settings = baselineSettings();
    settings.clickHighlight = true;
    settings.clickHighlightColor = QColor(12, 200, 34);
    settings.clickHighlightShadowColor = QColor(56, 78, 90);

    const auto config = settings.toConfig();
    EXPECT_EQ(config.video.clickHighlightRed, 12u);
    EXPECT_EQ(config.video.clickHighlightGreen, 200u);
    EXPECT_EQ(config.video.clickHighlightBlue, 34u);
    EXPECT_EQ(config.video.clickHighlightShadowRed, 56u);
    EXPECT_EQ(config.video.clickHighlightShadowGreen, 78u);
    EXPECT_EQ(config.video.clickHighlightShadowBlue, 90u);
}

TEST(HydrocapGuiSettings, ClickHighlightColorChannelsAreClampedNotWrapped)
{
    // QColor 允许越界通道值（setRed(300) 会存成 300，渲染时才截），一路带到 BGRA 写入
    // 就会回绕成 300-256=44——这里必须夹住。用的是无效 QColor 之外的构造路径，
    // 因为 setRed 接受任意 int。
    HydrocapRecordingSettings settings = baselineSettings();
    settings.clickHighlight = true;
    QColor high{0, 0, 0};
    high.setRed(300);
    high.setGreen(-20);
    high.setBlue(255);
    settings.clickHighlightColor = high;

    const auto config = settings.toConfig();
    EXPECT_EQ(config.video.clickHighlightRed, 255u) << "上溢夹到 255，不能回绕";
    EXPECT_EQ(config.video.clickHighlightGreen, 0u) << "下溢夹到 0";
    EXPECT_EQ(config.video.clickHighlightBlue, 255u);
}

TEST(HydrocapGuiSettings, ClickHighlightOffIsNotValidatedAway){
    // 关着的时候半径时长填 0 也不该拦住录制：validate() 只在真的打开时看这两个数。
    HydrocapRecordingSettings settings = baselineSettings();
    settings.clickHighlight = false;
    settings.clickHighlightRadius = 0;
    settings.clickHighlightDurationMs = 0;

    const auto config = settings.toConfig();
    EXPECT_TRUE(hydrocap::config::validate(config, nullptr));
}

TEST(HydrocapGuiSettings, WindowTargetSuppressesRegionAndScreen)
{
    // 三个目标只能剩一个进配置。早先这里只清了 videoDeviceId，于是"先框区域、再选窗口"
    // 会让 windowId 与 regionEnabled=true 同时写进配置：工厂按窗口录、文件却自相矛盾，
    // 下次启动先恢复窗口、区域被丢掉。
    HydrocapRecordingSettings settings = baselineSettings();
    settings.regionEnabled = true;
    settings.region = QRect(0, 0, 640, 480);
    settings.windowId = QStringLiteral("196717");

    const auto config = settings.toConfig();
    EXPECT_EQ(config.video.windowId, "196717");
    EXPECT_FALSE(config.video.regionEnabled) << "窗口模式下不该带着区域";
    EXPECT_EQ(config.video.regionWidth, 0);
    EXPECT_EQ(config.video.regionHeight, 0);
    EXPECT_TRUE(config.video.deviceId.empty()) << "窗口模式下不该带着显示器";
}

TEST(HydrocapGuiSettings, RegionTargetSuppressesScreenButKeepsRegion)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.windowId.clear();
    settings.regionEnabled = true;
    settings.region = QRect(10, 20, 640, 480);

    const auto config = settings.toConfig();
    EXPECT_TRUE(config.video.windowId.empty());
    EXPECT_TRUE(config.video.regionEnabled);
    EXPECT_EQ(config.video.regionWidth, 640);
    EXPECT_TRUE(config.video.deviceId.empty()) << "区域模式下不该带着显示器";
}

TEST(HydrocapGuiSettings, ScreenTargetHasNeitherWindowNorRegion)
{
    HydrocapRecordingSettings settings = baselineSettings();
    settings.windowId.clear();
    settings.regionEnabled = false;

    const auto config = settings.toConfig();
    EXPECT_TRUE(config.video.windowId.empty());
    EXPECT_FALSE(config.video.regionEnabled);
    EXPECT_EQ(config.video.deviceId, "monitor:0");
}

} // namespace
