#pragma once

/**
 * @file fakeclock.h
 * @brief 可控时钟：让"录制时长 / 超时"这类逻辑不依赖真实时间，测试可以瞬间跑完。
 */

#include "hydrocap/port/ihydrocapclock.h"

namespace hydrocap::test {

/**
 * @brief 手动推进的时钟替身。
 */
class HydrocapFakeClock final : public port::IHydrocapClock {
public:
    HydrocapFakeClock() = default;

    /**
     * @brief 取当前时间。
     * @return 上次 advance()/set() 后的值。
     */
    [[nodiscard]] media::HydrocapMediaTime now() const noexcept override { return m_now; }

    /**
     * @brief 让时间前进。
     * @param[in] delta 增量，可为负以模拟时间回退的异常场景。
     */
    void advance(media::HydrocapMediaTime delta) { m_now += delta; }

    /**
     * @brief 直接设定当前时间。
     * @param[in] value 目标时间。
     */
    void set(media::HydrocapMediaTime value) { m_now = value; }

private:
    media::HydrocapMediaTime m_now{0};
};

} // namespace hydrocap::test
