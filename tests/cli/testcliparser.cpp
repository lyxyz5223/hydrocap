// 命令行解析的单元测试。
//
// 这一层不碰设备、不碰 FFmpeg，所以"参数写错返回 2"这条需求可以完整钉住。
// 重点两条：
//   ① `--res` 只控制输出尺寸，不能改变采集区域；
//   ② 认不出来的参数一律报错——静默忽略会产出"命令成功但结果不是要的"。

#include "cli/hydrocapliparser.h"

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

namespace hydrocap::cli {
namespace {

/**
 * @brief 用参数列表跑一次解析。
 * @param[in] args 不含程序名的参数。
 * @return 解析结果。
 */
HydrocapResult<HydrocapCliRequest> parse(const std::vector<std::string>& args)
{
    std::vector<std::string> full;
    full.emplace_back("hydrocap_cli.exe");
    full.insert(full.end(), args.begin(), args.end());
    return parseArguments(full);
}

/**
 * @brief 断言解析失败并带指定错误码。
 * @param[in] result 解析结果。
 * @param[in] code   期望的错误码。
 */
void expectRejected(const HydrocapResult<HydrocapCliRequest>& result, HydrocapErrorCode code)
{
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), code) << result.status().message();
}

TEST(CliParserTest, EveryCommandHasConsistentLibraryGeneratedHelp)
{
    using Command = HydrocapCliCommand;
    for (const auto command : {Command::Help, Command::Version, Command::Devices, Command::Record,
                               Command::Start, Command::Stop, Command::Status, Command::Recover,
                               Command::Trim, Command::Split, Command::Join}) {
        const std::string name = commandName(command);
        SCOPED_TRACE(name);
        const auto topic = parse({"help", name});
        ASSERT_TRUE(topic.ok()) << topic.status().message();
        ASSERT_TRUE(topic.value().showHelp);
        EXPECT_EQ(topic.value().command, command);
        const auto& text = topic.value().helpText;
        EXPECT_NE(text.find("hydrocap_cli " + name), std::string::npos);
        EXPECT_NE(text.find("--help"), std::string::npos);
        EXPECT_EQ(text.find("--worker"), std::string::npos);
        EXPECT_EQ(text.find("--pipe"), std::string::npos);
        std::vector<std::vector<std::string>> forms{{name, "-h"}, {name, "--help"}, {"--help", name}};
        if (command != Command::Help) {
            forms.push_back({"--" + name, "--help"});
            forms.push_back({"help", "--" + name});
        }
        for (const auto& args : forms) {
            SCOPED_TRACE(args.front() + " " + args.back());
            const auto result = parse(args);
            ASSERT_TRUE(result.ok()) << result.status().message();
            EXPECT_TRUE(result.value().showHelp);
            EXPECT_EQ(result.value().helpText, text);
        }
    }
}

TEST(CliParserTest, OverviewAndExpandedHelpAreDistinct)
{
    const auto overview = parse({"help"});
    const auto expanded = parse({"--help-all"});
    ASSERT_TRUE(overview.ok() && expanded.ok());
    EXPECT_EQ(overview.value().helpText, parse({"-h"}).value().helpText);
    EXPECT_EQ(overview.value().helpText.find("--duration"), std::string::npos);
    for (const auto* option : {"--json", "--duration", "--region", "--discard", "--begin", "--at", "--out-dir"}) {
        EXPECT_NE(expanded.value().helpText.find(option), std::string::npos) << option;
    }
    EXPECT_EQ(expanded.value().helpText.find("--worker"), std::string::npos);
    EXPECT_NE(parse({"help", "recover"}).value().helpText.find("--discard"), std::string::npos);
    EXPECT_EQ(parse({"help", "start"}).value().helpText.find("--duration"), std::string::npos);
    EXPECT_FALSE(parse({"help", "start", "stop"}).ok());
}

TEST(CliParserTest, HelpNeverRequiresOrRunsTheTarget)
{
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"help", "trim"}, {"trim", "-h"}, {"--trim", "--help"}}) {
        const auto result = parse(args);
        ASSERT_TRUE(result.ok());
        EXPECT_TRUE(result.value().showHelp);
        EXPECT_EQ(result.value().command, HydrocapCliCommand::Trim);
    }
    EXPECT_TRUE(parse({"--help"}).value().showHelp);
    EXPECT_FALSE(parse({"help", "unknown"}).ok());
}

TEST(CliParserTest, DiagnosticOptionsDoNotChangeCommandResults)
{
    using Level = port::HydrocapLogLevel;
    auto result = parse({"devices", "--json", "--quiet", "--log-file", "日志 01.log"});
    ASSERT_TRUE(result.ok()) << result.status().message();
    EXPECT_TRUE(result.value().json);
    EXPECT_TRUE(result.value().quiet);
    EXPECT_EQ(result.value().logFile.wstring(), L"日志 01.log");
    EXPECT_EQ(result.value().logLevel, Level::Info);
    EXPECT_EQ(result.value().consoleLevel, Level::Warn);

    const auto debug = parse({"--record", "--duration", "3", "-v"});
    ASSERT_TRUE(debug.ok());
    EXPECT_EQ(debug.value().logLevel, Level::Debug);
    EXPECT_EQ(debug.value().consoleLevel, Level::Debug);
    const auto worker = parse({"start", "--log-level=trace", "--worker", "--pipe", "p"});
    ASSERT_TRUE(worker.ok());
    EXPECT_EQ(worker.value().logLevel, Level::Trace);
    EXPECT_EQ(worker.value().consoleLevel, Level::Trace);
    EXPECT_FALSE(parse({"record", "-v", "-q"}).ok());
    EXPECT_FALSE(parse({"status", "--log-level", "nope"}).ok());
    EXPECT_FALSE(parse({"recover", "--log-file", "--discard"}).ok());
    EXPECT_FALSE(parse({"record", "--log-file", "record.mp4"}).ok());
    EXPECT_FALSE(parse({"record", "--log-file", "record.mp4.part"}).ok());
}

TEST(CliParserTest, VerboseIsAvailableToEveryExecutableSubcommand)
{
    using Command = HydrocapCliCommand;
    using Level = port::HydrocapLogLevel;
    struct Case {
        Command command;
        std::vector<std::string> tail;
    };
    const std::vector<Case> cases{
        {Command::Record, {}}, {Command::Start, {}}, {Command::Devices, {}},
        {Command::Status, {}}, {Command::Stop, {}}, {Command::Recover, {}},
        {Command::Trim, {"in.mp4", "-o", "out.mp4"}},
        {Command::Split, {"in.mp4", "--at", "2", "--out-dir", "parts"}},
        {Command::Join, {"a.mp4", "b.mp4", "-o", "merged.mp4"}},
    };
    for (const auto& item : cases) {
        const std::string name = commandName(item.command);
        for (const auto* flag : {"-v", "--verbose"}) {
            std::vector<std::string> middle{name, flag};
            middle.insert(middle.end(), item.tail.begin(), item.tail.end());
            std::vector<std::string> after{name};
            after.insert(after.end(), item.tail.begin(), item.tail.end());
            after.emplace_back(flag);
            std::vector<std::string> before{flag, name};
            before.insert(before.end(), item.tail.begin(), item.tail.end());
            for (const auto& [position, args] : std::vector<std::pair<std::string, std::vector<std::string>>>{
                     {"middle", middle}, {"after", after}, {"before", before}}) {
                SCOPED_TRACE(name + " / " + flag + " / " + position);
                const auto result = parse(args);
                ASSERT_TRUE(result.ok()) << result.status().message();
                EXPECT_EQ(result.value().command, item.command);
                EXPECT_TRUE(result.value().verbose);
                EXPECT_EQ(result.value().logLevel, Level::Debug);
                EXPECT_EQ(result.value().consoleLevel, Level::Debug);
            }
        }
    }
}

TEST(CliParserTest, VerboseWorksOnQueryCommandsAndBeforeTheSubcommand)
{
    using Level = port::HydrocapLogLevel;
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"status", "-v"}, {"devices", "-v"}, {"start", "-v"}, {"--verbose", "status"},
             {"--verbose", "devices"}, {"--verbose", "recover"}, {"-v", "stop"}}) {
        SCOPED_TRACE(args.front() + " " + args.back());
        const auto result = parse(args);
        ASSERT_TRUE(result.ok()) << result.status().message();
        EXPECT_TRUE(result.value().verbose);
        EXPECT_EQ(result.value().logLevel, Level::Debug);
        EXPECT_EQ(result.value().consoleLevel, Level::Debug);
    }
    // 统一诊断组也让 --quiet 可写在子命令前后；它不改变结果，只影响终端诊断。
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"--quiet", "status"}, {"status", "--quiet"}, {"-q", "devices", "--json"}}) {
        const auto result = parse(args);
        ASSERT_TRUE(result.ok()) << result.status().message();
        EXPECT_TRUE(result.value().quiet);
        EXPECT_FALSE(result.value().verbose);
        EXPECT_EQ(result.value().consoleLevel, Level::Warn);
    }
    const auto explicitLevel = parse({"status", "-v", "--log-level", "warn"});
    ASSERT_TRUE(explicitLevel.ok()) << explicitLevel.status().message();
    EXPECT_TRUE(explicitLevel.value().verbose);
    EXPECT_EQ(explicitLevel.value().consoleLevel, Level::Warn);
}

TEST(CliParserTest, VerboseAndQuietConflictWithinOrAcrossCommandLevels)
{
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"status", "-v", "--quiet"}, {"status", "--verbose", "-q"},
             {"devices", "-v", "--quiet"}, {"stop", "-q", "--verbose"},
             {"recover", "--verbose", "-q"}, {"record", "-v", "-q"},
             {"trim", "-v", "a.mp4", "--quiet", "-o", "b.mp4"},
             {"split", "-q", "a.mp4", "--at", "2", "--out-dir", "d", "-v"},
             {"join", "--verbose", "a.mp4", "b.mp4", "-o", "c.mp4", "-q"},
             {"-v", "status", "--quiet"}, {"--verbose", "devices", "-q"},
             {"-q", "status", "--verbose"}, {"--quiet", "record", "-v"},
             {"-v", "-q", "stop"}, {"--quiet", "--verbose", "recover"}}) {
        SCOPED_TRACE(args.front() + " " + args.back());
        expectRejected(parse(args), HydrocapErrorCode::InvalidArgument);
    }
}

TEST(CliParserTest, HelpAndVersionDoNotAcceptDiagnosticSwitches)
{
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"help", "-v"}, {"-v", "help"}, {"help", "status", "--verbose"},
             {"--verbose", "help", "status"}, {"version", "-v"}, {"-v", "version"},
             {"--verbose", "-V"}, {"-V", "--quiet"}, {"help", "-q"}, {"-q", "help"}}) {
        SCOPED_TRACE(args.front() + " " + args.back());
        expectRejected(parse(args), HydrocapErrorCode::InvalidArgument);
    }
    const auto help = parse({"help", "status"});
    ASSERT_TRUE(help.ok()) << help.status().message();
    EXPECT_TRUE(help.value().showHelp);
    const auto version = parse({"-V"});
    ASSERT_TRUE(version.ok()) << version.status().message();
    EXPECT_EQ(version.value().command, HydrocapCliCommand::Version);
}

TEST(CliParserTest, ModernRecordAllowsManualStopAndClockDuration)
{
    const auto manual = parse({"record"});
    ASSERT_TRUE(manual.ok());
    EXPECT_EQ(manual.value().duration.count(), 0);
    const auto timed = parse({"record", "-d", "1:30", "-o", "课堂 录制.mp4", "-v"});
    ASSERT_TRUE(timed.ok());
    EXPECT_EQ(timed.value().duration.count(), 90);
    EXPECT_EQ(timed.value().config.output.nameTemplate, "课堂 录制");
    EXPECT_TRUE(timed.value().verbose);
    for (const auto* invalid : {"0", "-1", "24:00:01", "0.5", "1:60"}) {
        EXPECT_FALSE(parse({"record", "-d", invalid}).ok()) << invalid;
    }
}

TEST(CliParserTest, DeviceSelectionSurvivesWorkerArgumentsAndAudioOrdering)
{
    const auto list = parse({"devices", "--json"});
    ASSERT_TRUE(list.ok());
    EXPECT_EQ(list.value().command, HydrocapCliCommand::Devices);
    EXPECT_TRUE(list.value().json);
    const auto result = parse({"start", "--monitor", "monitor:1", "--mic-device", "mic1",
        "--audio", "mix", "--system-device", "out1", "--worker", "--pipe", "p"});
    ASSERT_TRUE(result.ok()) << result.status().message();
    const auto& config = result.value().config;
    EXPECT_EQ(config.video.deviceId, "monitor:1");
    EXPECT_EQ(config.audio.deviceId, "mic1");
    ASSERT_TRUE(config.audioMixWith);
    EXPECT_EQ(config.audioMixWith->deviceId, "out1");
}

TEST(CliParserTest, RegionAndOutputSizeAreIndependent)
{
    const auto result = parse({"record", "--region", "-1280,0,1280,720", "--res", "native",
        "--hide-cursor", "--highlight-clicks", "--video-format", "hevc"});
    ASSERT_TRUE(result.ok()) << result.status().message();
    const auto& video = result.value().config.video;
    EXPECT_TRUE(video.regionEnabled);
    EXPECT_EQ(video.regionX, -1280);
    EXPECT_EQ(video.regionWidth, 1280);
    EXPECT_EQ(video.format.width, 0);
    EXPECT_FALSE(video.drawCursor);
    EXPECT_TRUE(video.clickHighlight);
    EXPECT_EQ(video.codecId, "hevc");
}

TEST(CliParserTest, PositionalInputsPreserveOrderAndUnicode)
{
    const auto result = parse({"join", "片段 一.mp4", "-i", "二.mp4", "三.mp4", "-o", "成品.mp4"});
    ASSERT_TRUE(result.ok());
    const auto& inputs = result.value().inputs;
    ASSERT_EQ(inputs.size(), 3u);
    EXPECT_EQ(inputs[0].wstring(), L"片段 一.mp4");
    EXPECT_EQ(inputs[1].wstring(), L"二.mp4");
    EXPECT_EQ(inputs[2].wstring(), L"三.mp4");
    EXPECT_EQ(result.value().editOutput.wstring(), L"成品.mp4");
}

TEST(CliParserTest, RejectsConflictsMissingValuesAndIgnoredOptions)
{
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"status", "--json"}, {"status", "--hide-cursor"}, {"record", "--monitor", "monitor:x"},
             {"start", "--monitor", "monitor:0", "--region", "0,0,640,480"},
             {"record", "--region", "0,0,641,480"}, {"record", "--region", "0,0,640,480,"},
             {"record", "--audio", "mic", "--system-device", "out"}, {"start", "--pipe", "p"},
             {"recover", "--dir", "--discard"}, {"record", "-o", "a.mp4", "--output=b.mp4"},
             {"record", "--audio", "mix", "--audio", "mic"}, {"record", "--backend="},
             {"record", "--video-format", "hevc", "-o", "a.avi"}}) {
        expectRejected(parse(args), HydrocapErrorCode::InvalidArgument);
    }
}

TEST(CliParserTest, VersionIsItsOwnCommand)
{
    const auto parsed = parse({"--version"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    EXPECT_EQ(parsed.value().command, HydrocapCliCommand::Version);
}

TEST(CliParserTest, EmptyArgumentsReportMissingCommand)
{
    expectRejected(parse({}), HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, TwoCommandsAreRejected)
{
    expectRejected(parse({"--record", "--status", "--duration", "3"}),
                   HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, RecordRequiresDuration)
{
    expectRejected(parse({"--record", "--output", "a.mp4"}), HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, StartRejectsDuration)
{
    expectRejected(parse({"--start", "--duration", "3"}), HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, UnknownOptionIsAnError)
{
    // 静默忽略会让脚本以为设置生效了，所以这里必须是错误。
    expectRejected(parse({"--record", "--duration", "3", "--codec", "h265"}),
                   HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, SwitchOptionsRejectInlineValues)
{
    expectRejected(parse({"--status=1"}), HydrocapErrorCode::InvalidArgument);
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

TEST(CliParserTest, EncoderPreferenceIsExplicitAndValidated)
{
    // 默认 auto：不写 --encoder 时行为不变（30fps 软件优先、60fps 硬件优先）。
    const auto defaults = parse({"--record", "--duration", "3"});
    ASSERT_TRUE(defaults.ok()) << defaults.status().message();
    EXPECT_EQ(defaults.value().config.video.encoder.preference,
              port::HydrocapEncoderPreference::Auto);

    const auto software = parse({"--record", "--duration", "3", "--encoder", "software"});
    ASSERT_TRUE(software.ok()) << software.status().message();
    EXPECT_EQ(software.value().config.video.encoder.preference,
              port::HydrocapEncoderPreference::Software);

    // 也支持 --key=value，和别的参数一致。
    const auto hardware = parse({"--record", "--duration", "3", "--encoder=hardware"});
    ASSERT_TRUE(hardware.ok()) << hardware.status().message();
    EXPECT_EQ(hardware.value().config.video.encoder.preference,
              port::HydrocapEncoderPreference::Hardware);

    // 与 --backend 一致，大小写不敏感：Windows 用户习惯把枚举写成 AUTO/HW。
    const auto upper = parse({"--record", "--duration", "3", "--encoder", "AUTO"});
    ASSERT_TRUE(upper.ok()) << upper.status().message();
    EXPECT_EQ(upper.value().config.video.encoder.preference,
              port::HydrocapEncoderPreference::Auto);
    const auto mixed = parse({"--record", "--duration", "3", "--encoder", "HardWare"});
    ASSERT_TRUE(mixed.ok()) << mixed.status().message();
    EXPECT_EQ(mixed.value().config.video.encoder.preference,
              port::HydrocapEncoderPreference::Hardware);

    for (const std::string& value : {"gpu", "fast", ""}) {
        expectRejected(parse({"--record", "--duration", "3", "--encoder", value}),
                       HydrocapErrorCode::InvalidArgument);
    }

    // 录制参数只对 --record/--start 有意义；`--status --encoder software` 说明
    // 调用方以为它能改正在录的那一场，必须报错而不是安静忽略。
    expectRejected(parse({"--status", "--encoder", "software"}),
                   HydrocapErrorCode::InvalidArgument);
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
                       HydrocapErrorCode::InvalidArgument);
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
                       HydrocapErrorCode::InvalidArgument);
    }
    for (const std::string& value : {"499", "50001", "abc"}) {
        expectRejected(parse({"--record", "--duration", "3", "--bitrate", value}),
                       HydrocapErrorCode::InvalidArgument);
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
                   HydrocapErrorCode::InvalidArgument);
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

    // 新增的四种格式，逐一确认能解析成对应容器。
    // 这条用例原本把 avi / mov 当作"必须被拒绝"的反例，那些断言现在反过来了：
    // 它们的真正问题（avi 装不了 AAC、mov 的扩展名与容器不符）已经在容器能力表
    // 与 extensionFor() 里解决，不需要在解析层拒绝。
    for (const auto& [extension, expected] : std::initializer_list<std::pair<const char*, const char*>>{
             {".mov", "mov"}, {".avi", "avi"}, {".flv", "flv"}, {".wav", "wav"}}) {
        // 带 --audio mic：wav 是纯音频容器，不给音源就是"录不出任何内容"，
        // 那是解析层有意拒绝的，不属于扩展名解析的范畴。
        const auto parsed = parse({"--record", "--duration", "3", "--audio", "mic", "--output",
                                   std::string{"x"} + extension});
        ASSERT_TRUE(parsed.ok()) << extension << ": " << parsed.status().message();
        EXPECT_EQ(parsed.value().config.output.container, expected) << extension;
    }

    // 不认识的扩展名仍然是"不支持"（退出码 4），不是"参数写错"（2）。
    expectRejected(parse({"--record", "--duration", "3", "--output", "c.3gp"}),
                   HydrocapErrorCode::NotSupported);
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
        expectRejected(parse(args), HydrocapErrorCode::InvalidArgument);
    }
}

TEST(CliParserTest, WorkerNeedsStartAndPipe)
{
    // 手敲出来的 --worker 会变成一个没人能停的录制进程，所以两条约束都要在。
    expectRejected(parse({"--record", "--duration", "3", "--worker", "--pipe", "p"}),
                   HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--start", "--worker"}), HydrocapErrorCode::InvalidArgument);

    const auto parsed = parse({"--start", "--worker", "--pipe", "\\\\.\\pipe\\hydrocap.1.1"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    EXPECT_TRUE(parsed.value().worker);
    EXPECT_EQ(parsed.value().pipeName, "\\\\.\\pipe\\hydrocap.1.1");
}

TEST(CliParserTest, RecoverDefaultsToKeepInWorkingDirectory)
{
    const auto parsed = parse({"--recover"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    EXPECT_EQ(parsed.value().command, HydrocapCliCommand::Recover);
    // 默认必须是不动手：启动流程也用这个策略，程序不替用户决定冲突怎么处理。
    EXPECT_EQ(parsed.value().recoveryPolicy, HydrocapRecoveryPolicy::Keep);
    EXPECT_EQ(parsed.value().recoveryDirectory, std::filesystem::path{"."});
}

TEST(CliParserTest, RecoverAcceptsEachPolicyAndDirectory)
{
    struct Case {
        std::string flag;
        HydrocapRecoveryPolicy expected;
    };
    for (const Case& item : {Case{"--keep", HydrocapRecoveryPolicy::Keep},
                             Case{"--rename", HydrocapRecoveryPolicy::Rename},
                             Case{"--overwrite", HydrocapRecoveryPolicy::Overwrite},
                             Case{"--discard", HydrocapRecoveryPolicy::Discard}}) {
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
                   HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, RecoveryOptionsBelongToRecoverOnly)
{
    // 装到别的子命令上等于"以为设置生效了"，必须报错而不是安静忽略。
    expectRejected(parse({"--record", "--duration", "3", "--rename"}),
                   HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--status", "--dir", "."}), HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, RecoverRejectsRecordingOptions)
{
    expectRejected(parse({"--recover", "--output", "a.mp4"}), HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--recover", "--duration", "3"}), HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, RecoveryDirectoryRequiresValue)
{
    expectRejected(parse({"--recover", "--dir"}), HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--recover", "--dir="}), HydrocapErrorCode::InvalidArgument);
}

// ── 剪辑组（--trim / --split / --join） ────────────────────────────────────
//
// 这一组的重点不是"能解析"，而是"参数写错时在解析期就拒"：转码器的错误只剩一句
// libav 原文，用户看不出是哪个参数的问题。

TEST(CliParserTest, TrimAcceptsBeginEndAndOutput)
{
    const auto parsed = parse({"--trim", "--input", "a.mp4", "--begin", "1:30", "--end",
                               "0:02:00.500", "--output", "b.mp4"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    const HydrocapCliRequest& request = parsed.value();
    EXPECT_EQ(request.command, HydrocapCliCommand::Trim);
    ASSERT_EQ(request.inputs.size(), 1u);
    EXPECT_EQ(request.inputs.front(), std::filesystem::path{"a.mp4"});
    EXPECT_EQ(request.editOutput, std::filesystem::path{"b.mp4"});
    // 输出容器由扩展名决定，执行期直接用，避免两处判断。
    EXPECT_EQ(request.editContainer, "mp4");
    // 1:30 = 90 s；0:02:00.5 = 120.5 s。
    EXPECT_EQ(request.trimBegin.count(), 90LL * 1'000'000'000);
    EXPECT_EQ(request.trimEnd.count(), 120'500'000'000LL);
}

TEST(CliParserTest, TimeAcceptsPlainSecondsMinutesAndFractions)
{
    // 三种写法都认：纯秒（脚本省事）、M:SS、H:MM:SS.mmm。
    for (const auto& [text, expectedNs] :
         std::vector<std::pair<std::string, long long>>{{"90", 90'000'000'000LL},
                                                       {"1:30", 90'000'000'000LL},
                                                       {"0:01:30.5", 90'500'000'000LL},
                                                       {"0.25", 250'000'000LL},
                                                       {".5", 500'000'000LL}}) {
        const auto parsed = parse({"--trim", "--input", "a.mp4", "--begin", text, "--output",
                                   "b.mp4"});
        ASSERT_TRUE(parsed.ok()) << text << "：" << parsed.status().message();
        EXPECT_EQ(parsed.value().trimBegin.count(), expectedNs) << text;
    }
}

TEST(CliParserTest, MalformedTimeIsRejected)
{
    for (const char* text : {"", "abc", "1:2:3:4", "1.2345", "1:", ":30", "-5"}) {
        const auto parsed =
            parse({"--trim", "--input", "a.mp4", "--begin", text, "--output", "b.mp4"});
        ASSERT_FALSE(parsed.ok()) << "应当拒绝：" << text;
        EXPECT_EQ(parsed.status().code(), HydrocapErrorCode::InvalidArgument) << text;
    }
}

TEST(CliParserTest, MinusSignInAnyTimeFieldIsRejected)
{
    // `1:-30` 的负号在第二段：只判 `text.front() == '-'` 拦不到它，
    // 而 `parseUnsigned` 走的是 std::from_chars，对 signed 类型**接受**前导减号。
    // 修法是把负号判断下沉到 parseUnsigned，一处管住所有字段。
    for (const char* text : {"1:-30", "1:2:-3", "0:-0.5"}) {
        const auto parsed =
            parse({"--trim", "--input", "a.mp4", "--begin", text, "--output", "b.mp4"});
        ASSERT_FALSE(parsed.ok()) << "应当拒绝：" << text;
        EXPECT_EQ(parsed.status().code(), HydrocapErrorCode::InvalidArgument) << text;
    }
}

TEST(CliParserTest, AbsurdlyLargeTimeIsRejectedInsteadOfOverflowing)
{
    // 这些值都还在 long long 的**单字段**范围里（from_chars 不会报 range 错误），
    // 但换算成纳秒时 `totalSeconds * 1'000'000'000` 会越过 int64——
    // 有符号溢出是 UB，Release 下可能得到一个负的入点。必须在这里就拒掉。
    for (const char* text :
         {"9223372036854775807", "1000000000", "100000:0:0:0", "99999999999:0:0"}) {
        const auto parsed =
            parse({"--trim", "--input", "a.mp4", "--begin", text, "--output", "b.mp4"});
        ASSERT_FALSE(parsed.ok()) << "应当拒绝：" << text;
        EXPECT_EQ(parsed.status().code(), HydrocapErrorCode::InvalidArgument) << text;
    }
    // 边界内侧仍然要能过：11 年的时长上限，课堂录制用不到但也不该误伤。
    const auto accepted = parse(
        {"--trim", "--input", "a.mp4", "--begin", "100000:0:0", "--output", "b.mp4"});
    ASSERT_TRUE(accepted.ok()) << accepted.status().message();
    EXPECT_EQ(accepted.value().trimBegin.count(), 360'000'000'000'000'000LL);
}

TEST(CliParserTest, TrimRejectsEmptySpan)
{
    // --end 早于或等于 --begin 得到的是空片段，不该写出一个零长文件。
    expectRejected(parse({"--trim", "--input", "a.mp4", "--begin", "5", "--end", "5", "--output",
                          "b.mp4"}),
                   HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--trim", "--input", "a.mp4", "--begin", "5", "--end", "3", "--output",
                          "b.mp4"}),
                   HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, TrimWithoutEndMeansToTheTail)
{
    // --end 缺省是 0，转码器把它解释成"到结尾"，不是"零长度"。
    const auto parsed = parse({"--trim", "--input", "a.mp4", "--begin", "5", "--output", "b.mp4"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    EXPECT_EQ(parsed.value().trimEnd.count(), 0);
}

TEST(CliParserTest, TrimRequiresExactlyOneInputAndAnOutput)
{
    expectRejected(parse({"--trim", "--output", "b.mp4"}), HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--trim", "--input", "a.mp4"}), HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--trim", "--input", "a.mp4", "--input", "c.mp4", "--output", "b.mp4"}),
                   HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, TrimRejectsUnsupportedOutputExtension)
{
    // 扩展名决定容器，不认的扩展名必须现在拒，不能等到转码器里才失败。
    expectRejected(parse({"--trim", "--input", "a.mp4", "--output", "b.txt"}),
                   HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--trim", "--input", "a.mp4", "--output", "noext"}),
                   HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, SplitSortsPointsAndKeepsDirectory)
{
    const auto parsed = parse({"--split", "--input", "a.mp4", "--at", "6", "--at", "2",
                               "--out-dir", "E:\\parts"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    const HydrocapCliRequest& request = parsed.value();
    EXPECT_EQ(request.command, HydrocapCliCommand::Split);
    EXPECT_EQ(request.splitDirectory, std::filesystem::path{"E:\\parts"});
    // 刀口顺序不该取决于命令行里的书写顺序。
    ASSERT_EQ(request.splitPoints.size(), 2u);
    EXPECT_EQ(request.splitPoints[0].count(), 2LL * 1'000'000'000);
    EXPECT_EQ(request.splitPoints[1].count(), 6LL * 1'000'000'000);
}

TEST(CliParserTest, SplitRequiresPointsDirectoryAndSingleInput)
{
    expectRejected(parse({"--split", "--input", "a.mp4", "--out-dir", "d"}),
                   HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--split", "--input", "a.mp4", "--at", "2"}),
                   HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--split", "--out-dir", "d", "--at", "2"}),
                   HydrocapErrorCode::InvalidArgument);
    expectRejected(
        parse({"--split", "--input", "a.mp4", "--input", "b.mp4", "--at", "2", "--out-dir", "d"}),
        HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, SplitRejectsDuplicateAndZeroPoints)
{
    // 重复刀口会切出一个零长片段；0 位置没有可切的东西。
    expectRejected(parse({"--split", "--input", "a.mp4", "--at", "2", "--at", "2", "--out-dir",
                          "d"}),
                   HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--split", "--input", "a.mp4", "--at", "0", "--out-dir", "d"}),
                   HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, SplitRejectsOutputAndTrimOptions)
{
    // 拆产出多个文件，单个 --output 只能说明其中一段的去处。
    expectRejected(parse({"--split", "--input", "a.mp4", "--at", "2", "--out-dir", "d",
                          "--output", "b.mp4"}),
                   HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--split", "--input", "a.mp4", "--at", "2", "--out-dir", "d",
                          "--begin", "1"}),
                   HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, JoinKeepsInputOrder)
{
    const auto parsed =
        parse({"--join", "--input", "a.mp4", "--input", "b.mp4", "--output", "c.mp4"});
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    const HydrocapCliRequest& request = parsed.value();
    EXPECT_EQ(request.command, HydrocapCliCommand::Join);
    ASSERT_EQ(request.inputs.size(), 2u);
    // 顺序即拼接顺序，不能被排序或去重。
    EXPECT_EQ(request.inputs[0], std::filesystem::path{"a.mp4"});
    EXPECT_EQ(request.inputs[1], std::filesystem::path{"b.mp4"});
    EXPECT_EQ(request.editOutput, std::filesystem::path{"c.mp4"});
}

TEST(CliParserTest, JoinNeedsTwoInputsAndAnOutput)
{
    expectRejected(parse({"--join", "--input", "a.mp4", "--output", "c.mp4"}),
                   HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--join", "--input", "a.mp4", "--input", "b.mp4"}),
                   HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, JoinRejectsTrimAndSplitOptions)
{
    expectRejected(parse({"--join", "--input", "a.mp4", "--input", "b.mp4", "--output", "c.mp4",
                          "--begin", "1"}),
                   HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--join", "--input", "a.mp4", "--input", "b.mp4", "--output", "c.mp4",
                          "--at", "2"}),
                   HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, EditOptionsBelongToEditCommandsOnly)
{
    // `--record --input a.mp4` 看起来像"录进这个文件"，实际 --record 只会新建文件。
    expectRejected(parse({"--record", "--duration", "3", "--input", "a.mp4"}),
                   HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--status", "--at", "2"}), HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--recover", "--begin", "1"}), HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, EditCommandsRejectRecordingAndRecoveryOptions)
{
    expectRejected(parse({"--trim", "--input", "a.mp4", "--output", "b.mp4", "--fps", "30"}),
                   HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--trim", "--input", "a.mp4", "--output", "b.mp4", "--rename"}),
                   HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--join", "--input", "a.mp4", "--input", "b.mp4", "--output", "c.mp4",
                          "--duration", "3"}),
                   HydrocapErrorCode::InvalidArgument);
}

TEST(CliParserTest, EachEditCommandIsItsOwnCommand)
{
    // 三个剪辑子命令之间也互斥，和录制组一样。
    expectRejected(parse({"--trim", "--split"}), HydrocapErrorCode::InvalidArgument);
    expectRejected(parse({"--join", "--trim"}), HydrocapErrorCode::InvalidArgument);
}

} // namespace
} // namespace hydrocap::cli
