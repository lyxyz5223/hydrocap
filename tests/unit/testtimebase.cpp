#include "wpsrec/media/timebase.h"

#include <gtest/gtest.h>

#include <chrono>

namespace wpsrec::media {
namespace {

TEST(RationalTest, ValidityAndValue)
{
    EXPECT_TRUE((WpsRecRational{30, 1}.valid()));
    EXPECT_FALSE((WpsRecRational{0, 1}.valid()));
    EXPECT_FALSE((WpsRecRational{30, 0}.valid()));
    EXPECT_DOUBLE_EQ((WpsRecRational{30000, 1001}.asDouble()), 30000.0 / 1001.0);
}

TEST(RationalTest, EqualityIsCrossMultiplied)
{
    EXPECT_EQ((WpsRecRational{30, 1}), (WpsRecRational{60, 2}));
    EXPECT_NE((WpsRecRational{30, 1}), (WpsRecRational{25, 1}));
}

TEST(TimebaseTest, MillisecondsRoundTrip)
{
    const WpsRecMediaTime oneAndAHalfSeconds{1'500'000'000};
    EXPECT_EQ(toTicks(oneAndAHalfSeconds, g_millisecondTimebase), 1500);
    EXPECT_EQ(fromTicks(1500, g_millisecondTimebase), oneAndAHalfSeconds);
}

TEST(TimebaseTest, RescaleBetweenTimebases)
{
    // 33 ms → 30fps 时间基（1/30000 秒）
    EXPECT_EQ(rescale(33, g_millisecondTimebase, WpsRecTimebase{1, 30000}), 990);
    // ms → 微秒
    EXPECT_EQ(rescale(1500, g_millisecondTimebase, WpsRecTimebase{1, 1'000'000}), 1'500'000);
    // 回到毫秒
    EXPECT_EQ(rescale(1'500'000, WpsRecTimebase{1, 1'000'000}, g_millisecondTimebase), 1500);
}

TEST(TimebaseTest, FrameIntervalForCommonRates)
{
    EXPECT_EQ(frameInterval(WpsRecRational{30, 1}), WpsRecMediaTime{33'333'333});
    EXPECT_EQ(frameInterval(WpsRecRational{60, 1}), WpsRecMediaTime{16'666'666});
    EXPECT_EQ(frameInterval(WpsRecRational{25, 1}), WpsRecMediaTime{40'000'000});
    EXPECT_EQ(frameInterval(WpsRecRational{0, 1}), WpsRecMediaTime::zero());
}

TEST(TimebaseTest, InvalidTimebaseIsSafe)
{
    EXPECT_EQ(toTicks(WpsRecMediaTime{1'000'000'000}, WpsRecTimebase{0, 0}), 0);
    EXPECT_EQ(fromTicks(100, WpsRecTimebase{1, 0}), WpsRecMediaTime::zero());
    EXPECT_EQ(rescale(100, WpsRecTimebase{1, 0}, g_millisecondTimebase), 0);
}

TEST(TimebaseTest, NegativeTimestampsRoundSymmetrically)
{
    EXPECT_EQ(toTicks(WpsRecMediaTime{-1'500'000}, g_millisecondTimebase), -2);
    EXPECT_EQ(toTicks(WpsRecMediaTime{1'500'000}, g_millisecondTimebase), 2);
}

} // namespace
} // namespace wpsrec::media
