// 命令行解析的单元测试。
//
// 这一层不碰设备、不碰 FFmpeg，所以"参数写错返回 2"这条需求可以完整钉住。
// 重点两条：
//   ① `--res` 必须同时落到采集区域上（只写 format 的话输出仍是整屏，见 wpsrecliparser.cpp
//      里 applyResolution 的注释）；
//   ② 认不出来的参数一律报错——静默忽略会产出"命令成功但结果不是要的"。

#include "cli/wpsrecliparser.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace wpsrec::cli {
namespace {

/**
 * @brief 用参数列表跑一次解析。
 * @param[in] args 不含程序名的参数。
 * @return 解析结果。
 */
WpsRecResult<WpsRecCliRequest> parse(const std::vector<std::string>& args)
{
    std::vector<std::string> full;
    full.emplace_back("wpsrecorder_cli.exe");
    full.insert(full.end(), args.begin(), args.end());
    return parseArguments(full);
}

/**
 * @brief 断言解析失败并带指定错误码。
 * @param[in] result 解析结果。
 * @param[in] code   期望的错误码。
 */
void expectRejected(const WpsRecResult<WpsRecCliRequest>& result, WpsRecErrorCode code)
{
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), code) << result.status().message();
}

TEST(CliParserTest, VersionIsItsOwnCommand)
{
    const auto parsed = parse({"--version"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    EXPECT_EQ(parsed.value().command, WpsRecCliCommand::Version);
}

TEST(CliParserTest, EmptyArgumentsReportMissingCommand)
{
    expectRejected(parse({}), WpsRecErrorCode::InvalidArgument);
}

TEST(CliParserTest, TwoCommandsAreRejected)
{
    expectRejected(parse({"--record", "--status", "--duration", "3"}),
                   WpsRecErrorCode::InvalidArgument);
}

TEST(CliParserTest, RecordRequiresDuration)
{
    expectRejected(parse({"--record", "--output", "a.mp4"}), WpsRecErrorCode::InvalidArgument);
}

TEST(CliParserTest, StartRejectsDuration)
{
    expectRejected(parse({"--start", "--duration", "3"}), WpsRecErrorCode::InvalidArgument);
}

TEST(CliParserTest, UnknownOptionIsAnError)
{
    // 静默忽略会让脚本以为设置生效了，所以这里必须是错误。
    expectRejected(parse({"--record", "--duration", "3", "--codec", "h265"}),
                   WpsRecErrorCode::InvalidArgument);
}

TEST(CliParserTest, SwitchOptionsRejectInlineValues)
{
    expectRejected(parse({"--status=1"}), WpsRecErrorCode::InvalidArgument);
}

TEST(CliParserTest, RecordDefaultsMatchTheRequirement)
{
    const auto parsed = parse({"--record", "--duration", "3"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    const auto& config = parsed.value().config;

    EXPECT_EQ(config.video.format.width, 1920);
    EXPECT_EQ(config.video.format.height, 1080);
    EXPECT_EQ(config.video.format.frameRate.num, 30);
    EXPECT_EQ(config.video.encoder.quality, 23);
    EXPECT_EQ(config.video.encoder.preset, "veryfast");
    EXPECT_TRUE(config.video.encoder.zeroLatency);
    EXPECT_FALSE(config.audio.enabled) << "CLI 默认无声：与 GUI 的\"开箱有声\"有意不同";
    EXPECT_EQ(config.output.container, "mp4");
    EXPECT_EQ(parsed.value().duration, std::chrono::seconds{3});
}

TEST(CliParserTest, ResolutionIsAScaleTargetNotACaptureRegion)
{
    // `--res` 的语义是"输出分辨率"，靠会话层的缩放处理器实现，**不是**裁切。
    //
    // 早先这里同时写了 regionEnabled + 区域尺寸，行为随屏幕大小而变：
    // 目标比屏幕小就变成"只抓左上角那一块"，目标比屏幕大又变成"缩放"。
    // 同一个参数在两种屏幕上含义不同，用户没法预测。现在只写 format，
    // 采集层抓整屏、会话层按 format 缩放。
    const auto parsed = parse({"--record", "--duration", "3", "--res", "1280x720"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    const auto& config = parsed.value().config;

    EXPECT_EQ(config.video.format.width, 1280);
    EXPECT_EQ(config.video.format.height, 720);
    EXPECT_FALSE(config.video.regionEnabled) << "分辨率不该顺带打开区域裁切";
    EXPECT_EQ(config.video.regionWidth, 0);
    EXPECT_EQ(config.video.regionHeight, 0);
}

TEST(CliParserTest, DefaultResolutionUsesTheSamePath)
{
    // 默认值走同一条路径：否则"不带 --res"和"带 --res 1920x1080"会录出两种行为。
    const auto parsed = parse({"--record", "--duration", "3"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    const auto& config = parsed.value().config;
    EXPECT_EQ(config.video.format.width, 1920);
    EXPECT_EQ(config.video.format.height, 1080);
    // 默认也是"整屏缩放"，不是"抓左上角 1920x1080"——否则小屏上会录到黑边。
    EXPECT_FALSE(config.video.regionEnabled);
}

TEST(CliParserTest, OddOrZeroResolutionIsRejected)
{
    for (const std::string& value : {"1281x720", "1280x721", "0x720", "1280", "abc", "1280x720x2"}) {
        expectRejected(parse({"--record", "--duration", "3", "--res", value}),
                       WpsRecErrorCode::InvalidArgument);
    }
}

TEST(CliParserTest, InlineValueSyntaxIsAccepted)
{
    const auto parsed = parse({"--record", "--duration", "3", "--fps=60", "--res=640x480"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    EXPECT_EQ(parsed.value().config.video.format.frameRate.num, 60);
    EXPECT_EQ(parsed.value().config.video.format.width, 640);
}

TEST(CliParserTest, FpsAndBitrateAreValidated)
{
    for (const std::string& value : {"0", "121", "abc"}) {
        expectRejected(parse({"--record", "--duration", "3", "--fps", value}),
                       WpsRecErrorCode::InvalidArgument);
    }
    for (const std::string& value : {"499", "50001", "abc"}) {
        expectRejected(parse({"--record", "--duration", "3", "--bitrate", value}),
                       WpsRecErrorCode::InvalidArgument);
    }

    const auto parsed = parse({"--record", "--duration", "3", "--bitrate", "4000"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    EXPECT_EQ(parsed.value().config.video.encoder.bitrateKbps, 4000U);
    EXPECT_EQ(parsed.value().config.video.encoder.quality, 0)
        << "指定码率后 CRF 必须失效，否则按哪个走取决于编码器";
}

TEST(CliParserTest, AudioSourcesMapToFlags)
{
    const auto none = parse({"--record", "--duration", "3", "--audio", "none"});
    ASSERT_TRUE(none.ok());
    EXPECT_FALSE(none.value().config.audio.enabled);

    const auto mic = parse({"--record", "--duration", "3", "--audio", "mic"});
    ASSERT_TRUE(mic.ok());
    EXPECT_TRUE(mic.value().config.audio.enabled);
    EXPECT_FALSE(mic.value().config.audio.loopback);

    const auto system = parse({"--record", "--duration", "3", "--audio", "system"});
    ASSERT_TRUE(system.ok());
    EXPECT_TRUE(system.value().config.audio.enabled);
    EXPECT_TRUE(system.value().config.audio.loopback);

    expectRejected(parse({"--record", "--duration", "3", "--audio", "foo"}),
                   WpsRecErrorCode::InvalidArgument);
}

TEST(CliParserTest, MixMapsToMicrophonePlusSystemLoopback)
{
    // 混音（FR-B3-3）：主路麦克风，第二路系统回环。两路方向固定，
    // 不让用户再选一次——两路同向既没意义也会抢同一台设备。
    const auto mixed = parse({"--record", "--duration", "3", "--audio", "mix"});
    ASSERT_TRUE(mixed.ok()) << mixed.status().message();
    const auto& config = mixed.value().config;

    EXPECT_TRUE(config.audio.enabled);
    EXPECT_FALSE(config.audio.loopback) << "主路应当是麦克风";
    ASSERT_TRUE(config.isMixedAudio());
    EXPECT_TRUE(config.audioMixWith->enabled);
    EXPECT_TRUE(config.audioMixWith->loopback) << "第二路应当是系统回环";

    // 产物仍然只有一条音轨：混音之后由编码器写一个流，配置层面没有第二条轨道。
    std::string reason;
    EXPECT_TRUE(config::validate(config, &reason)) << reason;
}

TEST(CliParserTest, MixSharesOneSetOfAudioEncoderSettings)
{
    // 第二路不该自己有一套编码参数：命令行里只有一份音频配置，两路理所当然共用。
    //
    // 注意 `--bitrate` 设的是**视频**码率，不是音频的（需求 §5.7.2 只有这一个码率参数）。
    // 早先这条用例拿 --bitrate 去断言音频码率，前提就是错的。
    const auto mixed = parse({"--record", "--duration", "3", "--audio", "mix"});
    ASSERT_TRUE(mixed.ok()) << mixed.status().message();
    const auto& config = mixed.value().config;
    ASSERT_TRUE(config.isMixedAudio());

    // 两路编码参数逐字段一致；音量也一致（用户只填了一个音量档）。
    EXPECT_EQ(config.audioMixWith->encoder.bitrateKbps, config.audio.encoder.bitrateKbps);
    EXPECT_EQ(config.audioMixWith->encoder.quality, config.audio.encoder.quality);
    EXPECT_DOUBLE_EQ(config.audioMixWith->volume, config.audio.volume);

    // 第二路的采样格式不该被 CLI 改掉：混音器自己重采样到 48k，不依赖这里填什么。
    EXPECT_EQ(config.audioMixWith->deviceId, std::string{}) << "第二路用默认回放设备";
}

TEST(CliParserTest, OutputExtensionDecidesContainer)
{
    const auto mp4 = parse({"--record", "--duration", "3", "--output", "a.mp4"});
    ASSERT_TRUE(mp4.ok()) << mp4.status().message();
    EXPECT_EQ(mp4.value().config.output.container, "mp4");
    EXPECT_EQ(mp4.value().config.output.nameTemplate, "a");

    const auto mkv = parse({"--record", "--duration", "3", "--output", "b.mkv"});
    ASSERT_TRUE(mkv.ok()) << mkv.status().message();
    EXPECT_EQ(mkv.value().config.output.container, "mkv");

    // 不认识的扩展名是"不支持"，不是"参数写错"：退出码 4 与 2 要分开。
    expectRejected(parse({"--record", "--duration", "3", "--output", "c.avi"}),
                   WpsRecErrorCode::NotSupported);

    // `.mov` 本次明确拒绝：接受它只会被装成 mp4 容器，产出叫 `.mp4`，
    // 输入与产出的扩展名对不上。等需求完成后再把 mov 容器真正接上。
    expectRejected(parse({"--record", "--duration", "3", "--output", "d.mov"}),
                   WpsRecErrorCode::NotSupported);
}

TEST(CliParserTest, BareOutputNameLandsInWorkingDirectory)
{
    const auto parsed = parse({"--record", "--duration", "3", "--output", "only_name.mp4"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    EXPECT_EQ(parsed.value().config.output.directory, std::filesystem::path{"."});
}

TEST(CliParserTest, RecordingOptionsAreRejectedOnOtherCommands)
{
    for (const std::vector<std::string>& args :
         {std::vector<std::string>{"--status", "--res", "1280x720"},
          std::vector<std::string>{"--stop", "--output", "a.mp4"},
          std::vector<std::string>{"--version", "--duration", "3"}}) {
        expectRejected(parse(args), WpsRecErrorCode::InvalidArgument);
    }
}

TEST(CliParserTest, WorkerNeedsStartAndPipe)
{
    // 手敲出来的 --worker 会变成一个没人能停的录制进程，所以两条约束都要在。
    expectRejected(parse({"--record", "--duration", "3", "--worker", "--pipe", "p"}),
                   WpsRecErrorCode::InvalidArgument);
    expectRejected(parse({"--start", "--worker"}), WpsRecErrorCode::InvalidArgument);

    const auto parsed = parse({"--start", "--worker", "--pipe", "\\\\.\\pipe\\wpsrecorder.1.1"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    EXPECT_TRUE(parsed.value().worker);
    EXPECT_EQ(parsed.value().pipeName, "\\\\.\\pipe\\wpsrecorder.1.1");
}

TEST(CliParserTest, RecoverDefaultsToKeepInWorkingDirectory)
{
    const auto parsed = parse({"--recover"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    EXPECT_EQ(parsed.value().command, WpsRecCliCommand::Recover);
    // 默认必须是不动手：启动流程也用这个策略，程序不替用户决定冲突怎么处理。
    EXPECT_EQ(parsed.value().recoveryPolicy, WpsRecRecoveryPolicy::Keep);
    EXPECT_EQ(parsed.value().recoveryDirectory, std::filesystem::path{"."});
}

TEST(CliParserTest, RecoverAcceptsEachPolicyAndDirectory)
{
    struct Case {
        std::string flag;
        WpsRecRecoveryPolicy expected;
    };
    for (const Case& item : {Case{"--keep", WpsRecRecoveryPolicy::Keep},
                             Case{"--rename", WpsRecRecoveryPolicy::Rename},
                             Case{"--overwrite", WpsRecRecoveryPolicy::Overwrite},
                             Case{"--discard", WpsRecRecoveryPolicy::Discard}}) {
        const auto parsed =
            parse({"--recover", item.flag, "--dir", "E:\\out"});
        ASSERT_TRUE(parsed.ok()) << item.flag << "：" << parsed.status().message();
        EXPECT_EQ(parsed.value().recoveryPolicy, item.expected);
        EXPECT_EQ(parsed.value().recoveryDirectory, std::filesystem::path{"E:\\out"});
    }
}

TEST(CliParserTest, RecoveryPoliciesAreMutuallyExclusive)
{
    expectRejected(parse({"--recover", "--rename", "--discard"}),
                   WpsRecErrorCode::InvalidArgument);
}

TEST(CliParserTest, RecoveryOptionsBelongToRecoverOnly)
{
    // 装到别的子命令上等于"以为设置生效了"，必须报错而不是安静忽略。
    expectRejected(parse({"--record", "--duration", "3", "--rename"}),
                   WpsRecErrorCode::InvalidArgument);
    expectRejected(parse({"--status", "--dir", "."}), WpsRecErrorCode::InvalidArgument);
}

TEST(CliParserTest, RecoverRejectsRecordingOptions)
{
    expectRejected(parse({"--recover", "--output", "a.mp4"}), WpsRecErrorCode::InvalidArgument);
    expectRejected(parse({"--recover", "--duration", "3"}), WpsRecErrorCode::InvalidArgument);
}

TEST(CliParserTest, RecoveryDirectoryRequiresValue)
{
    expectRejected(parse({"--recover", "--dir"}), WpsRecErrorCode::InvalidArgument);
    expectRejected(parse({"--recover", "--dir="}), WpsRecErrorCode::InvalidArgument);
}

} // namespace
} // namespace wpsrec::cli
