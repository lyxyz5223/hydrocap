#include "cli/hydrocapconsole.h"
#include "logging/hydrocaplog.h"

#include <fmt/format.h>
#include <windows.h>

#include <cstdio>
#include <mutex>

namespace hydrocap::cli::console {
namespace {

// 在创建任何工作线程前设置；进度行和异步日志共用 stderr，必须按完整消息串行化。
bool g_quiet = false;
bool g_progressActive = false;
std::mutex g_errorMutex;

// 使用 /utf-8 编译。fmt 在 Windows 控制台调用 WriteConsoleW，重定向时写 UTF-8 字节；
// 不接管标准流、不修改共享控制台代码页。管道提前关闭不应打断录制收尾。
void write(std::FILE* target, std::string_view text, bool newline) noexcept
{
    try {
        if (newline) fmt::println(target, "{}", text);
        else fmt::print(target, "{}", text);
        std::fflush(target);
    } catch (...) {
        // 输出设备已不可用；此处不能再次调用日志系统，否则可能递归进入本函数。
    }
}

void endLine()
{
    if (g_progressActive) write(stderr, {}, true);
    g_progressActive = false;
}

void diagnostic(std::string_view message, logging::Level level) noexcept
{
    // 用户提示必须同步可见，即使日志后端满载。cli.ui 只归档，不从日志回调再次打印。
    logging::write(level, "cli.ui", message);
    if (g_quiet && level != logging::Level::Error) return;
    std::lock_guard lock(g_errorMutex);
    endLine();
    write(stderr, message, true);
}

} // namespace

void setQuiet(bool quiet) noexcept { g_quiet = quiet; }
void print(std::string_view text) noexcept { write(stdout, text, false); }
void println(std::string_view text) noexcept { write(stdout, text, true); }
void notice(std::string_view message) noexcept { diagnostic(message, logging::Level::Info); }
void error(std::string_view message) noexcept { diagnostic(message, logging::Level::Error); }

void logLine(std::string_view line) noexcept
{
    std::lock_guard lock(g_errorMutex);
    endLine();
    write(stderr, line, false);
}

void progress(int percent) noexcept
{
    if (g_quiet) return;
    DWORD mode = 0;
    const bool interactive = GetConsoleMode(GetStdHandle(STD_ERROR_HANDLE), &mode) != FALSE;
    try {
        std::lock_guard lock(g_errorMutex);
        g_progressActive = interactive && percent < 100;
        write(stderr, fmt::format("{}[progress] {:3}%", interactive ? "\r" : "", percent), !g_progressActive);
    } catch (...) {
        // 进度渲染失败不能终止转码。
    }
}

void finishProgress() noexcept
{
    std::lock_guard lock(g_errorMutex);
    endLine();
}

} // namespace hydrocap::cli::console
