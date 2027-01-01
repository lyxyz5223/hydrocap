// `session.json` 的读写契约测试。
//
// 这一层是跨进程唯一的锚点：--start 写、--status / --stop 读、worker 每 200 ms 刷新。
// 读侧口径错一次，表现是"录制在跑但 --status 报 idle"，脚本会当成没录上。

#include "ipc/hydrocaplijson.h"
#include "ipc/hydrocaplisessionfile.h"

#include <gtest/gtest.h>

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <system_error>

namespace hydrocap::ipc {
namespace {

namespace fs = std::filesystem;

/**
 * @brief 一次测试用的临时目录。
 */
class TempDirectory {
public:
    TempDirectory()
    {
        static int s_counter = 0;
        m_path = fs::temp_directory_path()
            / ("hydrocap-cli-session-" + std::to_string(::GetCurrentProcessId()) + "-"
               + std::to_string(++s_counter));
        std::error_code error;
        fs::remove_all(m_path, error);
        fs::create_directories(m_path, error);
    }

    ~TempDirectory()
    {
        std::error_code error;
        fs::remove_all(m_path, error);
    }

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    /** @brief 目录路径。 @return 路径。 */
    [[nodiscard]] const fs::path& path() const noexcept { return m_path; }

private:
    fs::path m_path; /**< 临时目录。 */
};

/**
 * @brief 直接写一段文本到 session.json（模拟损坏或被手工改过的文件）。
 * @param[in] path 目标路径。
 * @param[in] text 内容。
 */
void writeRaw(const fs::path& path, const std::string& text)
{
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out << text;
}

/**
 * @brief 读整个文件。
 * @param[in] path 文件。
 * @return 内容。
 */
std::string readAll(const fs::path& path)
{
    std::ifstream in{path, std::ios::binary};
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

TEST(SessionFileTest, WorkerRecordSurvivesARoundTrip)
{
    TempDirectory dir;
    const fs::path path = dir.path() / "session.json";

    HydrocapSessionRecord written;
    written.pid = 4321;
    written.pipeName = "\\\\.\\pipe\\hydrocap.4321.7";
    written.output = fs::path{dir.path() / "out.mp4"};
    written.startedAt = "2026-11-26T10:00:00";
    written.state = "recording";

    ASSERT_TRUE(writeSessionRecord(path, written).ok());

    HydrocapSessionRecord read;
    ASSERT_TRUE(readSessionRecord(path, read));
    EXPECT_EQ(read.pid, 4321U);
    EXPECT_EQ(read.pipeName, written.pipeName);
    EXPECT_EQ(read.output, written.output);
    EXPECT_EQ(read.startedAt, written.startedAt);
    EXPECT_EQ(read.state, "recording");
    EXPECT_FALSE(read.foreground);
}

TEST(SessionFileTest, ForegroundRecordIsAcceptedWithoutAControlPipe)
{
    // 前台 --record 没有管道。这条记录以前会被当成损坏文件，--status 直接报 idle。
    TempDirectory dir;
    const fs::path path = dir.path() / "session.json";

    HydrocapSessionRecord written;
    written.pid = 1234;
    written.output = dir.path() / "fg.mp4";
    written.state = "recording";
    written.foreground = true;
    ASSERT_TRUE(writeSessionRecord(path, written).ok());

    // 字段必须真的落到盘上：读侧只认这个显式标记。
    EXPECT_NE(readAll(path).find("\"foreground\":true"), std::string::npos);

    HydrocapSessionRecord read;
    ASSERT_TRUE(readSessionRecord(path, read));
    EXPECT_TRUE(read.foreground);
    EXPECT_TRUE(read.pipeName.empty());
    EXPECT_EQ(read.pid, 1234U);
    EXPECT_EQ(read.output, written.output);
}

TEST(SessionFileTest, MissingPipeWithoutTheForegroundMarkIsTreatedAsCorrupt)
{
    TempDirectory dir;
    const fs::path path = dir.path() / "session.json";
    writeRaw(path, R"({"pid":99,"pipe":"","output":"out.mp4","state":"recording"})");

    HydrocapSessionRecord read;
    EXPECT_FALSE(readSessionRecord(path, read));
}

TEST(SessionFileTest, ForegroundRecordStillRequiresAnOutputPath)
{
    TempDirectory dir;
    const fs::path path = dir.path() / "session.json";
    writeRaw(path, R"({"pid":99,"pipe":"","output":"","foreground":true})");

    HydrocapSessionRecord read;
    EXPECT_FALSE(readSessionRecord(path, read));
}

TEST(SessionFileTest, BrokenPidIsRejected)
{
    TempDirectory dir;
    const fs::path path = dir.path() / "session.json";

    HydrocapSessionRecord read;
    writeRaw(path, R"({"pid":0,"pipe":"p","output":"o.mp4"})");
    EXPECT_FALSE(readSessionRecord(path, read));

    writeRaw(path, R"({"pid":-5,"pipe":"p","output":"o.mp4"})");
    EXPECT_FALSE(readSessionRecord(path, read));

    // 数字本身合法但超出 DWORD 范围。
    writeRaw(path, R"({"pid":9000000000000000000,"pipe":"p","output":"o.mp4"})");
    EXPECT_FALSE(readSessionRecord(path, read));

    // 超出 int64：无溢出检查的累加是未定义行为，可能绕过上面的范围判断。
    writeRaw(path, R"({"pid":99999999999999999999999,"pipe":"p","output":"o.mp4"})");
    EXPECT_FALSE(readSessionRecord(path, read));
}

TEST(SessionFileTest, MissingFileReadsAsNoRecording)
{
    TempDirectory dir;
    HydrocapSessionRecord read;
    EXPECT_FALSE(readSessionRecord(dir.path() / "nope.json", read));
}

TEST(SessionFileTest, RemoveDropsBothTheRecordAndItsTemporarySibling)
{
    TempDirectory dir;
    const fs::path path = dir.path() / "session.json";
    writeRaw(path, "{}");
    writeRaw(dir.path() / "session.json.tmp", "{}");

    removeSessionRecord(path);
    EXPECT_FALSE(fs::exists(path));
    EXPECT_FALSE(fs::exists(dir.path() / "session.json.tmp"));
}

TEST(JsonTest, IntegerOverflowIsRejectedInsteadOfWrapping)
{
    std::int64_t value = 0;
    EXPECT_TRUE(jsonFindInteger(R"({"n":123})", "n", value));
    EXPECT_EQ(value, 123);
    // 20 位以上：累加会在 int64 里溢出（UB），必须在乘之前拦住。
    EXPECT_FALSE(jsonFindInteger(R"({"n":99999999999999999999999})", "n", value));
    EXPECT_FALSE(jsonFindInteger(R"({"n":-99999999999999999999999})", "n", value));
    // 边界：int64 的负半轴比正半轴多一个值，-9223372036854775808 必须读得出来，
    // 而它的相反数 9223372036854775808 必须拒绝。
    ASSERT_TRUE(jsonFindInteger(R"({"n":-9223372036854775808})", "n", value));
    EXPECT_EQ(value, std::numeric_limits<std::int64_t>::min());
    ASSERT_TRUE(jsonFindInteger(R"({"n":9223372036854775807})", "n", value));
    EXPECT_EQ(value, std::numeric_limits<std::int64_t>::max());
    EXPECT_FALSE(jsonFindInteger(R"({"n":9223372036854775808})", "n", value));
}

TEST(SessionFileTest, SessionRecordPreservesStatsAndReadsLegacyJsonWithoutStats)
{
    TempDirectory dir;
    const fs::path path = dir.path() / "session.json";

    HydrocapSessionRecord written;
    written.pid = 2468;
    written.output = dir.path() / "live.mp4";
    written.startedAt = "2026-12-30T11:30:00";
    written.state = "paused";
    written.foreground = true;
    written.durationMs = 12345;
    written.framesWritten = 370;
    written.droppedFrames = 2;
    written.paused = true;
    ASSERT_TRUE(writeSessionRecord(path, written).ok());

    HydrocapSessionRecord read;
    ASSERT_TRUE(readSessionRecord(path, read));
    EXPECT_EQ(read.durationMs, 12345);
    EXPECT_EQ(read.framesWritten, 370U);
    EXPECT_EQ(read.droppedFrames, 2U);
    EXPECT_TRUE(read.paused);

    // 旧版不含统计字段的 session.json 必须向后兼容。
    writeRaw(path, R"({"pid":1357,"pipe":"","output":"legacy.mp4","state":"paused","foreground":true})");
    HydrocapSessionRecord legacy;
    ASSERT_TRUE(readSessionRecord(path, legacy));
    EXPECT_EQ(legacy.pid, 1357U);
    EXPECT_EQ(legacy.durationMs, 0);
    EXPECT_EQ(legacy.framesWritten, 0U);
    EXPECT_EQ(legacy.droppedFrames, 0U);
    EXPECT_TRUE(legacy.paused);
}

} // namespace
} // namespace hydrocap::ipc
