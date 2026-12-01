/**
 * @file testclickhighlight.cpp
 * @brief 点击高亮的纯逻辑：衰减曲线、半径收缩、逐像素落点、越界裁剪、热点表容量。
 *
 * 这一层不碰 Win32、不碰屏幕：一帧就是一块内存，画完直接查像素。所以"圆圈到底
 * 落在哪个像素上、点了区域外的点在画面里会不会冒出来"都能钉死——这些恰恰是最
 * 容易写错又最难看出来的地方（画面里多个圆、少个圆、位置差半块屏都不会报错）。
 *
 * 鼠标钩子那一层（`WpsRecMouseHook`）不在这里测：它要真的全局点击才会被触发，
 * 而 `start`/`stop` 之外没有任何可注入的口子。它剩下的逻辑只有"按下 → 记一次"，
 * 已在 `WpsRecClickHotspot`/渲染器两侧的用例里覆盖。
 */

#include "capture/wpsrecclickhighlight.h"
#include "capture/wpsrecscreengrabber.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace {

using wpsrec::capture::WpsRecClickHighlightRenderer;
using wpsrec::capture::WpsRecClickHighlightStyle;
using wpsrec::capture::WpsRecClickHotspot;
using wpsrec::capture::WpsRecClickMark;
using wpsrec::capture::WpsRecGrabRegion;

/** @brief 一帧 BGRA：底色固定，便于分辨"画过"与"没画过"。 */
struct Frame {
    static constexpr int kWidth = 64;
    static constexpr int kHeight = 48;
    static constexpr std::uint8_t kBackground = 40;

    Frame() : pixels(static_cast<std::size_t>(kWidth) * 4U * kHeight, kBackground) {}

    [[nodiscard]] const std::uint8_t* at(int x, int y) const
    {
        return pixels.data() + (static_cast<std::ptrdiff_t>(y) * kWidth + x) * 4;
    }

    std::vector<std::uint8_t> pixels;
};

/** @brief 一个与帧完全重合的区域。 */
WpsRecGrabRegion regionFor(const Frame&)
{
    WpsRecGrabRegion region;
    region.x = 0;
    region.y = 0;
    region.width = Frame::kWidth;
    region.height = Frame::kHeight;
    return region;
}

/** @brief 默认样式：半径够小，正好落在 64×48 的帧里。 */
WpsRecClickHighlightStyle styleForTest()
{
    WpsRecClickHighlightStyle style;
    style.enabled = true;
    style.radiusPx = 10;
    style.durationMs = 500;
    style.red = 255;
    style.green = 0;
    style.blue = 0;
    return style;
}

TEST(WpsRecClickHighlight, AlphaFadesFromOpaqueToInvisible)
{
    // 刚点下去是全不透明，过一半时间剩一半，到期为 0。写反了就是"点下去没影、之后才冒出来"。
    EXPECT_DOUBLE_EQ(WpsRecClickHighlightRenderer::alphaAt(0, 500), 1.0);
    EXPECT_DOUBLE_EQ(WpsRecClickHighlightRenderer::alphaAt(250, 500), 0.5);
    EXPECT_DOUBLE_EQ(WpsRecClickHighlightRenderer::alphaAt(500, 500), 0.0);
    EXPECT_DOUBLE_EQ(WpsRecClickHighlightRenderer::alphaAt(900, 500), 0.0) << "过期之后不应复活";
    EXPECT_DOUBLE_EQ(WpsRecClickHighlightRenderer::alphaAt(-5, 500), 0.0) << "负的年龄按无效处理";
}

TEST(WpsRecClickHighlight, RadiusShrinksWithAge)
{
    const int fresh = WpsRecClickHighlightRenderer::radiusAt(0, 500, 20);
    const int middle = WpsRecClickHighlightRenderer::radiusAt(250, 500, 20);
    EXPECT_EQ(fresh, 20) << "刚点下去是完整半径";
    EXPECT_LT(middle, fresh) << "要边缩边淡，否则挨着的两个点会糊成一片";
    EXPECT_GE(middle, 1);
    EXPECT_EQ(WpsRecClickHighlightRenderer::radiusAt(500, 500, 20), 0) << "到期就不该再画";
}

TEST(WpsRecClickHighlight, RingIsPaintedInBgraOrder)
{
    Frame frame;
    WpsRecGrabRegion region = regionFor(frame);
    const auto style = styleForTest();

    std::vector<WpsRecClickMark> marks{{30, 24, 0}};
    ASSERT_TRUE(WpsRecClickHighlightRenderer::draw(style, marks, 0, region, frame.pixels.data(),
                                                   Frame::kWidth * 4, Frame::kWidth, Frame::kHeight)
                    .ok());

    // 环分三段：外侧黑、中间红、内侧白。半径 10 时环厚 3.5，三段各约 1.17 像素。
    const auto* outerEdge = frame.at(30 + 9, 24);
    EXPECT_EQ(outerEdge[0], 0) << "外侧黑边：浅色背景上的对比";
    EXPECT_EQ(outerEdge[1], 0);
    EXPECT_EQ(outerEdge[2], 0);

    const auto* middle = frame.at(30 + 8, 24);
    EXPECT_GT(middle[2], Frame::kBackground) << "中间保留配置色（红），BGRA 第三个字节是红";
    EXPECT_LT(middle[0], Frame::kBackground) << "蓝色分量应该被压向 0";

    const auto* innerEdge = frame.at(30 + 7, 24);
    EXPECT_EQ(innerEdge[0], 255) << "内侧白边：深色背景上的对比";
    EXPECT_EQ(innerEdge[1], 255);
    EXPECT_EQ(innerEdge[2], 255);

    // 圆心本身不画（画的是环不是实心圆），否则会糊住被点的那个控件。
    const auto* center = frame.at(30, 24);
    EXPECT_EQ(center[2], Frame::kBackground) << "圆心不该被涂";

    // alpha 通道保持原样：写成 0 会让预览里出现一个个黑洞。
    EXPECT_EQ(outerEdge[3], Frame::kBackground);
}

TEST(WpsRecClickHighlight, RingHasBlackAndWhiteBandsOnLightAndDarkScenes)
{
    // 纯色光圈在白底或黑底上会消失。黑/白包边保证两种极端背景下都至少有一侧可见。
    for (const std::uint8_t background : {std::uint8_t{20}, std::uint8_t{235}}) {
        Frame frame;
        std::fill(frame.pixels.begin(), frame.pixels.end(), background);

        auto style = styleForTest();
        style.radiusPx = 20;
        std::vector<WpsRecClickMark> marks{{32, 24, 0}};
        ASSERT_TRUE(WpsRecClickHighlightRenderer::draw(style, marks, 0, regionFor(frame),
                                                       frame.pixels.data(), Frame::kWidth * 4,
                                                       Frame::kWidth, Frame::kHeight)
                        .ok());

        int darkest = 255;
        int brightest = 0;
        for (int y = 24 - 21; y <= 24 + 21; ++y) {
            for (int x = 32 - 21; x <= 32 + 21; ++x) {
                const int red = frame.at(x, y)[2];
                darkest = std::min(darkest, red);
                brightest = std::max(brightest, red);
            }
        }
        EXPECT_LT(darkest, 40) << "背景 " << int(background) << " 上应有黑边";
        EXPECT_GT(brightest, 220) << "背景 " << int(background) << " 上应有白边";
    }
}

TEST(WpsRecClickHighlight, AlphaChannelIsUntouched)
{
    Frame frame;
    WpsRecGrabRegion region = regionFor(frame);
    auto style = styleForTest();
    std::vector<WpsRecClickMark> marks{{20, 20, 0}};
    ASSERT_TRUE(WpsRecClickHighlightRenderer::draw(style, marks, 0, region, frame.pixels.data(),
                                                   Frame::kWidth * 4, Frame::kWidth, Frame::kHeight)
                    .ok());

    for (int index = 0; index < Frame::kWidth * Frame::kHeight; ++index) {
        ASSERT_EQ(frame.pixels[static_cast<std::size_t>(index) * 4U + 3U], Frame::kBackground)
            << "第 " << index << " 个像素的 alpha 被改了";
    }
}

TEST(WpsRecClickHighlight, ClickOutsideTheRegionIsSkipped)
{
    Frame frame;
    WpsRecGrabRegion region = regionFor(frame);
    region.x = 100; // 帧是从 (100,0) 起的一块，点在 (0,24) 就落在画面外
    region.y = 0;
    const auto style = styleForTest();

    std::vector<WpsRecClickMark> marks{{0, 24, 0}};
    ASSERT_TRUE(WpsRecClickHighlightRenderer::draw(style, marks, 0, region, frame.pixels.data(),
                                                   Frame::kWidth * 4, Frame::kWidth, Frame::kHeight)
                    .ok());

    for (const std::uint8_t pixel : frame.pixels) {
        ASSERT_EQ(pixel, Frame::kBackground) << "区域外的点击不该在画面里留下任何东西";
    }
}

TEST(WpsRecClickHighlight, PartialRingIsClippedNotWrapped)
{
    // 圆心在左上角外侧一点点：只该画出右下那一段弧，绝不能绕到对面去（下标回绕是这个
    // 画法最容易出的 bug，表现为画面另一头冒出一个圈）。
    Frame frame;
    WpsRecGrabRegion region = regionFor(frame);
    const auto style = styleForTest();

    std::vector<WpsRecClickMark> marks{{-2, -2, 0}};
    ASSERT_TRUE(WpsRecClickHighlightRenderer::draw(style, marks, 0, region, frame.pixels.data(),
                                                   Frame::kWidth * 4, Frame::kWidth, Frame::kHeight)
                    .ok());

    const auto* nearCorner = frame.at(4, 4);
    EXPECT_GT(nearCorner[2], Frame::kBackground) << "靠近左上角的弧应该被画出来";

    const auto* farCorner = frame.at(Frame::kWidth - 1, Frame::kHeight - 1);
    EXPECT_EQ(farCorner[2], Frame::kBackground) << "右下角不该出现回绕出来的圈";
}

TEST(WpsRecClickHighlight, ExpiredMarksLeaveNoTrace)
{
    Frame frame;
    WpsRecGrabRegion region = regionFor(frame);
    const auto style = styleForTest();

    std::vector<WpsRecClickMark> marks{{30, 24, 0}};
    ASSERT_TRUE(WpsRecClickHighlightRenderer::draw(style, marks, 5000, region, frame.pixels.data(),
                                                   Frame::kWidth * 4, Frame::kWidth, Frame::kHeight)
                    .ok());

    for (const std::uint8_t pixel : frame.pixels) {
        ASSERT_EQ(pixel, Frame::kBackground);
    }
}

TEST(WpsRecClickHighlight, DisabledStyleDrawsNothing)
{
    Frame frame;
    WpsRecGrabRegion region = regionFor(frame);
    auto style = styleForTest();
    style.enabled = false;

    std::vector<WpsRecClickMark> marks{{30, 24, 0}};
    ASSERT_TRUE(WpsRecClickHighlightRenderer::draw(style, marks, 0, region, frame.pixels.data(),
                                                   Frame::kWidth * 4, Frame::kWidth, Frame::kHeight)
                    .ok());

    for (const std::uint8_t pixel : frame.pixels) {
        ASSERT_EQ(pixel, Frame::kBackground);
    }
}

TEST(WpsRecClickHighlight, InvalidArgumentsAreRejected)
{
    Frame frame;
    WpsRecGrabRegion region = regionFor(frame);
    auto style = styleForTest();
    style.radiusPx = 0;
    std::vector<WpsRecClickMark> marks{{30, 24, 0}};

    EXPECT_FALSE(WpsRecClickHighlightRenderer::draw(style, marks, 0, region, frame.pixels.data(),
                                                    Frame::kWidth * 4, Frame::kWidth, Frame::kHeight)
                     .ok())
        << "半径 0 是配置错误，应该报出来而不是静默不画";

    style = styleForTest();
    EXPECT_FALSE(WpsRecClickHighlightRenderer::draw(style, marks, 0, region, nullptr,
                                                    Frame::kWidth * 4, Frame::kWidth, Frame::kHeight)
                     .ok());
    EXPECT_FALSE(WpsRecClickHighlightRenderer::draw(style, marks, 0, region, frame.pixels.data(),
                                                    Frame::kWidth * 4 - 1, Frame::kWidth,
                                                    Frame::kHeight)
                     .ok())
        << "行跨度小于 width*4 会把行与行压在一起，必须拒绝";
}

TEST(WpsRecClickHotspot, KeepsOnlyTheNewestMarks)
{
    WpsRecClickHotspot hotspot;
    for (std::size_t index = 0; index < WpsRecClickHotspot::kCapacity + 3; ++index) {
        hotspot.noteClick(WpsRecClickMark{static_cast<std::int32_t>(index), 0,
                                          static_cast<std::int64_t>(index)});
    }

    const auto marks = hotspot.snapshot();
    ASSERT_EQ(marks.size(), WpsRecClickHotspot::kCapacity) << "容量固定，满了两边都会出事";
    EXPECT_EQ(marks.front().x, 3) << "满了要丢最旧的，留着最新的";
    EXPECT_EQ(marks.back().x, static_cast<std::int32_t>(WpsRecClickHotspot::kCapacity + 2));
}

TEST(WpsRecClickHotspot, PruneDropsOldMarksOnly)
{
    WpsRecClickHotspot hotspot;
    hotspot.noteClick(WpsRecClickMark{1, 1, 100});
    hotspot.noteClick(WpsRecClickMark{2, 2, 900});

    hotspot.prune(500);

    const auto marks = hotspot.snapshot();
    ASSERT_EQ(marks.size(), 1U);
    EXPECT_EQ(marks.front().x, 2);

    hotspot.clear();
    EXPECT_EQ(hotspot.size(), 0U);
}

} // namespace
