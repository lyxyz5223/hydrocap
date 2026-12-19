#pragma once

/**
 * @file hydrocapliprocess.h
 * @brief 取进程的内存与 CPU：`--status` 的 `mem_mb` / `cpu_pct` 两个字段的事实来源。
 *
 * 为什么不由会话层提供：会话只知道媒体，不知道宿主进程吃了多少内存。D7 明确要求
 * "状态数据来自 worker 自身"，所以这两个数在这里现算，不猜也不估算。
 */

#include <cstdint>

namespace hydrocap::ipc {

/**
 * @brief 一次进程采样。
 */
struct HydrocapProcessSample {
    std::uint64_t workingSetBytes{0}; /**< 工作集字节数。 */
    std::uint64_t cpuTime100ns{0};    /**< 累计 CPU 时间（100 ns）。 */
    bool valid{false};                /**< 采样是否成功；失败时两个值都是 0。 */

    /**
     * @brief 工作集换算成 MB。
     * @return 向零取整的 MB 数。
     */
    [[nodiscard]] std::uint64_t workingSetMb() const noexcept
    {
        return workingSetBytes / (1024U * 1024U);
    }
};

/**
 * @brief 采样一个进程。
 * @param[in] pid 进程号；传 0 表示当前进程。
 * @return 采样结果；失败时 valid == false。
 * @note 用 PROCESS_QUERY_LIMITED_INFORMATION：不需要提权，也能读自己以外的同用户进程。
 */
[[nodiscard]] HydrocapProcessSample sampleProcess(std::uint32_t pid) noexcept;

/**
 * @brief 由两次采样算区间内的平均 CPU 占用。
 * @param[in] before            区间起点的采样。
 * @param[in] after             区间终点的采样。
 * @param[in] wallElapsed100ns  两次采样之间的墙钟时长（100 ns）。
 * @return 相对**单核**的百分比，四舍五入；多线程编码时可以超过 100。
 * @note 用"累计 CPU 时间差 / 墙钟差"而不是瞬时占用：`--status` 本来就是每秒被问一次，
 *       平均值更稳，也不需要额外开一个高频采样线程。
 */
[[nodiscard]] int cpuPercentBetween(const HydrocapProcessSample& before,
                                    const HydrocapProcessSample& after,
                                    std::uint64_t wallElapsed100ns) noexcept;

} // namespace hydrocap::ipc
