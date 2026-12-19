/**
 * @file testguiscreengeometry.cpp
 * @brief 逻辑坐标 → 物理像素的换算。
 *
 * 这段数学只在"框选区域"时用到，但它错了的表现是"录出来的画面偏了一块"，而不是报错，
 * 所以用构造出来的映射表把它钉住：单屏 100%、150% 缩放、负原点的第二块屏、跨屏选择、
 * 奇偶取整，各一条。
 *
 * 只用 QRect，不需要 QApplication。
 */

#include "gui/hydrocapscreengeometry.h"

#include <QGuiApplication>
#include <QRect>
#include <QScreen>
#include <QVector>

#include <gtest/gtest.h>

namespace {

using hydrocap::gui::logicalToPhysical;
using hydrocap::gui::HydrocapScreenMap;

/**
 * @brief 一块 1920×1080、100% 缩放的屏。
 * @return 逻辑与物理相同的映射。
 */
HydrocapScreenMap identityScreen()
{
    HydrocapScreenMap map;
    map.logical = QRect(0, 0, 1920, 1080);
    map.physical = QRect(0, 0, 1920, 1080);
    return map;
}

// ── 单屏 ────────────────────────────────────────────────────────────

TEST(HydrocapGuiScreenGeometry, IdentityWhenThereIsNoScaling)
{
    const QVector<HydrocapScreenMap> maps{identityScreen()};

    EXPECT_EQ(logicalToPhysical(QRect(100, 50, 640, 480), maps), QRect(100, 50, 640, 480));
}

TEST(HydrocapGuiScreenGeometry, ScalesByTheScreenRatio)
{
    // 逻辑 1280×720、物理 1920×1080 = 150%。
    HydrocapScreenMap map;
    map.logical = QRect(0, 0, 1280, 720);
    map.physical = QRect(0, 0, 1920, 1080);

    const QVector<HydrocapScreenMap> maps{map};

    EXPECT_EQ(logicalToPhysical(QRect(100, 100, 200, 100), maps), QRect(150, 150, 300, 150));
}

TEST(HydrocapGuiScreenGeometry, UsesThePhysicalOriginOfTheScreen)
{
    // 第二块屏：逻辑与物理都在主屏右边，但缩放不同。
    HydrocapScreenMap primary;
    primary.logical = QRect(0, 0, 1920, 1080);
    primary.physical = QRect(0, 0, 1920, 1080);

    HydrocapScreenMap secondary;
    secondary.logical = QRect(1920, 0, 1280, 720);
    secondary.physical = QRect(1920, 0, 1920, 1080);

    const QVector<HydrocapScreenMap> maps{primary, secondary};

    // 逻辑 (2020,100) 在第二块屏上：相对该屏 100 逻辑像素 → 150 物理像素。
    EXPECT_EQ(logicalToPhysical(QRect(2020, 100, 200, 100), maps),
              QRect(2070, 150, 300, 150));
}

TEST(HydrocapGuiScreenGeometry, HandlesNegativeVirtualDesktopOrigins)
{
    // 副屏放在主屏左边时，虚拟桌面原点是负的——采集层就是按这套坐标 BitBlt。
    HydrocapScreenMap left;
    left.logical = QRect(-1920, 0, 1920, 1080);
    left.physical = QRect(-1920, 0, 1920, 1080);

    HydrocapScreenMap primary;
    primary.logical = QRect(0, 0, 1920, 1080);
    primary.physical = QRect(0, 0, 1920, 1080);

    const QVector<HydrocapScreenMap> maps{left, primary};

    EXPECT_EQ(logicalToPhysical(QRect(-1800, 100, 400, 300), maps), QRect(-1800, 100, 400, 300));
}

// ── 边界 ────────────────────────────────────────────────────────────

TEST(HydrocapGuiScreenGeometry, RejectsEmptyOrForeignSelections)
{
    const QVector<HydrocapScreenMap> maps{identityScreen()};

    EXPECT_TRUE(logicalToPhysical(QRect(), maps).isEmpty());
    // 完全落在所有屏之外（比如拖到了不存在的第三块屏）
    EXPECT_TRUE(logicalToPhysical(QRect(5000, 5000, 100, 100), maps).isEmpty());
    EXPECT_TRUE(logicalToPhysical(QRect(10, 10, 100, 100), QVector<HydrocapScreenMap>{}).isEmpty());
}

TEST(HydrocapGuiScreenGeometry, RoundsDownToEvenSize)
{
    const QVector<HydrocapScreenMap> maps{identityScreen()};

    // 编码器要偶数尺寸；向下取偶而不是四舍五入，免得进位越出屏外。
    EXPECT_EQ(logicalToPhysical(QRect(10, 10, 641, 481), maps), QRect(10, 10, 640, 480));
    // 1 像素高取偶后是 0——退化的区域直接判失败，不返回一个高度为 0 的矩形让调用方去猜。
    EXPECT_TRUE(logicalToPhysical(QRect(10, 10, 641, 1), maps).isEmpty());
}

TEST(HydrocapGuiScreenGeometry, ClampsSelectionToTheHostScreen)
{
    const QVector<HydrocapScreenMap> maps{identityScreen()};

    // 起点在屏内、右边界超出：裁到 1920-1900 = 20（偶数），高度也裁到屏底。
    const QRect physical = logicalToPhysical(QRect(1900, 1000, 400, 400), maps);

    EXPECT_EQ(physical, QRect(1900, 1000, 20, 80));
}

// ── 真机：Win32 的物理矩形要与 Qt 的逻辑几何 + 缩放比对得上 ──────────
//
// 上面前几条用的是构造出来的映射表，测的是算式。这一条测的是"映射表本身对不对"：
// 名字匹配错了（绑到别的显示器）、或者缩放比取错，这里都会露出来。
TEST(HydrocapGuiScreenGeometry, Win32RectsAgreeWithQtScaling)
{
    const auto screens = QGuiApplication::screens();
    if (screens.isEmpty()) {
        GTEST_SKIP() << "没有屏幕（无头环境）";
    }

    const QVector<HydrocapScreenMap> maps = hydrocap::gui::screenMaps();
    ASSERT_EQ(maps.size(), screens.size());

    for (int index = 0; index < maps.size(); ++index) {
        const qreal ratio = screens.at(index)->devicePixelRatio();
        EXPECT_NEAR(static_cast<double>(maps.at(index).physical.width()),
                    static_cast<double>(maps.at(index).logical.width()) * ratio, 2.0)
            << "屏幕 " << index << " 的物理宽度与逻辑宽度×缩放对不上";
        EXPECT_NEAR(static_cast<double>(maps.at(index).physical.height()),
                    static_cast<double>(maps.at(index).logical.height()) * ratio, 2.0)
            << "屏幕 " << index << " 的物理高度与逻辑高度×缩放对不上";
    }
}

} // namespace
