#include "capture/wpsrecframepacer.h"

#include <gtest/gtest.h>

namespace wpsrec::capture {
namespace {

using media::WpsRecMediaTime;
using media::WpsRecRational;
using media::WpsRecTimebase;

/** @brief 30fps 的帧间隔，测试里反复用到。 */
constexpr std::int64_t g_thirtyFpsInterval = 33'333'333;

TEST(FramePacerTest, IntervalFollowsFrameRate)
{
    WpsRecFramePacer pacer;
    pacer.reset(WpsRecMediaTime{0}, WpsRecRational{30, 1});
    EXPECT_EQ(pacer.interval(), WpsRecMediaTime{g_thirtyFpsInterval});

    pacer.reset(WpsRecMediaTime{0}, WpsRecRational{60, 1});
    EXPECT_EQ(pacer.interval(), WpsRecMediaTime{16'666'666});
}

TEST(FramePacerTest, PtsIsNormalizedToFrameIndex)
{
    WpsRecFramePacer pacer;
    pacer.reset(WpsRecMediaTime{0}, WpsRecRational{30, 1});

    // 每帧都准点：pts 必须是 n × 间隔，而不是"抓完时的墙钟时间"
    for (std::int64_t index = 0; index < 5; ++index) {
        EXPECT_EQ(pacer.pts(), WpsRecMediaTime{index * g_thirtyFpsInterval});
        EXPECT_EQ(pacer.nextDeadline(), WpsRecMediaTime{index * g_thirtyFpsInterval});
        EXPECT_EQ(pacer.advance(pacer.nextDeadline()), 0) << "准点出帧不应计为丢帧";
    }
    EXPECT_EQ(pacer.frameIndex(), 5);
}

TEST(FramePacerTest, StartOffsetShiftsDeadlines)
{
    const WpsRecMediaTime start{1'000'000'000}; // 录制零点在 1s 处
    WpsRecFramePacer pacer;
    pacer.reset(start, WpsRecRational{30, 1});

    EXPECT_EQ(pacer.pts(), WpsRecMediaTime{0}) << "pts 永远相对零点，与时钟绝对值无关";
    EXPECT_EQ(pacer.nextDeadline(), start);

    pacer.advance(start + WpsRecMediaTime{g_thirtyFpsInterval});
    EXPECT_EQ(pacer.pts(), WpsRecMediaTime{g_thirtyFpsInterval});
    EXPECT_EQ(pacer.nextDeadline(), start + WpsRecMediaTime{g_thirtyFpsInterval});
}

// 抓屏卡顿（切全屏、GPU 重建）会落后好几格。此时不能老老实实补帧，
// 否则播放端会看到一段"快放"；正确行为是快进到最近一格并如实上报丢帧数。
TEST(FramePacerTest, LateTickSkipsFramesInsteadOfCatchingUp)
{
    WpsRecFramePacer pacer;
    pacer.reset(WpsRecMediaTime{0}, WpsRecRational{30, 1});

    const auto now = WpsRecMediaTime{g_thirtyFpsInterval * 10};
    const std::int64_t skipped = pacer.advance(now);

    EXPECT_EQ(skipped, 9) << "落后 10 格只应保留当前这一格";
    EXPECT_EQ(pacer.frameIndex(), 10);
    EXPECT_EQ(pacer.pts(), now);
    EXPECT_GE(pacer.nextDeadline(), now) << "下一次截止时间不得早于当前时刻";
}

TEST(FramePacerTest, SlightlyLateTickDoesNotSkip)
{
    WpsRecFramePacer pacer;
    pacer.reset(WpsRecMediaTime{0}, WpsRecRational{30, 1});

    // 晚 20ms 出帧（还不到一整格）：属于正常抖动，不能丢帧，
    // 否则每次抓屏慢几毫秒就会持续掉帧
    EXPECT_EQ(pacer.advance(WpsRecMediaTime{20'000'000}), 0);
    EXPECT_EQ(pacer.frameIndex(), 1);
}

TEST(FramePacerTest, InvalidFrameRateIsInert)
{
    WpsRecFramePacer pacer;
    pacer.reset(WpsRecMediaTime{0}, WpsRecRational{0, 1});

    EXPECT_EQ(pacer.interval(), WpsRecMediaTime{0});
    EXPECT_EQ(pacer.advance(WpsRecMediaTime{1'000'000'000}), 0);
    EXPECT_EQ(pacer.frameIndex(), 0) << "帧率非法时不推进，也不假装自己跑过";
}

TEST(FramePacerTest, PtsNeverGoesBackwards)
{
    WpsRecFramePacer pacer;
    pacer.reset(WpsRecMediaTime{0}, WpsRecRational{30, 1});

    WpsRecMediaTime previous{-1};
    for (std::int64_t index = 0; index < 100; ++index) {
        const auto pts = pacer.pts();
        EXPECT_GT(pts.count(), previous.count()) << "pts 必须严格递增";
        previous = pts;
        // 一半准点、一半晚到 20ms，模拟抖动
        pacer.advance(pts + WpsRecMediaTime{index % 2 == 0 ? 0 : 20'000'000});
    }
}

} // namespace
} // namespace wpsrec::capture
