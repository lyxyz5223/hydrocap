/**
 * @file testguitaskbar.cpp
 * @brief 悬浮条工作区避让的纯布局测试。
 */

#include "gui/hydrocaptaskbar.h"

#include <gtest/gtest.h>

namespace hydrocap::gui {
namespace {

TEST(TaskbarPlacement, CentersInsideTheAvailableArea)
{
    const QRect target(0, 0, 1920, 1080);
    const QRect available(0, 0, 1920, 1040);
    const QRect bar = placeFloatingBar(target, QSize(300, 52), available, {});

    EXPECT_EQ(bar.size(), QSize(300, 52));
    EXPECT_EQ(bar.center().x(), target.center().x());
    EXPECT_GE(bar.top(), available.top());
    EXPECT_LE(bar.bottom(), available.bottom());
}

TEST(TaskbarPlacement, MovesAboveABottomTaskbar)
{
    const QRect target(100, 860, 800, 220);
    const QRect available(0, 0, 1920, 1040);
    HydrocapTaskbarInfo taskbar;
    taskbar.valid = true;
    taskbar.edge = HydrocapTaskbarEdge::Bottom;
    taskbar.rect = QRect(0, 1040, 1920, 40);
    taskbar.thickness = 40;

    const QRect bar = placeFloatingBar(target, QSize(300, 52), available, taskbar);

    EXPECT_LE(bar.bottom(), taskbar.rect.top() - 1);
    EXPECT_GE(bar.top(), available.top());
}

TEST(TaskbarPlacement, ReservesRoomForAnAutoHiddenBottomTaskbar)
{
    const QRect target(0, 0, 1920, 1080);
    const QRect available(0, 0, 1920, 1080);
    HydrocapTaskbarInfo taskbar;
    taskbar.valid = true;
    taskbar.edge = HydrocapTaskbarEdge::Bottom;
    taskbar.autoHide = true;
    taskbar.rect = QRect(0, 1078, 1920, 2);
    taskbar.thickness = 48;

    const QRect bar = placeFloatingBar(target, QSize(300, 52), available, taskbar);

    EXPECT_LE(bar.bottom(), 1080 - 48 - 8);
}

TEST(TaskbarPlacement, NeverOverlapsATopTaskbar)
{
    const QRect target(0, 0, 1920, 1080);
    const QRect available(0, 40, 1920, 1040);
    HydrocapTaskbarInfo taskbar;
    taskbar.valid = true;
    taskbar.edge = HydrocapTaskbarEdge::Top;
    taskbar.rect = QRect(0, 0, 1920, 40);
    taskbar.thickness = 40;

    const QRect bar = placeFloatingBar(target, QSize(300, 52), available, taskbar);

    EXPECT_GE(bar.top(), 40);
}

TEST(TaskbarPlacement, NeverOverlapsALeftTaskbar)
{
    const QRect target(0, 0, 1920, 1080);
    const QRect available(40, 0, 1880, 1080);
    HydrocapTaskbarInfo taskbar;
    taskbar.valid = true;
    taskbar.edge = HydrocapTaskbarEdge::Left;
    taskbar.rect = QRect(0, 0, 40, 1080);
    taskbar.thickness = 40;

    const QRect bar = placeFloatingBar(target, QSize(300, 52), available, taskbar);

    EXPECT_GE(bar.left(), 40);
}

TEST(TaskbarPlacement, ReservesRoomForAnAutoHiddenTopTaskbar)
{
    const QRect target(0, 0, 1920, 1080);
    const QRect available(0, 0, 1920, 1080);
    HydrocapTaskbarInfo taskbar;
    taskbar.valid = true;
    taskbar.edge = HydrocapTaskbarEdge::Top;
    taskbar.autoHide = true;
    taskbar.rect = QRect(0, 0, 1920, 2);
    taskbar.thickness = 48;

    const QRect bar = placeFloatingBar(target, QSize(300, 52), available, taskbar);

    EXPECT_GE(bar.top(), 48 + 8);
}

TEST(TaskbarPlacement, EmptyBarSizeProducesAnEmptyRect)
{
    EXPECT_TRUE(placeFloatingBar(QRect(0, 0, 100, 100), QSize(), QRect(0, 0, 100, 100), {})
                    .isNull());
}

TEST(TaskbarPlacement, DraggingClampsTheBarInsideTheWorkArea)
{
    const QRect available(0, 0, 1920, 1040);
    // 用户把悬浮条拖到屏幕右下角，甚至拖进任务栏区域。
    const QRect clamped = clampFloatingBar(QRect(1800, 1030, 300, 52), available, {});

    EXPECT_EQ(clamped.size(), QSize(300, 52));
    EXPECT_EQ(clamped.right(), available.right());
    EXPECT_EQ(clamped.bottom(), available.bottom());
}

TEST(TaskbarPlacement, DraggingKeepsRoomForAnAutoHiddenTaskbar)
{
    const QRect available(0, 0, 1920, 1080);
    HydrocapTaskbarInfo taskbar;
    taskbar.valid = true;
    taskbar.edge = HydrocapTaskbarEdge::Bottom;
    taskbar.autoHide = true;
    taskbar.rect = QRect(0, 1078, 1920, 2);
    taskbar.thickness = 48;

    const QRect clamped = clampFloatingBar(QRect(0, 1070, 300, 52), available, taskbar);

    EXPECT_LE(clamped.bottom(), 1080 - 48 - 8);
}

TEST(TaskbarPlacement, DraggingCannotMoveTheBarOffTheLeftEdge)
{
    const QRect available(0, 0, 1920, 1040);
    const QRect clamped = clampFloatingBar(QRect(-500, -20, 300, 52), available, {});

    EXPECT_EQ(clamped.topLeft(), available.topLeft());
}

} // namespace
} // namespace hydrocap::gui
