#pragma once

/**
 * @file hydrocapsteadyclock.h
 * @brief 单调时钟实现（QPC 之上的 std::chrono::steady_clock）。
 */

#include "hydrocap/port/ihydrocapclock.h"

#include <memory>

namespace hydrocap::capture {

/**
 * @brief 创建单调时钟，零点为创建时刻。
 * @return 时钟对象，恒不为空。
 * @note 为什么不用 system_clock：系统对时、用户改时间都会让它跳变，而录制时间轴不允许
 *       出现"倒退 3 秒"这种事件。steady_clock 在 Windows 上就是 QPC，分辨率亚微秒。
 */
[[nodiscard]] std::unique_ptr<port::IHydrocapClock> createSteadyClock();

} // namespace hydrocap::capture
