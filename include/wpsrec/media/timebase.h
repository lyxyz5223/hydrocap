#pragma once

/**
 * @file timebase.h
 * @brief 时间与时间基。
 * @note 全工程内部统一用 WpsRecMediaTime = std::chrono::nanoseconds（相对"录制零点"），
 *       只有交给容器或编码器时才换算成目标时间基的 tick。这样任何模块都不需要知道
 *       别人的时间基，也就不会出现"每个模块各有一套毫秒"导致的累积漂移。
 */

#include <chrono>
#include <cstdint>
#include <ratio>

namespace wpsrec::media {

/**
 * @brief 内部统一时间单位：纳秒，相对录制零点，允许为负（预滚、时间偏移场景）。
 */
using WpsRecMediaTime = std::chrono::nanoseconds;

/**
 * @brief 有理数：帧率、采样率关系、容器时间基都用它表示。
 * @note 30/1 与 60/2 相等，比较通过交叉相乘完成，不先做浮点归一化。
 */
struct WpsRecRational {
    std::int32_t num{0}; /**< 分子，必须大于 0 才有效。 */
    std::int32_t den{1}; /**< 分母，必须大于 0 才有效。 */

    /**
     * @brief 判断分子分母是否都为正。
     * @return true 表示可参与换算。
     */
    [[nodiscard]] constexpr bool valid() const noexcept { return num > 0 && den > 0; }

    /**
     * @brief 转成浮点数，仅用于显示与统计，不参与时间戳换算。
     * @return num / den 的浮点近似值。
     */
    [[nodiscard]] constexpr double asDouble() const noexcept
    {
        return static_cast<double>(num) / static_cast<double>(den);
    }
};

/**
 * @brief 时间基：1 tick = num / den 秒。默认 1/1000（毫秒）。
 */
using WpsRecTimebase = WpsRecRational;

/** @brief 毫秒时间基 1/1000，CLI 与调试输出最常用的刻度。 */
inline constexpr WpsRecTimebase g_millisecondTimebase{1, 1000};

/** @brief 纳秒时间基 1/1e9，与 WpsRecMediaTime 一比一对应。 */
inline constexpr WpsRecTimebase g_nanosecondTimebase{1, 1'000'000'000};

/**
 * @brief 有理数相等：交叉相乘，避免 30/1 与 60/2 被判为不等。
 * @param[in] a 左操作数。
 * @param[in] b 右操作数。
 * @return true 表示两者数值相等。
 */
[[nodiscard]] inline constexpr bool operator==(const WpsRecRational& a,
                                               const WpsRecRational& b) noexcept
{
    return static_cast<std::int64_t>(a.num) * b.den == static_cast<std::int64_t>(b.num) * a.den;
}

/**
 * @brief 有理数不等，等价于 !(a == b)。
 * @param[in] a 左操作数。
 * @param[in] b 右操作数。
 * @return true 表示两者数值不相等。
 */
[[nodiscard]] inline constexpr bool operator!=(const WpsRecRational& a,
                                               const WpsRecRational& b) noexcept
{
    return !(a == b);
}

/**
 * @brief 绝对时间换算成 tick，四舍五入且对负数对称。
 * @param[in] time 待换算的时间。
 * @param[in] tb   目标时间基。
 * @return 对应的 tick 数；时间基非法时返回 0。
 */
[[nodiscard]] inline std::int64_t toTicks(WpsRecMediaTime time, WpsRecTimebase tb) noexcept
{
    if (!tb.valid()) {
        return 0;
    }
    const std::int64_t ns = time.count();
    const std::int64_t den = tb.den;
    const std::int64_t num = tb.num;
    const std::int64_t divisor = 1'000'000'000LL * num; // ns → tick 的分母
    if (divisor == 0) {
        return 0;
    }
    const std::int64_t numerator = ns * den;
    const std::int64_t half = divisor / 2;
    return numerator >= 0 ? (numerator + half) / divisor : (numerator - half) / divisor;
}

/**
 * @brief tick 换算成绝对时间。
 * @param[in] ticks tick 数。
 * @param[in] tb    来源时间基。
 * @return 对应的 WpsRecMediaTime；时间基非法时返回 0。
 */
[[nodiscard]] inline WpsRecMediaTime fromTicks(std::int64_t ticks, WpsRecTimebase tb) noexcept
{
    if (!tb.valid()) {
        return WpsRecMediaTime::zero();
    }
    const std::int64_t ns = ticks * tb.num * 1'000'000'000LL / tb.den;
    return WpsRecMediaTime{ns};
}

/**
 * @brief 在两个时间基之间换算 tick。
 * @param[in] ticks 源 tick 数。
 * @param[in] from  源时间基。
 * @param[in] to    目标时间基。
 * @return 目标时间基下的 tick 数；任一参数非法时返回 0。
 * @note 模块间传递时间戳一律走它，禁止手写 *1000/90 之类的魔法数。
 */
[[nodiscard]] inline std::int64_t rescale(std::int64_t ticks, WpsRecTimebase from,
                                          WpsRecTimebase to) noexcept
{
    if (!from.valid() || !to.valid()) {
        return 0;
    }
    // ticks * (from.num/from.den) 秒 * (to.den/to.num) tick/秒
    const std::int64_t numerator = ticks * from.num * to.den;
    const std::int64_t denominator = static_cast<std::int64_t>(from.den) * to.num;
    if (denominator == 0) {
        return 0;
    }
    const std::int64_t half = denominator / 2;
    return numerator >= 0 ? (numerator + half) / denominator : (numerator - half) / denominator;
}

/**
 * @brief 由帧率算帧间隔。
 * @param[in] frameRate 帧率，例如 {30, 1}。
 * @return 一帧的时长；帧率非法时返回 0。
 * @note 结果是截断值（30fps → 33'333'333ns）。这里不做累积补偿，补偿由会话层按
 *       "第 n 帧 = n × 间隔"计算，避免逐帧四舍五入造成的漂移。
 */
[[nodiscard]] inline WpsRecMediaTime frameInterval(WpsRecRational frameRate) noexcept
{
    if (!frameRate.valid()) {
        return WpsRecMediaTime::zero();
    }
    const std::int64_t ns = 1'000'000'000LL * frameRate.den / frameRate.num;
    return WpsRecMediaTime{ns};
}

/**
 * @brief 帧率的浮点表示，仅用于显示。
 * @param[in] frameRate 帧率。
 * @return 每秒帧数。
 */
[[nodiscard]] inline double fps(WpsRecRational frameRate) noexcept { return frameRate.asDouble(); }

} // namespace wpsrec::media
