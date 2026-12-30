#include "cli/hydrocaplicommands.h"
#include "cli/hydrocapconsole.h"
#include "logging/hydrocaplog.h"
#include "hydrocaputf8path.h"

#include "cli/hydrocapliexitcode.h"
#include "cli/hydrocapliworker.h"
#include "ipc/hydrocaplijson.h"
#include "ipc/hydrocaplipipe.h"
#include "ipc/hydrocaplirecovery.h"
#include "ipc/hydrocaplisessionfile.h"
#include "ipc/hydrocaplisessionlock.h"
#include "runtime/hydrocapruntime.h"
#include "hydrocap/config/hydrocaprecordingconfig.h"
#include "hydrocap/port/ihydrocaptranscoder.h"

#include <fmt/format.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <limits>
#include <ostream>
#include <streambuf>
#include <string>
#include <thread>
#include <vector>

namespace hydrocap::cli {
namespace {

// 跨进程契约（session.json / 管道 / 恢复）与组合根都住在共享库里，GUI 用的是同一份。
// 这里显式引入名字，而不是 `using namespace`：多一个名字就能看出它从哪来。
using ipc::currentProcessId;
using ipc::isProcessAlive;
using ipc::jsonFindBool;
using ipc::jsonFindInteger;
using ipc::jsonFindString;
using ipc::makePipeName;
using ipc::pipeRequest;
using ipc::readSessionRecord;
using ipc::recoverStaleParts;
using ipc::removeSessionRecord;
using ipc::sampleProcess;
using ipc::sessionFilePath;
using ipc::writeSessionRecord;
using ipc::HydrocapRecoveryPolicy;
using ipc::HydrocapRecoveryReport;
using ipc::HydrocapSessionRecord;
using runtime::createRuntime;
using logging::Level;

/** @brief 前台录制期间被 Ctrl+C 打断的标志。 */
std::atomic<bool> g_interrupted{false};

/**
 * @brief 控制台中断处理。
 * @param[in] type 事件类型。
 * @return TRUE 表示已处理（不让系统直接杀进程）。
 * @note 只置标志、不做收尾：处理函数运行在系统新建的线程上，在那里调 stop() 会和
 *       主线程的会话状态机抢同一把锁，一旦排队就拖过系统给的 5 秒宽限，进程被强杀
 *       ——那正是"Ctrl+C 后文件坏掉"的经典成因。
 */
BOOL WINAPI consoleInterruptHandler(DWORD type)
{
    switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        g_interrupted.store(true, std::memory_order_relaxed);
        return TRUE;
    default:
        return FALSE;
    }
}

/**
 * @brief 路径转 UTF-8。
 * @param[in] path 路径。
 * @return UTF-8 文本。
 */
std::string toUtf8(const std::filesystem::path& path)
{
    return utf8FromPath(path);
}

/**
 * @brief 前台录制的观察者：把状态与错误写 stderr。
 */
class HydrocapConsoleObserver final : public port::IHydrocapSessionObserver {
public:
    /**
     * @brief 构造。
     * @param[in] verbose true 表示连统计也打（`--verbose`）。
     */
    explicit HydrocapConsoleObserver(bool verbose) : m_verbose(verbose) {}

    void onStateChanged(port::HydrocapSessionState state) override
    {
        logging::write(Level::Info, "state", port::toString(state));
    }

    void onStats(const port::HydrocapSessionStats& stats) override
    {
        if (!m_verbose) {
            return;
        }
        logging::log(Level::Info, "stats", "elapsed={}ms frames={} fps={:.1f}",
                     stats.elapsed.count() / 1'000'000, stats.frameCount, stats.fps);
    }

    void onError(const HydrocapStatus& status) override
    {
        logging::write(Level::Error, "record", status.message());
    }

    void onCompleted(const port::HydrocapSessionResult& result) override
    {
        logging::write(Level::Info, "done", toUtf8(result.outputPath));
    }

private:
    bool m_verbose{false}; /**< 是否打印逐秒统计。 */
};

/**
 * @brief 等一个进程退出。
 * @param[in] process 进程句柄。
 * @param[in] timeoutMs 上限。
 * @return true 表示已退出。
 */
bool waitForExit(HANDLE process, std::uint32_t timeoutMs)
{
    return WaitForSingleObject(process, timeoutMs) == WAIT_OBJECT_0;
}

/**
 * @brief 按 PID 等退出（用于 --stop：它只拿得到 session.json 里的 PID）。
 * @param[in] pid 进程号。
 * @param[in] timeoutMs 上限。
 * @return true 表示已退出（或确认没有这个进程）。
 * @note 打不开进程时与 isProcessAlive() 同一口径：只有 ERROR_INVALID_PARAMETER 才算
 *       "没有这个进程"，其它失败按"还活着"返回 false。
 */
bool waitForProcessExit(std::uint32_t pid, std::uint32_t timeoutMs)
{
    const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) {
        return GetLastError() == ERROR_INVALID_PARAMETER;
    }
    const bool exited = waitForExit(process, timeoutMs);
    CloseHandle(process);
    return exited;
}

/**
 * @brief 把 worker 的原始退出码归一成需求定义的取值。
 * @param[in] code worker 进程退出码。
 * @return `{0,2,3,4,5,130}` 之一；0 不会出现在"没就绪"上下文里，返回 4；
 *         其它值（`0xC0000135` 这类系统终止码）一律归 1。
 * @note 不原样透传的理由：bash 的 `$?` 只保留低 8 位，3221225781 会变成 53，
 *       比"未知码"更难判断。原始值仍然由调用方打到 stderr。
 */
int normalizeWorkerExitCode(DWORD code)
{
    switch (code) {
    case 2:
    case 3:
    case 4:
    case 5:
    case 130:
        return static_cast<int>(code);
    case 0:
        // 没就绪却正常退出：进程起来了但没开始录，属于输出侧失败。
        return exitValue(HydrocapExitCode::OutputFailed);
    default:
        return exitValue(HydrocapExitCode::Failure);
    }
}

// IPC 恢复接口只接受 ostream。按行转换而不是缓存整次扫描，也不会拆开中文字符。
class HydrocapRecoveryBuffer final : public std::streambuf {
    int_type overflow(int_type ch) override
    {
        if (traits_type::eq_int_type(ch, traits_type::eof())) return traits_type::not_eof(ch);
        if (traits_type::to_char_type(ch) == '\n') {
            console::notice(m_line);
            m_line.clear();
        } else {
            m_line.push_back(traits_type::to_char_type(ch));
        }
        return ch;
    }
    std::string m_line;
};

HydrocapRecoveryReport recoverDirectory(const std::filesystem::path& directory,
                                       port::IHydrocapMuxerFactory& muxers, HydrocapRecoveryPolicy policy)
{
    HydrocapRecoveryBuffer buffer;
    std::ostream messages(&buffer);
    return recoverStaleParts(directory, muxers, policy, &messages);
}

/**
 * @brief 回收残留 `.part` 并把过程写 stderr。
 * @param[in] directory 输出目录。
 * @param[in] muxers    封装器工厂。
 * @note 启动流程固定用 `Keep`：只处理没有歧义的部分（没有同名成品），遇到冲突两份
 *       都留着、只报告。要动手必须由用户显式运行 `--recover` 并给出策略。
 * @note 失败不影响录制：能恢复一个是一个，恢复不了也还有 `.part` 本身可播。
 */
void recoverPartFiles(const std::filesystem::path& directory, port::IHydrocapMuxerFactory& muxers)
{
    const HydrocapRecoveryReport report =
        recoverDirectory(directory, muxers, HydrocapRecoveryPolicy::Keep);
    if (report.recovered > 0 || report.failed > 0 || report.conflicts > 0
        || report.leftovers > 0) {
        console::notice(fmt::format("[recover] 已处理 {}，失败 {}，冲突 {}，未处理 {}",
                                    report.recovered, report.failed, report.conflicts, report.leftovers));
    }
    if (report.conflicts > 0) {
        console::notice(fmt::format("[recover] 冲突项的两份文件均已保留；如需处理，请运行 recover --dir \"{}\" "
                                    "并指定 --rename / --overwrite / --discard", toUtf8(directory)));
    }
}

/**
 * @brief 把 argv 里的原始参数拼成"再起一个自己"的命令行。
 * @param[in] pipeName 要追加的 `--pipe` 取值。
 * @return 宽字符命令行，第一段是 exe 全路径（带引号）。
 * @note 直接复用 GetCommandLineW 的后半段，而不是重新拼 options：少一处"参数表变了
 *       但 worker 没跟着变"的漏项。`--worker` 与 `--pipe` 追加在最后。
 */
std::wstring buildWorkerCommandLine(const std::string& pipeName)
{
    wchar_t executable[MAX_PATH * 4]{};
    const DWORD length = GetModuleFileNameW(nullptr, executable, static_cast<DWORD>(std::size(executable)));

    std::wstring line;
    line.push_back(L'"');
    line.append(executable, length);
    line.append(L"\"");

    // 原始命令行里去掉第一个 token（程序名），其余原样带过去。
    const wchar_t* original = GetCommandLineW();
    const wchar_t* cursor = original;
    if (*cursor == L'"') {
        ++cursor;
        while (*cursor != L'\0' && *cursor != L'"') {
            ++cursor;
        }
        if (*cursor == L'"') {
            ++cursor;
        }
    } else {
        while (*cursor != L'\0' && *cursor != L' ') {
            ++cursor;
        }
    }
    line.append(cursor);
    line.append(L" --worker --pipe \"");
    const std::wstring widePipe(pipeName.begin(), pipeName.end());
    line.append(widePipe);
    line.append(L"\"");
    return line;
}

/**
 * @brief 剪辑期间的进度观察者。
 * @note 进度只在 `--verbose` 下打，且用 `\r` 覆盖同一行：剪辑是单进程顺序活，
 *       不需要像录制那样留一份可回看的日志，刷屏反而把真正的错误顶出屏幕。
 */
class HydrocapSilentProgress final : public port::IHydrocapProgressObserver {
public:
    /**
     * @brief 构造。
     * @param[in] verbose true 表示往 stderr 打进度。
     */
    explicit HydrocapSilentProgress(bool verbose) : m_verbose(verbose) {}
    ~HydrocapSilentProgress() override { if (m_verbose) console::finishProgress(); }

    void onProgress(double fraction) override
    {
        if (!m_verbose) {
            return;
        }
        // 每 10% 一次：再细对终端没意义，还会拖慢转码循环。
        const int percent = static_cast<int>(fraction * 100.0);
        if (percent / 10 == m_lastPercent / 10 && m_lastPercent >= 0) {
            return;
        }
        m_lastPercent = percent;
        console::progress(percent);
    }

    [[nodiscard]] bool cancelled() const override
    {
        // Ctrl+C 交给 g_interrupted：转码是在调用方线程里跑的，捕获到就作废半成品。
        return g_interrupted.load(std::memory_order_relaxed);
    }

private:
    bool m_verbose{false};    /**< 是否打印进度。 */
    int m_lastPercent{-1};    /**< 上次打印的百分比，用于去重。 */
};

/**
 * @brief 剪辑的公共前置：建运行时、取转码器/拼接器。
 * @param[out] runtime 运行时的持有者。
 * @return 失败时返回错误状态。
 * @note 剪辑不拿录制锁：转码器只读已有文件、写新文件，与正在进行的录制没有交集。
 *       `--recover` 必须拿锁是因为它会挪动 `.part`，剪辑不会。
 */
HydrocapStatus prepareEdit(std::unique_ptr<runtime::HydrocapRuntime>& runtime)
{
    auto created = createRuntime();
    if (!created.ok()) {
        return created.status();
    }
    runtime = std::move(created).value();
    return {};
}

} // namespace

int runDevices(bool json)
{
    auto runtime = createRuntime();
    if (!runtime.ok()) {
        console::error(runtime.status().message());
        return exitValue(exitCodeFor(runtime.status()));
    }
    auto& devices = *runtime.value()->devices;
    const auto video = devices.videoDevices();
    const auto audio = devices.audioDevices();
    if (!video.ok() || !audio.ok()) {
        const auto& error = !video.ok() ? video.status() : audio.status();
        console::error(error.message());
        return exitValue(exitCodeFor(error));
    }
    bool first = true;
    if (json) console::print("[");
    else console::println("类型\t名称（* 默认）\t设备 ID");
    const auto emitDevice = [&](const port::HydrocapDeviceInfo& device, const char* type) {
        if (json) {
            console::print(fmt::format("{}{{\"type\":{},\"id\":{},\"name\":{},\"default\":{},"
                                       "\"width\":{},\"height\":{},\"sampleRate\":{},\"channels\":{}}}",
                                       first ? "" : ",", ipc::jsonQuote(type), ipc::jsonQuote(device.id),
                                       ipc::jsonQuote(device.displayName), device.isDefault, device.width,
                                       device.height, device.sampleRate, device.channels));
            first = false;
        } else {
            auto line = fmt::format("{}\t{}{}", type, device.isDefault ? "* " : "  ", device.displayName);
            if (device.width) line += fmt::format(" {}x{}", device.width, device.height);
            if (device.sampleRate) line += fmt::format(" {} Hz", device.sampleRate);
            console::println(fmt::format("{}\t{}", line, device.id));
        }
    };
    for (const auto& device : video.value()) emitDevice(device, "monitor");
    for (const auto& device : audio.value()) emitDevice(device, device.isLoopback ? "system" : "mic");
    if (json) console::println("]");
    return 0;
}

int runRecord(const HydrocapCliRequest& request)
{
    // 录制独占锁。三态必须分开：Busy 是"别人在录"，Failed 是"互斥体建不出来"
    // （权限、句柄耗尽）——把后者也当成"没人录"继续跑，就是开了一个没有互斥体
    // 保护的第二个录制，比直接失败更糟。
    ipc::HydrocapSessionLock lock;
    switch (lock.acquire()) {
    case ipc::HydrocapSessionLock::Outcome::Acquired:
        break;
    case ipc::HydrocapSessionLock::Outcome::Busy:
        console::error("已有录制正在进行，无法开始新的录制");
        return exitValue(HydrocapExitCode::StateConflict);
    case ipc::HydrocapSessionLock::Outcome::Failed:
        console::error(fmt::format("无法建立录制锁（错误码 {}），录制未开始", lock.lastError()));
        return exitValue(HydrocapExitCode::Failure);
    }

    auto runtime = createRuntime();
    if (!runtime.ok()) {
        console::error(runtime.status().message());
        return exitValue(exitCodeFor(runtime.status()));
    }
    recoverPartFiles(request.config.output.directory, *runtime.value()->muxers);

    // 观察者必须在会话之前构造、之后析构：接口存的是裸指针，反了就是悬空。
    HydrocapConsoleObserver observer{request.verbose};

    auto created = runtime.value()->sessions->create(request.config);
    if (!created.ok()) {
        console::error(created.status().message());
        return exitValue(exitCodeFor(created.status()));
    }
    auto session = std::move(created).value();
    // 挂上观察者：`--verbose` 的统计、状态切换、错误与成品路径都靠它写 stderr。
    // attach() 的契约要求观察者活过会话，上面的声明顺序保证了这一点。
    session->attach(&observer);

    g_interrupted.store(false, std::memory_order_relaxed);
    SetConsoleCtrlHandler(consoleInterruptHandler, TRUE);

    const bool syncMark = GetEnvironmentVariableW(L"HYDROCAP_SYNC_MARK", nullptr, 0) != 0;
    if (syncMark) console::notice("[sync-mark] start-begin");
    const HydrocapStatus started = session->start();
    if (syncMark) console::notice("[sync-mark] start-returned");
    if (!started.ok()) {
        console::error(started.message());
        SetConsoleCtrlHandler(consoleInterruptHandler, FALSE);
        return exitValue(exitCodeFor(started));
    }

    // 前台录制也写 session.json：`--status` 在 `--record` 期间同样要能看到"正在录"。
    // 这条记录没有控制管道（`--record` 自己就是录制进程），所以必须显式标 foreground，
    // 否则读侧会把"空 pipe"当成损坏文件，`--status` 直接报 idle。
    HydrocapSessionRecord record;
    record.pid = currentProcessId();
    record.output = session->outputPath();
    record.state = "recording";
    record.foreground = true;
    const auto updateForegroundRecord = [&] {
        const port::HydrocapSessionStats stats = session->stats();
        const port::HydrocapSessionState currentState = session->state();
        record.state = std::string(port::toString(currentState));
        record.durationMs = stats.elapsed.count() / 1'000'000LL;
        record.framesWritten = stats.frameCount;
        record.droppedFrames = stats.droppedFrames;
        record.paused = currentState == port::HydrocapSessionState::Paused;
        (void)writeSessionRecord(sessionFilePath(), record);
    };
    updateForegroundRecord();

    const auto deadline = request.duration.count() == 0 ? std::chrono::steady_clock::time_point::max()
                                                       : std::chrono::steady_clock::now() + request.duration;
    if (request.duration.count() == 0) console::notice("正在录制，按 Ctrl+C 停止并保存。");
    auto nextRecordRefresh = std::chrono::steady_clock::now() + std::chrono::milliseconds{200};
    while (!g_interrupted.load(std::memory_order_relaxed)
           && std::chrono::steady_clock::now() < deadline) {
        if (session->state() == port::HydrocapSessionState::Failed) {
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= nextRecordRefresh) {
            updateForegroundRecord();
            nextRecordRefresh = now + std::chrono::milliseconds{200};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }

    const bool interrupted = g_interrupted.load(std::memory_order_relaxed);
    // stop() 返回的是"结果或错误"，不是纯状态：成功时产物路径就在 value() 里。
    const auto stopped = session->stop();
    SetConsoleCtrlHandler(consoleInterruptHandler, FALSE);
    removeSessionRecord(sessionFilePath());
    lock.release();

    if (!stopped.ok()) {
        console::error(stopped.status().message());
        return exitValue(exitCodeFor(stopped.status()));
    }

    console::println(toUtf8(stopped.value().outputPath));

    // 指标写 stderr：stdout 按契约只有产物路径一行，不能多。这段是"排除帧率不达标"的依据：
    // 写了多少帧、平均多少 fps、有多少帧被会话拒收，一次看全。
    const port::HydrocapSessionStats stats = session->stats();
    console::notice(fmt::format("[record] 时长 {:.2f} s，写入 {} 帧，平均 {:.1f} fps，"
                                "拒收 {} 帧，码率 {:.0f} kbps，{} 字节",
                                std::chrono::duration<double>(stats.elapsed).count(), stats.frameCount,
                                stats.fps, stats.droppedFrames, stats.bitrateKbps, stats.bytesWritten));
    return interrupted ? exitValue(HydrocapExitCode::Interrupted) : exitValue(HydrocapExitCode::Ok);
}

int runStart(const HydrocapCliRequest& request)
{
    // ① 已经有录制在跑就不再起第二个。判据是"PID 还活着"，不是"文件存在"：
    //    被强杀的 worker 一定会留下 session.json，把文件当证据会让机器再也起不来。
    HydrocapSessionRecord existing;
    if (readSessionRecord(sessionFilePath(), existing)) {
        if (isProcessAlive(existing.pid)) {
            console::error(fmt::format("已有录制正在进行（pid {}，输出 {}）", existing.pid, toUtf8(existing.output)));
            return exitValue(HydrocapExitCode::StateConflict);
        }
        console::notice(fmt::format("[start] 清理上次未正常结束的录制状态（pid {}）", existing.pid));
        removeSessionRecord(sessionFilePath());
    }

    // ② 回收残留 `.part`。必须放在"确认没有录制在跑"之后：那一步之前扫描会把
    //    正在写的 `.part` 当成残骸。
    auto runtime = createRuntime();
    if (!runtime.ok()) {
        console::error(runtime.status().message());
        return exitValue(exitCodeFor(runtime.status()));
    }
    recoverPartFiles(request.config.output.directory, *runtime.value()->muxers);

    // ③ 起 worker。管道名在这里生成并写进命令行，--start 自己也要用它等就绪。
    const std::string pipeName = makePipeName(currentProcessId());
    const std::wstring commandLine = buildWorkerCommandLine(pipeName);

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process{};

    // DETACHED_PROCESS：worker 不继承调用方的控制台，父进程退出后它也不会收到 Ctrl+C。
    // CREATE_BREAKAWAY_FROM_JOB：脚本常把 CLI 放在 job 里跑，job 关闭时会连带杀掉子进程；
    // 允许 breakaway 时尽量脱离（不允许就退回普通创建，不因此失败）。
    const DWORD flags = DETACHED_PROCESS | CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB;
    std::vector<wchar_t> mutableLine(commandLine.begin(), commandLine.end());
    mutableLine.push_back(L'\0');
    BOOL created = CreateProcessW(nullptr, mutableLine.data(), nullptr, nullptr, FALSE, flags,
                                  nullptr, nullptr, &startup, &process);
    if (created == FALSE) {
        mutableLine.assign(commandLine.begin(), commandLine.end());
        mutableLine.push_back(L'\0');
        created = CreateProcessW(nullptr, mutableLine.data(), nullptr, nullptr, FALSE,
                                 DETACHED_PROCESS | CREATE_NO_WINDOW, nullptr, nullptr, &startup,
                                 &process);
    }
    if (created == FALSE) {
        console::error("无法启动后台录制进程");
        return exitValue(HydrocapExitCode::OutputFailed);
    }
    CloseHandle(process.hThread);

    // ④ 等"真的开始录"：管道能应答才算。进程创建成功不代表设备打得开。
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{15};
    bool ready = false;
    while (std::chrono::steady_clock::now() < deadline) {
        if (waitForExit(process.hProcess, 0)) {
            break; // worker 提前退出：设备打不开、输出目录不可写等
        }
        const auto response = pipeRequest(pipeName, "{\"cmd\":\"status\"}", 1000);
        if (response.ok()) {
            ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }

    if (!ready) {
        // 两种失败要分开处理：进程已经退出，还是活着但不应答。
        // 后者不能就这么放手——它已经写过 session.json、可能已经开始录，而我刚把锚点删了；
        // 之后再没有 --stop 能找到它（管道名只在这个进程的栈上），只能任务管理器强杀。
        const bool exited = waitForExit(process.hProcess, 0);
        DWORD exitCode = 0;
        GetExitCodeProcess(process.hProcess, &exitCode);

        const std::string reason = takeLastError();
        if (!exited) {
            (void)TerminateProcess(process.hProcess,
                                   static_cast<UINT>(exitValue(HydrocapExitCode::Failure)));
            (void)waitForExit(process.hProcess, 5000);
        }
        CloseHandle(process.hProcess);
        // 无论哪条分支都清一次锚点：被终止的 worker 来不及自己删。
        removeSessionRecord(sessionFilePath());

        if (!reason.empty()) {
            console::error(reason);
        } else if (exited) {
            console::error(fmt::format("后台录制进程未在 15 秒内就绪（退出码 {}）", exitCode));
        } else {
            console::error("后台录制进程在 15 秒内无响应，已终止；若其已开始录制，残留的 .part 文件可通过 recover 处理");
        }
        // 已经退出的进程才谈得上"透传它的退出码"；被我们终止的那条路径没有原始码可用。
        return exited ? normalizeWorkerExitCode(exitCode)
                      : exitValue(HydrocapExitCode::OutputFailed);
    }
    CloseHandle(process.hProcess);

    // ⑤ 输出成品路径，让脚本知道该去开哪个文件。
    HydrocapSessionRecord record;
    if (readSessionRecord(sessionFilePath(), record)) {
        console::println(toUtf8(record.output));
    }
    return exitValue(HydrocapExitCode::Ok);
}

int runStop()
{
    HydrocapSessionRecord record;
    if (!readSessionRecord(sessionFilePath(), record)) {
        console::error("当前没有录制");
        return exitValue(HydrocapExitCode::StateConflict);
    }
    if (!isProcessAlive(record.pid)) {
        console::error("当前没有录制（上次的状态文件已过期，已清理）");
        removeSessionRecord(sessionFilePath());
        return exitValue(HydrocapExitCode::StateConflict);
    }
    if (record.foreground) {
        // 前台录制没有控制通道：可能是 `--record`，也可能是 GUI（两者都写 foreground=true）。
        // 这里不能"顺手杀掉"：那是用户正在录的那一份，杀掉等于替用户决定丢弃。
        console::error(fmt::format("当前为前台录制（record 或 GUI，pid {}）：record 请在窗口内按 Ctrl+C 结束，GUI 请点击「停止」", record.pid));
        return exitValue(HydrocapExitCode::StateConflict);
    }

    const auto response = pipeRequest(record.pipeName, "{\"cmd\":\"stop\"}", 20000);
    if (!response.ok()) {
        console::error(fmt::format("无法联系录制进程：{}", response.status().message()));
        return exitValue(HydrocapExitCode::StateConflict);
    }

    bool ok = false;
    std::int64_t code = exitValue(HydrocapExitCode::OutputFailed);
    std::string message;
    std::string output;
    (void)jsonFindBool(response.value(), "ok", ok);
    (void)jsonFindInteger(response.value(), "code", code);
    (void)jsonFindString(response.value(), "message", message);
    const bool hasOutput = jsonFindString(response.value(), "output", output);

    // worker 应答之后还要走完 removeSessionRecord 与退出，给它一点时间，避免
    // "stop 返回后立刻 start" 撞上一个还没退干净的进程。
    if (!waitForProcessExit(record.pid, 15000)) {
        console::error("录制进程未在 15 秒内退出");
    }
    removeSessionRecord(sessionFilePath());

    if (!ok) {
        console::error(message.empty() ? "处理失败" : message);
        return static_cast<int>(code);
    }
    if (hasOutput) {
        console::println(output);
    }
    return exitValue(HydrocapExitCode::Ok);
}

int runStatus()
{
    HydrocapSessionRecord record;
    if (!readSessionRecord(sessionFilePath(), record) || !isProcessAlive(record.pid)) {
        console::println(buildIdleStatusJson());
        return exitValue(HydrocapExitCode::Ok);
    }

    // 前台录制没有管道可问，直接走下面的降级读数；不去发那个注定失败的请求。
    if (!record.foreground) {
        const auto response = pipeRequest(record.pipeName, "{\"cmd\":\"status\"}", 3000);
        if (response.ok()) {
            // 原样打印：worker 组的就是契约里的那一行，重新拼一次只会多一个不一致的机会。
            console::println(response.value());
            return exitValue(HydrocapExitCode::Ok);
        }
    }

    // 降级：进程还在但管道不可用（前台 --record / GUI / worker 正忙 / 管道坏了）。
    // 需求 D7 要求"仍输出合法 JSON"，实时时长/帧数由 session.json 定期刷新的快照补齐。
    HydrocapStatusSnapshot snapshot;
    const bool isPaused = record.paused || record.state == "paused";
    snapshot.state = isPaused ? port::HydrocapSessionState::Paused
                              : port::HydrocapSessionState::Recording;
    const std::int64_t clampedDurationMs = std::clamp<std::int64_t>(
        record.durationMs, 0, std::numeric_limits<std::int64_t>::max() / 1'000'000LL);
    snapshot.durationNs = clampedDurationMs * 1'000'000LL;
    snapshot.framesWritten = record.framesWritten;
    snapshot.droppedFrames = record.droppedFrames;
    if (clampedDurationMs > 0 && record.framesWritten > 0) {
        snapshot.averageFps = static_cast<double>(record.framesWritten) * 1000.0
            / static_cast<double>(clampedDurationMs);
    }
    snapshot.memoryMb = sampleProcess(record.pid).workingSetMb();
    snapshot.output = record.output;
    console::notice(record.foreground ? "[status] 前台录制（record / GUI）无控制通道，已降级为进程级读数"
                                      : "[status] 控制通道不可用，已降级为进程级读数");
    console::println(buildStatusJson(snapshot));
    return exitValue(HydrocapExitCode::Ok);
}

int runRecover(const HydrocapCliRequest& request)
{
    // 与录制共用同一把锁：录制在跑时磁盘上的 `.part` 是"正在写的那份"，
    // 此刻收尾会把它当残骸挪走。拿不到锁就直接报冲突，比扫一遍再判断可靠。
    ipc::HydrocapSessionLock lock;
    switch (lock.acquire()) {
    case ipc::HydrocapSessionLock::Outcome::Acquired:
        break;
    case ipc::HydrocapSessionLock::Outcome::Busy:
        console::error("已有录制正在进行，无法处理残留文件（请先执行 --stop）");
        return exitValue(HydrocapExitCode::StateConflict);
    case ipc::HydrocapSessionLock::Outcome::Failed:
        console::error(fmt::format("无法建立录制锁（错误码 {}），未处理残留文件", lock.lastError()));
        return exitValue(HydrocapExitCode::Failure);
    }

    auto runtime = createRuntime();
    if (!runtime.ok()) {
        console::error(runtime.status().message());
        return exitValue(exitCodeFor(runtime.status()));
    }

    const HydrocapRecoveryReport report =
        recoverDirectory(request.recoveryDirectory, *runtime.value()->muxers, request.recoveryPolicy);
    lock.release();

    // stdout 一行 JSON，逐条过程在 stderr：脚本读这一行判断结果，不用去解析中文日志。
    console::println(fmt::format("{{\"recovered\":{},\"failed\":{},\"conflicts\":{},\"leftovers\":{},"
                                 "\"discarded\":{},\"backups\":{}}}",
                                 report.recovered, report.failed, report.conflicts, report.leftovers,
                                 report.discarded, report.backups));

    if (report.failed > 0) {
        console::error(fmt::format("[recover] {} 项恢复失败", report.failed));
        return exitValue(HydrocapExitCode::OutputFailed);
    }
    if (report.conflicts > 0) {
        console::error(fmt::format("[recover] 有 {} 个冲突未处理，两份文件均已保留。请指定 --rename / --overwrite / --discard 后继续", report.conflicts));
        return exitValue(HydrocapExitCode::StateConflict);
    }
    return exitValue(HydrocapExitCode::Ok);
}

int runTrim(const HydrocapCliRequest& request)
{
    std::unique_ptr<runtime::HydrocapRuntime> runtime;
    if (const HydrocapStatus prepared = prepareEdit(runtime); !prepared.ok()) {
        console::error(prepared.message());
        return exitValue(exitCodeFor(prepared));
    }

    auto transcoder = runtime->postProcess->createTranscoder();
    if (!transcoder.ok()) {
        console::error(transcoder.status().message());
        return exitValue(exitCodeFor(transcoder.status()));
    }

    port::HydrocapTranscodeRequest edit;
    edit.input = request.inputs.front();
    edit.output = request.editOutput;
    edit.trimBegin = request.trimBegin;
    edit.trimEnd = request.trimEnd;
    edit.container = request.editContainer;
    // 裁剪默认只要"换个入点出点"，画面本身不该被重压一遍：流拷贝既快又不掉质量。
    // 入点不落在关键帧上时由转码器自己降级成重编码，这里不预判。
    edit.copyStreams = true;

    g_interrupted.store(false, std::memory_order_relaxed);
    SetConsoleCtrlHandler(consoleInterruptHandler, TRUE);
    HydrocapSilentProgress observer{request.verbose};
    const HydrocapStatus status = transcoder.value()->run(edit, observer);
    SetConsoleCtrlHandler(consoleInterruptHandler, FALSE);

    if (!status.ok()) {
        console::error(status.message());
        return exitValue(exitCodeFor(status));
    }

    console::println(toUtf8(request.editOutput));
    console::notice(fmt::format("[trim] {} → {}", toUtf8(request.inputs.front()), toUtf8(request.editOutput)));
    return exitValue(HydrocapExitCode::Ok);
}

int runSplit(const HydrocapCliRequest& request)
{
    std::unique_ptr<runtime::HydrocapRuntime> runtime;
    if (const HydrocapStatus prepared = prepareEdit(runtime); !prepared.ok()) {
        console::error(prepared.message());
        return exitValue(exitCodeFor(prepared));
    }

    auto transcoder = runtime->postProcess->createTranscoder();
    if (!transcoder.ok()) {
        console::error(transcoder.status().message());
        return exitValue(exitCodeFor(transcoder.status()));
    }

    const std::filesystem::path& input = request.inputs.front();
    // 拆分沿用输入的扩展名：切一段出来还是同一种文件，没必要让它换容器。
    const std::filesystem::path extension = input.extension();
    const std::string container = config::containerFromExtension(toUtf8(extension));
    if (container.empty()) {
        console::error(fmt::format("输入文件的扩展名无法用于拆分：\"{}\"（支持 {}）",
                                   toUtf8(extension), config::availableContainerList()));
        return exitValue(HydrocapExitCode::Usage);
    }

    // 刀口两端各补一个边界：0 起点 + 末尾的 0（表示到结尾）。这样"切 N 段"就是
    // N+1 个点两两成段，循环里不必为第一段和最后一段写特例。
    std::vector<media::HydrocapMediaTime> boundaries;
    boundaries.reserve(request.splitPoints.size() + 2);
    boundaries.push_back(media::HydrocapMediaTime{0});
    boundaries.insert(boundaries.end(), request.splitPoints.begin(), request.splitPoints.end());
    boundaries.push_back(media::HydrocapMediaTime{0});

    if (!request.splitDirectory.empty()) {
        std::error_code dirError;
        std::filesystem::create_directories(request.splitDirectory, dirError);
        if (dirError) {
            console::error(fmt::format("无法创建输出目录：{}（错误码 {}）", toUtf8(request.splitDirectory), dirError.value()));
            return exitValue(HydrocapExitCode::OutputFailed);
        }
    }

    // 预检全部产物路径：先确认没有任何一段会撞上已存在的文件。
    // 不预检的话，要到第 N 段才报 AlreadyExists——前面几段已经切出来了，用户既没拿到
    // 完整结果，又得自己挑拣哪些文件是这次新生成的。GUI 的拆分页一开始就是全量预检。
    const auto partPath = [&](std::size_t index) {
        return request.splitDirectory / pathFromUtf8(toUtf8(input.stem()) + "_part"
            + std::to_string(index + 1) + toUtf8(extension));
    };
    for (std::size_t index = 0; index + 1 < boundaries.size(); ++index) {
        const auto part = partPath(index);
        std::error_code probeError;
        const bool exists = std::filesystem::exists(part, probeError);
        if (probeError) {
            console::error(fmt::format("无法检查拆分产物是否已存在：{}", toUtf8(part)));
            return exitValue(HydrocapExitCode::OutputFailed);
        }
        if (exists) {
            console::error(fmt::format("拆分目标已存在：{}（换一个 --out-dir，或先清理旧产物）", toUtf8(part)));
            return exitValue(HydrocapExitCode::StateConflict);
        }
    }

    g_interrupted.store(false, std::memory_order_relaxed);
    SetConsoleCtrlHandler(consoleInterruptHandler, TRUE);

    HydrocapSilentProgress observer{request.verbose};
    for (std::size_t index = 0; index + 1 < boundaries.size(); ++index) {
        port::HydrocapTranscodeRequest edit;
        edit.input = input;
        edit.output = partPath(index);
        edit.trimBegin = boundaries[index];
        edit.trimEnd = boundaries[index + 1];
        edit.container = container;
        edit.copyStreams = true;

        const auto end = edit.trimEnd.count() == 0 ? "结尾" : fmt::format("{} ms", edit.trimEnd.count() / 1'000'000);
        console::notice(fmt::format("[split] {} ({} ms ~ {})", toUtf8(edit.output), edit.trimBegin.count() / 1'000'000, end));
        const HydrocapStatus status = transcoder.value()->run(edit, observer);
        if (!status.ok()) {
            SetConsoleCtrlHandler(consoleInterruptHandler, FALSE);
            console::error(status.message());
            // 已经切出来的段落留在盘上不删：它们各自是完整可播的文件，删掉只是把
            // 一次白干变成一次白干外加丢了已经做好的部分。
            return exitValue(exitCodeFor(status));
        }
        console::println(toUtf8(edit.output));
    }

    SetConsoleCtrlHandler(consoleInterruptHandler, FALSE);
    return exitValue(HydrocapExitCode::Ok);
}

int runJoin(const HydrocapCliRequest& request)
{
    std::unique_ptr<runtime::HydrocapRuntime> runtime;
    if (const HydrocapStatus prepared = prepareEdit(runtime); !prepared.ok()) {
        console::error(prepared.message());
        return exitValue(exitCodeFor(prepared));
    }

    auto joiner = runtime->postProcess->createJoiner();
    if (!joiner.ok()) {
        console::error(joiner.status().message());
        return exitValue(exitCodeFor(joiner.status()));
    }

    // 拼接是纯重封装：不重编码，所以参数不一致时只能报错。降级成重编码在这里不做——
    // 那会把"为什么慢"和"为什么画质变了"藏进一个用户没要求的操作里。
    //
    // Ctrl+C 与 --trim / --split 对齐：让用户能中止一次大会话的拼接；拼接器在段内会
    // 周期性检查取消点，命中后自己删半成品，这里再兜一次底（删不掉也不影响退出码）。
    g_interrupted.store(false, std::memory_order_relaxed);
    SetConsoleCtrlHandler(consoleInterruptHandler, TRUE);
    HydrocapSilentProgress observer{request.verbose};
    const auto joined = joiner.value()->join(request.inputs, request.editOutput, observer);
    SetConsoleCtrlHandler(consoleInterruptHandler, FALSE);
    if (!joined.ok()) {
        console::error(joined.status().message());
        if (joined.status().code() == HydrocapErrorCode::Cancelled) {
            std::error_code ignored;
            std::filesystem::remove(request.editOutput, ignored);
        }
        return exitValue(exitCodeFor(joined.status()));
    }

    console::println(toUtf8(request.editOutput));
    console::notice(fmt::format("[join] {} 段 → {}", request.inputs.size(), toUtf8(request.editOutput)));
    return exitValue(HydrocapExitCode::Ok);
}

} // namespace hydrocap::cli
