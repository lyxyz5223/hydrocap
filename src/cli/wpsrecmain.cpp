#include "cli/wpsreclicommands.h"
#include "cli/wpsrecliexitcode.h"
#include "cli/wpsrecliparser.h"
#include "cli/wpsrecliworker.h"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#ifndef WPSREC_CLI_VERSION
#define WPSREC_CLI_VERSION "0.0.0"
#endif

namespace {

/**
 * @brief 宽字符转 UTF-8。
 * @param[in] text 宽字符文本。
 * @return UTF-8 文本。
 * @note `--output` 允许中文路径，argv 是宽字符、解析器吃 UTF-8，所以这里必须真转换，
 *       不能用 `std::string(argv[i])`（那会按 ANSI 代码页砍掉非 ASCII 字符）。
 */
std::string toUtf8(const wchar_t* text)
{
    if (text == nullptr || *text == L'\0') {
        return {};
    }
    const int length = static_cast<int>(std::wcslen(text));
    const int required = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
    if (required <= 0) {
        return {};
    }
    std::string converted(static_cast<std::size_t>(required), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, length, converted.data(), required, nullptr, nullptr);
    return converted;
}

} // namespace

/**
 * @brief 入口：解析 → 分派。
 * @param[in] argc 参数个数。
 * @param[in] argv 宽字符参数（用 wmain 拿原始 Unicode，中文路径才不会变成问号）。
 * @return 进程退出码，见 wpsrecliexitcode.h。
 */
int wmain(int argc, wchar_t** argv)
{
    // 让中文/重定向都按 UTF-8 走：脚本读 stdout 时不该依赖控制台代码页。
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc));
    for (int index = 0; index < argc; ++index) {
        args.push_back(toUtf8(argv[index]));
    }

    auto parsed = wpsrec::cli::parseArguments(args);
    if (!parsed.ok()) {
        std::fprintf(stderr, "%s\n", std::string(parsed.status().message()).c_str());
        return wpsrec::cli::exitValue(wpsrec::cli::exitCodeFor(parsed.status()));
    }
    const wpsrec::cli::WpsRecCliRequest& request = parsed.value();

    if (request.worker) {
        return wpsrec::cli::runWorker(request);
    }

    // 解析期做过的自动调整要告诉用户（如 avi 存不了 aac、已换成 mp3）。
    // 走 stderr：stdout 要被 `--status` 的 JSON 独占，混一行提示进去评测脚本就解析不了。
    for (const std::string& notice : request.appliedNotices) {
        std::fprintf(stderr, "[调整] %s\n", notice.c_str());
    }

    switch (request.command) {
    case wpsrec::cli::WpsRecCliCommand::Version:
        std::printf("wpsrecorder %s (build %s %s)\n", WPSREC_CLI_VERSION, __DATE__, __TIME__);
        return wpsrec::cli::exitValue(wpsrec::cli::WpsRecExitCode::Ok);
    case wpsrec::cli::WpsRecCliCommand::Record: return wpsrec::cli::runRecord(request);
    case wpsrec::cli::WpsRecCliCommand::Start: return wpsrec::cli::runStart(request);
    case wpsrec::cli::WpsRecCliCommand::Stop: return wpsrec::cli::runStop();
    case wpsrec::cli::WpsRecCliCommand::Status: return wpsrec::cli::runStatus();
    case wpsrec::cli::WpsRecCliCommand::Recover: return wpsrec::cli::runRecover(request);
    case wpsrec::cli::WpsRecCliCommand::Trim: return wpsrec::cli::runTrim(request);
    case wpsrec::cli::WpsRecCliCommand::Split: return wpsrec::cli::runSplit(request);
    case wpsrec::cli::WpsRecCliCommand::Join: return wpsrec::cli::runJoin(request);
    }
    return wpsrec::cli::exitValue(wpsrec::cli::WpsRecExitCode::Usage);
}
