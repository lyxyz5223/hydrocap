#include "logging/hydrocaplog.h"
#include "runtime/hydrocapffmpegbridge.h"

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavutil/log.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace hydrocap::logging {
namespace {

using namespace std::chrono_literals;
using Path = std::filesystem::path;

class TempDirectory final {
public:
    TempDirectory()
    {
        static std::atomic<unsigned> sequence{0};
#ifdef _WIN32
        const auto pid = static_cast<unsigned long>(_getpid());
#else
        const auto pid = static_cast<unsigned long>(getpid());
#endif
        m_path = std::filesystem::temp_directory_path()
            / ("hydrocap-log-test-" + std::to_string(pid)
               + "-" + std::to_string(sequence.fetch_add(1)));
        std::filesystem::remove_all(m_path);
        std::filesystem::create_directories(m_path);
    }

    ~TempDirectory()
    {
        std::error_code error;
        std::filesystem::remove_all(m_path, error);
    }

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    const Path& path() const noexcept { return m_path; }
    Path operator/(std::string_view name) const { return m_path / std::string{name}; }

private:
    Path m_path;
};

std::string readFile(const Path& path)
{
    std::ifstream input(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

std::size_t occurrences(std::string_view text, std::string_view needle)
{
    std::size_t count = 0;
    for (auto at = text.find(needle); at != std::string_view::npos;
         at = text.find(needle, at + needle.size())) {
        ++count;
    }
    return count;
}

Options fileOptions(const TempDirectory& directory)
{
    Options options;
    options.file = directory / "hydrocap.log";
    options.diagnosticDirectory = directory / "diagnostics";
    options.level = Level::Info;
    return options;
}

TEST(LoggingTest, WritesSelectedLevelsToUnicodeFileWithoutDuplicatingMessages)
{
    const TempDirectory temporary;
    Options options = fileOptions(temporary);
    options.file = temporary / "中文 日志.log";
    {
        Session session(options);
        ASSERT_TRUE(fileReady());
        log(Level::Trace, "test.trace", "trace-hidden {}", 1);
        log(Level::Debug, "test.debug", "debug-hidden {}", 2);
        log(Level::Info, "test.info", "信息 {}", "成功");
        log(Level::Warn, "test.warn", "警告 {}", 3);
        log(Level::Error, "test.error", "错误 {}", 4);
        flush();
    }
    const std::string text = readFile(options.file);
    EXPECT_EQ(text.find("trace-hidden"), std::string::npos);
    EXPECT_EQ(text.find("debug-hidden"), std::string::npos);
    EXPECT_NE(text.find("[info] [T"), std::string::npos);
    EXPECT_NE(text.find("[test.info] 信息 成功"), std::string::npos);
    EXPECT_NE(text.find("[warning] [T"), std::string::npos);
    EXPECT_NE(text.find("[test.warn] 警告 3"), std::string::npos);
    EXPECT_NE(text.find("[error] [T"), std::string::npos);
    EXPECT_NE(text.find("[test.error] 错误 4"), std::string::npos);
}

TEST(LoggingTest, AggregatesAcrossWriterBatchesButSeparatesThreadsAndLevels)
{
    const TempDirectory temporary;
    Options options = fileOptions(temporary);
    std::uint64_t aggregated = 0;
    {
        Session session(options);
        write(Level::Info, "capture", "重复消息");
        std::this_thread::sleep_for(8ms); // 给写线程一个先取走首条记录的机会。
        for (int i = 1; i < 20; ++i) write(Level::Info, "capture", "重复消息");
        write(Level::Info, "capture", "另一条消息");
        write(Level::Warn, "capture", "重复消息");
        flush();
        aggregated = stats().aggregated;
        EXPECT_GE(aggregated, 19u);

        std::thread first([] { write(Level::Info, "worker", "两个线程的消息"); });
        std::thread second([] { write(Level::Info, "worker", "两个线程的消息"); });
        first.join();
        second.join();
        flush();
    }
    const std::string text = readFile(options.file);
    EXPECT_EQ(occurrences(text, "重复消息"), 2u) << text;
    EXPECT_NE(text.find("重复消息 [count=20 span="), std::string::npos) << text;
    // 刷新时还可能追加日志后端的计数汇总；这里定位业务告警本身。
    const auto warningPosition = text.find("[warning] [T");
    ASSERT_NE(warningPosition, std::string::npos);
    const auto warningEnd = text.find('\n', warningPosition);
    const auto warningLine = text.substr(warningPosition, warningEnd - warningPosition);
    EXPECT_NE(warningLine.find("[capture] 重复消息"), std::string::npos) << text;
    EXPECT_EQ(warningLine.find("[count="), std::string::npos);
    EXPECT_EQ(occurrences(text, "两个线程的消息"), 2u);
    EXPECT_EQ(text.find("两个线程的消息 [count="), std::string::npos);
    EXPECT_EQ(occurrences(text, "另一条消息"), 1u);
}

TEST(LoggingTest, WarningAndErrorBurstOverflowsToEmergencyWithoutCountingAsDropped)
{
    const TempDirectory temporary;
    Options options;
    options.diagnosticDirectory = temporary / "diagnostics";
    options.level = Level::Info;
    options.console = true;
    options.consoleLevel = Level::Trace;
    options.normalCapacity = 4;
    options.criticalCapacity = 2;
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool release = false;
    std::vector<std::string> lines;
    options.consoleWriter = [&](std::string_view message) {
        std::unique_lock lock(mutex);
        lines.emplace_back(message);
        if (message.find("BLOCK-WRITER") != std::string_view::npos) {
            entered = true;
            changed.notify_all();
            changed.wait(lock, [&] { return release; });
        }
    };
    {
        Session session(options);
        write(Level::Info, "test", "BLOCK-WRITER");
        {
            std::unique_lock lock(mutex);
            ASSERT_TRUE(changed.wait_for(lock, 5s, [&] { return entered; }));
        }
        for (int i = 0; i < 200; ++i) write(Level::Info, "flood", "flood " + std::to_string(i));
        for (int i = 0; i < 12; ++i) write(Level::Error, "critical", "critical " + std::to_string(i));
        EXPECT_GT(stats().droppedNormal, 0u);
        {
            std::lock_guard lock(mutex);
            release = true;
        }
        changed.notify_all();
        flush();
        const auto counters = stats();
        EXPECT_GT(counters.emergency, 0u);
        EXPECT_EQ(counters.droppedCritical, 0u);
    }
    bool sawCriticalInConsole = false;
    bool sawOverflowSummary = false;
    for (const auto& line : lines) {
        if (line.find("[error] [critical] critical 0") != std::string::npos) sawCriticalInConsole = true;
        if (line.find("[warn] [logging] totals: droppedNormal=") != std::string::npos) sawOverflowSummary = true;
    }
    EXPECT_TRUE(sawCriticalInConsole);
    EXPECT_TRUE(sawOverflowSummary);
    Path emergency;
    for (const auto& item : std::filesystem::directory_iterator(options.diagnosticDirectory)) {
        if (item.path().filename().u8string().starts_with(u8"emergency-")) emergency = item.path();
    }
    ASSERT_FALSE(emergency.empty());
    const std::string text = readFile(emergency);
    EXPECT_NE(text.find("[critical] critical 2"), std::string::npos);
    EXPECT_NE(text.find("critical 11"), std::string::npos);
}

TEST(LoggingTest, CriticalErrorsOvertakeOrdinaryRecordsNotYetTakenByWriter)
{
    const TempDirectory temporary;
    Options options;
    options.diagnosticDirectory = temporary / "diagnostics";
    options.level = Level::Info;
    options.normalCapacity = 256;
    options.console = true;
    options.consoleLevel = Level::Trace;
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool release = false;
    std::vector<std::string> lines;
    options.consoleWriter = [&](std::string_view message) {
        std::unique_lock lock(mutex);
        lines.emplace_back(message);
        if (message.find("BLOCK-WRITER") != std::string_view::npos) {
            entered = true;
            changed.notify_all();
            changed.wait(lock, [&] { return release; });
        }
    };
    {
        Session session(options);
        write(Level::Info, "test", "BLOCK-WRITER");
        {
            std::unique_lock lock(mutex);
            ASSERT_TRUE(changed.wait_for(lock, 5s, [&] { return entered; }));
        }
        for (int i = 0; i < 100; ++i) write(Level::Info, "flood", "ordinary " + std::to_string(i));
        write(Level::Error, "critical", "critical overtakes backlog");
        {
            std::lock_guard lock(mutex);
            release = true;
        }
        changed.notify_all();
        flush();
        EXPECT_EQ(stats().droppedNormal, 0u);
        EXPECT_EQ(stats().droppedCritical, 0u);
    }
    std::size_t critical = lines.size();
    std::size_t lastOrdinary = lines.size();
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find("[critical] critical overtakes backlog") != std::string::npos) critical = i;
        if (lines[i].find("[flood] ordinary 99") != std::string::npos) lastOrdinary = i;
    }
    ASSERT_LT(critical, lines.size());
    ASSERT_LT(lastOrdinary, lines.size());
    // 写线程当时只允许写完已经取走的一页；剩余普通积压要让位给新到的错误。
    EXPECT_LT(critical, lastOrdinary);
}

TEST(LoggingTest, OverflowSummaryIsPersistedOnceWithoutFeedingItsOwnCounters)
{
    const TempDirectory temporary;
    const Path blocker = temporary / "not-a-directory";
    {
        std::ofstream file(blocker, std::ios::binary);
        file << "occupied";
    }
    Options options;
    options.file = blocker / "hydrocap.log";
    options.diagnosticDirectory = temporary / "emergency-summary";
    options.level = Level::Info;
    {
        Session session(options);
        write(Level::Error, "test", "critical after open failure");
        flush();
        const auto first = stats();
        EXPECT_EQ(first.emergency, 2u);
        for (int i = 0; i < 3; ++i) {
            flush();
            std::this_thread::sleep_for(30ms);
        }
        std::this_thread::sleep_for(1100ms);
        flush();
        const auto after = stats();
        EXPECT_EQ(after.emergency, first.emergency);
        EXPECT_EQ(after.writeFailures, first.writeFailures);
        EXPECT_EQ(after.droppedCritical, first.droppedCritical);
    }
    Path emergency;
    for (const auto& item : std::filesystem::directory_iterator(options.diagnosticDirectory)) {
        if (item.path().filename().u8string().starts_with(u8"emergency-")) emergency = item.path();
    }
    ASSERT_FALSE(emergency.empty());
    EXPECT_EQ(occurrences(readFile(emergency), "totals: droppedNormal="), 1u);
}

TEST(LoggingTest, TruncationMarkerFitsInsideMessageAndSnapshotBudgets)
{
    const TempDirectory temporary;
    Options options = fileOptions(temporary);
    options.console = true;
    options.consoleLevel = Level::Warn;
    std::mutex mutex;
    std::vector<std::string> lines;
    options.consoleWriter = [&](std::string_view message) {
        std::lock_guard lock(mutex);
        lines.emplace_back(message);
    };
    {
        Session session(options);
        write(Level::Warn, "cap", std::string(9000, 'x'));
        submitSnapshot(std::string(300 * 1024, 's') + "\nEND\n");
        flush();
    }
    const std::string prefix = "[warn] [cap] ";
    std::string consoleBody;
    {
        std::lock_guard lock(mutex);
        for (const auto& line : lines) {
            if (!line.starts_with(prefix)) continue;
            consoleBody = line.substr(prefix.size());
            while (!consoleBody.empty() && (consoleBody.back() == '\n' || consoleBody.back() == '\r')) {
                consoleBody.pop_back();
            }
        }
    }
    ASSERT_FALSE(consoleBody.empty());
    EXPECT_LE(consoleBody.size(), 8192u);
    EXPECT_TRUE(consoleBody.ends_with("... [truncated]"));

    Path failure;
    for (const auto& item : std::filesystem::directory_iterator(options.diagnosticDirectory)) {
        if (item.path().filename().u8string().starts_with(u8"failure-")) failure = item.path();
    }
    ASSERT_FALSE(failure.empty());
    const std::string text = readFile(failure);
    const auto prefixAt = text.find("[failure] ");
    ASSERT_NE(prefixAt, std::string::npos);
    const auto bodyStart = prefixAt + std::string_view("[failure] ").size();
    const auto bodyEnd = text.find('\n', bodyStart);
    ASSERT_NE(bodyEnd, std::string::npos);
    auto snapshotBody = text.substr(bodyStart, bodyEnd - bodyStart);
    if (!snapshotBody.empty() && snapshotBody.back() == '\r') snapshotBody.pop_back();
    EXPECT_LE(snapshotBody.size(), 256u * 1024u);
    EXPECT_TRUE(snapshotBody.ends_with("... [truncated]"));
}

TEST(LoggingTest, FailureSnapshotBypassesNormalTrafficAndPreservesFirstCause)
{
    const TempDirectory temporary;
    Options options = fileOptions(temporary);
    {
        Session session(options);
        write(Level::Info, "session", "ordinary background");
        submitSnapshot("FIRST ROOT CAUSE codec_open=-12\nstate=Running frames=10\n");
        for (int i = 0; i < 100; ++i) write(Level::Info, "session", "background " + std::to_string(i));
        flush();
        EXPECT_EQ(stats().droppedSnapshots, 0u);
        EXPECT_EQ(stats().droppedCritical, 0u);
    }
    Path failure;
    for (const auto& item : std::filesystem::directory_iterator(options.diagnosticDirectory)) {
        if (item.path().filename().u8string().starts_with(u8"failure-")) failure = item.path();
    }
    ASSERT_FALSE(failure.empty());
    const std::string snapshot = readFile(failure);
    EXPECT_NE(snapshot.find("[error] [T"), std::string::npos);
    EXPECT_NE(snapshot.find("[failure] FIRST ROOT CAUSE codec_open=-12\nstate=Running frames=10"), std::string::npos);
    // 快照走独立故障文件，不排在也会被轮换的普通日志后面。
    EXPECT_EQ(readFile(options.file).find("FIRST ROOT CAUSE"), std::string::npos);
    EXPECT_NE(readFile(options.file).find("[session] ordinary background"), std::string::npos);
}

TEST(LoggingTest, RotatesBySizeAndKeepsConfiguredNumberOfBackups)
{
    const TempDirectory temporary;
    Options options = fileOptions(temporary);
    options.rotationBytes = 512;
    options.backups = 2;
    {
        Session session(options);
        for (int i = 0; i < 120; ++i) {
            write(Level::Info, "rotate", "rotation line " + std::to_string(i)
                                              + " padding padding padding padding padding");
        }
        flush();
    }
    EXPECT_TRUE(std::filesystem::exists(temporary / "hydrocap.log"));
    EXPECT_TRUE(std::filesystem::exists(temporary / "hydrocap.1.log"));
    EXPECT_TRUE(std::filesystem::exists(temporary / "hydrocap.2.log"));
    EXPECT_FALSE(std::filesystem::exists(temporary / "hydrocap.3.log"));
    EXPECT_NE(readFile(temporary / "hydrocap.log").find("rotation line 119"), std::string::npos);
    EXPECT_FALSE(readFile(temporary / "hydrocap.1.log").empty());
}

TEST(LoggingTest, FileOpenFailureSwitchesWarningsToEmergencyDiagnostics)
{
    const TempDirectory temporary;
    const Path blocker = temporary / "not-a-directory";
    {
        std::ofstream file(blocker, std::ios::binary);
        file << "occupied";
    }
    Options options = fileOptions(temporary);
    options.file = blocker / "hydrocap.log";
    options.diagnosticDirectory = temporary / "emergency-dir";
    {
        Session session(options);
        EXPECT_FALSE(fileReady());
        write(Level::Error, "test", "critical after open failure");
        flush();
        EXPECT_GT(stats().writeFailures, 0u);
        EXPECT_EQ(stats().droppedCritical, 0u);
    }
    Path emergency;
    for (const auto& item : std::filesystem::directory_iterator(options.diagnosticDirectory)) {
        if (item.path().filename().u8string().starts_with(u8"emergency-")) emergency = item.path();
    }
    ASSERT_FALSE(emergency.empty());
    const std::string text = readFile(emergency);
    EXPECT_NE(text.find("Cannot open log file"), std::string::npos);
    EXPECT_NE(text.find("critical after open failure"), std::string::npos);
}

TEST(LoggingTest, ProfileEnvironmentLowersThresholdToTrace)
{
#ifdef _WIN32
    char* previous = nullptr;
    std::size_t previousSize = 0;
    _dupenv_s(&previous, &previousSize, "HYDROCAP_PROFILE");
    ASSERT_EQ(_putenv_s("HYDROCAP_PROFILE", "1"), 0);
    struct Restore {
        char* previous;
        ~Restore()
        {
            _putenv_s("HYDROCAP_PROFILE", previous ? previous : "");
            std::free(previous);
        }
    } restore{previous};
#else
    const char* previous = std::getenv("HYDROCAP_PROFILE");
    const std::string saved = previous ? previous : "";
    ASSERT_EQ(setenv("HYDROCAP_PROFILE", "1", 1), 0);
    struct Restore {
        std::string previous;
        ~Restore() { previous.empty() ? unsetenv("HYDROCAP_PROFILE") : setenv("HYDROCAP_PROFILE", previous.c_str(), 1); }
    } restore{saved};
#endif
    const TempDirectory temporary;
    Options options = fileOptions(temporary);
    options.level = Level::Error;
    {
        Session session(options);
        log(Level::Trace, "profile.test", "trace-is-visible {}", 42);
        flush();
    }
    EXPECT_NE(readFile(options.file).find("trace-is-visible 42"), std::string::npos);
}

TEST(LoggingTest, FfmpegBridgeMapsLevelsCategoriesAndSuppressesFilteredDebug)
{
    const TempDirectory temporary;
    Options options = fileOptions(temporary);
    options.level = Level::Info;
    {
        Session session(options);
        runtime::installFfmpegLogBridge();
        av_log(nullptr, AV_LOG_ERROR, "ffmpeg 中文错误 %d\n", 42);
        av_log(nullptr, AV_LOG_DEBUG, "filtered-debug %d\n", 7);

        struct FakeContext {
            const AVClass* av_class;
        };
        AVClass avClass{};
        avClass.class_name = "demo";
        avClass.version = LIBAVUTIL_VERSION_INT;
        FakeContext context{&avClass};
        av_log(&context, AV_LOG_WARNING, "context warning %s\n", "value");
        flush();
    }
    const std::string text = readFile(options.file);
    EXPECT_NE(text.find(" [ffmpeg] ffmpeg 中文错误 42"), std::string::npos) << text;
    EXPECT_NE(text.find(" [ffmpeg.demo] "), std::string::npos) << text;
    EXPECT_NE(text.find("context warning value"), std::string::npos) << text;
    EXPECT_EQ(text.find("filtered-debug"), std::string::npos) << text;
}

TEST(LoggingTest, FileAndConsoleThresholdsAreAppliedPerDestination)
{
    // 终端门槛更低：Trace/Debug 只能进终端，不能借“终端接受”落进 Info 门槛的文件。
    {
        const TempDirectory temporary;
        Options options = fileOptions(temporary);
        options.level = Level::Info;
        options.console = true;
        options.consoleLevel = Level::Trace;
        std::mutex mutex;
        std::vector<std::string> lines;
        options.consoleWriter = [&](std::string_view message) {
            std::lock_guard lock(mutex);
            lines.emplace_back(message);
        };
        {
            Session session(options);
            write(Level::Trace, "threshold", "console-trace-only");
            write(Level::Debug, "threshold", "console-debug-only");
            write(Level::Info, "threshold", "both-info");
            flush();
            EXPECT_EQ(stats().droppedNormal, 0u);
        }
        const std::string file = readFile(options.file);
        EXPECT_EQ(file.find("console-trace-only"), std::string::npos) << file;
        EXPECT_EQ(file.find("console-debug-only"), std::string::npos) << file;
        EXPECT_NE(file.find("both-info"), std::string::npos) << file;
        std::string console;
        {
            std::lock_guard lock(mutex);
            for (const auto& line : lines) console += line;
        }
        EXPECT_NE(console.find("console-trace-only"), std::string::npos) << console;
        EXPECT_NE(console.find("console-debug-only"), std::string::npos) << console;
        EXPECT_NE(console.find("both-info"), std::string::npos) << console;
    }
    // 文件门槛更高：Warn 只进终端，Error 才同时写文件。
    {
        const TempDirectory temporary;
        Options options = fileOptions(temporary);
        options.level = Level::Error;
        options.console = true;
        options.consoleLevel = Level::Warn;
        std::mutex mutex;
        std::vector<std::string> lines;
        options.consoleWriter = [&](std::string_view message) {
            std::lock_guard lock(mutex);
            lines.emplace_back(message);
        };
        {
            Session session(options);
            write(Level::Warn, "threshold", "console-warn-only");
            write(Level::Error, "threshold", "both-error");
            flush();
            EXPECT_EQ(stats().droppedNormal, 0u);
        }
        const std::string file = readFile(options.file);
        EXPECT_EQ(file.find("console-warn-only"), std::string::npos) << file;
        EXPECT_NE(file.find("both-error"), std::string::npos) << file;
        std::string console;
        {
            std::lock_guard lock(mutex);
            for (const auto& line : lines) console += line;
        }
        EXPECT_NE(console.find("console-warn-only"), std::string::npos) << console;
        EXPECT_NE(console.find("both-error"), std::string::npos) << console;
    }
}

TEST(LoggingTest, OpenFailureCountsDroppedNormalAndReportsTotals)
{
    const TempDirectory temporary;
    const Path blocker = temporary / "not-a-directory";
    {
        std::ofstream file(blocker, std::ios::binary);
        file << "occupied";
    }
    Options options = fileOptions(temporary);
    options.file = blocker / "hydrocap.log";
    options.diagnosticDirectory = temporary / "emergency-open";
    options.level = Level::Info;
    {
        Session session(options);
        ASSERT_FALSE(fileReady());
        write(Level::Info, "loss", "ordinary after open failure 1");
        write(Level::Info, "loss", "ordinary after open failure 2");
        flush();
        const auto after = stats();
        EXPECT_FALSE(fileReady());
        EXPECT_GE(after.writeFailures, 1u);
        EXPECT_EQ(after.droppedNormal, 2u);
    }
    Path emergency;
    for (const auto& item : std::filesystem::directory_iterator(options.diagnosticDirectory)) {
        if (item.path().filename().u8string().starts_with(u8"emergency-")) emergency = item.path();
    }
    ASSERT_FALSE(emergency.empty());
    const std::string text = readFile(emergency);
    EXPECT_NE(text.find("totals: droppedNormal=2 "), std::string::npos) << text;
}

TEST(LoggingTest, RuntimeWriteFailureCountsDroppedNormalAfterRotationFails)
{
    const TempDirectory temporary;
    // backups=1 时轮转需要把 hydrocap.log 改名为 hydrocap.1.log；预先放一个同名目录，
    // 让第二条记录触发轮转时改名失败并抛出，走到运行期写失败而不是打开失败的分支。
    std::filesystem::create_directory(temporary / "hydrocap.1.log");
    Options options = fileOptions(temporary);
    options.level = Level::Info;
    options.rotationBytes = 128;
    options.backups = 1;
    options.diagnosticDirectory = temporary / "diagnostics";
    {
        Session session(options);
        ASSERT_TRUE(fileReady());
        write(Level::Info, "loss", "first");
        flush();
        ASSERT_TRUE(fileReady());
        write(Level::Info, "loss",
              "second message that pushes the sink over the rotation limit and fails to rotate");
        write(Level::Info, "loss", "third ordinary after write failure");
        flush();
        const auto after = stats();
        EXPECT_FALSE(fileReady());
        EXPECT_EQ(after.writeFailures, 1u);
        EXPECT_EQ(after.droppedNormal, 2u);
    }
    Path emergency;
    for (const auto& item : std::filesystem::directory_iterator(options.diagnosticDirectory)) {
        if (item.path().filename().u8string().starts_with(u8"emergency-")) emergency = item.path();
    }
    ASSERT_FALSE(emergency.empty());
    const std::string text = readFile(emergency);
    EXPECT_NE(text.find("totals: droppedNormal=2 "), std::string::npos) << text;
}

TEST(LoggingTest, PeriodicRefreshKeepsTotalsAndFlushBarrierWhileBacklogged)
{
    const TempDirectory temporary;
    Options options;
    options.level = Level::Info;
    options.console = true;
    options.consoleLevel = Level::Trace;
    options.normalCapacity = 1024;
    options.diagnosticDirectory = temporary / "diagnostics";
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::string> lines;
    options.consoleWriter = [&](std::string_view message) {
        // 放慢写线程，让普通队列在 1 秒刷新点仍有上千条积压；同时制造队列溢出，
        // 使 reportOverflow() 在积压期间产出可观察的 totals 汇总。
        std::this_thread::sleep_for(1ms);
        std::lock_guard lock(mutex);
        lines.emplace_back(message);
        changed.notify_all();
    };
    Session session(options);
    std::atomic<bool> running{true};
    std::thread producer([&] {
        std::uint64_t i = 0;
        while (running.load(std::memory_order_relaxed)) {
            write(Level::Info, "flood", "backlog " + std::to_string(i++));
            if ((i & 31u) == 0) std::this_thread::sleep_for(100us);
        }
    });
    bool sawTotals = false;
    {
        std::unique_lock lock(mutex);
        sawTotals = changed.wait_for(lock, 10s, [&] {
            return std::any_of(lines.begin(), lines.end(), [](const std::string& line) {
                return line.find("[warn] [logging] totals: droppedNormal=") != std::string::npos;
            });
        });
    }
    // 生产者仍在运行时写线程还积压着大量记录，此时就应已产出周期汇总，而不是等排空。
    EXPECT_TRUE(sawTotals);
    EXPECT_GT(stats().droppedNormal, 0u);
    running.store(false);
    producer.join();
    // 队列此刻仍接近容量上限；先让写线程排掉一批腾出位置，避免哨兵记录本身被容量丢弃。
    std::this_thread::sleep_for(200ms);
    write(Level::Info, "barrier", "BARRIER-SENTINEL");
    flush();
    bool sentinel = false;
    std::size_t summaryIndex = lines.size();
    std::size_t lastFloodIndex = lines.size();
    {
        std::lock_guard lock(mutex);
        for (std::size_t i = 0; i < lines.size(); ++i) {
            if (summaryIndex == lines.size()
                && lines[i].find("[warn] [logging] totals: droppedNormal=") != std::string::npos) {
                summaryIndex = i;
            }
            if (lines[i].find("[flood] backlog ") != std::string::npos) lastFloodIndex = i;
            if (lines[i].find("[barrier] BARRIER-SENTINEL") != std::string::npos) sentinel = true;
        }
    }
    // flush() 返回时调用前已入队的哨兵必须已经写出（屏障不能在积压期间提前完成）。
    ASSERT_TRUE(sentinel);
    ASSERT_LT(summaryIndex, lines.size());
    EXPECT_LT(summaryIndex, lastFloodIndex);
}

TEST(LoggingTest, FlushBarrierCompletesForEarlierRecordsWhileProducerKeepsRunning)
{
    const TempDirectory temporary;
    Options options;
    options.level = Level::Info;
    options.console = true;
    options.consoleLevel = Level::Trace;
    options.normalCapacity = 256;
    options.diagnosticDirectory = temporary / "diagnostics";
    options.consoleWriter = [](std::string_view) { std::this_thread::sleep_for(1ms); };
    Session session(options);
    std::atomic<bool> running{true};
    std::thread producer([&] {
        std::uint64_t i = 0;
        while (running.load(std::memory_order_relaxed)) {
            write(Level::Info, "flood", "backlog " + std::to_string(i++));
            if ((i & 31u) == 0) std::this_thread::sleep_for(100us);
        }
    });
    std::this_thread::sleep_for(400ms);
    EXPECT_GT(stats().droppedNormal, 0u);
    std::atomic<bool> flushed{false};
    std::thread flusher([&] {
        flush();
        flushed.store(true, std::memory_order_release);
    });
    const bool stillProducing = [&] {
        const auto deadline = std::chrono::steady_clock::now() + 8s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (flushed.load(std::memory_order_acquire)) return running.load();
            std::this_thread::sleep_for(10ms);
        }
        return false;
    }();
    // 先让持续生产者停下，确保即使断言失败也不会把写线程/测试线程永远留在阻塞里。
    running.store(false);
    producer.join();
    flusher.join();
    EXPECT_TRUE(stillProducing);
}

TEST(LoggingTest, AggregatedSuffixStaysWithinMessageBudget)
{
    const TempDirectory temporary;
    Options options;
    options.level = Level::Info;
    options.console = true;
    options.consoleLevel = Level::Trace;
    options.diagnosticDirectory = temporary / "diagnostics";
    std::mutex mutex;
    std::vector<std::string> lines;
    options.consoleWriter = [&](std::string_view message) {
        std::lock_guard lock(mutex);
        lines.emplace_back(message);
    };
    const std::string full(8192, 'x');
    const std::string nearLimit(8100, 'y');
    {
        Session session(options);
        write(Level::Info, "cap", full);
        write(Level::Info, "cap", full);
        write(Level::Info, "cap", nearLimit);
        write(Level::Info, "cap", nearLimit);
        flush();
        EXPECT_EQ(stats().aggregated, 2u);
    }
    std::string fullBody, nearBody;
    {
        std::lock_guard lock(mutex);
        for (const auto& line : lines) {
            const std::string prefix = "[info] [cap] ";
            if (!line.starts_with(prefix)) continue;
            auto body = line.substr(prefix.size());
            while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) body.pop_back();
            if (body.starts_with('x')) fullBody = std::move(body);
            else if (body.starts_with('y')) nearBody = std::move(body);
        }
    }
    ASSERT_FALSE(fullBody.empty());
    EXPECT_LE(fullBody.size(), 8192u);
    EXPECT_TRUE(fullBody.ends_with("... [truncated]")) << fullBody.size();
    ASSERT_FALSE(nearBody.empty());
    EXPECT_LE(nearBody.size(), 8192u);
    EXPECT_NE(nearBody.find(" [count=2 span="), std::string::npos) << nearBody.size();
    EXPECT_TRUE(nearBody.ends_with("ms]")) << nearBody.size();
}

TEST(LoggingTest, ThreadIdReuseDoesNotMergeAcrossThreadLifetimes)
{
    const TempDirectory temporary;
    Options options = fileOptions(temporary);
    {
        Session session(options);
        // 顺序创建/销毁短命线程：Windows 常把刚退出的线程 ID 立刻发给下一个线程。
        // 聚合键必须是线程首次使用时领取的序号，而不是可复用的 OS 线程 ID。
        for (int i = 0; i < 24; ++i) {
            std::thread worker([] { write(Level::Info, "worker", "同一线程复用消息"); });
            worker.join();
        }
        flush();
        EXPECT_EQ(stats().aggregated, 0u);
    }
    const std::string text = readFile(options.file);
    EXPECT_EQ(occurrences(text, "同一线程复用消息"), 24u) << text;
    EXPECT_EQ(text.find("同一线程复用消息 [count="), std::string::npos);
    EXPECT_NE(text.find(" [info] [T"), std::string::npos);
}

TEST(LoggingTest, HighWatermarkEmitsThrottledWarningAt85Percent)
{
    const TempDirectory temporary;
    Options options = fileOptions(temporary);
    options.normalCapacity = 10;
    options.console = true;
    std::mutex gate;
    std::condition_variable gateCv;
    bool releaseWriter = false;
    bool writerPaused = false;
    options.consoleWriter = [&](std::string_view) {
        std::unique_lock lock(gate);
        if (!releaseWriter) {
            writerPaused = true;
            gateCv.notify_all();
            gateCv.wait(lock, [&] { return releaseWriter; });
        }
    };
    {
        Session session(options);
        // 第 1 条触发 writer 进入阻塞回调，后续 9 条填满 90% (>= 85%) 触发高水位告警。
        write(Level::Info, "burst", "block-writer");
        {
            std::unique_lock lock(gate);
            gateCv.wait_for(lock, std::chrono::seconds(2), [&] { return writerPaused; });
        }
        for (int i = 0; i < 9; ++i) {
            write(Level::Info, "burst", "fill-" + std::to_string(i));
        }
        {
            std::lock_guard lock(gate);
            releaseWriter = true;
        }
        gateCv.notify_all();
        flush();

        // 10 秒节流窗口内再次触发不应重复记数。
        const auto firstCount = stats().highWatermarkWarnings;
        EXPECT_EQ(firstCount, 1u);
    }
    const std::string text = readFile(options.file);
    EXPECT_NE(text.find("normal log queue high watermark"), std::string::npos) << text;
}

TEST(LoggingTest, PruneDiagnosticsEnforcesByteCapWhileSkippingActivePid)
{
    const TempDirectory temporary;
    const auto dir = temporary.path() / "diag";
    std::filesystem::create_directories(dir);

    const auto writeSized = [&](const std::string& name, std::size_t bytes,
                                std::chrono::hours ageHours) {
        const auto path = dir / name;
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out << std::string(bytes, 'x');
        }
        std::error_code ec;
        std::filesystem::last_write_time(
            path, std::filesystem::file_time_type::clock::now() - ageHours, ec);
        return path;
    };

    const auto oldDead1 = writeSized("worker-999991.log", 2048, std::chrono::hours(5));
    const auto oldDead2 = writeSized("worker-999992.log", 2048, std::chrono::hours(3));
    const auto recentDead = writeSized("worker-999993.log", 1024, std::chrono::hours(1));
#ifdef _WIN32
    const auto selfPid = static_cast<unsigned long>(_getpid());
#else
    const auto selfPid = static_cast<unsigned long>(getpid());
#endif
    const auto activeSelf =
        writeSized("worker-" + std::to_string(selfPid) + ".log", 2048, std::chrono::hours(10));

    // 上限 3500 字节：当前存活进程(2048B)必须保留，最旧的死进程日志被依次清理直到 <= 3500B。
    pruneDiagnosticsDirectory(dir, 3500);

    EXPECT_TRUE(std::filesystem::exists(activeSelf)) << "正在运行的当前进程日志不能被删除";
    EXPECT_FALSE(std::filesystem::exists(oldDead1)) << "最旧的非存活日志应被容量上限清理";
    EXPECT_FALSE(std::filesystem::exists(oldDead2)) << "次旧的非存活日志应被容量上限清理";
    EXPECT_TRUE(std::filesystem::exists(recentDead)) << "未超上限的最新日志应保留";
}

} // namespace
} // namespace hydrocap::logging
