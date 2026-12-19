#include "capture/hydrocapframepacer.h"

#include <gtest/gtest.h>

namespace hydrocap::capture {
namespace {

using media::HydrocapMediaTime;
using media::HydrocapRational;
using media::HydrocapTimebase;

/** @brief 30fps 的帧间隔，测试里反复用到。 */
constexpr std::int64_t g_thirtyFpsInterval = 33'333'333;

TEST(FramePacerTest, IntervalFollowsFrameRate)
{
    HydrocapFramePacer pacer;
    pacer.reset(HydrocapMediaTime{0}, HydrocapRational{30, 1});
    EXPECT_EQ(pacer.interval(), HydrocapMediaTime{g_thirtyFpsInterval});

    pacer.reset(HydrocapMediaTime{0}, HydrocapRational{60, 1});
    EXPECT_EQ(pacer.interval(), HydrocapMediaTime{16'666'666});
}

TEST(FramePacerTest, PtsIsNormalizedToFrameIndex)
{
    HydrocapFramePacer pacer;
    pacer.reset(HydrocapMediaTime{0}, HydrocapRational{30, 1});

    // 每帧都准点：pts 必须是 n × 间隔，而不是"抓完时的墙钟时间"
    for (std::int64_t index = 0; index < 5; ++index) {
        EXPECT_EQ(pacer.pts(), HydrocapMediaTime{index * g_thirtyFpsInterval});
        EXPECT_EQ(pacer.nextDeadline(), HydrocapMediaTime{index * g_thirtyFpsInterval});
        EXPECT_EQ(pacer.advance(pacer.nextDeadline()), 0) << "准点出帧不应计为丢帧";
    }
    EXPECT_EQ(pacer.frameIndex(), 5);
}

TEST(FramePacerTest, StartOffsetShiftsDeadlines)
{
    const HydrocapMediaTime start{1'000'000'000}; // 录制零点在 1s 处
    HydrocapFramePacer pacer;
    pacer.reset(start, HydrocapRational{30, 1});

    EXPECT_EQ(pacer.pts(), HydrocapMediaTime{0}) << "pts 永远相对零点，与时钟绝对值无关";
    EXPECT_EQ(pacer.nextDeadline(), start);

    pacer.advance(start + HydrocapMediaTime{g_thirtyFpsInterval});
    EXPECT_EQ(pacer.pts(), HydrocapMediaTime{g_thirtyFpsInterval});
    EXPECT_EQ(pacer.nextDeadline(), start + HydrocapMediaTime{g_thirtyFpsInterval});
}

// 抓屏卡顿（切全屏、GPU 重建）会落后好几格。此时不能老老实实补帧，
// 否则播放端会看到一段"快放"；正确行为是快进到最近一格并如实上报丢帧数。
TEST(FramePacerTest, LateTickSkipsFramesInsteadOfCatchingUp)
{
    HydrocapFramePacer pacer;
    pacer.reset(HydrocapMediaTime{0}, HydrocapRational{30, 1});

    const auto now = HydrocapMediaTime{g_thirtyFpsInterval * 10};
    const std::int64_t skipped = pacer.advance(now);

    EXPECT_EQ(skipped, 9) << "落后 10 格只应保留当前这一格";
    EXPECT_EQ(pacer.frameIndex(), 10);
    EXPECT_EQ(pacer.pts(), now);
    EXPECT_GE(pacer.nextDeadline(), now) << "下一次截止时间不得早于当前时刻";
}

TEST(FramePacerTest, SlightlyLateTickDoesNotSkip)
{
    HydrocapFramePacer pacer;
    pacer.reset(HydrocapMediaTime{0}, HydrocapRational{30, 1});

    // 晚 20ms 出帧（还不到一整格）：属于正常抖动，不能丢帧，
    // 否则每次抓屏慢几毫秒就会持续掉帧
    EXPECT_EQ(pacer.advance(HydrocapMediaTime{20'000'000}), 0);
    EXPECT_EQ(pacer.frameIndex(), 1);
}

// 一次卡顿只该吃掉它越过的那些格子，吃掉的必须如实计入 skipped，节拍本身不能歪。
// 用例守住的是"晚到多少就丢多少"：晚 1.2 格丢 1 帧、位号推到 2，之后的截止时间
// 依旧落在整格上（n × 间隔），而不是被这次卡顿带到"永久晚 7ms"的位置。
TEST(FramePacerTest, SkipAccountsForExactlyTheSlotsThatWereMissed)
{
    HydrocapFramePacer pacer;
    pacer.reset(HydrocapMediaTime{0}, HydrocapRational{30, 1});
    const HydrocapMediaTime interval{g_thirtyFpsInterval};

    // 第 0 帧抓到一半卡了 40ms（比一格多 7ms）：丢掉第 1 格。
    EXPECT_EQ(pacer.advance(HydrocapMediaTime{40'000'000}), 1);
    EXPECT_EQ(pacer.frameIndex(), 2);
    EXPECT_EQ(pacer.nextDeadline(), interval * 2) << "节拍必须仍对齐在整格上";

    // 之后每一帧都准点：不许再丢，位号与截止时间逐帧对齐。
    for (std::int64_t index = 2; index < 12; ++index) {
        EXPECT_EQ(pacer.advance(pacer.nextDeadline()), 0) << "准点出帧不该继续掉帧";
        EXPECT_EQ(pacer.frameIndex(), index + 1);
        EXPECT_EQ(pacer.nextDeadline(), interval * (index + 1)) << "不得残留相位偏移";
    }
}

// 位号 3 的格子在 99'999'999ns 就该出帧，等到 106'666'665ns 才交，已经越过了它：
// 3 格全算丢，落地到第 4 格。丢帧计数必须贴合"真正越过的格子数"，
// 多算一格会让丢帧率虚高，少算一格会掩盖卡顿。
TEST(FramePacerTest, FractionalLatenessIsNotRoundedUp)
{
    HydrocapFramePacer pacer;
    pacer.reset(HydrocapMediaTime{0}, HydrocapRational{30, 1});
    const HydrocapMediaTime interval{g_thirtyFpsInterval};

    const auto now = interval * 32 / 10; // 106'666'665ns
    const std::int64_t skipped = pacer.advance(now);
    EXPECT_EQ(skipped, 3);
    EXPECT_EQ(pacer.frameIndex(), 4);
    EXPECT_EQ(pacer.pts(), interval * 4) << "落地格的 pts 必须严格晚于收到帧的时刻";
    EXPECT_GT(pacer.pts(), now);
}

TEST(FramePacerTest, InvalidFrameRateIsInert)
{
    HydrocapFramePacer pacer;
    pacer.reset(HydrocapMediaTime{0}, HydrocapRational{0, 1});

    EXPECT_EQ(pacer.interval(), HydrocapMediaTime{0});
    EXPECT_EQ(pacer.advance(HydrocapMediaTime{1'000'000'000}), 0);
    EXPECT_EQ(pacer.frameIndex(), 0) << "帧率非法时不推进，也不假装自己跑过";
}

TEST(FramePacerTest, PtsNeverGoesBackwards)
{
    HydrocapFramePacer pacer;
    pacer.reset(HydrocapMediaTime{0}, HydrocapRational{30, 1});

    HydrocapMediaTime previous{-1};
    for (std::int64_t index = 0; index < 100; ++index) {
        const auto pts = pacer.pts();
        EXPECT_GT(pts.count(), previous.count()) << "pts 必须严格递增";
        previous = pts;
        // 一半准点、一半晚到 20ms，模拟抖动
        pacer.advance(pts + HydrocapMediaTime{index % 2 == 0 ? 0 : 20'000'000});
    }
}

} // namespace
} // namespace hydrocap::capture
