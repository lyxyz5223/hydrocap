#pragma once

/**
 * @file hydrocapliworker.h
 * @brief worker 进程：真正的后台录制者。`--start` 起完它就退出，它留在这里录。
 *
 * 它只做四件事：起会话、写 `session.json`、在管道上应答 `status` / `stop`、收尾退出。
 * 所有"怎么录"的知识都在会话层，这里没有一行业务逻辑——这样 CLI 与 GUI 才可能行为一致。
 */

#include "cli/hydrocapliparser.h"
#include "cli/hydrocaplistatusjson.h"
#include "ipc/hydrocapliprocess.h"
#include "hydrocap/port/ihydrocapsession.h"

#include <cstdint>
#include <optional>
#include <string_view>

namespace hydrocap::cli {

/**
 * @brief 一条控制请求该当成哪个命令。
 * @note 只有 `{"cmd":"stop"}` / `{"cmd":"status"}` 是明确的；其余一律 Unknown，
 *       主循环按"回一份状态快照"处理。
 */
enum class HydrocapWorkerCommand {
    Status,  /**< 取状态快照。 */
    Stop,    /**< 收尾并退出。 */
    Unknown, /**< 认不出来：回状态快照，比回 error 更有用。 */
};

/**
 * @brief 解析请求里的 `cmd` 字段，判断该做什么。
 * @param[in] line 管道上收到的一行。
 * @return 命令分类。
 * @note 早期实现用 `line.find("\"stop\"")` 子串匹配，`{"note":"stop"}` 也会把录制停掉；
 *       这里按 JSON 字段判定，只认 `cmd` 的值。
 */
[[nodiscard]] HydrocapWorkerCommand classifyWorkerRequest(std::string_view line) noexcept;

/**
 * @brief 会话自行结束时，worker 该用哪个退出码。
 * @param[in] state 会话当前状态。
 * @return 已完成/已失败时携带退出码；仍在跑（含暂停、收尾中）返回空。
 */
[[nodiscard]] std::optional<int> workerExitCodeForState(port::HydrocapSessionState state) noexcept;

/**
 * @brief 组一份状态快照。
 * @param[in] session         会话。
 * @param[in] baseline        进程采样基线（worker 启动时取）。
 * @param[in] wallElapsed100ns 基线到现在的墙钟时长。
 * @return 可直接交给 buildStatusJson() 的快照。
 */
[[nodiscard]] HydrocapStatusSnapshot buildSnapshot(const port::IHydrocapRecordingSession& session,
                                                 const ipc::HydrocapProcessSample& baseline,
                                                 std::uint64_t wallElapsed100ns);

/**
 * @brief 跑 worker 主循环（阻塞直到 stop 或会话自行结束）。
 * @param[in] request 解析结果；必须带 `--worker`、`--pipe` 与录制配置。
 * @return 进程退出码（0 成功；设备/输出/状态冲突按需求 §5.7.5）。
 */
[[nodiscard]] int runWorker(const HydrocapCliRequest& request);

/**
 * @brief 把 worker 启动失败的原因写到 `last_error.txt`。
 * @param[in] message 原因。
 * @note 为什么要这个文件：worker 是 `CREATE_NO_WINDOW` 起的，它的 stderr 不属于用户
 *       的终端。`--start` 只拿得到退出码，没有这句话就只能说"起不来，代码 3"。
 */
void writeLastError(const std::string& message);

/**
 * @brief 读走并删除 `last_error.txt`。
 * @return 内容；没有时为空的。
 */
[[nodiscard]] std::string takeLastError();

} // namespace hydrocap::cli
