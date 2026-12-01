#include "gui/wpsrecsettingsdialog.h"

#include "runtime/wpsrecruntime.h"

#include <gtest/gtest.h>

#include <QComboBox>
#include <QSpinBox>

namespace wpsrec::gui {
namespace {

TEST(WpsRecSettingsDialogTest, LoadsEveryFieldIntoTheControls)
{
    runtime::WpsRecRuntime runtime; // 设备枚举为空也能构造：下拉里只剩"系统默认"。
    WpsRecRecordingSettings initial;
    initial.frameRate = 60;
    initial.resolutionWidth = 1920;
    initial.resolutionHeight = 1080;
    initial.quality = 0;
    initial.bitrateKbps = 9000;
    initial.countdownSeconds = 5;
    initial.countdownBackground = QColor(90, 40, 70);
    initial.container = QStringLiteral("mkv");
    initial.minimizeMode = WpsRecMinimizeMode::Taskbar;
    initial.drawCursor = false;
    initial.encoderPreference = port::WpsRecEncoderPreference::Hardware;

    WpsRecSettingsDialog dialog(runtime, initial);
    const WpsRecRecordingSettings loaded = dialog.settings();

    EXPECT_EQ(loaded.frameRate, 60);
    EXPECT_EQ(loaded.resolutionWidth, 1920);
    EXPECT_EQ(loaded.resolutionHeight, 1080);
    EXPECT_EQ(loaded.quality, 0);
    EXPECT_EQ(loaded.bitrateKbps, 9000);
    EXPECT_EQ(loaded.countdownSeconds, 5);
    EXPECT_EQ(loaded.countdownBackground, QColor(90, 40, 70));
    EXPECT_EQ(loaded.container, QStringLiteral("mkv"));
    EXPECT_EQ(loaded.minimizeMode, WpsRecMinimizeMode::Taskbar);
    EXPECT_FALSE(loaded.drawCursor);
    EXPECT_EQ(loaded.encoderPreference, port::WpsRecEncoderPreference::Hardware);
}

TEST(WpsRecSettingsDialogTest, EditsAreCollectedBack)
{
    runtime::WpsRecRuntime runtime;
    WpsRecRecordingSettings initial;
    WpsRecSettingsDialog dialog(runtime, initial);

    auto* fps = dialog.findChild<QComboBox*>(QStringLiteral("settingsFpsCombo"));
    auto* minimize = dialog.findChild<QComboBox*>(QStringLiteral("settingsMinimizeCombo"));
    auto* volume = dialog.findChild<QSpinBox*>(QStringLiteral("settingsClickRadiusSpin"));
    ASSERT_NE(fps, nullptr);
    ASSERT_NE(minimize, nullptr);
    ASSERT_NE(volume, nullptr);

    fps->setCurrentIndex(fps->findData(60));
    minimize->setCurrentIndex(minimize->findData(static_cast<int>(WpsRecMinimizeMode::None)));
    volume->setValue(80);

    const WpsRecRecordingSettings edited = dialog.settings();
    EXPECT_EQ(edited.frameRate, 60);
    EXPECT_EQ(edited.minimizeMode, WpsRecMinimizeMode::None);
    EXPECT_EQ(edited.clickHighlightRadius, 80);
}

} // namespace
} // namespace wpsrec::gui
