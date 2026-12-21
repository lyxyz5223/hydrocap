#include "gui/hydrocapcrashhandler.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include <gtest/gtest.h>

#include <exception>
#include <cstdlib>
#include <memory>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace hydrocap::gui {
namespace {

// 死亡测试的子进程会重新执行测试体：父进程先把稳定路径放进环境，子进程沿用它。
// 路径必须在父进程的 QTemporaryDir 存活期间有效。
class CrashReportPath final {
public:
    CrashReportPath()
    {
        m_path = qEnvironmentVariable("HYDROCAP_CRASH_TEST_PATH");
        if (m_path.isEmpty()) {
            m_directory = std::make_unique<QTemporaryDir>();
            if (m_directory->isValid()) m_path = m_directory->filePath(QStringLiteral("crash.log"));
#ifdef Q_OS_WIN
            SetEnvironmentVariableW(L"HYDROCAP_CRASH_TEST_PATH",
                                    reinterpret_cast<LPCWSTR>(m_path.utf16()));
#endif
        }
    }
    ~CrashReportPath()
    {
        if (m_directory) {
#ifdef Q_OS_WIN
            SetEnvironmentVariableW(L"HYDROCAP_CRASH_TEST_PATH", nullptr);
#endif
        }
    }
    CrashReportPath(const CrashReportPath&) = delete;
    CrashReportPath& operator=(const CrashReportPath&) = delete;

    bool valid() const
    {
        return m_directory == nullptr ? !m_path.isEmpty() : m_directory->isValid();
    }
    QString path() const { return m_path; }

private:
    std::unique_ptr<QTemporaryDir> m_directory;
    QString m_path;
};

QString readReport(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(file.readAll());
}

__declspec(noinline) void touchNullPage()
{
    volatile int* address = nullptr;
    *address = 42;
}

__declspec(noinline) void terminateWithoutException()
{
    std::terminate();
}

// gtest 默认会在测试体外面加 SEH __try/__except，把访问冲突记成普通失败并返回退出码 1；
// EXPECT_DEATH 只看子进程是否非零退出，于是会误判成“崩了”。只有显式关掉
// catch_exceptions，访问冲突才会真正走到 SetUnhandledExceptionFilter 和崩溃报告线程。
class GuiCrashTest : public testing::Test {
protected:
    static void SetUpTestSuite()
    {
        s_previousCatchExceptions = GTEST_FLAG_GET(catch_exceptions);
        GTEST_FLAG_SET(catch_exceptions, false);
    }
    static void TearDownTestSuite()
    {
        GTEST_FLAG_SET(catch_exceptions, s_previousCatchExceptions);
    }

private:
    inline static bool s_previousCatchExceptions = true;
};

#ifdef Q_OS_WIN
TEST_F(GuiCrashTest, AccessViolationIsReportedOffTheFaultingThreadWithRawFrames)
{
    const CrashReportPath report;
    ASSERT_TRUE(report.valid());
    EXPECT_DEATH({
        installCrashHandlers(report.path());
        touchNullPage();
    }, "");

    const QString text = readReport(report.path());
    ASSERT_FALSE(text.isEmpty());
    EXPECT_TRUE(text.contains(QStringLiteral("未处理的 Win32 异常")));
    EXPECT_TRUE(text.contains(QStringLiteral("EXCEPTION_ACCESS_VIOLATION")));
    EXPECT_TRUE(text.contains(QStringLiteral("异常地址: 0x")));
    EXPECT_TRUE(text.contains(QStringLiteral("模块基址=0x")));
    EXPECT_TRUE(text.contains(QStringLiteral("偏移=+0x")));
    EXPECT_TRUE(text.contains(QStringLiteral("---- 调用栈（")));
#if defined(_M_X64)
    EXPECT_TRUE(text.contains(QStringLiteral("RIP=0x")));
    EXPECT_TRUE(text.contains(QStringLiteral("RSP=0x")));
#endif
    // panic 路径随后 abort 时不能把同一份报告再追加一次。
    EXPECT_EQ(text.count(QStringLiteral("================ 崩溃报告 ================")), 1);
}

TEST_F(GuiCrashTest, TerminateReportsOnceAndStillTerminates)
{
    const CrashReportPath report;
    ASSERT_TRUE(report.valid());
    EXPECT_DEATH({
        installCrashHandlers(report.path());
        terminateWithoutException();
    }, "");

    const QString text = readReport(report.path());
    ASSERT_FALSE(text.isEmpty());
    EXPECT_TRUE(text.contains(QStringLiteral("std::terminate")));
    EXPECT_EQ(text.count(QStringLiteral("================ 崩溃报告 ================")), 1);
}

TEST_F(GuiCrashTest, QtFatalDetailKeepsTextAndAbortDoesNotDuplicateReport)
{
    const CrashReportPath report;
    ASSERT_TRUE(report.valid());
    EXPECT_DEATH({
        installCrashHandlers(report.path());
        reportQtFatal(QStringLiteral("qFatal 探针：导出失败"));
        std::abort();
    }, "");

    const QString text = readReport(report.path());
    ASSERT_FALSE(text.isEmpty());
    EXPECT_TRUE(text.contains(QStringLiteral("Qt qFatal")));
    EXPECT_TRUE(text.contains(QStringLiteral("qFatal 探针：导出失败")));
    EXPECT_EQ(text.count(QStringLiteral("================ 崩溃报告 ================")), 1);
}
#endif

} // namespace
} // namespace hydrocap::gui
