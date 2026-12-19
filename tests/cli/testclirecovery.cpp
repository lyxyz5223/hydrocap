// 残留 `.part` 收尾的行为测试。
//
// 用假封装器工厂：这一层要验的是"改名 / 重封装 / 冲突策略 / 删源"几件事，
// 与真实容器的字节无关。真容器那条路由 tests/session 的 testrecoverpart.cpp 覆盖。

#include "ipc/hydrocaplirecovery.h"

#include <gtest/gtest.h>

#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace hydrocap::ipc {
namespace {

namespace fs = std::filesystem;

/**
 * @brief 假重封装器：把源内容复制到目标，模拟"换容器成功"。
 */
class FakeRemuxer final : public port::IHydrocapRemuxer {
public:
    /**
     * @brief 绑定调用记录与失败开关。
     * @param[in] calls 调用计数。
     * @param[in] fail  为 true 时一律返回失败。
     */
    FakeRemuxer(int& calls, bool& fail) noexcept : m_calls(calls), m_fail(fail) {}

    HydrocapStatus remux(const port::HydrocapRemuxConfig& config) override
    {
        ++m_calls;
        if (m_fail) {
            return HydrocapStatus{HydrocapErrorCode::MuxFailed, "remux failed on purpose"};
        }
        std::error_code error;
        if (!fs::exists(config.source, error)) {
            return HydrocapStatus{HydrocapErrorCode::IoError, "source is missing"};
        }
        if (fs::exists(config.target, error)) {
            return HydrocapStatus{HydrocapErrorCode::AlreadyExists, "target exists"};
        }
        fs::copy_file(config.source, config.target, error);
        if (error) {
            return HydrocapStatus{HydrocapErrorCode::IoError, error.message()};
        }
        return HydrocapStatus{};
    }

private:
    int& m_calls;  /**< 被调次数，测试据此确认"该调的调了、不该调的没调"。 */
    bool& m_fail;  /**< 失败开关。 */
};

/**
 * @brief 假封装器工厂：只实现重封装那一半。
 */
class FakeMuxerFactory final : public port::IHydrocapMuxerFactory {
public:
    HydrocapResult<std::unique_ptr<port::IHydrocapMuxer>> createMuxer(
        const port::HydrocapMuxerConfig& /*config*/) override
    {
        return HydrocapStatus{HydrocapErrorCode::NotSupported, "not used in this test"};
    }

    HydrocapResult<std::unique_ptr<port::IHydrocapRemuxer>> createRemuxer() override
    {
        return std::unique_ptr<port::IHydrocapRemuxer>{
            std::make_unique<FakeRemuxer>(remuxCalls, failRemux)};
    }

    int remuxCalls{0};      /**< 重封装被调次数。 */
    bool failRemux{false};  /**< 让重封装一律失败。 */
};

/**
 * @brief 一次测试用的临时目录。
 */
class TempDirectory {
public:
    TempDirectory()
    {
        static int s_counter = 0;
        m_path = fs::temp_directory_path()
            / ("hydrocap-cli-recovery-" + std::to_string(++s_counter));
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

    /**
     * @brief 造一个文件。
     * @param[in] name    文件名。
     * @param[in] content 内容。
     * @return 完整路径。
     */
    fs::path touch(const std::string& name, const std::string& content = "payload")
    {
        const fs::path file = m_path / name;
        std::ofstream out{file, std::ios::binary};
        out << content;
        return file;
    }

private:
    fs::path m_path; /**< 临时目录。 */
};

/**
 * @brief 读一个文件的内容。
 * @param[in] path 文件。
 * @return 内容（失败时为空）。
 */
std::string readAll(const fs::path& path)
{
    std::ifstream in{path, std::ios::binary};
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

/**
 * @brief 列出目录里除指定文件之外、名字含某片段的所有文件。
 * @param[in] directory 目录。
 * @param[in] fragment  文件名必须含这个片段。
 * @return 匹配的路径（排序后）。
 */
std::vector<fs::path> findByName(const fs::path& directory, const std::string& fragment)
{
    std::vector<fs::path> found;
    for (const auto& entry : fs::directory_iterator{directory}) {
        const std::string name = entry.path().filename().string();
        if (name.find(fragment) != std::string::npos) {
            found.push_back(entry.path());
        }
    }
    return found;
}

/**
 * @brief 窄字符串转宽字符串（工具路径由 CMake 以 UTF-8 宏传进来）。
 * @param[in] text UTF-8 文本。
 * @return 宽字符串。
 */
std::wstring widen(const char* text)
{
    if (text == nullptr || *text == '\0') {
        return {};
    }
    const int size = ::MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (size <= 1) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(size - 1), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text, -1, out.data(), size);
    return out;
}

#if defined(HYDROCAP_FILE_LOCK_TOOL)
/**
 * @brief 在独立进程里占住一个文件，析构时放开。
 *
 * 为什么不在测试进程里自己 `CreateFile`：那条路测的是"本进程自己删自己占的文件"，
 * 与"另一个程序正在使用此文件"的真实场景不是一回事，也没法验证"占用消失后能否处理"。
 * 工具是独立 exe，父进程一关它的 stdin，占用立刻消失。
 */
class FileLockProcess {
public:
    FileLockProcess() = default;

    ~FileLockProcess() { release(); }

    FileLockProcess(const FileLockProcess&) = delete;
    FileLockProcess& operator=(const FileLockProcess&) = delete;

    /**
     * @brief 启动工具并等它报告"已占住"。
     * @param[in] file 要占住的文件。
     * @return true 表示占用已生效。
     */
    bool start(const fs::path& file)
    {
        SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        HANDLE childInput = nullptr;
        HANDLE parentOutput = nullptr;
        HANDLE childOutput = nullptr;
        HANDLE parentInput = nullptr;
        if (::CreatePipe(&childInput, &parentOutput, &inherit, 0) == 0) {
            return false;
        }
        if (::CreatePipe(&parentInput, &childOutput, &inherit, 0) == 0) {
            ::CloseHandle(childInput);
            ::CloseHandle(parentOutput);
            return false;
        }
        // 父进程这两端不能被子进程继承：否则别的子进程也握着写端，管道永远不会 EOF。
        ::SetHandleInformation(parentOutput, HANDLE_FLAG_INHERIT, 0);
        ::SetHandleInformation(parentInput, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = childInput;
        startup.hStdOutput = childOutput;
        startup.hStdError = childOutput;

        const std::wstring tool = widen(HYDROCAP_FILE_LOCK_TOOL);
        std::wstring command = L"\"" + tool + L"\" \"" + file.wstring() + L"\"";
        std::vector<wchar_t> buffer(command.begin(), command.end());
        buffer.push_back(L'\0');

        PROCESS_INFORMATION process{};
        const BOOL created = ::CreateProcessW(nullptr, buffer.data(), nullptr, nullptr, TRUE,
                                              CREATE_NO_WINDOW, nullptr, nullptr, &startup,
                                              &process);
        const DWORD createError = ::GetLastError();
        ::CloseHandle(childInput);
        ::CloseHandle(childOutput);
        if (created == 0) {
            ::CloseHandle(parentInput);
            ::CloseHandle(parentOutput);
            std::fprintf(stderr, "[file_lock] CreateProcess failed: %lu\n",
                         static_cast<unsigned long>(createError));
            return false;
        }
        m_process = process.hProcess;
        m_thread = process.hThread;
        // 端别搞反：第一个管道的**写端**归父进程，用来控制"放手"；
        // 第二个管道的**读端**归父进程，用来读握手行。
        m_stdin = parentOutput;
        m_stdout = parentInput;

        // 工具先打一行 `locked` 再阻塞，读到换行即占用已生效。
        std::string line;
        char current = 0;
        DWORD received = 0;
        while (::ReadFile(m_stdout, &current, 1, &received, nullptr) != 0 && received == 1) {
            if (current == '\n') {
                break;
            }
            line.push_back(current);
        }
        if (line.find("locked") == std::string::npos) {
            std::fprintf(stderr, "[file_lock] handshake failed, received=[%s]\n", line.c_str());
            return false;
        }
        return true;
    }

    /**
     * @brief 放开占用并等工具退出。
     * @param[in] timeoutMs 等待上限，超时就强杀（强杀同样会关闭句柄，占用一样消失）。
     */
    void release(DWORD timeoutMs = 5000)
    {
        if (m_stdin != nullptr) {
            ::CloseHandle(m_stdin);
            m_stdin = nullptr;
        }
        if (m_process != nullptr) {
            if (::WaitForSingleObject(m_process, timeoutMs) == WAIT_TIMEOUT) {
                ::TerminateProcess(m_process, 1);
                ::WaitForSingleObject(m_process, timeoutMs);
            }
            ::CloseHandle(m_process);
            m_process = nullptr;
        }
        if (m_thread != nullptr) {
            ::CloseHandle(m_thread);
            m_thread = nullptr;
        }
        if (m_stdout != nullptr) {
            ::CloseHandle(m_stdout);
            m_stdout = nullptr;
        }
    }

private:
    HANDLE m_process{nullptr}; /**< 工具进程。 */
    HANDLE m_thread{nullptr};  /**< 主线程句柄，只为关掉。 */
    HANDLE m_stdin{nullptr};   /**< 写端：关掉它工具就放手。 */
    HANDLE m_stdout{nullptr};  /**< 读端：接收握手行。 */
};
#endif

TEST(CliRecoveryTest, MkvPartIsRenamedInPlace)
{
    TempDirectory dir;
    const fs::path part = dir.touch("a.mkv.part");

    FakeMuxerFactory muxers;
    std::ostringstream log;
    const HydrocapRecoveryReport report =
        recoverStaleParts(dir.path(), muxers, HydrocapRecoveryPolicy::Keep, &log);

    EXPECT_EQ(report.recovered, 1);
    EXPECT_EQ(report.failed, 0);
    EXPECT_EQ(muxers.remuxCalls, 0) << "mkv 的 .part 就是成品容器，不该再搬一次";
    EXPECT_TRUE(fs::exists(dir.path() / "a.mkv"));
    EXPECT_FALSE(fs::exists(part));
}

TEST(CliRecoveryTest, Mp4PartIsRemuxedAndTheSourceIsRemoved)
{
    TempDirectory dir;
    const fs::path part = dir.touch("b.mp4.part");

    FakeMuxerFactory muxers;
    std::ostringstream log;
    const HydrocapRecoveryReport report =
        recoverStaleParts(dir.path(), muxers, HydrocapRecoveryPolicy::Keep, &log);

    EXPECT_EQ(report.recovered, 1);
    EXPECT_EQ(muxers.remuxCalls, 1);
    EXPECT_TRUE(fs::exists(dir.path() / "b.mp4"));
    // 漏删源会让 `.part` 永久留在盘上：下次扫描成品已存在，再没人处理它。
    EXPECT_FALSE(fs::exists(part)) << "重封装成功后必须删掉源 .part";
}

TEST(CliRecoveryTest, KeepPolicyLeavesBothSidesOnConflict)
{
    TempDirectory dir;
    dir.touch("c.mp4.part", "stale");
    dir.touch("c.mp4", "product");

    FakeMuxerFactory muxers;
    std::ostringstream log;
    const HydrocapRecoveryReport report =
        recoverStaleParts(dir.path(), muxers, HydrocapRecoveryPolicy::Keep, &log);

    EXPECT_EQ(report.recovered, 0);
    EXPECT_EQ(report.conflicts, 1);
    EXPECT_EQ(muxers.remuxCalls, 0) << "冲突时连打开都不做";
    EXPECT_TRUE(fs::exists(dir.path() / "c.mp4.part")) << "默认策略下源必须原样留着";
    EXPECT_EQ(readAll(dir.path() / "c.mp4"), "product") << "绝不覆盖已有成品";
    EXPECT_NE(log.str().find("冲突"), std::string::npos)
        << "要告诉用户为什么没处理、下一步能用什么参数";
}

TEST(CliRecoveryTest, RenamePolicyRecoversToTimestampedFile)
{
    TempDirectory dir;
    const fs::path part = dir.touch("f.mp4.part", "stale");
    dir.touch("f.mp4", "product");

    FakeMuxerFactory muxers;
    std::ostringstream log;
    const HydrocapRecoveryReport report =
        recoverStaleParts(dir.path(), muxers, HydrocapRecoveryPolicy::Rename, &log);

    EXPECT_EQ(report.recovered, 1);
    EXPECT_EQ(report.conflicts, 0);
    EXPECT_EQ(readAll(dir.path() / "f.mp4"), "product") << "成品不动";
    EXPECT_FALSE(fs::exists(part)) << "收尾成功后源被删";

    // 新名字：f.<yyyyMMdd-HHmmss>.mp4，内容来自 .part。目录里除原成品外应当只有它。
    std::vector<fs::path> newFiles;
    for (const auto& entry : fs::directory_iterator{dir.path()}) {
        if (entry.path() != dir.path() / "f.mp4") {
            newFiles.push_back(entry.path());
        }
    }
    ASSERT_EQ(newFiles.size(), 1) << log.str();
    EXPECT_EQ(newFiles.front().extension(), ".mp4");
    EXPECT_EQ(readAll(newFiles.front()), "stale");
}

TEST(CliRecoveryTest, OverwritePolicyBacksUpTheProduct)
{
    TempDirectory dir;
    const fs::path part = dir.touch("e.mp4.part", "stale");
    dir.touch("e.mp4", "product");

    FakeMuxerFactory muxers;
    std::ostringstream log;
    const HydrocapRecoveryReport report =
        recoverStaleParts(dir.path(), muxers, HydrocapRecoveryPolicy::Overwrite, &log);

    EXPECT_EQ(report.recovered, 1);
    EXPECT_EQ(report.backups, 1);
    EXPECT_FALSE(fs::exists(part));
    EXPECT_EQ(readAll(dir.path() / "e.mp4"), "stale") << "原名上现在是救回来的内容";

    const std::vector<fs::path> backups = findByName(dir.path(), ".bak.mp4");
    ASSERT_EQ(backups.size(), 1) << log.str();
    EXPECT_EQ(readAll(backups.front()), "product") << "旧成品必须留着，不是删掉";
}

TEST(CliRecoveryTest, DiscardPolicyRemovesOnlyThePart)
{
    TempDirectory dir;
    const fs::path part = dir.touch("g.mp4.part", "stale");
    dir.touch("g.mp4", "product");

    FakeMuxerFactory muxers;
    std::ostringstream log;
    const HydrocapRecoveryReport report =
        recoverStaleParts(dir.path(), muxers, HydrocapRecoveryPolicy::Discard, &log);

    EXPECT_EQ(report.recovered, 0);
    EXPECT_EQ(report.discarded, 1);
    EXPECT_EQ(muxers.remuxCalls, 0);
    EXPECT_FALSE(fs::exists(part)) << "用户显式要求丢弃";
    EXPECT_EQ(readAll(dir.path() / "g.mp4"), "product");
}

TEST(CliRecoveryTest, OverwriteFailureRestoresTheProduct)
{
    TempDirectory dir;
    const fs::path part = dir.touch("h.mp4.part", "stale");
    dir.touch("h.mp4", "product");

    FakeMuxerFactory muxers;
    muxers.failRemux = true;
    std::ostringstream log;
    const HydrocapRecoveryReport report =
        recoverStaleParts(dir.path(), muxers, HydrocapRecoveryPolicy::Overwrite, &log);

    EXPECT_EQ(report.failed, 1);
    EXPECT_EQ(report.backups, 0) << "回滚成功等于没留下备份";
    EXPECT_TRUE(fs::exists(part));
    EXPECT_EQ(readAll(dir.path() / "h.mp4"), "product") << "收尾失败必须把成品换回原名";
    EXPECT_TRUE(findByName(dir.path(), ".bak.mp4").empty());
}

TEST(CliRecoveryTest, LockedSourceKeepsItsDataWhenItCannotBeRemoved)
{
#if !defined(HYDROCAP_FILE_LOCK_TOOL)
    GTEST_SKIP() << "本次构建没有 hydrocap_file_lock（tools 未加入）";
#else
    TempDirectory dir;
    const fs::path part = dir.touch("d.mp4.part", "stale");

    // 另一个进程只共享读写、不共享 delete：删除与改名都会被拒——这是最坏情况，
    // 成品已经写好，源却动不了。
    FileLockProcess lock;
    ASSERT_TRUE(lock.start(part)) << "占用工具没起来";

    FakeMuxerFactory muxers;
    std::ostringstream log;
    const HydrocapRecoveryReport report =
        recoverStaleParts(dir.path(), muxers, HydrocapRecoveryPolicy::Keep, &log);

    EXPECT_EQ(report.recovered, 1) << "成品照样产出，不能因为源清不掉就说失败";
    EXPECT_EQ(report.leftovers, 1);
    EXPECT_TRUE(fs::exists(dir.path() / "d.mp4"));
    EXPECT_TRUE(fs::exists(part)) << "删不掉时源必须原样留着";
    EXPECT_NE(log.str().find("源文件删不掉"), std::string::npos) << log.str();
    EXPECT_NE(log.str().find("成品已生成"), std::string::npos) << "要说明成品是成功的，别让人以为整次收尾失败";

    // 工具一退出，占用就消失：同一条路径立刻可以删掉，数据仍是我们写的那份。
    lock.release();
    EXPECT_EQ(readAll(part), "stale");
    std::error_code removed;
    EXPECT_TRUE(fs::remove(part, removed)) << "占用消失后源必须可删";
    EXPECT_FALSE(removed);
#endif
}

TEST(CliRecoveryTest, SourceBecomesProcessableAfterTheHolderExits)
{
#if !defined(HYDROCAP_FILE_LOCK_TOOL)
    GTEST_SKIP() << "本次构建没有 hydrocap_file_lock（tools 未加入）";
#else
    TempDirectory dir;
    const fs::path part = dir.touch("j.mp4.part", "stale");

    {
        FileLockProcess lock;
        ASSERT_TRUE(lock.start(part)) << "占用工具没起来";

        FakeMuxerFactory muxers;
        const HydrocapRecoveryReport locked =
            recoverStaleParts(dir.path(), muxers, HydrocapRecoveryPolicy::Keep, nullptr);
        EXPECT_EQ(locked.recovered, 1);
        EXPECT_EQ(locked.leftovers, 1);
        EXPECT_TRUE(fs::exists(part)) << "占用期间源动不了，只能留给人处理";
    }

    // 工具退出后占用消失。成品已存在，用 Discard 清源——它必须这次真的删得掉。
    FakeMuxerFactory muxers;
    const HydrocapRecoveryReport after =
        recoverStaleParts(dir.path(), muxers, HydrocapRecoveryPolicy::Discard, nullptr);
    EXPECT_EQ(after.discarded, 1) << "占用消失后源应当可以被处理";
    EXPECT_EQ(after.failed, 0);
    EXPECT_FALSE(fs::exists(part));
    EXPECT_EQ(readAll(dir.path() / "j.mp4"), "stale") << "成品是占用期间从源救回来的那份";
#endif
}

TEST(CliRecoveryTest, ForeignPartFilesAreLeftAlone)
{
    TempDirectory dir;
    dir.touch("notes.txt.part");

    FakeMuxerFactory muxers;
    const HydrocapRecoveryReport report =
        recoverStaleParts(dir.path(), muxers, HydrocapRecoveryPolicy::Keep, nullptr);

    EXPECT_EQ(report.recovered + report.failed + report.conflicts + report.leftovers, 0)
        << "别的 .part 不是我们写的";
    EXPECT_TRUE(fs::exists(dir.path() / "notes.txt.part"));
}

TEST(CliRecoveryTest, MissingDirectoryIsNotAnError)
{
    TempDirectory dir;
    FakeMuxerFactory muxers;
    const HydrocapRecoveryReport report =
        recoverStaleParts(dir.path() / "no-such-dir", muxers, HydrocapRecoveryPolicy::Keep, nullptr);

    EXPECT_EQ(report.recovered + report.failed + report.conflicts, 0);
}

} // namespace
} // namespace hydrocap::cli
