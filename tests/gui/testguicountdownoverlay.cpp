#include "gui/hydrocapcountdownoverlay.h"

#include <QGuiApplication>
#include <QColor>
#include <QScreen>

#include <gtest/gtest.h>

namespace hydrocap::gui {
namespace {

TEST(HydrocapCountdownOverlayTest, ShowsTheRequestedSecondsAndTargetThenHides)
{
    HydrocapCountdownOverlay overlay;
    const QRect target(100, 80, 640, 480);
    overlay.start(target, 5);

    EXPECT_EQ(overlay.seconds(), 5);
    EXPECT_EQ(overlay.targetRect(), target);
    EXPECT_TRUE(overlay.isVisible());

    overlay.setSeconds(3);
    EXPECT_EQ(overlay.seconds(), 3);

    overlay.finish();
    EXPECT_EQ(overlay.seconds(), 0);
    EXPECT_FALSE(overlay.isVisible());
}

TEST(HydrocapCountdownOverlayTest, FollowsTheTargetRectWhileVisible)
{
    HydrocapCountdownOverlay overlay;
    const QRect area = QGuiApplication::primaryScreen()->availableGeometry();
    const QRect first = area.adjusted(60, 60, -60, -60);
    overlay.start(first, 5);
    const QPoint before = overlay.pos();

    // 窗口被拖动 / 区域重新框选：只换目标矩形，不重新数秒。
    const QRect second = first.translated(24, 18);
    overlay.setTargetRect(second);

    EXPECT_EQ(overlay.seconds(), 5);
    EXPECT_EQ(overlay.targetRect(), second);
    EXPECT_NE(overlay.pos(), before);
    EXPECT_EQ(overlay.geometry().center(), second.center());
}

TEST(HydrocapCountdownOverlayTest, BackgroundColorCanBeChanged)
{
    HydrocapCountdownOverlay overlay;
    overlay.setBackgroundColor(QColor(90, 40, 70));
    EXPECT_EQ(overlay.backgroundColor(), QColor(90, 40, 70));

    overlay.setBackgroundColor(QColor());
    EXPECT_EQ(overlay.backgroundColor(), QColor(90, 40, 70)) << "无效颜色不该把背景擦掉";
}

TEST(HydrocapCountdownOverlayTest, ZeroSecondsDoesNotShow)
{
    HydrocapCountdownOverlay overlay;
    overlay.start(QRect(0, 0, 100, 100), 0);
    EXPECT_EQ(overlay.seconds(), 0);
    EXPECT_FALSE(overlay.isVisible());
}

} // namespace
} // namespace hydrocap::gui
