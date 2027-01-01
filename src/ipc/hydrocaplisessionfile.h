#pragma once

/**
 * @file hydrocaplisessionfile.h
 * @brief `session.json`：跨进程的"当前有没有录制、在哪个管道上"这一条事实。
 *
 * 位置由需求 §7.3 定死：`%LOCALAPPDATA%\hydrocap\session.json`。三个进程（--start 写完退出、
 * --status / --stop 读）之间靠它找到对方；管道只是数据面，控制面的锚点是这个文件。
 *
 * 两条实现约束：
 *   * **原子替换**：`--status` 每 200 ms 读一次，读到一个写了一半的文件就会解析失败。
 *     所以先写同名 `.tmp`，再用 MoveFileEx(REPLACE_EXISTING) 换上去。
 *   * **缺失或损坏都当"没有录制"**：需求 §7.2 的容错口径。判断"有没有在录"最终仍要看
 *     PID 是否存活，文件本身不作数——进程被强杀时它一定会留在盘上。
 */

#include "hydrocap/core/hydrocapresult.h"

#include <cstdint>
#include <filesystem>
#include <string>

namespace hydrocap::ipc {

/**
 * @brief session.json 的内容。
 */
struct HydrocapSessionRecord {
    std::uint32_t pid{0};        /**< worker 进程号。 */
    std::string pipeName{};      /**< 管道全名，形如 `\\.\pipe\hydrocap.<pid>.<id>`。 */
    std::filesystem::path output{}; /**< 本次录制的目标路径（成品名）。 */
    std::string startedAt{};     /**< 开始时间，本地时间 ISO 8601（秒精度）。 */
    std::string state{"recording"}; /**< 粗粒度状态，供管道不可用时降级读取。 */

    /**
     * @brief 这份记录来自前台的 `--record`（没有控制管道）。
     *
     * `--record` 自己就是录制进程，没有 worker、也没有命名管道；但它同样要写 session.json，
     * 否则 `--status` 在它运行期间报 idle、`--start` 还会以为没人录而去抢单实例锁。
     *
     * 它和"文件损坏"必须分开：两者都是 pipe 缺失，处理却相反——前者要按进程级读数正常
     * 报告"正在录"，后者只能当没有录制。所以文件里显式写 `"foreground":true`，
     * 读侧见到这个字段才接受空 pipe。
     */
    bool foreground{false};
    std::int64_t durationMs{0};     /**< 已录时长（毫秒），不含暂停；供降级 status 读取。 */
    std::uint64_t framesWritten{0}; /**< 已写入容器的视频帧数；供降级 status 读取。 */
    std::uint64_t droppedFrames{0}; /**< 会话拒收/丢弃的帧数；供降级 status 读取。 */
    bool paused{false};             /**< 是否处于暂停状态；供降级 status 读取。 */
};

/**
 * @brief 取 session.json 的完整路径。
 * @return `%LOCALAPPDATA%\hydrocap\session.json`；取不到 LOCALAPPDATA 时退回当前目录。
 */
[[nodiscard]] std::filesystem::path sessionFilePath();

/**
 * @brief 原子写入 session.json（目录不存在时创建）。
 * @param[in] path   目标路径。
 * @param[in] record 记录内容。
 * @return 成功返回空状态；写盘失败返回 IoError。
 */
HydrocapStatus writeSessionRecord(const std::filesystem::path& path,
                                const HydrocapSessionRecord& record);

/**
 * @brief 读取 session.json。
 * @param[in]  path   路径。
 * @param[out] record 读到的内容。
 * @return true 表示文件存在、格式合法且必备字段齐全；false 表示"当成没有录制"。
 * @note 必备字段：`pid` 与 `output`；`pipe` 在 `"foreground":true` 时可以为空（前台
 *       `--record` 没有控制通道），其余情况缺失即视为损坏。区别只在这里，调用方统一按
 *       `record.foreground` 决定是"降级读数"还是"没有录制"。
 */
[[nodiscard]] bool readSessionRecord(const std::filesystem::path& path,
                                     HydrocapSessionRecord& record);

/**
 * @brief 删除 session.json（不存在时也算成功）。
 * @param[in] path 路径。
 */
void removeSessionRecord(const std::filesystem::path& path) noexcept;

/**
 * @brief 进程是否还活着。
 * @param[in] pid 进程号。
 * @return true 表示进程存在且未退出。
 * @note 判据是 `OpenProcess(SYNCHRONIZE)` 成功且 `WaitForSingleObject(0)` 超时：
 *       前者挡"没有这个进程"，后者挡"进程已退出但句柄还开着"。
 */
[[nodiscard]] bool isProcessAlive(std::uint32_t pid) noexcept;

/**
 * @brief 当前进程号。
 * @return 进程号。
 */
[[nodiscard]] std::uint32_t currentProcessId() noexcept;

} // namespace hydrocap::ipc
