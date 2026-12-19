#include "hydrocap/media/hydrocaptimebase.h"

#include <gtest/gtest.h>

#include <chrono>
#include <limits>

namespace hydrocap::media {
namespace {

TEST(RationalTest, ValidityAndValue)
{
    EXPECT_TRUE((HydrocapRational{30, 1}.valid()));
    EXPECT_FALSE((HydrocapRational{0, 1}.valid()));
    EXPECT_FALSE((HydrocapRational{30, 0}.valid()));
    EXPECT_DOUBLE_EQ((HydrocapRational{30000, 1001}.asDouble()), 30000.0 / 1001.0);
}

TEST(RationalTest, EqualityIsCrossMultiplied)
{
    EXPECT_EQ((HydrocapRational{30, 1}), (HydrocapRational{60, 2}));
    EXPECT_NE((HydrocapRational{30, 1}), (HydrocapRational{25, 1}));
}

TEST(TimebaseTest, MillisecondsRoundTrip)
{
    const HydrocapMediaTime oneAndAHalfSeconds{1'500'000'000};
    EXPECT_EQ(toTicks(oneAndAHalfSeconds, g_millisecondTimebase), 1500);
    EXPECT_EQ(fromTicks(1500, g_millisecondTimebase), oneAndAHalfSeconds);
}

TEST(TimebaseTest, RescaleBetweenTimebases)
{
    // 33 ms → 30fps 时间基（1/30000 秒）
    EXPECT_EQ(rescale(33, g_millisecondTimebase, HydrocapTimebase{1, 30000}), 990);
    // ms → 微秒
    EXPECT_EQ(rescale(1500, g_millisecondTimebase, HydrocapTimebase{1, 1'000'000}), 1'500'000);
    // 回到毫秒
    EXPECT_EQ(rescale(1'500'000, HydrocapTimebase{1, 1'000'000}, g_millisecondTimebase), 1500);
}

TEST(TimebaseTest, FrameIntervalForCommonRates)
{
    EXPECT_EQ(frameInterval(HydrocapRational{30, 1}), HydrocapMediaTime{33'333'333});
    EXPECT_EQ(frameInterval(HydrocapRational{60, 1}), HydrocapMediaTime{16'666'666});
    EXPECT_EQ(frameInterval(HydrocapRational{25, 1}), HydrocapMediaTime{40'000'000});
    EXPECT_EQ(frameInterval(HydrocapRational{0, 1}), HydrocapMediaTime::zero());
}

TEST(TimebaseTest, InvalidTimebaseIsSafe)
{
    EXPECT_EQ(toTicks(HydrocapMediaTime{1'000'000'000}, HydrocapTimebase{0, 0}), 0);
    EXPECT_EQ(fromTicks(100, HydrocapTimebase{1, 0}), HydrocapMediaTime::zero());
    EXPECT_EQ(rescale(100, HydrocapTimebase{1, 0}, g_millisecondTimebase), 0);
}

TEST(TimebaseTest, NegativeTimestampsRoundSymmetrically)
{
    EXPECT_EQ(toTicks(HydrocapMediaTime{-1'500'000}, g_millisecondTimebase), -2);
    EXPECT_EQ(toTicks(HydrocapMediaTime{1'500'000}, g_millisecondTimebase), 2);
}

// 纳秒时间基的 den = 1e9。旧实现直接算 ns * den，只要 ns > 2^63 / 1e9 ≈ 9.2 秒
// 就会发生有符号溢出（UB），而"把纳秒时间转成纳秒 tick"恰恰是最常见的一次调用。
TEST(TimebaseTest, TenHoursInNanosecondTimebaseDoesNotOverflow)
{
    const HydrocapMediaTime tenHours = std::chrono::hours(10);
    EXPECT_EQ(toTicks(tenHours, g_nanosecondTimebase), 36'000'000'000'000LL);
    EXPECT_EQ(fromTicks(36'000'000'000'000LL, g_nanosecondTimebase), tenHours);
}

// 常见容器时间基 1/90000：ns * 90000 在约 28 小时处溢出，长录制同样踩得到。
TEST(TimebaseTest, TenHoursInNinetyKilohertzTimebase)
{
    const HydrocapMediaTime tenHours = std::chrono::hours(10);
    const HydrocapTimebase ninetyKilohertz{1, 90000};
    EXPECT_EQ(toTicks(tenHours, ninetyKilohertz), 3'240'000'000LL);
    EXPECT_EQ(fromTicks(3'240'000'000LL, ninetyKilohertz), tenHours);
}

// 极端输入不追求精度，但绝不允许 UB：必须钳到 int64 边界。
TEST(TimebaseTest, ExtremeValuesSaturateInsteadOfOverflowing)
{
    constexpr std::int64_t maxValue = (std::numeric_limits<std::int64_t>::max)();
    constexpr std::int64_t minValue = (std::numeric_limits<std::int64_t>::min)();
    const HydrocapTimebase kilosecond{1000, 1}; // 1 tick = 1000 秒

    EXPECT_EQ(fromTicks(maxValue, kilosecond), HydrocapMediaTime{maxValue});
    EXPECT_EQ(fromTicks(minValue, kilosecond), HydrocapMediaTime{minValue});
    EXPECT_EQ(toTicks(HydrocapMediaTime{maxValue}, g_nanosecondTimebase), maxValue);
    EXPECT_EQ(toTicks(HydrocapMediaTime{minValue}, g_nanosecondTimebase), minValue);
}

// 负数在毫秒基下仍然对称，且边界值不做四舍五入之外的补偿。
TEST(TimebaseTest, NegativeBoundaryStaysWithinRange)
{
    constexpr std::int64_t minValue = (std::numeric_limits<std::int64_t>::min)();
    EXPECT_EQ(toTicks(HydrocapMediaTime{minValue}, g_millisecondTimebase), -9'223'372'036'855LL);
}

// 常见时间基都要能往返（误差不超过半个 tick），覆盖整数倍的 1/1000、1/90000，
// 以及 1001/30000 这类不能约分干净的 NTSC 时间基。
TEST(TimebaseTest, RoundTripsForCommonTimebases)
{
    const HydrocapTimebase timebases[] = {
        g_millisecondTimebase, g_nanosecondTimebase,
        HydrocapTimebase{1, 90000}, HydrocapTimebase{1, 48'000},
        HydrocapTimebase{1, 44'100}, HydrocapTimebase{1001, 30'000},
    };
    const std::int64_t seconds[] = {0, 1, 61, 3600, 21'600}; // 最长 6 小时

    for (const auto& tb : timebases) {
        const std::int64_t tolerance = fromTicks(1, tb).count() / 2 + 1;
        for (const std::int64_t second : seconds) {
            const HydrocapMediaTime time = std::chrono::seconds{second};
            const HydrocapMediaTime back = fromTicks(toTicks(time, tb), tb);
            EXPECT_LE(std::chrono::abs(back - time).count(), tolerance)
                << "timebase " << tb.num << "/" << tb.den << " at " << second << "s";
        }
    }
}

} // namespace
} // namespace hydrocap::media
