#pragma once

/**
 * @file ihydrocapclock.h
 * @brief 时钟抽象。
 * @note 全局只有一把单调时钟（QPC / steady_clock），采集端、会话层、统计都从这里取时间，
 *       避免"每个模块各调一次系统时间"导致的漂移。
 */

#include "hydrocap/media/hydrocaptimebase.h"

namespace hydrocap::port {

/**
 * @brief 单调时钟。
 * @note now() 返回进程启动以来的单调时长，**不含**日历语义；录制零点由会话层在 start
 *       时记录，之后所有 pts 都是相对零点的 HydrocapMediaTime。
 */
class IHydrocapClock {
public:
    virtual ~IHydrocapClock() = default;

    IHydrocapClock(const IHydrocapClock&) = delete;
    IHydrocapClock& operator=(const IHydrocapClock&) = delete;

    /**
     * @brief 取当前单调时间。
     * @return 单调递增的时间值，不得回退。
     * @note 实现必须线程安全且不阻塞，可能被多路采集线程并发调用。
     */
    [[nodiscard]] virtual media::HydrocapMediaTime now() const noexcept = 0;

protected:
    IHydrocapClock() = default;
};

} // namespace hydrocap::port
