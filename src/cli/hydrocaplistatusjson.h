#pragma once

/**
 * @file hydrocaplistatusjson.h
 * @brief `--status` 的一行 JSON：拼装与转义都在这里，别处不再手写字符串。
 *
 * 契约（需求 §5.7.4）：stdout 只有一行紧凑 JSON、必备字段一个不少、不得改名；
 * 允许追加字段。这里额外给 `paused` 与 `output`，因为脚本按单行读，追加字段不破坏契约。
 *
 * 不引入 JSON 库：字段固定、类型简单，手写反而能保证"顺序固定、不产生换行与空格"，
 * 也避免为了一个状态输出多带一份依赖。
 */

#include "hydrocap/port/ihydrocapsession.h"
#include "ipc/hydrocaplisessionfile.h"

#include <cstdint>
#include <filesystem>
#include <string>

namespace hydrocap::cli {

/**
 * @brief 组 JSON 所需的全部事实。
 */
struct HydrocapStatusSnapshot {
    /**
     * @brief 会话状态。
     * @note 需求把 `state` 限定成 `idle` / `recording` 两值，所以这里保留原始状态，
     *       由 buildStatusJson() 负责折叠：暂停仍算 recording，正在收尾也算 recording。
     */
    port::HydrocapSessionState state{port::HydrocapSessionState::Idle};

    std::int64_t durationNs{0};   /**< 已录时长（纳秒），不含暂停。 */
    std::uint64_t framesWritten{0}; /**< 已写入容器的视频帧数。 */
    double averageFps{0.0};       /**< 平均实际帧率。 */
    std::uint64_t droppedFrames{0}; /**< 会话拒收的帧数（收尾窗口里被挡下的那种）。 */
    std::uint64_t memoryMb{0};    /**< 进程工作集，MB。 */
    int cpuPercent{0};            /**< 相对单核的 CPU 占用，可 >100。 */

    /** @brief 产物路径；为空表示还没产出。 */
    std::filesystem::path output{};
};

/**
 * @brief 把快照拼成一行 JSON（不含换行）。
 * @param[in] snapshot 状态快照。
 * @return 紧凑 JSON 文本，末尾不带换行。
 * @note 调用方负责补 `\n`：单行 + 结尾换行是需求原文，两者分开做才好测试。
 */
[[nodiscard]] std::string buildStatusJson(const HydrocapStatusSnapshot& snapshot);

/**
 * @brief 未录制时的 JSON。
 * @return `{"state":"idle",...}` 全部计数值为 0 的一行。
 */
[[nodiscard]] std::string buildIdleStatusJson();

/**
 * @brief 从 `session.json` 构造降级状态快照（前台 `--record` / GUI / 控制管道不可用时使用）。
 * @param[in] record   已读取的会话记录（兼容不含实时统计字段的旧版文件）。
 * @param[in] memoryMb 从进程查询到的工作集内存（MB）。
 * @return 可直接交给 buildStatusJson() 的状态快照。
 */
[[nodiscard]] HydrocapStatusSnapshot buildFallbackStatusSnapshot(
    const ipc::HydrocapSessionRecord& record, std::uint64_t memoryMb);

} // namespace hydrocap::cli
