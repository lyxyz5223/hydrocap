#include "ipc/hydrocaplisessionfile.h"

#include "ipc/hydrocaplijson.h"

#include <windows.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string_view>
#include <system_error>

namespace hydrocap::ipc {
namespace {

/**
 * @brief 取环境变量（宽字符版本，不走 ANSI 代码页）。
 * @param[in] name 变量名。
 * @return 值；不存在时为空。
 */
std::wstring environmentValue(const wchar_t* name)
{
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) {
        return {};
    }
    std::wstring value(required, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), required);
    if (written == 0 || written >= required) {
        return {};
    }
    value.resize(written);
    return value;
}

/**
 * @brief 路径转 UTF-8。
 * @param[in] path 路径。
 * @return UTF-8 文本。
 */
std::string toUtf8(const std::filesystem::path& path)
{
    const std::u8string utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
}

} // namespace

std::filesystem::path sessionFilePath()
{
    const std::wstring localAppData = environmentValue(L"LOCALAPPDATA");
    if (localAppData.empty()) {
        // 取不到环境变量时退回当前目录而不是报错：CLI 仍要能用，只是状态文件换了地方。
        return std::filesystem::path{"hydrocap_session.json"};
    }
    return std::filesystem::path{localAppData} / L"hydrocap" / L"session.json";
}

HydrocapStatus writeSessionRecord(const std::filesystem::path& path,
                               const HydrocapSessionRecord& record)
{
    std::error_code error;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), error);
        if (error) {
            return HydrocapStatus{HydrocapErrorCode::IoError,
                                "cannot create " + toUtf8(path.parent_path()) + ": "
                                    + error.message()};
        }
    }

    std::string json;
    json.append("{\"pid\":");
    json.append(std::to_string(record.pid));
    json.append(",\"pipe\":");
    json.append(jsonQuote(record.pipeName));
    json.append(",\"output\":");
    json.append(jsonQuote(toUtf8(record.output)));
    json.append(",\"started_at\":");
    json.append(jsonQuote(record.startedAt));
    json.append(",\"state\":");
    json.append(jsonQuote(record.state));
    json.append(",\"foreground\":");
    json.append(record.foreground ? "true" : "false");
    json.append(",\"duration_ms\":");
    json.append(std::to_string(record.durationMs));
    json.append(",\"frames_written\":");
    json.append(std::to_string(record.framesWritten));
    json.append(",\"dropped_frames\":");
    json.append(std::to_string(record.droppedFrames));
    json.append(",\"paused\":");
    json.append(record.paused ? "true" : "false");
    json.append("}\n");

    // 先写 .tmp 再原子替换：读者随时可能在读，写一半的文件会被解析成"损坏"，
    // 于是 --status 偶发报 idle——那种问题只在压力下出现，最难查。
    std::filesystem::path temporary = path;
    temporary += ".tmp";
    {
        std::ofstream out{temporary, std::ios::binary | std::ios::trunc};
        if (!out) {
            return HydrocapStatus{HydrocapErrorCode::IoError,
                                "cannot open " + toUtf8(temporary) + " for writing"};
        }
        out.write(json.data(), static_cast<std::streamsize>(json.size()));
        out.flush();
        if (!out) {
            return HydrocapStatus{HydrocapErrorCode::IoError,
                                "cannot write " + toUtf8(temporary)};
        }
    }

    if (MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) == FALSE) {
        std::filesystem::remove(temporary, error);
        return HydrocapStatus{HydrocapErrorCode::IoError,
                            "cannot replace " + toUtf8(path) + ": "
                                + std::system_category().message(static_cast<int>(GetLastError()))};
    }
    return {};
}

bool readSessionRecord(const std::filesystem::path& path, HydrocapSessionRecord& record)
{
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string text = buffer.str();

    std::int64_t pid = 0;
    std::string pipe;
    std::string output;
    if (!jsonFindInteger(text, "pid", pid) || pid <= 0 || pid > 0xFFFFFFFFLL) {
        return false;
    }
    // 前台 `--record` 没有控制管道，空 pipe 是它的正常形态；损坏的文件同样会缺 pipe。
    // 两者靠 `"foreground":true` 区分：没有这个字段就按损坏处理（当作无录制）。
    bool foreground = false;
    if (jsonFindBool(text, "foreground", foreground) && foreground) {
        // 前台录制：允许 pipe 为空，但成品路径仍然是必备的。
    } else if (!jsonFindString(text, "pipe", pipe) || pipe.empty()) {
        return false;
    }
    if (!jsonFindString(text, "output", output) || output.empty()) {
        return false;
    }

    record.pid = static_cast<std::uint32_t>(pid);
    record.pipeName = std::move(pipe);
    record.foreground = foreground;
    record.output = std::filesystem::path{std::u8string{output.begin(), output.end()}};
    record.startedAt.clear();
    record.state = "recording";
    std::string startedAt;
    if (jsonFindString(text, "started_at", startedAt)) {
        record.startedAt = std::move(startedAt);
    }
    std::string state;
    if (jsonFindString(text, "state", state)) {
        record.state = std::move(state);
    }
    record.durationMs = 0;
    record.framesWritten = 0;
    record.droppedFrames = 0;
    record.paused = record.state == "paused";
    std::int64_t durationMs = 0;
    if (jsonFindInteger(text, "duration_ms", durationMs) && durationMs >= 0) {
        record.durationMs = durationMs;
    }
    std::int64_t framesWritten = 0;
    if (jsonFindInteger(text, "frames_written", framesWritten) && framesWritten >= 0) {
        record.framesWritten = static_cast<std::uint64_t>(framesWritten);
    }
    std::int64_t droppedFrames = 0;
    if (jsonFindInteger(text, "dropped_frames", droppedFrames) && droppedFrames >= 0) {
        record.droppedFrames = static_cast<std::uint64_t>(droppedFrames);
    }
    bool paused = false;
    if (jsonFindBool(text, "paused", paused)) {
        record.paused = paused;
    }
    return true;
}

void removeSessionRecord(const std::filesystem::path& path) noexcept
{
    std::error_code error;
    std::filesystem::remove(path, error);
    std::filesystem::path temporary = path;
    temporary += ".tmp";
    std::filesystem::remove(temporary, error);
}

bool isProcessAlive(std::uint32_t pid) noexcept
{
    if (pid == 0) {
        return false;
    }
    const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) {
        // 只有 ERROR_INVALID_PARAMETER 能说明"没有这个进程"。访问被拒等其它失败证明不了
        // 进程已死，按存活处理：宁可让 --stop 报"联系不上"，也不能把还在录的状态文件删掉。
        // waitForProcessExit() 用同一口径，两处不能再出现"同一失败两种解释"。
        return GetLastError() != ERROR_INVALID_PARAMETER;
    }
    const DWORD waited = WaitForSingleObject(process, 0);
    CloseHandle(process);
    return waited == WAIT_TIMEOUT;
}

std::uint32_t currentProcessId() noexcept
{
    return static_cast<std::uint32_t>(GetCurrentProcessId());
}

} // namespace hydrocap::ipc
