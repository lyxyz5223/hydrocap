#include "cli/hydrocapliworker.h"

#include "cli/hydrocapliexitcode.h"
#include "ipc/hydrocaplijson.h"
#include "ipc/hydrocaplipipe.h"
#include "ipc/hydrocaplisessionfile.h"
#include "ipc/hydrocaplisessionlock.h"
#include "logging/hydrocaplog.h"
#include "runtime/hydrocapruntime.h"

#include <windows.h>

#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace hydrocap::cli {
namespace {

// 与 hydrocaplicommands.cpp 同一口径：共享库里的名字显式引进来，能看出出处。
using ipc::cpuPercentBetween;
using ipc::currentProcessId;
using ipc::jsonFindString;
using ipc::jsonQuote;
using ipc::removeSessionRecord;
using ipc::sampleProcess;
using ipc::sessionFilePath;
using ipc::writeSessionRecord;
using ipc::HydrocapPipeServer;
using ipc::HydrocapProcessSample;
using ipc::HydrocapSessionRecord;
using runtime::createRuntime;

/**
 * @brief `last_error.txt` 的路径。
 * @return 与 session.json 同目录。
 */
std::filesystem::path lastErrorPath()
{
    std::filesystem::path path = sessionFilePath();
    if (path.has_parent_path()) {
        return path.parent_path() / "last_error.txt";
    }
    return std::filesystem::path{"hydrocap_last_error.txt"};
}

/**
 * @brief 当前本地时间的 ISO 8601 文本（秒精度）。
 * @return 形如 `2026-11-26T03:10:00`。
 */
std::string nowIso8601()
{
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    char buffer[32]{};
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%S", &local);
    return buffer;
}

/**
 * @brief 当前墙钟的 100 ns 计数，用来算 CPU 占比的分母。
 * @return steady_clock 的计数（单位 100 ns）。
 */
std::uint64_t wallNow100ns()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::duration<std::uint64_t, std::ratio<1, 10'000'000>>>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

/**
 * @brief 把会话的当前事实写进 session.json。
 * @param[in] session 会话。
 * @param[in] pipe    管道名。
 * @param[in] output  成品路径（可能为空）。
 * @return 写盘状态；失败只影响降级读取，不终止录制。
 */
HydrocapStatus refreshSessionRecord(const port::IHydrocapRecordingSession& session,
                                  const std::string& pipe, const std::filesystem::path& output,
                                  const std::string& startedAt)
{
    const port::HydrocapSessionStats stats = session.stats();
    const port::HydrocapSessionState currentState = session.state();
    HydrocapSessionRecord record;
    record.pid = currentProcessId();
    record.pipeName = pipe;
    record.output = output;
    record.startedAt = startedAt;
    record.state = currentState == port::HydrocapSessionState::Paused ? "paused" : "recording";
    record.durationMs = stats.elapsed.count() / 1'000'000LL;
    record.framesWritten = stats.frameCount;
    record.droppedFrames = stats.droppedFrames;
    record.paused = currentState == port::HydrocapSessionState::Paused;
    return writeSessionRecord(sessionFilePath(), record);
}

/**
 * @brief 组 stop 的响应。
 * @param[in] status 收尾结果。
 * @param[in] output 成品路径。
 * @return 一行 JSON。
 */
std::string stopResponse(const HydrocapStatus& status, const std::filesystem::path& output)
{
    std::string json = "{\"ok\":";
    json.append(status.ok() ? "true" : "false");
    json.append(",\"code\":");
    json.append(std::to_string(exitValue(exitCodeFor(status))));
    if (status.ok()) {
        const std::u8string text = output.u8string();
        json.append(",\"output\":");
        json.append(jsonQuote(std::string(reinterpret_cast<const char*>(text.data()), text.size())));
    } else {
        json.append(",\"message\":");
        json.append(jsonQuote(status.message()));
    }
    json.push_back('}');
    return json;
}

} // namespace

HydrocapWorkerCommand classifyWorkerRequest(std::string_view line) noexcept
{
    std::string command;
    if (!jsonFindString(line, "cmd", command)) {
        return HydrocapWorkerCommand::Unknown;
    }
    if (command == "stop") {
        return HydrocapWorkerCommand::Stop;
    }
    if (command == "status") {
        return HydrocapWorkerCommand::Status;
    }
    return HydrocapWorkerCommand::Unknown;
}

std::optional<int> workerExitCodeForState(port::HydrocapSessionState state) noexcept
{
    switch (state) {
    case port::HydrocapSessionState::Completed: return exitValue(HydrocapExitCode::Ok);
    case port::HydrocapSessionState::Failed: return exitValue(HydrocapExitCode::OutputFailed);
    default: return std::nullopt;
    }
}

HydrocapStatusSnapshot buildSnapshot(const port::IHydrocapRecordingSession& session,
                                   const HydrocapProcessSample& baseline,
                                   std::uint64_t wallElapsed100ns)
{
    HydrocapStatusSnapshot snapshot;
    snapshot.state = session.state();

    const port::HydrocapSessionStats stats = session.stats();
    snapshot.durationNs = stats.elapsed.count();
    snapshot.framesWritten = stats.frameCount;
    snapshot.averageFps = stats.fps;
    snapshot.droppedFrames = stats.droppedFrames;
    snapshot.output = session.outputPath();

    // 内存与 CPU 取的是**当前进程**：worker 就是录制进程，--record 也一样。
    const HydrocapProcessSample now = sampleProcess(0);
    snapshot.memoryMb = now.workingSetMb();
    snapshot.cpuPercent = cpuPercentBetween(baseline, now, wallElapsed100ns);
    return snapshot;
}

int runWorker(const HydrocapCliRequest& request)
{
    // 与 `--record`、`--recover`、GUI 抢同一把录制锁。三态分开：Busy 是"别人在录"，
    // Failed 是"互斥体建不出来"——后者继续录就是没有互斥体保护的第二个录制。
    ipc::HydrocapSessionLock lock;
    switch (lock.acquire()) {
    case ipc::HydrocapSessionLock::Outcome::Acquired:
        break;
    case ipc::HydrocapSessionLock::Outcome::Busy:
        writeLastError("another recording is already running");
        return exitValue(HydrocapExitCode::StateConflict);
    case ipc::HydrocapSessionLock::Outcome::Failed:
        writeLastError("cannot create the recording mutex (error "
                       + std::to_string(lock.lastError()) + ")");
        return exitValue(HydrocapExitCode::Failure);
    }

    auto runtime = createRuntime();
    if (!runtime.ok()) {
        writeLastError(std::string{runtime.status().message()});
        return exitValue(exitCodeFor(runtime.status()));
    }

    auto created = runtime.value()->sessions->create(request.config);
    if (!created.ok()) {
        writeLastError(std::string{created.status().message()});
        return exitValue(exitCodeFor(created.status()));
    }
    auto session = std::move(created).value();

    const HydrocapStatus started = session->start();
    if (!started.ok()) {
        writeLastError(std::string{started.message()});
        return exitValue(exitCodeFor(started));
    }

    // 到这里录制真的开始了，才写 session.json：写早了会让 --status 指着一个还没起来的
    // worker，写晚了会让 --start 的等待窗口里读不到输出路径。
    const std::string startedAt = nowIso8601();
    const std::string& pipeName = request.pipeName;
    if (const HydrocapStatus written = refreshSessionRecord(*session, pipeName, session->outputPath(),
                                                          startedAt);
        !written.ok()) {
        // 状态文件写不了就等于 --status / --stop 找不到它，继续录只会留下一个谁也停不掉的进程。
        session->stop();
        writeLastError(std::string{written.message()});
        return exitValue(HydrocapExitCode::OutputFailed);
    }

    auto server = HydrocapPipeServer::create(pipeName);
    if (!server.ok()) {
        session->stop();
        writeLastError(std::string{server.status().message()});
        removeSessionRecord(sessionFilePath());
        return exitValue(HydrocapExitCode::OutputFailed);
    }

    const HydrocapProcessSample baseline = sampleProcess(0);
    const std::uint64_t baselineWall = wallNow100ns();

    int exitCodeValue = exitValue(HydrocapExitCode::Ok);
    bool finished = false;
    while (!finished) {
        auto received = server.value()->receive(200);
        if (received.ok()) {
            const std::string line = std::move(received).value();
            if (classifyWorkerRequest(line) == HydrocapWorkerCommand::Stop) {
                // stop() 成功时携带产物描述，失败时携带原因；两者都要回给 --stop，
                // 否则调用方只知道"失败了"，不知道是设备、输出还是状态冲突。
                const auto stopped = session->stop();
                if (!stopped.ok()) logging::write(logging::Level::Error, "worker.stop", stopped.status().message());
                exitCodeValue = exitValue(stopped.ok() ? HydrocapExitCode::Ok
                                                       : exitCodeFor(stopped.status()));
                const auto result = stopped.ok() ? std::filesystem::path{stopped.value().outputPath}
                                                 : std::filesystem::path{};
                server.value()->reply(stopResponse(stopped.ok() ? HydrocapStatus{}
                                                                : stopped.status(),
                                                   result));
                finished = true;
                break;
            }
            // 默认回 status：`--status` 是高频路径，请求里出现未知内容时也回一份合法快照，
            // 比回 error 更有用（脚本拿到的是可解析的 JSON，而不是又一种失败形状）。
            const HydrocapStatusSnapshot snapshot =
                buildSnapshot(*session, baseline, wallNow100ns() - baselineWall);
            server.value()->reply(buildStatusJson(snapshot));
            continue;
        }

        if (received.status().code() != HydrocapErrorCode::Timeout) {
            logging::write(logging::Level::Warn, "worker.pipe", received.status().message());
            // 管道坏了但会话还在：继续录，只是没人能控制它。等会话自己结束再退出。
            std::this_thread::sleep_for(std::chrono::milliseconds{200});
        }

        // 每 200 ms 刷一次状态文件（需求 §7.3），顺便看会话是不是已经自己结束了。
        if (const auto refreshed = refreshSessionRecord(*session, pipeName, session->outputPath(), startedAt);
            !refreshed.ok()) {
            logging::write(logging::Level::Warn, "worker.status", refreshed.message());
        }
        if (const std::optional<int> endedCode = workerExitCodeForState(session->state())) {
            if (*endedCode != 0) {
                const auto failure = session->failureSummary();
                logging::log(logging::Level::Error, "worker", "后台录制异常结束，首次原因={}，错误次数={}",
                             failure.first.message(), failure.count);
            }
            exitCodeValue = *endedCode;
            finished = true;
        }
    }

    removeSessionRecord(sessionFilePath());
    lock.release();
    return exitCodeValue;
}

void writeLastError(const std::string& message)
{
    logging::write(logging::Level::Error, "worker.start", message);
    const std::filesystem::path path = lastErrorPath();
    std::error_code error;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), error);
    }
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    if (out) {
        out << message;
    }
}

std::string takeLastError()
{
    const std::filesystem::path path = lastErrorPath();
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        return {};
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    in.close();
    std::error_code error;
    std::filesystem::remove(path, error);
    return buffer.str();
}

} // namespace hydrocap::cli
