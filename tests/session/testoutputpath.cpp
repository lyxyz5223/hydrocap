// 输出路径与文件名模板：把"时刻"变成入参，才能在测试里断言确定的结果。

#include "session/hydrocapoutputpath.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>

namespace hydrocap {
namespace {

/**
 * @brief 造一个"本地时间 2026-11-15 23:04:27"的时刻。
 * @return 系统时钟时间点。
 * @note 用 mktime 而不是硬编码 epoch 秒：模板是按**本地时区**展开的，
 *       硬编码会在不同时区的机器上得到不同结果。
 */
std::chrono::system_clock::time_point fixedTime()
{
    std::tm local{};
    local.tm_year = 2026 - 1900;
    local.tm_mon = 11 - 1;
    local.tm_mday = 15;
    local.tm_hour = 23;
    local.tm_min = 4;
    local.tm_sec = 27;
    local.tm_isdst = -1;
    return std::chrono::system_clock::from_time_t(std::mktime(&local));
}

TEST(OutputPathTest, ExpandsDateAndTimeTokens)
{
    const auto now = fixedTime();
    EXPECT_EQ(session::expandNameTemplate("{date}_{time}", now), "20261115_230427");
    EXPECT_EQ(session::expandNameTemplate("{datetime}", now), "20261115_230427");
    EXPECT_EQ(session::expandNameTemplate("hydrocap_{date}", now), "hydrocap_20261115");
}

TEST(OutputPathTest, KeepsUnknownTokensAndSanitizesSeparators)
{
    const auto now = fixedTime();
    EXPECT_EQ(session::expandNameTemplate("clip-{unknown}", now), "clip-{unknown}");
    // 模板来自配置文件，不该有能力把产物写到别的目录去。
    EXPECT_EQ(session::expandNameTemplate("../escape", now), ".._escape");
    EXPECT_EQ(session::expandNameTemplate("a/b:c", now), "a_b_c");
}

TEST(OutputPathTest, FallsBackToAUsableName)
{
    const auto now = fixedTime();
    EXPECT_EQ(session::expandNameTemplate("", now), "hydrocap");
    EXPECT_EQ(session::expandNameTemplate("   ", now), "hydrocap");
    EXPECT_EQ(session::expandNameTemplate("name.", now), "name") << "Windows 会丢掉结尾的点";
}

TEST(OutputPathTest, ResolvesPathWithContainerExtension)
{
    config::HydrocapOutputConfig output;
    output.directory = std::filesystem::temp_directory_path() / "hydrocap-outputpath-test";
    output.nameTemplate = "sample";
    output.container = "mkv";

    const auto path = session::resolveOutputPath(output, fixedTime());
    ASSERT_TRUE(path.ok()) << path.status().message();
    EXPECT_EQ(path.value().filename(), "sample.mkv");
    EXPECT_EQ(path.value().parent_path(), output.directory);

    output.container = "mp4";
    const auto mp4 = session::resolveOutputPath(output, fixedTime());
    ASSERT_TRUE(mp4.ok()) << mp4.status().message();
    EXPECT_EQ(mp4.value().filename(), "sample.mp4");
}

TEST(OutputPathTest, AvoidsOverwritingAnExistingRecording)
{
    config::HydrocapOutputConfig output;
    output.directory = std::filesystem::temp_directory_path() / "hydrocap-outputpath-test";
    output.nameTemplate = "duplicate";
    output.container = "mp4";

    std::error_code error;
    std::filesystem::remove_all(output.directory, error);
    std::filesystem::create_directories(output.directory, error);
    ASSERT_FALSE(error);

    const auto first = session::resolveOutputPath(output, fixedTime());
    ASSERT_TRUE(first.ok()) << first.status().message();
    {
        std::ofstream placeholder{first.value()};
        ASSERT_TRUE(placeholder.good());
    }

    const auto second = session::resolveOutputPath(output, fixedTime());
    ASSERT_TRUE(second.ok()) << second.status().message();
    EXPECT_EQ(second.value().filename(), "duplicate-1.mp4")
        << "重名时加序号，不覆盖已录好的素材";

    std::filesystem::remove_all(output.directory, error);
}

TEST(OutputPathTest, TreatsAnInProgressPartFileAsTakenToo)
{
    // 录制期写的是 `<成品>.part`，成品要等收尾才出现。只查成品名的话，第二个会话
    // 在第一个会话的整个录制期间都能算出同一个路径，接着 avio_open(WRITE) 把它正在
    // 写的文件截断——两段素材一起废掉。
    config::HydrocapOutputConfig output;
    output.directory = std::filesystem::temp_directory_path() / "hydrocap-outputpath-test";
    output.nameTemplate = "inprogress";
    output.container = "mp4";

    std::error_code error;
    std::filesystem::remove_all(output.directory, error);
    std::filesystem::create_directories(output.directory, error);
    ASSERT_FALSE(error);

    {
        // 只放 `.part`，故意不放成品名。
        std::ofstream inProgress{output.directory / "inprogress.mp4.part"};
        ASSERT_TRUE(inProgress.good());
    }

    const auto resolved = session::resolveOutputPath(output, fixedTime());
    ASSERT_TRUE(resolved.ok()) << resolved.status().message();
    EXPECT_EQ(resolved.value().filename(), "inprogress-1.mp4")
        << "正在录的 .part 也算占用：换个名字，别截断别人正在写的文件";

    std::filesystem::remove_all(output.directory, error);
}

TEST(OutputPathTest, RefusesToGuessWhenExistenceCannotBeChecked)
{
    // 老写法是 `while (exists(candidate, error) && !error && ...)`：error 一置位
    // 循环就安静退出，然后把"可能已存在"的候选交出去——一个查不清的路径会盖掉
    // 用户上一段素材。这里要求明确失败。
    //
    // 怎么造出 error：普通非法字符（`?`）与超长路径都被 MSVC 当成 not_found
    // （error 保持 0），`C:\System Volume Information` 也返回"找不到"。实测能稳定
    // 拿到 ERROR_INVALID_PARAMETER(87) 的只有 `\\?\` 设备命名空间下的非法组合，
    // 而且它不依赖权限与磁盘状态。
    config::HydrocapOutputConfig output;
    output.directory = std::filesystem::path{"\\\\?\\NUL"};
    output.nameTemplate = "probe";
    output.container = "mp4";

    const auto resolved = session::resolveOutputPath(output, fixedTime());

    ASSERT_FALSE(resolved.ok()) << "判不清是否重名时必须报错，不能猜";
    EXPECT_EQ(resolved.status().code(), HydrocapErrorCode::IoError);
    EXPECT_NE(resolved.status().message().find("cannot check"), std::string::npos)
        << resolved.status().message();
}

} // namespace
} // namespace hydrocap
