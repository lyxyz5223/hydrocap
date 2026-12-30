#include "logging/hydrocaplog.h"

#include <spdlog/details/log_msg.h>
#include <spdlog/details/os.h>
#include <spdlog/sinks/rotating_file_sink.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#endif

namespace hydrocap::logging {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::system_clock;
using Sink = spdlog::sinks::rotating_file_sink_st;
using Path = std::filesystem::path;

// 不注册 spdlog 全局 logger。每个 sink 只在自己的写线程使用，保留生产线程的时间和 ID。
// 聚合键不能用 OS 线程 ID：线程退出后 ID 会被复用，会把两个线程的日志并成一条。
// 每个线程首次报告日志时领取一个进程内单调序号，只用于聚合比较；公开日志里的
// [T...] 仍是 OS 线程 ID。
std::atomic<std::uint64_t> nextThreadSequence{0};

std::uint64_t acquireThreadSequence() noexcept
{
    thread_local const std::uint64_t sequence = nextThreadSequence.fetch_add(1, std::memory_order_relaxed) + 1;
    return sequence;
}

struct HydrocapEntry {
    Level level;
    std::string category;
    std::string message;
    Clock::time_point first{Clock::now()};
    Clock::time_point last{first};
    std::size_t thread{spdlog::details::os::thread_id()};
    std::uint64_t threadSequence{acquireThreadSequence()};
    std::uint64_t count{1};
    std::uint64_t sequence{};
    // 日志后端自己生成的计数汇总不参与“应急/丢弃”统计，否则汇总会观测到自己。
    bool internal{false};
};
using Queue = std::deque<HydrocapEntry>;

std::string bounded(std::string_view text, std::size_t limit)
{
    if (text.size() <= limit) return std::string{text};
    static constexpr std::string_view marker = "... [truncated]";
    if (limit <= marker.size()) {
        while (limit && (static_cast<unsigned char>(text[limit]) & 0xc0) == 0x80) --limit;
        return std::string{text.substr(0, limit)};
    }
    // 截断说明也占正文额度；不要在硬上限之外再追加标记。
    std::size_t body = limit - marker.size();
    while (body && (static_cast<unsigned char>(text[body]) & 0xc0) == 0x80) --body;
    std::string result{text.substr(0, body)};
    result.append(marker);
    return result;
}

// 只合并同一线程、模块、级别及完整文本相同的连续消息。不同路径/错误码不能相互吞并。
// 写线程跨批次保留一条待写记录，因此即使每次入队都立刻唤醒写线程，也能按时间窗口聚合。
bool canMerge(const HydrocapEntry& aggregate, const HydrocapEntry& entry)
{
    return aggregate.level == entry.level && aggregate.threadSequence == entry.threadSequence
        && aggregate.category == entry.category && entry.first >= aggregate.first
        && entry.first - aggregate.first < 1s && aggregate.message == entry.message
        && entry.sequence > aggregate.sequence
        && !aggregate.message.ends_with("[truncated]");
}

std::unique_ptr<Sink> openSink(const Path& file, std::size_t bytes, std::size_t backups)
{
    auto sink = std::make_unique<Sink>(file.native(), bytes, backups);
    sink->set_pattern("%Y-%m-%d %H:%M:%S.%e [%l] [T%t] [%n] %v");
    return sink;
}

void persist(Sink& sink, const HydrocapEntry& entry)
{
    static constexpr spdlog::level::level_enum levels[]{spdlog::level::trace, spdlog::level::debug,
        spdlog::level::info, spdlog::level::warn, spdlog::level::err};
    spdlog::details::log_msg message{entry.first, {}, entry.category,
                                     levels[static_cast<unsigned>(entry.level)], entry.message};
    message.thread_id = entry.thread;
    sink.log(message);
    if (entry.level == Level::Error) sink.flush();
}

void reportFailure() noexcept
{
#ifdef _WIN32
    OutputDebugStringW(L"Hydrocap: diagnostic file unavailable\n");
#endif
}

bool isDiagnosticPidActive(std::uint32_t pid) noexcept
{
    if (pid == 0) {
        return false;
    }
#ifdef _WIN32
    if (pid == static_cast<std::uint32_t>(GetCurrentProcessId())) {
        return true;
    }
    const HANDLE handle = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (handle == nullptr) {
        return GetLastError() != ERROR_INVALID_PARAMETER;
    }
    const DWORD wait = WaitForSingleObject(handle, 0);
    CloseHandle(handle);
    return wait == WAIT_TIMEOUT;
#else
    if (pid == static_cast<std::uint32_t>(spdlog::details::os::pid())) {
        return true;
    }
    if (pid > static_cast<std::uint32_t>(std::numeric_limits<pid_t>::max())) {
        return false;
    }
    const int rc = ::kill(static_cast<pid_t>(pid), 0);
    return rc == 0 || errno == EPERM;
#endif
}

// 仅清理本程序诊断目录下符合固定 PID 文件名的旧归档，不触碰用户指定的日志路径与存活进程日志。
void pruneDiagnostics(const Path& directory, std::size_t maxTotalBytes)
{
    struct DiagnosticFile {
        std::filesystem::file_time_type modified;
        Path path;
        std::uint64_t bytes{0};
        bool activePid{false};
    };

    std::error_code error;
    std::vector<DiagnosticFile> history;
    std::uint64_t totalBytes = 0;
    for (const auto& item : std::filesystem::directory_iterator(directory, error)) {
        if (!item.is_regular_file(error) || item.path().extension() != ".log") continue;
        const auto stem = item.path().stem().u8string();
        if (!stem.starts_with(u8"worker-") && !stem.starts_with(u8"emergency-") && !stem.starts_with(u8"failure-")) continue;
        auto pidView = std::u8string_view{stem}.substr(stem.find(u8'-') + 1);
        if (pidView.ends_with(u8".1") || pidView.ends_with(u8".2")) pidView.remove_suffix(2);
        if (pidView.empty() || pidView.find_first_not_of(u8"0123456789") != pidView.npos) continue;
        std::uint64_t pidNum64 = 0;
        bool pidOverflow = false;
        for (const char8_t ch : pidView) {
            pidNum64 = pidNum64 * 10u + static_cast<std::uint64_t>(ch - u8'0');
            if (pidNum64 > std::numeric_limits<std::uint32_t>::max()) {
                pidOverflow = true;
                break;
            }
        }
        if (pidOverflow) continue;
        const auto pidNum = static_cast<std::uint32_t>(pidNum64);
        const auto modified = item.last_write_time(error);
        if (error) continue;
        const auto size = item.file_size(error);
        if (error) continue;
        totalBytes += size;
        history.push_back(DiagnosticFile{modified, item.path(), size, isDiagnosticPidActive(pidNum)});
    }
    std::sort(history.begin(), history.end(), [](const DiagnosticFile& a, const DiagnosticFile& b) {
        return a.modified > b.modified;
    });
    const auto cutoff = std::filesystem::file_time_type::clock::now() - 24h;
    for (std::size_t i = history.size(); i > 0; --i) {
        const std::size_t idx = i - 1;
        auto& entry = history[idx];
        if (entry.activePid) {
            continue;
        }
        const bool overCount = idx >= 30 && entry.modified < cutoff;
        const bool overBytes = maxTotalBytes > 0 && totalBytes > maxTotalBytes;
        if (overCount || overBytes) {
            if (std::filesystem::remove(entry.path, error)) {
                totalBytes = totalBytes >= entry.bytes ? totalBytes - entry.bytes : 0;
            }
        }
    }
}

std::atomic<std::shared_ptr<HydrocapLogBackend>>& active()
{
    static std::atomic<std::shared_ptr<HydrocapLogBackend>> backend;
    return backend;
}

thread_local bool inWriter = false;
} // namespace

Path defaultDirectory()
{
#ifdef _WIN32
    std::wstring value(32768, L'\0');
    const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(), static_cast<DWORD>(value.size()));
    if (length && length < value.size()) {
        value.resize(length);
        return Path{value} / "hydrocap" / "hydrocap" / "diagnostics";
    }
#else
    if (const char* home = std::getenv("HOME")) return Path{home} / ".local/state/hydrocap/diagnostics";
#endif
    return std::filesystem::temp_directory_path() / "hydrocap" / "diagnostics";
}

void pruneDiagnosticsDirectory(const std::filesystem::path& directory,
                               std::size_t maxTotalBytes) noexcept
{
    try {
        pruneDiagnostics(directory, maxTotalBytes);
    } catch (...) {
    }
}

class HydrocapLogBackend final : public port::IHydrocapLogger {
public:
    explicit HydrocapLogBackend(Options options) : m_options(std::move(options))
    {
#ifdef _WIN32
        if (GetEnvironmentVariableW(L"HYDROCAP_PROFILE", nullptr, 0)) {
#else
        if (std::getenv("HYDROCAP_PROFILE")) {
#endif
            m_options.level = m_options.consoleLevel = Level::Trace;
        }
        if (m_options.diagnosticDirectory.empty()) m_options.diagnosticDirectory = defaultDirectory();
        m_pruneDiagnostics = m_options.diagnosticDirectory == defaultDirectory();
        if (!m_options.file.empty()) {
            try {
                m_file = openSink(m_options.file, m_options.rotationBytes, m_options.backups);
                m_fileReady = true;
            } catch (...) {
                ++m_stats.writeFailures;
                reportFailure();
            }
        }
    }

    void start()
    {
        m_rescue = std::thread([this] { consume(true); });
        m_writer = std::thread([this] { consume(false); });
        if (!m_options.file.empty() && !m_fileReady) {
            log(Level::Error, "logging", "Cannot open log file; using emergency diagnostics");
        }
    }

    ~HydrocapLogBackend() override { stop(); }

    void stop() noexcept
    {
        // 主线程排空时仍可能因写入失败转交应急线程，必须按此顺序关停。
        for (auto* lane : {&m_main, &m_backup}) {
            {
                std::lock_guard lock(m_mutex);
                lane->stopping = true;
            }
            lane->wake.notify_one();
            auto& thread = lane == &m_main ? m_writer : m_rescue;
            if (thread.joinable()) thread.join();
        }
    }

    bool accepts(Level level) const noexcept
    {
        if (level > Level::Error) return false;
        const bool file = !m_options.file.empty();
        const bool terminal = m_options.console && m_options.consoleWriter
            && level >= m_options.consoleLevel;
        return (file && level >= m_options.level) || terminal;
    }
    bool ready() const noexcept { return m_fileReady.load(); }
    HydrocapLogStats counters() const noexcept
    {
        std::lock_guard lock(m_mutex);
        return m_stats;
    }

    void log(Level level, std::string_view category, std::string_view message) noexcept override
    {
        if (!accepts(level) || inWriter) return;
        const bool critical = level >= Level::Warn;
        try {
            HydrocapEntry entry{level, bounded(category, 128), bounded(message, 8192)};
            std::lock_guard lock(m_mutex);
            if (m_main.stopping) return;
            entry.sequence = ++m_nextSequence;
            auto& queue = critical ? m_main.priority : m_main.normal;
            const std::size_t capacity = critical ? m_options.criticalCapacity : m_options.normalCapacity;
            if (queue.size() < capacity) {
                queue.push_back(std::move(entry));
                if (!critical && capacity > 0 && queue.size() * 100 >= capacity * 85) {
                    m_highWatermarkPending = true;
                    m_highWatermarkDepth = std::max(m_highWatermarkDepth, queue.size());
                }
                m_main.wake.notify_one();
            } else if (critical) {
                rescue(std::move(entry));
            } else {
                ++m_stats.droppedNormal;
            }
        } catch (...) {
            std::lock_guard lock(m_mutex);
            if (critical) ++m_stats.droppedCritical;
            else ++m_stats.droppedNormal;
        }
    }

    void snapshot(std::string text) noexcept
    {
        try {
            HydrocapEntry entry{Level::Error, "failure", bounded(text, 256 * 1024)};
            std::lock_guard lock(m_mutex);
            if (m_backup.stopping || m_backup.priority.size() >= 8) {
                ++m_stats.droppedSnapshots;
                return;
            }
            m_backup.priority.push_back(std::move(entry));
            m_backup.wake.notify_one();
        } catch (...) {
            std::lock_guard lock(m_mutex);
            ++m_stats.droppedSnapshots;
        }
    }

    void barrier() noexcept
    {
        if (inWriter) return;
        std::unique_lock lock(m_mutex);
        for (auto* lane : {&m_main, &m_backup}) {
            const auto ticket = ++lane->requested;
            // 主队列里的每条记录都有单调序号。屏障记下请求时的最后序号，写线程只要
            // 处理完所有不大于它的记录（包括待聚合的那一条）就可以放行，不必等后来
            // 源源不断入队的记录把队列排空。应急通道没有序号，保持排空即放行。
            const auto target = lane == &m_main ? m_nextSequence : std::numeric_limits<std::uint64_t>::max();
            lane->barriers.emplace_back(ticket, target);
            lane->wake.notify_one();
            m_flushed.wait(lock, [&] { return lane->completed >= ticket || lane->finished; });
        }
    }

private:
    struct HydrocapLane {
        Queue normal, priority;
        std::condition_variable wake;
        std::uint64_t requested{}, completed{};
        std::deque<std::pair<std::uint64_t, std::uint64_t>> barriers;
        bool stopping{}, finished{};
    };

    static bool barrierReached(const HydrocapLane& lane, std::uint64_t target) noexcept
    {
        const bool normalDone = lane.normal.empty() || lane.normal.front().sequence > target;
        const bool priorityDone = lane.priority.empty() || lane.priority.front().sequence > target;
        return normalDone && priorityDone;
    }

    // 调用方持锁。应急通道和故障快照分开限额，不覆盖已经接收的原始错误。
    void rescue(HydrocapEntry entry)
    {
        if (m_backup.normal.size() >= 256) {
            if (!entry.internal) ++m_stats.droppedCritical;
            return;
        }
        m_backup.normal.push_back(std::move(entry));
        if (!m_backup.normal.back().internal) ++m_stats.emergency;
        m_backup.wake.notify_one();
    }

    void failed() noexcept
    {
        std::lock_guard lock(m_mutex);
        ++m_stats.writeFailures;
    }

    void saveEmergency(const HydrocapEntry& entry, bool snapshot) noexcept
    {
        try {
            auto& sink = snapshot ? m_failureFile : m_emergencyFile;
            if (!sink) {
                const auto name = fmt::format("{}-{}.log", snapshot ? "failure" : "emergency", spdlog::details::os::pid());
                sink = openSink(m_options.diagnosticDirectory / name, 10 * 1024 * 1024, 2);
            }
            persist(*sink, entry);
            sink->flush();
        } catch (...) {
            if (!entry.internal) failed();
            reportFailure();
        }
    }

    void deliver(HydrocapEntry& entry) noexcept
    {
        // 写入资格按目的地分别判定：终端门槛更低时，文件也不能收下低于文件门槛的记录。
        if (m_fileReady && !m_options.file.empty() && entry.level >= m_options.level) {
            try {
                persist(*m_file, entry);
            } catch (...) {
                if (!entry.internal) failed();
                m_fileReady = false;
            }
        }
        if (!m_fileReady && !m_options.file.empty()) {
            if (entry.level >= Level::Warn) {
                try {
                    std::lock_guard lock(m_mutex);
                    rescue(entry);
                } catch (...) {
                    if (!entry.internal) failed();
                }
            } else if (entry.level >= m_options.level) {
                // 主文件已配置但不可用（打开失败，或运行期写入/刷新失败后不再重试）：
                // Info 及以下没有应急文件可转交，计入 droppedNormal 让 totals 汇总可见。
                try {
                    std::lock_guard lock(m_mutex);
                    ++m_stats.droppedNormal;
                } catch (...) {
                }
            }
        }
        if (m_options.console && m_options.consoleWriter && entry.level >= m_options.consoleLevel
            && entry.category != "cli.ui") {
            try {
                m_options.consoleWriter(fmt::format("[{}] [{}] {}\n", port::toString(entry.level), entry.category, entry.message));
            } catch (...) {
                if (!entry.internal) failed();
            }
        }
    }

    void reportOverflow()
    {
        const auto current = counters();
        if (current.droppedNormal == m_reported.droppedNormal && current.emergency == m_reported.emergency
            && current.droppedCritical == m_reported.droppedCritical && current.droppedSnapshots == m_reported.droppedSnapshots
            && current.writeFailures == m_reported.writeFailures && current.aggregated == m_reported.aggregated) return;
        auto text = fmt::format("totals: droppedNormal={} emergency={} droppedCritical={} droppedSnapshots={} writeFailures={} aggregated={}",
                                current.droppedNormal, current.emergency, current.droppedCritical, current.droppedSnapshots,
                                current.writeFailures, current.aggregated);
        HydrocapEntry summary{Level::Warn, "logging", std::move(text)};
        summary.internal = true;
        m_reported = current;
        deliver(summary);
    }

    void consume(bool backup) noexcept
    {
        inWriter = true;
        if (backup && m_pruneDiagnostics) {
            try { pruneDiagnostics(m_options.diagnosticDirectory, m_options.maxDirectoryBytes); } catch (...) { failed(); }
        }
        auto& lane = backup ? m_backup : m_main;
        // 每次只取一页普通记录和当前全部关键记录：关键记录不必等整条普通积压写尽，
        // 而一页内仍按入队序号归并，保持同线程事件的先后关系。持锁区不碰磁盘、终端和用户回调。
        static constexpr std::size_t normalPage = 64;
        Queue priority, normal;
        auto deadline = std::chrono::steady_clock::now() + 1s;
        HydrocapEntry pendingPriority, pendingNormal;
        bool hasPriority = false, hasNormal = false;
        const auto emit = [&](HydrocapEntry& entry, bool snapshot = false) {
            if (entry.count > 1) {
                try {
                    // 聚合后缀也在入队时套用的 8192 字节上限之内；超出时整体截断，
                    // 让 "... [truncated]" 仍是正文最后一项且不越过上限。
                    entry.message = bounded(fmt::format("{} [count={} span={}ms]", entry.message, entry.count,
                        std::chrono::duration_cast<std::chrono::milliseconds>(entry.last - entry.first).count()), 8192);
                } catch (...) { failed(); }
            }
            if (backup) saveEmergency(entry, snapshot);
            else deliver(entry);
        };
        const auto collect = [&](HydrocapEntry& entry, HydrocapEntry& pending, bool& hasPending) {
            if (hasPending && canMerge(pending, entry)) {
                pending.last = entry.last;
                ++pending.count;
                std::lock_guard lock(m_mutex);
                ++m_stats.aggregated;
                return;
            }
            if (hasPending) emit(pending);
            pending = std::move(entry);
            hasPending = true;
        };
        while (true) {
            std::unique_lock lock(m_mutex);
            lane.wake.wait_until(lock, deadline, [&] {
                return lane.stopping || !lane.priority.empty() || !lane.normal.empty() || lane.requested != lane.completed;
            });
            priority.clear();
            normal.clear();
            while (!lane.priority.empty()) {
                priority.push_back(std::move(lane.priority.front()));
                lane.priority.pop_front();
            }
            for (std::size_t i = 0; i < normalPage && !lane.normal.empty(); ++i) {
                normal.push_back(std::move(lane.normal.front()));
                lane.normal.pop_front();
            }
            const bool remaining = !lane.priority.empty() || !lane.normal.empty();
            std::size_t watermarkDepth = 0;
            if (!backup && m_highWatermarkPending) {
                const auto now = std::chrono::steady_clock::now();
                const bool stillHigh =
                    m_options.normalCapacity > 0
                    && lane.normal.size() * 100 >= m_options.normalCapacity * 85;
                if (!m_hasLastWatermarkWarn || now - m_lastWatermarkWarn >= 10s) {
                    watermarkDepth = m_highWatermarkDepth;
                    m_highWatermarkPending = false;
                    m_highWatermarkDepth = 0;
                    m_lastWatermarkWarn = now;
                    m_hasLastWatermarkWarn = true;
                    ++m_stats.highWatermarkWarnings;
                } else if (!stillHigh) {
                    // 节流窗口内队列已回落至水位线以下：清除挂起标记，避免 10 秒后在空队列上误报陈旧告警。
                    m_highWatermarkPending = false;
                    m_highWatermarkDepth = 0;
                }
            }
            const bool done = lane.stopping && !remaining;
            const bool drained = !remaining;
            const bool due = std::chrono::steady_clock::now() >= deadline;
            bool barrierDue = false;
            if (!lane.barriers.empty()) {
                if (backup) barrierDue = drained;
                else barrierDue = barrierReached(lane, lane.barriers.front().second);
            }
            // 周期刷新与屏障完成分开：即使仍有积压，到期也要写出待聚合记录、上报计数并刷新文件；
            // 屏障按请求时的序号水位放行：此前入队的记录（含待聚合项）都写完即可，
            // 不会被之后持续入队的日志无限推迟，也不会在调用前已入队的记录写完之前返回。
            const bool refresh = done || due || (drained && lane.requested != lane.completed) || barrierDue;
            lock.unlock();
            if (backup) {
                // 快照先于应急错误落盘，二者写入不同文件，不会被主日志轮换覆盖。
                for (auto& entry : priority) {
                    emit(entry, true);
                }
                priority.clear();
                for (auto& entry : normal) {
                    emit(entry);
                }
                normal.clear();
            } else {
                // 普通与告警分队列是为了告警不被普通日志堵住。两批各自仍保留了入队序号，
                // 按序号归并后写入，既不丢失同线程的先后关系，也允许较早的普通日志与
                // 上一批待聚合消息合并。级别切换时先写出另一条待写消息，告警最多等一次
                // 普通日志落盘，不会为聚合长期滞留。
                auto urgent = priority.begin();
                auto ordinary = normal.begin();
                while (urgent != priority.end() || ordinary != normal.end()) {
                    const bool takeUrgent = ordinary == normal.end()
                        || (urgent != priority.end() && urgent->sequence < ordinary->sequence);
                    HydrocapEntry& entry = takeUrgent ? *urgent++ : *ordinary++;
                    if (entry.level >= Level::Warn) {
                        if (hasNormal) {
                            emit(pendingNormal);
                            hasNormal = false;
                        }
                        collect(entry, pendingPriority, hasPriority);
                    } else {
                        if (hasPriority) {
                            emit(pendingPriority);
                            hasPriority = false;
                        }
                        collect(entry, pendingNormal, hasNormal);
                    }
                }
                priority.clear();
                normal.clear();
                if (watermarkDepth > 0) {
                    try {
                        HydrocapEntry warn{
                            Level::Warn, "logging",
                            fmt::format("normal log queue high watermark: {}/{}", watermarkDepth,
                                        m_options.normalCapacity)};
                        warn.internal = true;
                        deliver(warn);
                    } catch (...) {
                    }
                }
            }
            if (refresh) {
                if (!backup) {
                    if (hasPriority) {
                        emit(pendingPriority);
                        hasPriority = false;
                    }
                    if (hasNormal) {
                        emit(pendingNormal);
                        hasNormal = false;
                    }
                }
                deadline = std::chrono::steady_clock::now() + 1s;
                if (!backup) {
                    try {
                        reportOverflow();
                        if (m_fileReady) m_file->flush();
                    } catch (...) {
                        failed();
                        m_fileReady = false;
                        reportFailure();
                    }
                }
            }
            if (refresh) {
                lock.lock();
                while (!lane.barriers.empty()) {
                    const auto [ticket, target] = lane.barriers.front();
                    const bool reached = backup
                        ? (done || (lane.normal.empty() && lane.priority.empty()))
                        : (done || barrierReached(lane, target));
                    if (!reached) break;
                    lane.completed = ticket;
                    lane.barriers.pop_front();
                }
                lane.finished = done;
                m_flushed.notify_all();
            }
            if (done) break;
        }
    }

    Options m_options;
    std::unique_ptr<Sink> m_file, m_emergencyFile, m_failureFile;
    std::atomic<bool> m_fileReady{};
    mutable std::mutex m_mutex;
    std::condition_variable m_flushed;
    HydrocapLane m_main, m_backup;
    HydrocapLogStats m_stats, m_reported;
    std::uint64_t m_nextSequence{};
    bool m_pruneDiagnostics{};
    bool m_highWatermarkPending{false};
    std::size_t m_highWatermarkDepth{0};
    bool m_hasLastWatermarkWarn{false};
    std::chrono::steady_clock::time_point m_lastWatermarkWarn{};
    std::thread m_writer, m_rescue;
};

HydrocapLogSession::HydrocapLogSession(Options options) noexcept
{
    try {
        if (active().load()) return;
        auto backend = std::make_shared<HydrocapLogBackend>(std::move(options));
        backend->start();
        std::shared_ptr<HydrocapLogBackend> empty;
        if (active().compare_exchange_strong(empty, backend)) m_backend = std::move(backend);
    } catch (...) { reportFailure(); }
}

HydrocapLogSession::~HydrocapLogSession()
{
    if (m_backend) {
        m_backend->stop();
        std::shared_ptr<HydrocapLogBackend> expected = m_backend;
        active().compare_exchange_strong(expected, nullptr);
    }
}

bool detail::accepts(Level level) noexcept
{
    const auto backend = active().load();
    return backend && backend->accepts(level);
}

bool fileReady() noexcept
{
    const auto backend = active().load();
    return backend && backend->ready();
}

HydrocapLogStats stats() noexcept
{
    if (auto backend = active().load()) return backend->counters();
    return {};
}

void write(Level level, std::string_view category, std::string_view message) noexcept
{
    if (auto backend = active().load()) backend->log(level, category, message);
}

void submitSnapshot(std::string text) noexcept
{
    if (auto backend = active().load()) backend->snapshot(std::move(text));
}

void flush() noexcept
{
    if (auto backend = active().load()) backend->barrier();
}

} // namespace hydrocap::logging
