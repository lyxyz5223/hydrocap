#include "cli/hydrocaplistatusjson.h"

#include "ipc/hydrocaplijson.h"

#include <fmt/format.h>
#include <algorithm>
#include <limits>
#include <string_view>

namespace hydrocap::cli {
namespace {

// JSON 转义与共享层（session.json）用的是同一个实现，不在这里再写一份。
using ipc::jsonQuote;

/**
 * @brief 路径转 UTF-8。
 * @param[in] path 路径。
 * @return UTF-8 文本。
 * @note 直接 `.string()` 在非中文 Windows 上会把中文路径变成 '?'；u8string() 才是对的。
 */
std::string pathToUtf8(const std::filesystem::path& path)
{
    const std::u8string utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
}

/**
 * @brief 把内部状态折叠成需求允许的两个取值。
 * @param[in] state 内部状态。
 * @return "recording" 或 "idle"。
 * @note 收尾中（Finalizing）仍报 recording：脚本在 --record 期间轮询时看到的状态不该
 *       在文件还没写完时先掉成 idle，那会被理解成"录完了，去读文件吧"。
 */
const char* contractState(port::HydrocapSessionState state) noexcept
{
    switch (state) {
    case port::HydrocapSessionState::Preparing:
    case port::HydrocapSessionState::Recording:
    case port::HydrocapSessionState::Paused:
    case port::HydrocapSessionState::Finalizing: return "recording";
    case port::HydrocapSessionState::Idle:
    case port::HydrocapSessionState::Completed:
    case port::HydrocapSessionState::Failed: return "idle";
    }
    return "idle";
}

} // namespace

std::string buildStatusJson(const HydrocapStatusSnapshot& snapshot)
{
    const std::int64_t seconds = snapshot.durationNs / 1'000'000'000;

    std::string json;
    json.reserve(160);
    json.append("{\"state\":");
    json.append(jsonQuote(contractState(snapshot.state)));
    json.append(",\"duration_sec\":");
    json.append(std::to_string(seconds));
    json.append(",\"frames_written\":");
    json.append(std::to_string(snapshot.framesWritten));
    json.append(",\"avg_fps\":");
    json.append(fmt::format("{:.1f}", snapshot.averageFps));
    json.append(",\"mem_mb\":");
    json.append(std::to_string(snapshot.memoryMb));
    json.append(",\"cpu_pct\":");
    json.append(std::to_string(snapshot.cpuPercent));
    json.append(",\"paused\":");
    json.append(snapshot.state == port::HydrocapSessionState::Paused ? "true" : "false");
    // 追加字段：帧数看着够、avg_fps 却不达标时，要靠它区分"被会话挡下"和"采集本身就慢"。
    json.append(",\"dropped_frames\":");
    json.append(std::to_string(snapshot.droppedFrames));
    if (!snapshot.output.empty()) {
        json.append(",\"output\":");
        json.append(jsonQuote(pathToUtf8(snapshot.output)));
    }
    json.push_back('}');
    return json;
}

std::string buildIdleStatusJson()
{
    return buildStatusJson(HydrocapStatusSnapshot{});
}

HydrocapStatusSnapshot buildFallbackStatusSnapshot(const ipc::HydrocapSessionRecord& record,
                                                   std::uint64_t memoryMb)
{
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
    snapshot.memoryMb = memoryMb;
    snapshot.output = record.output;
    return snapshot;
}

} // namespace hydrocap::cli
