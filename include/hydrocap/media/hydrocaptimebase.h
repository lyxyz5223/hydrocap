#pragma once

/**
 * @file hydrocaptimebase.h
 * @brief 时间与时间基。
 * @note 全工程内部统一用 HydrocapMediaTime = std::chrono::nanoseconds（相对"录制零点"），
 *       只有交给容器或编码器时才换算成目标时间基的 tick。这样任何模块都不需要知道
 *       别人的时间基，也就不会出现"每个模块各有一套毫秒"导致的累积漂移。
 */

#include <chrono>
#include <cstdint>
#include <limits>
#include <ratio>

namespace hydrocap::media {

/**
 * @brief 内部统一时间单位：纳秒，相对录制零点，允许为负（预滚、时间偏移场景）。
 */
using HydrocapMediaTime = std::chrono::nanoseconds;

/**
 * @brief 有理数：帧率、采样率关系、容器时间基都用它表示。
 * @note 30/1 与 60/2 相等，比较通过交叉相乘完成，不先做浮点归一化。
 */
struct HydrocapRational {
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
using HydrocapTimebase = HydrocapRational;

/** @brief 毫秒时间基 1/1000，CLI 与调试输出最常用的刻度。 */
inline constexpr HydrocapTimebase g_millisecondTimebase{1, 1000};

/** @brief 纳秒时间基 1/1e9，与 HydrocapMediaTime 一比一对应。 */
inline constexpr HydrocapTimebase g_nanosecondTimebase{1, 1'000'000'000};

/**
 * @brief 有理数相等：交叉相乘，避免 30/1 与 60/2 被判为不等。
 * @param[in] a 左操作数。
 * @param[in] b 右操作数。
 * @return true 表示两者数值相等。
 */
[[nodiscard]] inline constexpr bool operator==(const HydrocapRational& a,
                                               const HydrocapRational& b) noexcept
{
    return static_cast<std::int64_t>(a.num) * b.den == static_cast<std::int64_t>(b.num) * a.den;
}

/**
 * @brief 有理数不等，等价于 !(a == b)。
 * @param[in] a 左操作数。
 * @param[in] b 右操作数。
 * @return true 表示两者数值不相等。
 */
[[nodiscard]] inline constexpr bool operator!=(const HydrocapRational& a,
                                               const HydrocapRational& b) noexcept
{
    return !(a == b);
}

/**
 * @brief 时间换算的底层整数工具。不对外使用，只服务于 tick 换算。
 * @note 存在的理由：时间戳是 int64，`ns * den` 这种"先乘后除"在本工程最常见的
 *       纳秒时间基（den = 1e9）下超过 9.2 秒就溢出，属于未定义行为。这里把乘法
 *       拆成"商乘 + 余数"，并在两条路径上都做溢出检测，保证任何输入都不产生 UB。
 */
namespace detail {

/**
 * @brief 检测有符号 64 位乘法是否溢出。
 * @param[in]  a   乘数。
 * @param[in]  b   乘数。
 * @param[out] out 仅在未溢出时写入 a * b。
 * @return true 表示结果可表示，已写入 out；false 表示溢出，out 未被修改。
 */
[[nodiscard]] constexpr bool mulChecked(std::int64_t a, std::int64_t b,
                                       std::int64_t& out) noexcept
{
    constexpr std::int64_t maxValue = (std::numeric_limits<std::int64_t>::max)();
    constexpr std::int64_t minValue = (std::numeric_limits<std::int64_t>::min)();

    if (a == 0 || b == 0) {
        out = 0;
        return true;
    }
    if (a > 0) {
        if (b > 0) {
            if (a > maxValue / b) {
                return false;
            }
        } else if (b < minValue / a) {
            return false;
        }
    } else {
        if (b > 0) {
            if (a < minValue / b) {
                return false;
            }
        } else if (b < maxValue / a) {
            return false;
        }
    }
    out = a * b;
    return true;
}

/**
 * @brief 检测有符号 64 位加法是否溢出。
 * @param[in]  a   加数。
 * @param[in]  b   加数。
 * @param[out] out 仅在未溢出时写入 a + b。
 * @return true 表示结果可表示，已写入 out；false 表示溢出，out 未被修改。
 */
[[nodiscard]] constexpr bool addChecked(std::int64_t a, std::int64_t b,
                                       std::int64_t& out) noexcept
{
    constexpr std::int64_t maxValue = (std::numeric_limits<std::int64_t>::max)();
    constexpr std::int64_t minValue = (std::numeric_limits<std::int64_t>::min)();

    if (b > 0) {
        if (a > maxValue - b) {
            return false;
        }
    } else if (a < minValue - b) {
        return false;
    }
    out = a + b;
    return true;
}

/**
 * @brief 求两个整数（含负数）的最大公约数。
 * @param[in] a 整数，可为负。
 * @param[in] b 整数，可为负。
 * @return 非负的最大公约数；a、b 均为 0 时返回 0。
 */
[[nodiscard]] constexpr std::int64_t greatestCommonDivisor(std::int64_t a,
                                                          std::int64_t b) noexcept
{
    if (a < 0) {
        a = -a;
    }
    if (b < 0) {
        b = -b;
    }
    while (b != 0) {
        const std::int64_t remainder = a % b;
        a = b;
        b = remainder;
    }
    return a;
}

/**
 * @brief 计算 value * mul / div，四舍五入且对负数对称，全过程不产生未定义行为。
 * @param[in] value 被换算的值，可为负。
 * @param[in] mul   乘数，必须大于 0。
 * @param[in] div   除数，必须大于 0。
 * @return 换算结果；mul 或 div 非法时返回 0；结果超出 int64 范围时钳到边界值。
 * @pre div * mul 在正常时间基下不会超过 2^63（1/1000、1/90000、1/1e9 都满足）。
 * @note 溢出而不是回绕是有意为之：时间戳饱和到 int64 边界仍可定位问题，回绕则会让
 *       一段 10 小时的录像拿到负数时间戳，排查时完全看不出因果。
 */
[[nodiscard]] constexpr std::int64_t mulDivRound(std::int64_t value, std::int64_t mul,
                                                 std::int64_t div) noexcept
{
    constexpr std::int64_t maxValue = (std::numeric_limits<std::int64_t>::max)();
    constexpr std::int64_t minValue = (std::numeric_limits<std::int64_t>::min)();

    if (mul <= 0 || div <= 0) {
        return 0;
    }

    // 先约分：纳秒时间基下 den 与 1e9 的公因子是 1e9，约完就只剩 value / 1；
    // 长录制（十几小时）因此重新回到安全范围，而不是靠运气不溢出。
    const std::int64_t factor = greatestCommonDivisor(mul, div);
    mul /= factor;
    div /= factor;

    // value * mul / div = (value / div) * mul + (value % div) * mul / div
    // 两段分别计算，避免 value * mul 直接相乘；余数段靠 div 兜住量级。
    const std::int64_t quotient = value / div;
    const std::int64_t remainder = value % div;

    std::int64_t head = 0;
    std::int64_t scaledRemainder = 0;
    if (!mulChecked(quotient, mul, head) || !mulChecked(remainder, mul, scaledRemainder)) {
        // 病态时间基（div * mul > 2^63，例如 num 与 den 都取到时 int32 上限）：
        // 精确值必然早已饱和，直接用浮点估计钳位，杜绝 UB 即可。
        const long double approx = static_cast<long double>(value) * static_cast<long double>(mul)
                                   / static_cast<long double>(div);
        if (approx >= static_cast<long double>(maxValue)) {
            return maxValue;
        }
        if (approx <= static_cast<long double>(minValue)) {
            return minValue;
        }
        return static_cast<std::int64_t>(approx);
    }

    // 余数段四舍五入（远离零）。scaledRemainder 本身可能很大，所以先取整商，
    // 再用 |rem| 与 div - |rem| 比较判断是否进一位，避免 2 * |rem| 溢出。
    std::int64_t tail = scaledRemainder / div;
    const std::int64_t tailRemainder = scaledRemainder % div;
    if (tailRemainder != 0) {
        const std::int64_t magnitude = tailRemainder < 0 ? -tailRemainder : tailRemainder;
        if (magnitude >= div - magnitude) {
            tail += tailRemainder > 0 ? 1 : -1;
        }
    }

    std::int64_t result = 0;
    if (!addChecked(head, tail, result)) {
        const bool positive = head > 0 || (head == 0 && tail > 0);
        return positive ? maxValue : minValue;
    }
    return result;
}

} // namespace detail

/**
 * @brief 绝对时间换算成 tick，四舍五入且对负数对称。
 * @param[in] time 待换算的时间。
 * @param[in] tb   目标时间基。
 * @return 对应的 tick 数；时间基非法时返回 0；结果超出 int64 范围时钳到边界值。
 * @note 中间量不会溢出：1e9 * num 的上界是 2.1e18（num 取自 int32），远小于 2^63；
 *       time * den 那一侧交由 detail::mulDivRound 约分并按商/余数拆分。
 */
[[nodiscard]] inline std::int64_t toTicks(HydrocapMediaTime time, HydrocapTimebase tb) noexcept
{
    if (!tb.valid()) {
        return 0;
    }
    // tick = num/den 秒 ⇒ ns → tick：乘以 den、除以 1e9 * num
    const std::int64_t divisor = 1'000'000'000LL * static_cast<std::int64_t>(tb.num);
    return detail::mulDivRound(time.count(), static_cast<std::int64_t>(tb.den), divisor);
}

/**
 * @brief tick 换算成绝对时间。
 * @param[in] ticks tick 数。
 * @param[in] tb    来源时间基。
 * @return 对应的 HydrocapMediaTime；时间基非法时返回 0；结果超出 int64 纳秒范围时钳到边界值。
 */
[[nodiscard]] inline HydrocapMediaTime fromTicks(std::int64_t ticks, HydrocapTimebase tb) noexcept
{
    if (!tb.valid()) {
        return HydrocapMediaTime::zero();
    }
    const std::int64_t multiplier = static_cast<std::int64_t>(tb.num) * 1'000'000'000LL;
    return HydrocapMediaTime{detail::mulDivRound(ticks, multiplier, static_cast<std::int64_t>(tb.den))};
}

/**
 * @brief 在两个时间基之间换算 tick。
 * @param[in] ticks 源 tick 数。
 * @param[in] from  源时间基。
 * @param[in] to    目标时间基。
 * @return 目标时间基下的 tick 数；任一参数非法时返回 0；超范围时钳到边界值。
 * @note 模块间传递时间戳一律走它，禁止手写 *1000/90 之类的魔法数。
 * @note 实现是"先落到内部统一时基（纳秒）再转出"，而不是四个因子相乘。原因：
 *       ticks * from.num * to.den 三个 int64 相乘极易溢出（1e7 × 90000 × 1000 已接近上限），
 *       拆成两次 64 位安全的乘除后，代价只有中间一次不足 1ns 的舍入，对任何音视频时间基都不可见。
 */
[[nodiscard]] inline std::int64_t rescale(std::int64_t ticks, HydrocapTimebase from,
                                          HydrocapTimebase to) noexcept
{
    if (!from.valid() || !to.valid()) {
        return 0;
    }
    return toTicks(fromTicks(ticks, from), to);
}

/**
 * @brief 由帧率算帧间隔。
 * @param[in] frameRate 帧率，例如 {30, 1}。
 * @return 一帧的时长；帧率非法时返回 0。
 * @note 结果是截断值（30fps → 33'333'333ns）。这里不做累积补偿，补偿由会话层按
 *       "第 n 帧 = n × 间隔"计算，避免逐帧四舍五入造成的漂移。
 * @note 1e9 * den 的上界是 2.1e18（den 取自 int32），不会溢出。
 */
[[nodiscard]] inline HydrocapMediaTime frameInterval(HydrocapRational frameRate) noexcept
{
    if (!frameRate.valid()) {
        return HydrocapMediaTime::zero();
    }
    const std::int64_t ns = 1'000'000'000LL * frameRate.den / frameRate.num;
    return HydrocapMediaTime{ns};
}

/**
 * @brief 帧率的浮点表示，仅用于显示。
 * @param[in] frameRate 帧率。
 * @return 每秒帧数。
 */
[[nodiscard]] inline double fps(HydrocapRational frameRate) noexcept { return frameRate.asDouble(); }

} // namespace hydrocap::media
