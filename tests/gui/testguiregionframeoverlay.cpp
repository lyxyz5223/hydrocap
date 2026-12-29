/**
 * @file testguiregionframeoverlay.cpp
 * @brief 录制范围提示框：位置、窗口性质与空目标的收起行为。
 */

#include "gui/hydrocapregionframeoverlay.h"

#include <QApplication>
#include <QScopeGuard>
#include <gtest/gtest.h>

using hydrocap::gui::HydrocapRegionFrameOverlay;

TEST(RegionFrameOverlay, CoversTheWholeTargetWithTheSharedPickerFrame)
{
    const auto original = QApplication::palette();
    const auto restore = qScopeGuard([&] { QApplication::setPalette(original); });
    auto palette = original;
    const QColor accent(111, 59, 184);
    palette.setColor(QPalette::Active, QPalette::Highlight, accent);
    QApplication::setPalette(palette);
    HydrocapRegionFrameOverlay overlay;
    const QRect target(100, 120, 400, 300);

    overlay.showFor(target);
    QCoreApplication::processEvents();

    EXPECT_TRUE(overlay.isVisible());
    EXPECT_EQ(overlay.targetRect(), target);
    EXPECT_EQ(overlay.frameBounds(), target)
        << "四条细边框窗口应正好围住录制范围";
    EXPECT_LT(overlay.geometry().height(), target.height())
        << "提示框拆成细边框条，不再移动整个目标大小的透明窗口";
    EXPECT_EQ(overlay.frameColor(), accent);
    EXPECT_EQ(overlay.objectName(), QStringLiteral("regionFrameOverlay"));
    EXPECT_TRUE(overlay.testAttribute(Qt::WA_TransparentForMouseEvents));
    EXPECT_TRUE(overlay.testAttribute(Qt::WA_ShowWithoutActivating));
    EXPECT_TRUE(overlay.testAttribute(Qt::WA_TranslucentBackground));
    EXPECT_TRUE((overlay.windowFlags() & Qt::WindowTransparentForInput) != 0);
    // 窗口自带的标志：无边框置顶工具窗，不抢焦点。
    EXPECT_TRUE((overlay.windowFlags() & Qt::FramelessWindowHint) != 0);
    EXPECT_TRUE((overlay.windowFlags() & Qt::WindowStaysOnTopHint) != 0);
    EXPECT_EQ(overlay.parentWidget(), nullptr);
}

TEST(RegionFrameOverlay, HidesForEmptyTargetAndClearsTheRememberedTarget)
{
    HydrocapRegionFrameOverlay overlay;
    overlay.showFor(QRect(10, 20, 300, 200));
    QCoreApplication::processEvents();
    ASSERT_TRUE(overlay.isVisible());

    overlay.showFor(QRect());
    EXPECT_FALSE(overlay.isVisible());
    EXPECT_TRUE(overlay.targetRect().isEmpty());

    overlay.showFor(QRect(30, 40, 200, 150));
    QCoreApplication::processEvents();
    EXPECT_TRUE(overlay.isVisible());
    overlay.hideFrame();
    EXPECT_FALSE(overlay.isVisible());
    EXPECT_TRUE(overlay.targetRect().isEmpty());
}

TEST(RegionFrameOverlay, HighBandOptionKeepsAllFourEdgesTogether)
{
    HydrocapRegionFrameOverlay overlay;
    const QRect target(80, 90, 520, 340);
    overlay.setHighBandEnabled(true);
    overlay.showFor(target);
    QCoreApplication::processEvents();

    EXPECT_TRUE(overlay.isVisible());
    EXPECT_EQ(overlay.frameBounds(), target);
    const auto edgeNames = {QStringLiteral("regionFrameOverlayBottom"),
                            QStringLiteral("regionFrameOverlayLeft"),
                            QStringLiteral("regionFrameOverlayRight")};
    for (const QString& name : edgeNames) {
        auto* edge = overlay.findChild<QWidget*>(name);
        ASSERT_NE(edge, nullptr);
        EXPECT_TRUE(edge->isVisible());
    }

    overlay.setHighBandEnabled(false);
    QCoreApplication::processEvents();
    EXPECT_TRUE(overlay.isVisible());
    EXPECT_EQ(overlay.frameBounds(), target);

    overlay.hideFrame();
    overlay.setHighBandEnabled(true);
    overlay.showFor(target);
    QCoreApplication::processEvents();
    EXPECT_TRUE(overlay.isVisible());
    EXPECT_EQ(overlay.frameBounds(), target);
}
