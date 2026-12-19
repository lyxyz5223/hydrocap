#include "gui/hydrocapresolutionrow.h"

#include <gtest/gtest.h>

#include <QComboBox>
#include <QSpinBox>

namespace hydrocap::gui {
namespace {

TEST(HydrocapResolutionRowTest, OriginalPresetMapsToZero)
{
    HydrocapResolutionRow row;
    row.setResolution(0, 0);
    EXPECT_EQ(row.resolutionWidth(), 0);
    EXPECT_EQ(row.resolutionHeight(), 0);
}

TEST(HydrocapResolutionRowTest, PresetAndCustomBothRoundTrip)
{
    HydrocapResolutionRow row;

    row.setResolution(1920, 1080);
    EXPECT_EQ(row.resolutionWidth(), 1920);
    EXPECT_EQ(row.resolutionHeight(), 1080);

    // 不在预设里的尺寸走"自定义"，不能被悄悄换成最近的预设。
    row.setResolution(1600, 900);
    EXPECT_EQ(row.resolutionWidth(), 1600);
    EXPECT_EQ(row.resolutionHeight(), 900);

    auto* combo = row.findChild<QComboBox*>(QStringLiteral("resolutionCombo"));
    auto* width = row.findChild<QSpinBox*>(QStringLiteral("resolutionWidthSpin"));
    auto* height = row.findChild<QSpinBox*>(QStringLiteral("resolutionHeightSpin"));
    ASSERT_NE(combo, nullptr);
    ASSERT_NE(width, nullptr);
    ASSERT_NE(height, nullptr);

    // 自定义时数字框可用；改成奇数后取值向下取偶（4:2:0 要求）。
    EXPECT_TRUE(width->isEnabled());
    width->setValue(1281);
    height->setValue(721);
    EXPECT_EQ(row.resolutionWidth(), 1280);
    EXPECT_EQ(row.resolutionHeight(), 720);

    // 切回"原始"时数字框禁用、取值归零。
    combo->setCurrentIndex(0);
    EXPECT_FALSE(width->isEnabled());
    EXPECT_EQ(row.resolutionWidth(), 0);
    EXPECT_EQ(row.resolutionHeight(), 0);
}

} // namespace
} // namespace hydrocap::gui
