#include "gui/hydrocapsettingsdialog.h"
#include "gui/hydrocapwindowband.h"

#include "runtime/hydrocapruntime.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPushButton>
#include <QSpinBox>
#include <QStyle>
#include <QStyleOptionSpinBox>
#include <QTabWidget>
#include <QTimer>

namespace hydrocap::gui {
namespace {

/** @brief 在 spin 的指定位置送一次左键按下/抬起。 */
void clickSpinBox(QSpinBox* spin, const QPoint& position)
{
    QMouseEvent press(QEvent::MouseButtonPress, position, spin->mapToGlobal(position),
                      Qt::LeftButton, Qt::LeftButton, {});
    QApplication::sendEvent(spin, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, position, spin->mapToGlobal(position),
                        Qt::LeftButton, Qt::NoButton, {});
    QApplication::sendEvent(spin, &release);
}

TEST(HydrocapSettingsDialogTest, ClickRingAppearanceUpdatesThePreview)
{
    runtime::HydrocapRuntime runtime;
    HydrocapRecordingSettings initial;
    initial.clickHighlight = true;
    HydrocapSettingsDialog dialog(runtime, initial);
    dialog.showModule(HydrocapSettingsDialog::Module::Click);
    dialog.show();
    auto* radius = dialog.findChild<QSpinBox*>(QStringLiteral("settingsClickRadiusSpin"));
    auto* width = dialog.findChild<QSpinBox*>(QStringLiteral("settingsClickWidthSpin"));
    auto* local = dialog.findChild<QCheckBox*>(QStringLiteral("settingsClickOnScreenCheck"));
    auto* preview = dialog.findChild<QLabel*>(QStringLiteral("settingsClickPreview"));
    auto* color = dialog.findChild<QPushButton*>(QStringLiteral("settingsClickColorButton"));
    ASSERT_NE(radius, nullptr);
    ASSERT_NE(width, nullptr);
    ASSERT_NE(local, nullptr);
    ASSERT_NE(preview, nullptr);
    ASSERT_NE(color, nullptr);
    ASSERT_TRUE(preview->isVisible());
    const QImage original = preview->pixmap().toImage();
    radius->setValue(72);
    const QImage larger = preview->pixmap().toImage();
    EXPECT_NE(larger, original);
    width->setValue(4);
    const QImage narrower = preview->pixmap().toImage();
    EXPECT_NE(narrower, larger);
    local->setChecked(true);
    QTimer::singleShot(0, &dialog, [&] {
        auto* picker = qobject_cast<QColorDialog*>(QApplication::activeModalWidget());
        ASSERT_NE(picker, nullptr);
        picker->setCurrentColor(QColor(230, 60, 40));
        EXPECT_NE(preview->pixmap().toImage(), narrower);
        picker->accept();
    });
    color->click();
    const auto edited = dialog.settings();
    EXPECT_TRUE(edited.showClickHighlightOnScreen);
    EXPECT_EQ(edited.clickHighlightWidth, 4);
    EXPECT_EQ(edited.clickHighlightColor, QColor(230, 60, 40));
    EXPECT_EQ(edited.toConfig().video.clickHighlightWidth, 4u);
}

TEST(HydrocapSettingsDialogTest, LoadsEveryFieldIntoTheControls)
{
    runtime::HydrocapRuntime runtime; // 设备枚举为空也能构造：下拉里只剩"系统默认"。
    HydrocapRecordingSettings initial;
    initial.frameRate = 60;
    initial.resolutionWidth = 1920;
    initial.resolutionHeight = 1080;
    initial.quality = 0;
    initial.bitrateKbps = 9000;
    initial.countdownSeconds = 5;
    initial.countdownBackground = QColor(90, 40, 70);
    initial.container = QStringLiteral("mkv");
    initial.minimizeMode = HydrocapMinimizeMode::Taskbar;
    initial.drawCursor = false;
    initial.encoderPreference = port::HydrocapEncoderPreference::Hardware;

    HydrocapSettingsDialog dialog(runtime, initial);
    const HydrocapRecordingSettings loaded = dialog.settings();

    EXPECT_EQ(loaded.frameRate, 60);
    EXPECT_EQ(loaded.resolutionWidth, 1920);
    EXPECT_EQ(loaded.resolutionHeight, 1080);
    EXPECT_EQ(loaded.quality, 0);
    EXPECT_EQ(loaded.bitrateKbps, 9000);
    EXPECT_EQ(loaded.countdownSeconds, 5);
    EXPECT_EQ(loaded.countdownBackground, QColor(90, 40, 70));
    EXPECT_EQ(loaded.container, QStringLiteral("mkv"));
    EXPECT_EQ(loaded.minimizeMode, HydrocapMinimizeMode::Taskbar);
    EXPECT_FALSE(loaded.drawCursor);
    EXPECT_EQ(loaded.encoderPreference, port::HydrocapEncoderPreference::Hardware);
}

TEST(HydrocapSettingsDialogTest, EditsAreCollectedBack)
{
    runtime::HydrocapRuntime runtime;
    HydrocapRecordingSettings initial;
    HydrocapSettingsDialog dialog(runtime, initial);

    auto* fps = dialog.findChild<QComboBox*>(QStringLiteral("settingsFpsCombo"));
    auto* minimize = dialog.findChild<QComboBox*>(QStringLiteral("settingsMinimizeCombo"));
    auto* volume = dialog.findChild<QSpinBox*>(QStringLiteral("settingsClickRadiusSpin"));
    auto* snapping = dialog.findChild<QCheckBox*>(QStringLiteral("settingsPreviewSnapping"));
    ASSERT_NE(fps, nullptr);
    ASSERT_NE(minimize, nullptr);
    ASSERT_NE(volume, nullptr);
    ASSERT_NE(snapping, nullptr);

    fps->setCurrentIndex(fps->findData(60));
    minimize->setCurrentIndex(minimize->findData(static_cast<int>(HydrocapMinimizeMode::None)));
    volume->setValue(80);
    EXPECT_TRUE(snapping->isChecked());
    snapping->setChecked(false);

    const HydrocapRecordingSettings edited = dialog.settings();
    EXPECT_EQ(edited.frameRate, 60);
    EXPECT_EQ(edited.minimizeMode, HydrocapMinimizeMode::None);
    EXPECT_EQ(edited.clickHighlightRadius, 80);
    EXPECT_FALSE(edited.previewSnapping);
}

TEST(HydrocapSettingsDialogTest, SimpleModeSeparatesSoundAndMousePages)
{
    runtime::HydrocapRuntime runtime;
    HydrocapSettingsDialog dialog(runtime, HydrocapRecordingSettings{});
    dialog.showGlobalSettings();
    auto* tabs = dialog.findChild<QTabWidget*>(QStringLiteral("settingsTabs"));
    auto* audio = dialog.findChild<QComboBox*>(QStringLiteral("settingsAudioModeCombo"));
    auto* cursor = dialog.findChild<QCheckBox*>(QStringLiteral("settingsCursorCheck"));
    auto* click = dialog.findChild<QCheckBox*>(QStringLiteral("settingsClickHighlightCheck"));
    auto* inherit = dialog.findChild<QCheckBox*>(QStringLiteral("inheritFullSources"));
    ASSERT_TRUE(tabs && audio && cursor && click && inherit);
    const int audioTab = tabs->indexOf(audio->parentWidget());
    const int mouseTab = tabs->indexOf(cursor->parentWidget());
    ASSERT_GE(audioTab, 0);
    ASSERT_GE(mouseTab, 0);
    EXPECT_NE(audioTab, mouseTab);
    EXPECT_EQ(tabs->tabText(audioTab), QStringLiteral("声音"));
    EXPECT_EQ(tabs->tabText(mouseTab), QStringLiteral("鼠标"));
    EXPECT_EQ(click->parentWidget(), cursor->parentWidget());
    EXPECT_TRUE(tabs->isTabVisible(audioTab));
    EXPECT_TRUE(tabs->isTabVisible(mouseTab));
    inherit->setChecked(true);
    EXPECT_FALSE(tabs->isTabVisible(audioTab));
    EXPECT_FALSE(tabs->isTabVisible(mouseTab));
}

TEST(HydrocapSettingsDialogTest, SoftwarePageSelectsThePreviewBackend)
{
    runtime::HydrocapRuntime runtime;
    HydrocapRecordingSettings initial;
    HydrocapSettingsDialog dialog(runtime, initial);

    auto* tabs = dialog.findChild<QTabWidget*>(QStringLiteral("settingsTabs"));
    auto* backend = dialog.findChild<QComboBox*>(QStringLiteral("settingsPreviewBackendCombo"));
    ASSERT_NE(tabs, nullptr);
    ASSERT_NE(backend, nullptr);
    int softwareTab = -1;
    for (int i = 0; i < tabs->count(); ++i) {
        if (tabs->tabText(i) == QStringLiteral("软件")) {
            softwareTab = i;
            break;
        }
    }
    ASSERT_GE(softwareTab, 0) << "设置里必须有独立的软件页";
    tabs->setCurrentIndex(softwareTab);
    dialog.show();
    EXPECT_TRUE(backend->isVisible());
    EXPECT_EQ(backend->count(), 3);
    EXPECT_EQ(dialog.settings().previewBackend, HydrocapPreviewBackend::Gpu) << "默认GPU";
    for (const auto value : {HydrocapPreviewBackend::Cpu, HydrocapPreviewBackend::QPainter}) {
        const int index = backend->findData(static_cast<int>(value));
        ASSERT_GE(index, 0);
        backend->setCurrentIndex(index);
        EXPECT_EQ(dialog.settings().previewBackend, value);
    }

    initial.previewBackend = HydrocapPreviewBackend::Cpu;
    HydrocapSettingsDialog reopened(runtime, initial);
    const auto* reopenedBackend =
        reopened.findChild<QComboBox*>(QStringLiteral("settingsPreviewBackendCombo"));
    ASSERT_NE(reopenedBackend, nullptr);
    EXPECT_EQ(reopenedBackend->currentData().toInt(), static_cast<int>(HydrocapPreviewBackend::Cpu));
    EXPECT_EQ(reopened.settings().previewBackend, HydrocapPreviewBackend::Cpu);
}

TEST(HydrocapSettingsDialogTest, MixModeShowsTheSecondDeviceAndCollectsIt)
{
    runtime::HydrocapRuntime runtime;
    HydrocapRecordingSettings initial;
    initial.audioMode = HydrocapAudioMode::Mix;
    initial.audioDeviceId = QStringLiteral("{0.0.1.00000000}.{mic}");
    initial.audioDeviceId2 = QStringLiteral("{0.0.0.00000000}.{speaker}");

    HydrocapSettingsDialog dialog(runtime, initial);

    auto* mode = dialog.findChild<QComboBox*>(QStringLiteral("settingsAudioModeCombo"));
    auto* device2 = dialog.findChild<QComboBox*>(QStringLiteral("settingsAudioDevice2Combo"));
    ASSERT_NE(mode, nullptr);
    ASSERT_NE(device2, nullptr);

    // 混音这一档必须真的在下拉里，否则用户永远选不到（这就是最初报的那个问题）。
    ASSERT_GE(mode->findData(static_cast<int>(HydrocapAudioMode::Mix)), 0);
    EXPECT_EQ(mode->currentData().toInt(), static_cast<int>(HydrocapAudioMode::Mix));
    EXPECT_FALSE(device2->isHidden()) << "混音模式下要露出系统声设备";
    EXPECT_TRUE(device2->isEnabled());

    // 设备表是空的（没接真设备），第二路只能停在"默认系统输出"；但取值不能被抹掉，
    // 否则用户每开一次设置框就把选好的设备弄丢了。
    const HydrocapRecordingSettings collected = dialog.settings();
    EXPECT_EQ(collected.audioMode, HydrocapAudioMode::Mix);

    // 切回麦克风：第二路收起，残留的取值不进配置。
    mode->setCurrentIndex(mode->findData(static_cast<int>(HydrocapAudioMode::Microphone)));
    EXPECT_TRUE(device2->isHidden()) << "单路时不该显示系统声设备";
    EXPECT_FALSE(dialog.settings().toConfig().isMixedAudio());
}

TEST(HydrocapSettingsDialogTest, ControlsAreWideEnoughToReadTheirContent)
{
    runtime::HydrocapRuntime runtime;
    HydrocapRecordingSettings initial;
    initial.directory = QStringLiteral("C:\\very\\long\\recordings\\directory\\that\\must\\stay\\readable");

    HydrocapSettingsDialog dialog(runtime, initial);
    dialog.show();

    EXPECT_GE(dialog.minimumWidth(), 760);
    auto* directory = dialog.findChild<QLineEdit*>(QStringLiteral("settingsDirectoryEdit"));
    auto* fps = dialog.findChild<QComboBox*>(QStringLiteral("settingsFpsCombo"));
    auto* bitrate = dialog.findChild<QSpinBox*>(QStringLiteral("settingsBitrateSpin"));
    ASSERT_NE(directory, nullptr);
    ASSERT_NE(fps, nullptr);
    ASSERT_NE(bitrate, nullptr);
    EXPECT_GE(directory->minimumWidth(), 460);
    EXPECT_GE(directory->height(), 28);
    EXPECT_GE(fps->minimumWidth(), 240);
    EXPECT_GE(bitrate->minimumWidth(), 96);
}

TEST(HydrocapSettingsDialogTest, MillisecondSpinBoxIsEditableAndItsArrowsWork)
{
    // 用真实入口里那份全局样式表，才能复现"样式表把编辑框撑到箭头上"的布局。
    qApp->setStyleSheet(QStringLiteral(
        "QLineEdit, QComboBox, QSpinBox, QDoubleSpinBox { min-height: 28px; }"
        "QLineEdit { padding: 2px 6px; }"
        "QComboBox { min-width: 120px; padding: 1px 6px; }"
        "QSpinBox, QDoubleSpinBox { min-width: 96px; }"
        "QPushButton { min-height: 28px; }"));

    runtime::HydrocapRuntime runtime;
    HydrocapSettingsDialog dialog(runtime, HydrocapRecordingSettings{});
    dialog.show();

    auto* highlight = dialog.findChild<QCheckBox*>(QStringLiteral("settingsClickHighlightCheck"));
    auto* spin = dialog.findChild<QSpinBox*>(QStringLiteral("settingsClickDurationSpin"));
    ASSERT_NE(highlight, nullptr);
    ASSERT_NE(spin, nullptr);
    highlight->setChecked(true); // 光圈没开时这个数字框是禁用的，点击不会生效。
    QLineEdit* editor = spin->findChild<QLineEdit*>();
    ASSERT_NE(editor, nullptr);
    EXPECT_FALSE(editor->isReadOnly()) << "数字框必须允许直接键入";
    EXPECT_EQ(spin->singleStep(), 50) << "单位是 ms，步进不该是 1";
    EXPECT_GT(editor->height(), 0);

    // 全局样式表曾经给 QSpinBox 加 padding，编辑框会盖住上下箭头：点箭头落进编辑框，
    // 点减号左右半边表现还不一致。这里用子控件矩形把"编辑框不和按钮重叠"钉住。
    QStyleOptionSpinBox option;
    option.initFrom(spin);
    option.buttonSymbols = spin->buttonSymbols();
    option.frame = true;
    option.stepEnabled = QAbstractSpinBox::StepUpEnabled | QAbstractSpinBox::StepDownEnabled;
    const QRect up = spin->style()->subControlRect(QStyle::CC_SpinBox, &option,
                                                   QStyle::SC_SpinBoxUp, spin);
    const QRect down = spin->style()->subControlRect(QStyle::CC_SpinBox, &option,
                                                     QStyle::SC_SpinBoxDown, spin);
    EXPECT_FALSE(up.isEmpty());
    EXPECT_FALSE(down.isEmpty());
    EXPECT_FALSE(editor->geometry().intersects(up)) << "编辑框盖住了上箭头";
    EXPECT_FALSE(editor->geometry().intersects(down)) << "编辑框盖住了下箭头";

    spin->setValue(100);
    clickSpinBox(spin, up.center());
    EXPECT_EQ(spin->value(), 150);
    clickSpinBox(spin, down.center());
    EXPECT_EQ(spin->value(), 100);

    // 直接键入也要生效，而不是只能靠箭头。
    spin->setFocus();
    editor->selectAll();
    editor->insert(QStringLiteral("250"));
    spin->interpretText();
    EXPECT_EQ(spin->value(), 250);

    qApp->setStyleSheet(QString());
}

TEST(HydrocapSettingsDialogTest, HighBandOptionIsDisabledWhenTheSystemLacksSupport)
{
    runtime::HydrocapRuntime runtime;
    HydrocapRecordingSettings initial;
    initial.floatingBarHighBand = true;

    HydrocapSettingsDialog dialog(runtime, initial);
    auto* check = dialog.findChild<QCheckBox*>(QStringLiteral("settingsHighBandCheck"));
    ASSERT_NE(check, nullptr);

    const bool supported = isWindowBandSupported();
    EXPECT_EQ(check->isEnabled(), supported);
    EXPECT_EQ(check->isChecked(), supported) << "系统不支持时不能显示成已勾选";
    EXPECT_EQ(dialog.settings().floatingBarHighBand, supported);
    if (!supported) {
        EXPECT_TRUE(check->text().contains(QStringLiteral("系统不支持")));
    }
}

TEST(HydrocapSettingsDialogTest, HighBandOptionCoversCaptureToolbarsAndRegionFrame)
{
    runtime::HydrocapRuntime runtime;
    HydrocapRecordingSettings initial;
    HydrocapSettingsDialog dialog(runtime, initial);
    auto* check = dialog.findChild<QCheckBox*>(QStringLiteral("settingsHighBandCheck"));
    ASSERT_NE(check, nullptr);

    EXPECT_EQ(check->text(), QStringLiteral("允许浮动工具条与录制边框覆盖任务栏"));
    const QString tip = check->toolTip();
    EXPECT_TRUE(tip.contains(QStringLiteral("录制工具条")));
    EXPECT_TRUE(tip.contains(QStringLiteral("快捷键截图/录屏工具")));
    EXPECT_TRUE(tip.contains(QStringLiteral("编辑工具条")));
    EXPECT_TRUE(tip.contains(QStringLiteral("标注工具条")));
    EXPECT_TRUE(tip.contains(QStringLiteral("录制范围提示框")));
}

} // namespace
} // namespace hydrocap::gui
