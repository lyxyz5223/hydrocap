// `--status` 那一行 JSON 与 session.json 读写工具的单元测试。
//
// 需求把这一行当接口（§5.7.4）：脚本按单行读、按固定字段名取值。所以这里钉的是
// "顺序固定、不出现换行与空格、必须字段一个不少"，以及写读两侧对反斜杠的处理——
// Windows 路径不转义会产出非法 JSON，脚本侧 json.loads 直接抛异常。

#include "cli/hydrocaplistatusjson.h"
#include "ipc/hydrocaplijson.h"

#include <gtest/gtest.h>

#include <limits>
#include <string>

namespace hydrocap::cli {
namespace {

// 这一组用例测的是 `--status` 那一行 JSON，取值/取值校验走的是共享层的 JSON 工具。
using ipc::jsonFindBool;
using ipc::jsonFindInteger;
using ipc::jsonFindString;
using ipc::jsonQuote;

TEST(CliJsonTest, QuotesAndBackslashesAreEscaped)
{
    EXPECT_EQ(jsonQuote("plain"), "\"plain\"");
    // 反斜杠必须先处理，否则 "\\\"" 会被转义成 "\\\\"" 之类的东西。
    EXPECT_EQ(jsonQuote("a\\b"), "\"a\\\\b\"");
    EXPECT_EQ(jsonQuote("say \"hi\""), "\"say \\\"hi\\\"\"");
    EXPECT_EQ(jsonQuote("tab\there"), "\"tab\\there\"");
    EXPECT_EQ(jsonQuote("line\nbreak"), "\"line\\nbreak\"");
}

TEST(CliJsonTest, FindReadsBackWhatQuoteWrote)
{
    const std::string document =
        std::string{"{\"path\":"} + jsonQuote("C:\\out\\a.mp4") + ",\"pid\":4242,\"ok\":true}";

    std::string path;
    ASSERT_TRUE(jsonFindString(document, "path", path));
    EXPECT_EQ(path, "C:\\out\\a.mp4");

    std::int64_t pid = 0;
    ASSERT_TRUE(jsonFindInteger(document, "pid", pid));
    EXPECT_EQ(pid, 4242);

    bool ok = false;
    ASSERT_TRUE(jsonFindBool(document, "ok", ok));
    EXPECT_TRUE(ok);
}

TEST(CliJsonTest, MissingKeysAndWrongTypesAreReported)
{
    const std::string document = "{\"pid\":\"not a number\",\"ok\":1}";

    std::string text;
    EXPECT_FALSE(jsonFindString(document, "absent", text));
    std::int64_t number = 0;
    EXPECT_FALSE(jsonFindInteger(document, "pid", number)) << "字符串不是整数";
    EXPECT_FALSE(jsonFindInteger(document, "absent", number));
    bool flag = false;
    EXPECT_FALSE(jsonFindBool(document, "ok", flag)) << "1 不是 JSON 布尔";
}

TEST(CliJsonTest, UnicodeEscapesAreDecoded)
{
    // 写侧不产出 \\u，但读侧要能吃下别人写的转义（手工改过、别的工具写过）。
    const std::string document = "{\"k\":\"a\\u4e2d b\"}";
    std::string value;
    ASSERT_TRUE(jsonFindString(document, "k", value));
    EXPECT_EQ(value, "a\xe4\xb8\xad b");
}

TEST(CliJsonTest, SurrogatePairsAreCombinedIntoOneCodePoint)
{
    // U+1F600 在 JSON 里是两个 \u 转义：高位代理 D83D + 低位代理 DE00。
    // 合成后是 4 字节 UTF-8，不能分两次各编成 3 字节。
    std::string value;
    ASSERT_TRUE(jsonFindString("{\"k\":\"\\ud83d\\ude00\"}", "k", value));
    EXPECT_EQ(value, "\xf0\x9f\x98\x80");

    // 孤立的代理不是合法字符，按损坏处理，不猜。
    EXPECT_FALSE(jsonFindString("{\"k\":\"\\ud83d\"}", "k", value));
    EXPECT_FALSE(jsonFindString("{\"k\":\"\\ude00\"}", "k", value));
}

TEST(CliStatusJsonTest, IdleOutputIsOneLineWithFixedFieldOrder)
{
    const std::string json = buildIdleStatusJson();
    EXPECT_EQ(json,
              "{\"state\":\"idle\",\"duration_sec\":0,\"frames_written\":0,\"avg_fps\":0.0,"
              "\"mem_mb\":0,\"cpu_pct\":0,\"paused\":false,\"dropped_frames\":0}");
    EXPECT_EQ(json.find('\n'), std::string::npos) << "契约要求单行";
    EXPECT_EQ(json.find(' '), std::string::npos) << "紧凑输出，不留空格";
}

TEST(CliStatusJsonTest, RecordingStateCarriesTheMeasuredValues)
{
    HydrocapStatusSnapshot snapshot;
    snapshot.state = port::HydrocapSessionState::Recording;
    snapshot.durationNs = 12'600'000'000; // 12.6 s → 取整 12
    snapshot.framesWritten = 361;
    snapshot.averageFps = 29.94;
    snapshot.droppedFrames = 7;
    snapshot.memoryMb = 512;
    snapshot.cpuPercent = 118;
    snapshot.output = std::filesystem::path{"C:\\out\\a.mp4"};

    const std::string json = buildStatusJson(snapshot);
    EXPECT_NE(json.find("\"state\":\"recording\""), std::string::npos);
    EXPECT_NE(json.find("\"duration_sec\":12"), std::string::npos) << "向下取整，不四舍五入";
    EXPECT_NE(json.find("\"frames_written\":361"), std::string::npos);
    EXPECT_NE(json.find("\"avg_fps\":29.9"), std::string::npos) << "1 位小数";
    EXPECT_NE(json.find("\"cpu_pct\":118"), std::string::npos) << "可以大于 100";
    EXPECT_NE(json.find("\"dropped_frames\":7"), std::string::npos);
    // 路径必须以转义后的形式出现，否则脚本侧解析会抛异常。
    EXPECT_NE(json.find("\"output\":\"C:\\\\out\\\\a.mp4\""), std::string::npos) << json;

    std::string path;
    ASSERT_TRUE(jsonFindString(json, "output", path));
    EXPECT_EQ(path, "C:\\out\\a.mp4");
}

TEST(CliStatusJsonTest, TransientStatesStillReadAsRecording)
{
    // 暂停与收尾都折叠成 recording：脚本在 --record 期间轮询时，
    // 文件还没写完就先看到 idle 会被理解成"录完了，去读文件吧"。
    for (const port::HydrocapSessionState state :
         {port::HydrocapSessionState::Preparing, port::HydrocapSessionState::Paused,
          port::HydrocapSessionState::Finalizing}) {
        HydrocapStatusSnapshot snapshot;
        snapshot.state = state;
        const std::string json = buildStatusJson(snapshot);
        EXPECT_NE(json.find("\"state\":\"recording\""), std::string::npos)
            << "state=" << static_cast<int>(state);
    }
}

TEST(CliStatusJsonTest, PausedFlagTracksTheRawState)
{
    HydrocapStatusSnapshot snapshot;
    snapshot.state = port::HydrocapSessionState::Paused;
    EXPECT_NE(buildStatusJson(snapshot).find("\"paused\":true"), std::string::npos);

    snapshot.state = port::HydrocapSessionState::Completed;
    EXPECT_NE(buildStatusJson(snapshot).find("\"paused\":false"), std::string::npos);
    EXPECT_NE(buildStatusJson(snapshot).find("\"state\":\"idle\""), std::string::npos);
}

TEST(CliStatusJsonTest, FallbackSnapshotUsesSessionRecordStatsAndHandlesLegacyDefaults)
{
    ipc::HydrocapSessionRecord live;
    live.state = "recording";
    live.durationMs = 10'000;
    live.framesWritten = 300;
    live.droppedFrames = 4;
    live.paused = false;
    live.output = std::filesystem::path{"C:\\out\\live.mp4"};

    const HydrocapStatusSnapshot liveSnap = buildFallbackStatusSnapshot(live, 256);
    EXPECT_EQ(liveSnap.state, port::HydrocapSessionState::Recording);
    EXPECT_EQ(liveSnap.durationNs, 10'000'000'000LL);
    EXPECT_EQ(liveSnap.framesWritten, 300U);
    EXPECT_EQ(liveSnap.droppedFrames, 4U);
    EXPECT_NEAR(liveSnap.averageFps, 30.0, 0.05);
    EXPECT_EQ(liveSnap.memoryMb, 256U);
    const std::string liveJson = buildStatusJson(liveSnap);
    EXPECT_NE(liveJson.find("\"duration_sec\":10"), std::string::npos);
    EXPECT_NE(liveJson.find("\"frames_written\":300"), std::string::npos);
    EXPECT_NE(liveJson.find("\"avg_fps\":30.0"), std::string::npos);
    EXPECT_NE(liveJson.find("\"dropped_frames\":4"), std::string::npos);
    EXPECT_NE(liveJson.find("\"paused\":false"), std::string::npos);

    // 旧版 session.json 仅带 state="paused"，不含统计字段与 paused 布尔值时仍正确降级。
    ipc::HydrocapSessionRecord legacyPaused;
    legacyPaused.state = "paused";
    legacyPaused.output = std::filesystem::path{"C:\\out\\legacy.mp4"};
    const HydrocapStatusSnapshot legacySnap = buildFallbackStatusSnapshot(legacyPaused, 128);
    EXPECT_EQ(legacySnap.state, port::HydrocapSessionState::Paused);
    EXPECT_EQ(legacySnap.durationNs, 0);
    EXPECT_EQ(legacySnap.framesWritten, 0U);
    EXPECT_DOUBLE_EQ(legacySnap.averageFps, 0.0);

    // 异常巨大的 durationMs 不应触发 int64 溢出变为负数。
    ipc::HydrocapSessionRecord huge;
    huge.state = "recording";
    huge.durationMs = std::numeric_limits<std::int64_t>::max();
    huge.framesWritten = 100;
    const HydrocapStatusSnapshot hugeSnap = buildFallbackStatusSnapshot(huge, 64);
    EXPECT_GT(hugeSnap.durationNs, 0);
}

} // namespace
} // namespace hydrocap::cli
