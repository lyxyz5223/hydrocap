#include "cli/hydrocaplicommands.h"
#include "cli/hydrocapliexitcode.h"
#include "cli/hydrocapliparser.h"
#include "cli/hydrocapliworker.h"
#include "cli/hydrocapconsole.h"
#include "hydrocaputf8path.h"
#include "logging/hydrocaplog.h"

#include <fmt/format.h>
#include <windows.h>

#include <cwchar>
#include <string>
#include <vector>

#ifndef HYDROCAP_CLI_VERSION
#define HYDROCAP_CLI_VERSION "0.0.0"
#endif

namespace {

namespace console = hydrocap::cli::console;
namespace logging = hydrocap::logging;
using Command = hydrocap::cli::HydrocapCliCommand;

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

int dispatch(const hydrocap::cli::HydrocapCliRequest& request)
{
    if (request.worker) return hydrocap::cli::runWorker(request);
    for (const auto& notice : request.appliedNotices) {
        console::notice(fmt::format("[调整] {}", notice));
    }

    switch (request.command) {
    case Command::Help: return 0;
    case Command::Devices: return hydrocap::cli::runDevices(request.json);
    case Command::Version:
        console::println(fmt::format("hydrocap {} (build {} {})", HYDROCAP_CLI_VERSION, __DATE__, __TIME__));
        return 0;
    case Command::Record: return hydrocap::cli::runRecord(request);
    case Command::Start: return hydrocap::cli::runStart(request);
    case Command::Stop: return hydrocap::cli::runStop();
    case Command::Status: return hydrocap::cli::runStatus();
    case Command::Recover: return hydrocap::cli::runRecover(request);
    case Command::Trim: return hydrocap::cli::runTrim(request);
    case Command::Split: return hydrocap::cli::runSplit(request);
    case Command::Join: return hydrocap::cli::runJoin(request);
    }
    return hydrocap::cli::exitValue(hydrocap::cli::HydrocapExitCode::Usage);
}

} // namespace

/**
 * @brief 入口：解析 → 分派。
 * @param[in] argc 参数个数。
 * @param[in] argv 宽字符参数（用 wmain 拿原始 Unicode，中文路径才不会变成问号）。
 * @return 进程退出码，见 hydrocapliexitcode.h。
 */
int wmain(int argc, wchar_t** argv)
{
    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc));
    for (int index = 0; index < argc; ++index) {
        args.push_back(toUtf8(argv[index]));
    }

    if (argc == 1) args.emplace_back("--help");
    auto parsed = hydrocap::cli::parseArguments(args);
    if (!parsed.ok()) {
        console::logLine(fmt::format("错误：{}\n用 hydrocap_cli help 查看命令，或用 hydrocap_cli help <命令> 查看参数。\n",
                                     parsed.status().message()));
        return hydrocap::cli::exitValue(hydrocap::cli::exitCodeFor(parsed.status()));
    }
    const hydrocap::cli::HydrocapCliRequest& request = parsed.value();

    if (request.showHelp) {
        console::print(request.helpText);
        return 0;
    }
    if (request.command == Command::Version) return dispatch(request);

    console::setQuiet(request.quiet);
    logging::Options options;
    options.level = request.logLevel;
    options.consoleLevel = request.consoleLevel;
    options.console = !request.quiet && !request.worker;
    options.consoleWriter = console::logLine;
    // start 与 worker 使用同一份 argv；文件只由 worker 打开，避免跨进程竞争轮换。
    if (request.command != Command::Start || request.worker) options.file = request.logFile;
    if (request.worker && options.file.empty()) {
        options.file = logging::defaultDirectory() / fmt::format("worker-{}.log", GetCurrentProcessId());
    }
    logging::Session logs{options};
    if (!options.file.empty() && !logging::fileReady() && !request.worker) {
        console::error(fmt::format("无法打开日志文件：{}，将继续执行命令。", hydrocap::utf8FromPath(options.file)));
    }
    const auto name = request.worker ? "worker" : commandName(request.command);
    logging::log(logging::Level::Info, "cli", "{} 开始，PID={}", name, GetCurrentProcessId());
    const int code = dispatch(request);
    logging::log(code == 0 || code == 130 ? logging::Level::Info : logging::Level::Error,
                 "cli", "{} 结束，退出码 {}", name, code);
    return code;
}
