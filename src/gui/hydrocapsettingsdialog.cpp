#include "gui/hydrocapsettingsdialog.h"

#include "gui/hydrocapcolorswatch.h"
#include "gui/hydrocapclickoverlay.h"
#include "gui/hydrocapiconbutton.h"
#include "gui/hydrocapresolutionrow.h"
#include "gui/hydrocapwindowband.h"
#include "runtime/hydrocapruntime.h"

#include "hydrocap/port/ihydrocapdeviceenumerator.h"

#include <QCheckBox>
#include <QColorDialog>
#include "hydrocapcombobox.h"
#include <QCameraDevice>
#include <QDialogButtonBox>
#include <QKeySequenceEdit>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMediaDevices>
#include <QPainter>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QTabWidget>
#include <QTabBar>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>

namespace hydrocap::gui {
namespace {

/** @brief 音源模式下拉的 data 值。 */
constexpr int kAudioNone = static_cast<int>(HydrocapAudioMode::None);
constexpr int kAudioMic = static_cast<int>(HydrocapAudioMode::Microphone);
constexpr int kAudioSystem = static_cast<int>(HydrocapAudioMode::System);
constexpr int kAudioMix = static_cast<int>(HydrocapAudioMode::Mix);

/** @brief 在 combo 里按 data 选中；找不到就选第 fallback 项。 */
void selectByData(QComboBox* combo, const QVariant& data, int fallback)
{
    const int index = combo->findData(data);
    combo->setCurrentIndex(index >= 0 ? index : fallback);
}

} // namespace

HydrocapSettingsDialog::HydrocapSettingsDialog(runtime::HydrocapRuntime& runtime,
                                           const HydrocapRecordingSettings& settings,
                                           QWidget* parent)
    : QDialog(parent)
    , m_runtime(runtime)
    , m_initial(settings)
{
    setWindowTitle(tr("录制设置"));
    setMinimumWidth(760);
    resize(800, 480);
    buildUi();
}

void HydrocapSettingsDialog::buildUi()
{
    auto* root = new QVBoxLayout(this);
    auto* tabs = new QTabWidget(this);
    tabs->setObjectName(QStringLiteral("settingsTabs"));

    // ── 录制 ──────────────────────────────────────────────────────────
    auto* recordPage = new QWidget(tabs);
    auto* recordForm = new QFormLayout(recordPage);
    recordForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    m_resolution = new HydrocapResolutionRow(recordPage);
    m_resolution->setResolution(m_initial.resolutionWidth, m_initial.resolutionHeight);

    m_fpsCombo = new HydrocapComboBox(recordPage);
    m_fpsCombo->setObjectName(QStringLiteral("settingsFpsCombo"));
    for (const int fps : g_frameRates) {
        m_fpsCombo->addItem(tr("%1 fps").arg(fps), fps);
    }
    selectByData(m_fpsCombo, m_initial.frameRate, 0);

    m_qualityCombo = new HydrocapComboBox(recordPage);
    m_qualityCombo->setObjectName(QStringLiteral("settingsQualityCombo"));
    const QString qualityLabels[]{tr("高质量"), tr("标准"), tr("小体积"), tr("自定义码率")};
    for (std::size_t i = 0; i < g_qualityLevels.size(); ++i) {
        m_qualityCombo->addItem(qualityLabels[i], g_qualityLevels[i]);
    }
    m_qualityCombo->setCurrentIndex(qualityLevelForCrf(m_initial.quality));
    if (m_qualityCombo->currentIndex() < 0) {
        m_qualityCombo->setCurrentIndex(g_defaultQualityLevel);
    }

    m_bitrateSpin = new QSpinBox(recordPage);
    m_bitrateSpin->setObjectName(QStringLiteral("settingsBitrateSpin"));
    m_bitrateSpin->setRange(500, 100000);
    m_bitrateSpin->setSingleStep(500);
    m_bitrateSpin->setMinimumWidth(140);
    m_bitrateSpin->setValue(std::max(m_initial.bitrateKbps, 500));
    m_bitrateSpin->setSuffix(tr(" kbps"));
    const auto syncBitrate = [this] {
        m_bitrateSpin->setEnabled(m_qualityCombo->currentData().toInt() == 0);
    };
    connect(m_qualityCombo, &QComboBox::currentIndexChanged, this, syncBitrate);
    syncBitrate();

    m_queueMemorySpin = new QSpinBox(recordPage);
    m_queueMemorySpin->setObjectName(QStringLiteral("settingsQueueMemorySpin"));
    m_queueMemorySpin->setRange(0, 4096);
    m_queueMemorySpin->setSingleStep(64);
    m_queueMemorySpin->setMinimumWidth(180);
    m_queueMemorySpin->setSuffix(tr(" MB"));
    m_queueMemorySpin->setSpecialValueText(tr("自动"));
    m_queueMemorySpin->setValue(std::clamp(m_initial.queueMemoryLimitMb, 0, 4096));
    m_queueMemorySpin->setToolTip(
        tr("限制录制时用于缓冲画面的内存。降低上限可能增加丢帧。"));

    m_countdownCombo = new HydrocapComboBox(recordPage);
    m_countdownCombo->setObjectName(QStringLiteral("settingsCountdownCombo"));
    for (const int seconds : {0, 3, 5, 10}) {
        m_countdownCombo->addItem(seconds == 0 ? tr("立即开始") : tr("%1 秒").arg(seconds),
                                  seconds);
    }
    selectByData(m_countdownCombo, m_initial.countdownSeconds, 0);

    m_countdownBackground = m_initial.countdownBackground;
    m_countdownColorButton = new HydrocapFlatButton(recordPage);
    m_countdownColorButton->setObjectName(QStringLiteral("settingsCountdownColorButton"));
    m_countdownColorButton->setFixedSize(52, 24);
    m_countdownColorButton->setCursor(Qt::PointingHandCursor);
    applyColorSwatch(m_countdownColorButton, tr("倒计时背景色"), m_countdownBackground);
    connect(m_countdownColorButton, &QPushButton::clicked, this,
            &HydrocapSettingsDialog::chooseCountdownBackground);
    auto* countdownRow = new QHBoxLayout();
    countdownRow->addWidget(m_countdownCombo, 1);
    countdownRow->addWidget(new QLabel(tr("背景"), recordPage));
    countdownRow->addWidget(m_countdownColorButton);

    m_containerCombo = new HydrocapComboBox(recordPage);
    m_containerCombo->setObjectName(QStringLiteral("settingsContainerCombo"));
    for (const config::HydrocapContainerProfile* const* item = config::allContainers();
         *item != nullptr; ++item) {
        const QString name = QString::fromUtf8((*item)->name);
        m_containerCombo->addItem(name.toUpper(), name);
    }
    selectByData(m_containerCombo, m_initial.container, 0);

    m_minimizeCombo = new HydrocapComboBox(recordPage);
    m_minimizeCombo->setObjectName(QStringLiteral("settingsMinimizeCombo"));
    m_minimizeCombo->addItem(tr("不自动最小化"), static_cast<int>(HydrocapMinimizeMode::None));
    m_minimizeCombo->addItem(tr("最小化到任务栏"), static_cast<int>(HydrocapMinimizeMode::Taskbar));
    m_minimizeCombo->addItem(tr("隐藏到托盘"), static_cast<int>(HydrocapMinimizeMode::Tray));
    selectByData(m_minimizeCombo, static_cast<int>(m_initial.minimizeMode), 2);

    const bool highBandSupported = isWindowBandSupported();
    m_highBandCheck = new QCheckBox(
        tr("允许浮动工具条与录制边框覆盖任务栏"),
        recordPage);
    m_highBandCheck->setObjectName(QStringLiteral("settingsHighBandCheck"));
    m_highBandCheck->setChecked(highBandSupported && m_initial.floatingBarHighBand);
    m_highBandCheck->setEnabled(highBandSupported);
    m_highBandCheck->setToolTip(
        highBandSupported
            ? tr("录制工具条、快捷键截图/录屏工具及其编辑工具条、标注工具条和录制范围提示框都可显示在任务栏之上。能否覆盖取决于 Windows 版本。")
            : tr("当前 Windows 版本不支持此选项。"));

    recordForm->addRow(tr("分辨率"), m_resolution);
    recordForm->addRow(tr("帧率"), m_fpsCombo);
    recordForm->addRow(tr("画质"), m_qualityCombo);
    recordForm->addRow(tr("码率"), m_bitrateSpin);
    recordForm->addRow(tr("倒计时"), countdownRow);
    recordForm->addRow(tr("视频格式"), m_containerCombo);
    recordForm->addRow(tr("开始录制时"), m_minimizeCombo);
    m_closeToTrayCheck = new QCheckBox(tr("关闭窗口时最小化到托盘"), recordPage);
    m_closeToTrayCheck->setObjectName(QStringLiteral("settingsCloseToTrayCheck"));
    m_closeToTrayCheck->setChecked(m_initial.closeToTray);
    recordForm->addRow(m_closeToTrayCheck);
    m_inputActivityCheck = new QCheckBox(tr("记录鼠标点击和键盘活动"), recordPage);
    m_inputActivityCheck->setObjectName(QStringLiteral("settingsInputActivityCheck"));
    m_inputActivityCheck->setChecked(m_initial.recordInputActivity);
    m_inputActivityCheck->setToolTip(tr("键盘轨仅记录活动时间。隐私快捷键仅控制输入事件轨，屏幕和音频继续录制。"));
    recordForm->addRow(m_inputActivityCheck);
    tabs->addTab(recordPage, tr("录制"));
    auto* shortcutsPage = new QWidget(tabs);
    auto* shortcutsForm = new QFormLayout(shortcutsPage);
    const auto shortcutEdit = [shortcutsPage](const QString& value, const QString& name) {
        auto* edit = new QKeySequenceEdit(QKeySequence::fromString(value, QKeySequence::PortableText),
                                         shortcutsPage);
        edit->setObjectName(name);
        edit->setToolTip(tr("按下修饰键加字母、数字或功能键。清空可禁用。"));
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
        edit->setClearButtonEnabled(true);
        edit->setMaximumSequenceLength(1);
#endif
        return edit;
    };
    m_screenshotShortcut = shortcutEdit(m_initial.screenshotShortcut, QStringLiteral("screenshotShortcutEdit"));
    m_recordingShortcut = shortcutEdit(m_initial.recordingShortcut, QStringLiteral("recordingShortcutEdit"));
    m_inputActivityShortcut = shortcutEdit(m_initial.inputActivityShortcut, QStringLiteral("inputActivityShortcutEdit"));
    shortcutsForm->addRow(tr("截图并编辑"), m_screenshotShortcut);
    shortcutsForm->addRow(tr("录屏快捷栏"), m_recordingShortcut);
    shortcutsForm->addRow(tr("暂停或恢复输入活动记录"), m_inputActivityShortcut);

    // 声音
    auto* audioPage = new QWidget(tabs);
    auto* audioForm = new QFormLayout(audioPage);
    audioForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    m_audioModeCombo = new HydrocapComboBox(audioPage);
    m_audioModeCombo->setObjectName(QStringLiteral("settingsAudioModeCombo"));
    m_audioModeCombo->addItem(tr("不录制声音"), kAudioNone);
    m_audioModeCombo->addItem(tr("麦克风"), kAudioMic);
    m_audioModeCombo->addItem(tr("系统声音"), kAudioSystem);
    m_audioModeCombo->addItem(tr("麦克风 + 系统声音"), kAudioMix);
    selectByData(m_audioModeCombo, static_cast<int>(m_initial.audioMode), 0);

    m_audioDeviceCombo = new HydrocapComboBox(audioPage);
    m_audioDeviceCombo->setObjectName(QStringLiteral("settingsAudioDeviceCombo"));
    m_audioDevices.clear();
    if (m_runtime.devices != nullptr) {
        const auto devices = m_runtime.devices->audioDevices();
        if (devices.ok()) {
            m_audioDevices = QVector<port::HydrocapDeviceInfo>(devices.value().begin(),
                                                            devices.value().end());
        }
    }

    // 混音第二路（系统回环）的设备：只有选了混音才显示。填充放到 addRow 之后
    // （见 audioForm->addRow 那几行），因为 setRowVisible 要求控件已经在表单里。
    m_audioDevice2Combo = new HydrocapComboBox(audioPage);
    m_audioDevice2Combo->setObjectName(QStringLiteral("settingsAudioDevice2Combo"));

    m_volumeSlider = new QSlider(Qt::Horizontal, audioPage);
    m_volumeSlider->setObjectName(QStringLiteral("settingsVolumeSlider"));
    m_volumeSlider->setRange(0, 200);
    m_volumeSlider->setValue(qRound(m_initial.volume * 100.0));
    m_volumeLabel = new QLabel(QStringLiteral("%1%").arg(m_volumeSlider->value()), audioPage);
    m_volumeLabel->setObjectName(QStringLiteral("settingsVolumeLabel"));
    auto* volumeRow = new QHBoxLayout();
    volumeRow->setObjectName(QStringLiteral("volumeRow"));
    volumeRow->addWidget(m_volumeSlider, 1);
    volumeRow->addWidget(m_volumeLabel);

    // 鼠标指针和点击光圈
    auto* mousePage = new QWidget(tabs);
    auto* mouseForm = new QFormLayout(mousePage);
    mouseForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    m_cursorCheck = new QCheckBox(tr("画面中显示鼠标指针"), mousePage);
    m_cursorCheck->setObjectName(QStringLiteral("settingsCursorCheck"));
    m_cursorCheck->setChecked(m_initial.drawCursor);

    m_clickHighlightCheck = new QCheckBox(tr("将点击光圈录入视频"), mousePage);
    m_clickHighlightCheck->setObjectName(QStringLiteral("settingsClickHighlightCheck"));
    m_clickHighlightCheck->setChecked(m_initial.clickHighlight);
    m_clickRadiusSpin = new QSpinBox(mousePage);
    m_clickRadiusSpin->setObjectName(QStringLiteral("settingsClickRadiusSpin"));
    m_clickRadiusSpin->setRange(2, 400);
    m_clickRadiusSpin->setValue(m_initial.clickHighlightRadius);
    m_clickRadiusSpin->setSuffix(tr(" px"));
    m_clickRadiusSpin->setMinimumWidth(100);
    m_clickRadiusSpin->setToolTip(tr("光圈外圈半径（像素）"));
    m_clickWidthSpin = new QSpinBox(mousePage);
    m_clickWidthSpin->setObjectName(QStringLiteral("settingsClickWidthSpin"));
    m_clickWidthSpin->setRange(0, m_clickRadiusSpin->value() - 1);
    m_clickWidthSpin->setSpecialValueText(tr("自动"));
    m_clickWidthSpin->setSuffix(tr(" px"));
    m_clickWidthSpin->setValue(m_initial.clickHighlightWidth);
    m_clickDurationSpin = new QSpinBox(mousePage);
    m_clickDurationSpin->setObjectName(QStringLiteral("settingsClickDurationSpin"));
    m_clickDurationSpin->setRange(50, 5000);
    m_clickDurationSpin->setSingleStep(50);
    m_clickDurationSpin->setValue(m_initial.clickHighlightDurationMs);
    m_clickDurationSpin->setSuffix(tr(" ms"));
    m_clickDurationSpin->setMinimumWidth(110);
    m_clickColor = m_initial.clickHighlightColor;
    m_clickColorButton = new HydrocapFlatButton(mousePage);
    m_clickColorButton->setObjectName(QStringLiteral("settingsClickColorButton"));
    m_clickColorButton->setFixedSize(52, 24);
    m_clickColorButton->setCursor(Qt::PointingHandCursor);
    applyColorSwatch(m_clickColorButton, tr("光圈颜色"), m_clickColor);
    connect(m_clickColorButton, &QPushButton::clicked, this,
            &HydrocapSettingsDialog::chooseClickColor);
    m_clickShadowColor = m_initial.clickHighlightShadowColor;
    m_clickShadowColorButton = new HydrocapFlatButton(mousePage);
    m_clickShadowColorButton->setObjectName(QStringLiteral("settingsClickShadowColorButton"));
    m_clickShadowColorButton->setFixedSize(52, 24);
    m_clickShadowColorButton->setCursor(Qt::PointingHandCursor);
    applyColorSwatch(m_clickShadowColorButton, tr("光圈柔边颜色"), m_clickShadowColor);
    connect(m_clickShadowColorButton, &QPushButton::clicked, this,
            &HydrocapSettingsDialog::chooseClickShadowColor);
    m_clickOptions = new QWidget(mousePage);
    auto* clickLayout = new QHBoxLayout(m_clickOptions);
    clickLayout->setContentsMargins(0, 0, 0, 0);
    auto* appearance = new QFormLayout();
    appearance->addRow(tr("半径"), m_clickRadiusSpin);
    appearance->addRow(tr("环宽"), m_clickWidthSpin);
    appearance->addRow(tr("光圈颜色"), m_clickColorButton);
    appearance->addRow(tr("柔边颜色"), m_clickShadowColorButton);
    appearance->addRow(tr("时长"), m_clickDurationSpin);
    m_clickOnScreenCheck = new QCheckBox(tr("录制时在本机屏幕显示"), m_clickOptions);
    m_clickOnScreenCheck->setObjectName(QStringLiteral("settingsClickOnScreenCheck"));
    m_clickOnScreenCheck->setChecked(m_initial.showClickHighlightOnScreen);
    appearance->addRow(m_clickOnScreenCheck);
    clickLayout->addLayout(appearance, 1);

    auto* previewLayout = new QVBoxLayout();
    m_clickPreview = new QLabel(m_clickOptions);
    m_clickPreview->setObjectName(QStringLiteral("settingsClickPreview"));
    m_clickPreview->setAccessibleName(tr("点击光圈预览"));
    m_clickPreview->setAlignment(Qt::AlignCenter);
    auto* tryClick = new HydrocapFlatButton(tr("试播光圈"), m_clickOptions);
    previewLayout->addWidget(m_clickPreview);
    previewLayout->addWidget(tryClick, 0, Qt::AlignCenter);
    clickLayout->addLayout(previewLayout);
    m_clickPreviewTimer = new QTimer(this);
    m_clickPreviewTimer->setInterval(16);
    connect(m_clickPreviewTimer, &QTimer::timeout, this, &HydrocapSettingsDialog::updateClickPreview);
    const auto animateClick = [this] {
        m_clickPreviewClock.start();
        m_clickPreviewTimer->start();
        updateClickPreview();
    };
    connect(tryClick, &QPushButton::clicked, this, animateClick);
    connect(m_clickRadiusSpin, &QSpinBox::valueChanged, this, [this](int radius) {
        m_clickWidthSpin->setMaximum(radius - 1);
        updateClickPreview();
    });
    connect(m_clickWidthSpin, &QSpinBox::valueChanged, this, &HydrocapSettingsDialog::updateClickPreview);
    connect(m_clickDurationSpin, &QSpinBox::valueChanged, this, animateClick);
    const auto syncClick = [this] {
        const bool on = m_clickHighlightCheck->isChecked();
        m_clickOptions->setEnabled(on);
        if (!on) {
            m_clickPreviewTimer->stop();
            m_clickPreviewClock.invalidate();
        }
        updateClickPreview();
    };
    connect(m_clickHighlightCheck, &QCheckBox::toggled, this, syncClick);
    syncClick();

    m_backendCombo = new HydrocapComboBox(tabs);
    m_backendCombo->setObjectName(QStringLiteral("settingsBackendCombo"));
    m_backendCombo->addItem(tr("自动（优先系统捕获）"),
                            static_cast<int>(config::HydrocapCaptureBackend::Auto));
    m_backendCombo->addItem(tr("系统捕获 WGC（推荐）"),
                            static_cast<int>(config::HydrocapCaptureBackend::Wgc));
    m_backendCombo->addItem(tr("桌面复制 DXGI"),
                            static_cast<int>(config::HydrocapCaptureBackend::Dxgi));
    m_backendCombo->addItem(tr("GDI（兼容性优先）"),
                            static_cast<int>(config::HydrocapCaptureBackend::Gdi));
    selectByData(m_backendCombo, static_cast<int>(m_initial.captureBackend), 0);

    m_encoderCombo = new HydrocapComboBox(tabs);
    m_encoderCombo->setObjectName(QStringLiteral("settingsEncoderCombo"));
    m_encoderCombo->addItem(tr("自动（30fps 软件优先，60fps 硬件优先）"),
                            static_cast<int>(port::HydrocapEncoderPreference::Auto));
    m_encoderCombo->addItem(tr("软件编码（启动较快）"),
                            static_cast<int>(port::HydrocapEncoderPreference::Software));
    m_encoderCombo->addItem(tr("硬件编码（帧率稳定）"),
                            static_cast<int>(port::HydrocapEncoderPreference::Hardware));
    selectByData(m_encoderCombo, static_cast<int>(m_initial.encoderPreference), 0);

    auto* cameraPage = new QWidget(tabs);
    // 摄像头画中画（FR-A2）：采集用 Qt Multimedia，会话侧只看到合成器接口，所以
    // 这里的设备枚举也走 Qt，和上面的音频设备不是同一套 id。
    m_cameraCheck = new QCheckBox(tr("启用摄像头画中画"), cameraPage);
    m_cameraCheck->setObjectName(QStringLiteral("settingsCameraCheck"));
    m_cameraCheck->setChecked(m_initial.cameraEnabled);

    m_cameraDeviceCombo = new HydrocapComboBox(tabs);
    m_cameraDeviceCombo->setObjectName(QStringLiteral("settingsCameraDeviceCombo"));
    m_cameraDeviceCombo->addItem(tr("系统默认摄像头"), QString());
    for (const QCameraDevice& camera : QMediaDevices::videoInputs()) {
        m_cameraDeviceCombo->addItem(camera.description(), QString::fromUtf8(camera.id()));
    }
    if (!m_initial.cameraDeviceId.isEmpty()
        && m_cameraDeviceCombo->findData(m_initial.cameraDeviceId) < 0) {
        // 摄像头被拔掉/换机器后仍保留上次的选择，插回来就能继续用；不能因为枚举不到
        // 就把用户存的 id 静默丢掉。
        m_cameraDeviceCombo->addItem(tr("上次选择的摄像头（当前未连接）"),
                                     m_initial.cameraDeviceId);
    }
    selectByData(m_cameraDeviceCombo, m_initial.cameraDeviceId, 0);

    m_cameraCornerCombo = new HydrocapComboBox(tabs);
    m_cameraCornerCombo->setObjectName(QStringLiteral("settingsCameraCornerCombo"));
    m_cameraCornerCombo->addItem(tr("右下角"),
                                 static_cast<int>(HydrocapCameraCorner::BottomRight));
    m_cameraCornerCombo->addItem(tr("左下角"),
                                 static_cast<int>(HydrocapCameraCorner::BottomLeft));
    m_cameraCornerCombo->addItem(tr("右上角"),
                                 static_cast<int>(HydrocapCameraCorner::TopRight));
    m_cameraCornerCombo->addItem(tr("左上角"),
                                 static_cast<int>(HydrocapCameraCorner::TopLeft));
    selectByData(m_cameraCornerCombo, static_cast<int>(m_initial.cameraCorner), 0);

    m_cameraScaleSpin = new QSpinBox(cameraPage);
    m_cameraScaleSpin->setObjectName(QStringLiteral("settingsCameraScaleSpin"));
    m_cameraScaleSpin->setRange(5, 80);
    m_cameraScaleSpin->setSuffix(tr(" %"));
    m_cameraScaleSpin->setValue(
        std::clamp(static_cast<int>(std::lround(m_initial.cameraScale * 100.0)), 5, 80));
    m_cameraScaleSpin->setToolTip(tr("画中画宽度占录制画面的比例；高度按摄像头画面宽高比计算。"));

    m_cameraMirrorCheck = new QCheckBox(tr("左右镜像"), cameraPage);
    m_cameraMirrorCheck->setObjectName(QStringLiteral("settingsCameraMirrorCheck"));
    m_cameraMirrorCheck->setChecked(m_initial.cameraMirror);

    m_cameraPreviewCheck = new QCheckBox(tr("录制时在屏幕上显示画中画"), cameraPage);
    m_cameraPreviewCheck->setObjectName(QStringLiteral("settingsCameraPreviewCheck"));
    m_cameraPreviewCheck->setChecked(m_initial.cameraPreview);
    m_cameraPreviewCheck->setToolTip(
        tr("拖动画中画预览可调整视频中的位置，拖动边缘可调整大小。"));
    m_cameraPreviewCheck->setEnabled(m_initial.cameraEnabled);

    m_cameraClickThroughCheck = new QCheckBox(tr("允许点击画中画下方的窗口"), cameraPage);
    m_cameraClickThroughCheck->setObjectName(QStringLiteral("settingsCameraClickThroughCheck"));
    m_cameraClickThroughCheck->setChecked(m_initial.cameraClickThrough);
    m_cameraClickThroughCheck->setToolTip(
        tr("开启后，可操作预览下方的窗口。要移动或调整预览大小，请先关闭此选项。"));
    m_cameraClickThroughCheck->setEnabled(m_initial.cameraEnabled && m_initial.cameraPreview);

    const auto syncCamera = [this] {
        m_cameraPreviewCheck->setEnabled(m_cameraCheck->isChecked());
        m_cameraClickThroughCheck->setEnabled(m_cameraCheck->isChecked()
                                              && m_cameraPreviewCheck->isChecked());
        const bool on = m_cameraCheck->isChecked();
        m_cameraDeviceCombo->setEnabled(on);
        m_cameraCornerCombo->setEnabled(on);
        m_cameraScaleSpin->setEnabled(on);
        m_cameraMirrorCheck->setEnabled(on);
    };
    connect(m_cameraCheck, &QCheckBox::toggled, this, syncCamera);
    connect(m_cameraPreviewCheck, &QCheckBox::toggled, this, syncCamera);
    syncCamera();

    audioForm->addRow(tr("音源"), m_audioModeCombo);
    audioForm->addRow(tr("设备"), m_audioDeviceCombo);
    audioForm->addRow(tr("系统声音设备"), m_audioDevice2Combo);
    audioForm->addRow(tr("增益"), volumeRow);
    tabs->addTab(audioPage, tr("声音"));

    mouseForm->addRow(m_cursorCheck);
    mouseForm->addRow(m_clickHighlightCheck);
    mouseForm->addRow(m_clickOptions);
    tabs->addTab(mousePage, tr("鼠标"));

    auto* cameraForm = new QFormLayout(cameraPage);
    cameraForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    cameraForm->addRow(m_cameraCheck);
    cameraForm->addRow(tr("摄像头"), m_cameraDeviceCombo);
    cameraForm->addRow(tr("画中画位置"), m_cameraCornerCombo);
    cameraForm->addRow(tr("画中画大小"), m_cameraScaleSpin);
    cameraForm->addRow(m_cameraMirrorCheck);
    cameraForm->addRow(m_cameraPreviewCheck);
    cameraForm->addRow(m_cameraClickThroughCheck);
    tabs->addTab(cameraPage, tr("摄像头"));

    // 表单已经把两个音频下拉都装进去了，这时才能按初始取值建列表：
    // `setRowVisible()` 对"还不在表单里的控件"是不生效的。
    refreshAudioDeviceList(m_initial.audioDeviceId);
    if (m_initial.audioMode == HydrocapAudioMode::Mix && !m_initial.audioDeviceId2.isEmpty()) {
        const int index = m_audioDevice2Combo->findData(m_initial.audioDeviceId2);
        if (index >= 0) {
            m_audioDevice2Combo->setCurrentIndex(index);
        }
    }

    // ── 输出 ──────────────────────────────────────────────────────────
    auto* outputPage = new QWidget(tabs);
    auto* outputForm = new QFormLayout(outputPage);
    outputForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    m_directoryEdit = new QLineEdit(m_initial.directory, outputPage);
    m_directoryEdit->setObjectName(QStringLiteral("settingsDirectoryEdit"));
    m_directoryEdit->setMinimumWidth(460);
    m_browseButton = new HydrocapFlatButton(tr("浏览…"), outputPage);
    m_browseButton->setObjectName(QStringLiteral("settingsBrowseButton"));
    auto* directoryRow = new QHBoxLayout();
    directoryRow->addWidget(m_directoryEdit, 1);
    directoryRow->addWidget(m_browseButton);

    m_templateEdit = new QLineEdit(m_initial.nameTemplate, outputPage);
    m_templateEdit->setObjectName(QStringLiteral("settingsTemplateEdit"));
    m_templateEdit->setMinimumWidth(460);
    m_templateEdit->setToolTip(tr("可用占位符：{date} 日期、{time} 时间"));

    outputForm->addRow(tr("保存到"), directoryRow);
    outputForm->addRow(tr("文件名"), m_templateEdit);
    tabs->addTab(outputPage, tr("输出"));

    auto* advancedPage = new QWidget(tabs);
    auto* advancedForm = new QFormLayout(advancedPage);
    advancedForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    advancedForm->addRow(tr("采集方式"), m_backendCombo);
    advancedForm->addRow(tr("编码方式"), m_encoderCombo);
    advancedForm->addRow(tr("录制缓冲内存"), m_queueMemorySpin);
    advancedForm->addRow(m_highBandCheck);
    m_previewSnappingCheck = new QCheckBox(tr("预览编辑时吸附到边界、中心线和常用角度"), advancedPage);
    m_previewSnappingCheck->setObjectName(QStringLiteral("settingsPreviewSnapping"));
    m_previewSnappingCheck->setChecked(m_initial.previewSnapping);
    m_previewSnappingCheck->setToolTip(tr("移动和缩放时对齐画布或其他来源，旋转时贴合 15° 的倍数。"));
    advancedForm->addRow(m_previewSnappingCheck);
    m_previewOverlapSnappingCheck = new QCheckBox(tr("允许重叠吸附"), advancedPage);
    m_previewOverlapSnappingCheck->setObjectName(QStringLiteral("settingsPreviewOverlapSnapping"));
    m_previewOverlapSnappingCheck->setChecked(m_initial.previewOverlapSnapping);
    m_previewOverlapSnappingCheck->setEnabled(m_initial.previewSnapping);
    connect(m_previewSnappingCheck, &QCheckBox::toggled, m_previewOverlapSnappingCheck, &QCheckBox::setEnabled);
    advancedForm->addRow(m_previewOverlapSnappingCheck);
    tabs->addTab(advancedPage, tr("高级"));

    auto* softwarePage = new QWidget(tabs);
    auto* softwareForm = new QFormLayout(softwarePage);
    softwareForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    m_previewBackendCombo = new HydrocapComboBox(softwarePage);
    m_previewBackendCombo->setObjectName(QStringLiteral("settingsPreviewBackendCombo"));
    m_previewBackendCombo->addItem(tr("GPU（D3D11；失败回退 CPU、QPainter）"),
                                   static_cast<int>(HydrocapPreviewBackend::Gpu));
    m_previewBackendCombo->addItem(tr("CPU（失败回退 QPainter）"),
                                   static_cast<int>(HydrocapPreviewBackend::Cpu));
    m_previewBackendCombo->addItem(tr("QPainter（兼容模式）"),
                                   static_cast<int>(HydrocapPreviewBackend::QPainter));
    selectByData(m_previewBackendCombo, static_cast<int>(m_initial.previewBackend), 0);
    m_previewBackendCombo->setToolTip(tr("只影响主界面预览，不改变录制画面。后端不可用时会自动尝试下一个。"));
    auto* previewBackendNote = new QLabel(
        tr("选择主界面预览使用的渲染后端。GPU 后端优先使用 D3D11；初始化或渲染失败时自动回退，"
           "仍能显示预览。"),
        softwarePage);
    previewBackendNote->setWordWrap(true);
    softwareForm->addRow(tr("主界面预览后端"), m_previewBackendCombo);
    softwareForm->addRow(previewBackendNote);
    tabs->addTab(softwarePage, tr("软件"));
    tabs->addTab(shortcutsPage, tr("快捷键"));

    root->addWidget(tabs, 1);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    buttons->setObjectName(QStringLiteral("settingsButtons"));
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    root->addWidget(buttons);

    connect(m_audioModeCombo, &QComboBox::currentIndexChanged, this,
            &HydrocapSettingsDialog::onAudioModeChanged);
    connect(m_volumeSlider, &QSlider::valueChanged, this, [this](int value) {
        m_volumeLabel->setText(QStringLiteral("%1%").arg(value));
    });
    connect(m_browseButton, &QPushButton::clicked, this, [this] {
        const QString chosen = QFileDialog::getExistingDirectory(
            this, tr("选择保存目录"), m_directoryEdit->text());
        if (!chosen.isEmpty()) {
            m_directoryEdit->setText(QDir::toNativeSeparators(chosen));
        }
    });

    // 下拉里是设备名、容器名，默认宽度会把后半截截掉；统一给一个能看全常见名字的下限。
    for (QComboBox* combo : findChildren<QComboBox*>()) {
        combo->setMinimumWidth(240);
    }
    onAudioModeChanged();
}

void HydrocapSettingsDialog::showGlobalSettings()
{
    auto* tabs = findChild<QTabWidget*>(QStringLiteral("settingsTabs"));
    auto* backendForm = qobject_cast<QFormLayout*>(m_backendCombo->parentWidget()->layout());
    const auto update = [tabs, backendForm, this](bool inherited) {
        const bool independent = !m_initial.advancedMode && !inherited;
        for (auto* page : {m_audioModeCombo->parentWidget(), m_cursorCheck->parentWidget(),
                           m_cameraCheck->parentWidget()}) {
            tabs->setTabVisible(tabs->indexOf(page), independent);
        }
        backendForm->setRowVisible(m_backendCombo, independent);
    };
    if (!m_initial.advancedMode) {
        m_inheritSources = new QCheckBox(tr("沿用完整模式的来源与模块设置"), this);
        m_inheritSources->setObjectName(QStringLiteral("inheritFullSources"));
        m_inheritSources->setChecked(m_initial.inheritFullSources);
        qobject_cast<QVBoxLayout*>(layout())->insertWidget(0, m_inheritSources);
        connect(m_inheritSources, &QCheckBox::toggled, this, update);
    }
    update(m_initial.inheritFullSources);
}

void HydrocapSettingsDialog::showModule(Module module)
{
    auto* tabs = findChild<QTabWidget*>(QStringLiteral("settingsTabs"));
    const bool audio = module == Module::Microphone || module == Module::SystemAudio;
    auto* modulePage = module == Module::Camera ? m_cameraCheck->parentWidget()
        : audio ? m_audioModeCombo->parentWidget() : m_cursorCheck->parentWidget();
    const int pageIndex = tabs->indexOf(modulePage);
    tabs->setCurrentIndex(pageIndex);
    for (int page = 0; page < tabs->count(); ++page) {
        tabs->setTabVisible(page, page == pageIndex);
    }
    tabs->tabBar()->hide();
    switch (module) {
    case Module::Camera:
        setWindowTitle(tr("摄像头设置"));
        break;
    case Module::Microphone: setWindowTitle(tr("麦克风设置")); break;
    case Module::SystemAudio: setWindowTitle(tr("系统声音设置")); break;
    case Module::Cursor: setWindowTitle(tr("鼠标指针设置")); break;
    case Module::Click: setWindowTitle(tr("点击光圈设置")); break;
    }
    if (audio) {
        auto* form = qobject_cast<QFormLayout*>(modulePage->layout());
        const bool mixing = m_initial.audioMode == HydrocapAudioMode::Mix;
        const bool second = module == Module::SystemAudio && mixing;
        form->setRowVisible(m_audioModeCombo, false);
        form->setRowVisible(m_audioDeviceCombo, !second);
        form->setRowVisible(m_audioDevice2Combo, second);
    } else if (module != Module::Camera) {
        auto* form = qobject_cast<QFormLayout*>(modulePage->layout());
        form->setRowVisible(m_cursorCheck, module == Module::Cursor);
        form->setRowVisible(m_clickHighlightCheck, module == Module::Click);
        form->setRowVisible(m_clickOptions, module == Module::Click);
    }
    setMinimumWidth(0);
    resize(module == Module::Click ? 620 : 540,
           module == Module::Camera || module == Module::Click ? 360 : 190);
}

void HydrocapSettingsDialog::onAudioModeChanged()
{
    const int mode = m_audioModeCombo->currentData().toInt();
    const bool needsDevice = mode != kAudioNone;
    m_audioDeviceCombo->setEnabled(needsDevice);
    m_audioDevice2Combo->setEnabled(mode == kAudioMix);
    refreshAudioDeviceList(m_audioDeviceCombo->currentData().toString());
}

void HydrocapSettingsDialog::refreshAudioDeviceList(const QString& preferredId)
{
    const int mode = m_audioModeCombo->currentData().toInt();
    // 混音时第一路固定是麦克风：回环那一路在第二个下拉里。
    const bool loopback = mode == kAudioSystem;

    // 第二路（系统回环）只在这两个模式下有意义；非混音时整行收起。
    const bool mixing = mode == kAudioMix;
    if (auto* form = qobject_cast<QFormLayout*>(m_audioDevice2Combo->parentWidget()->layout())) {
        form->setRowVisible(m_audioDevice2Combo, mixing);
    }
    // 先记下第二路当前的选择再清空——清空之后 `currentData()` 就没了。
    const QString keptSecond = m_audioDevice2Combo->currentData().toString();
    m_audioDevice2Combo->blockSignals(true);
    m_audioDevice2Combo->clear();

    m_audioDeviceCombo->blockSignals(true);
    m_audioDeviceCombo->clear();
    m_audioDeviceCombo->addItem(loopback ? tr("默认系统输出") : tr("默认麦克风"), QString());
    for (const port::HydrocapDeviceInfo& device : m_audioDevices) {
        if (device.isLoopback != loopback) {
            continue;
        }
        m_audioDeviceCombo->addItem(QString::fromStdString(device.displayName),
                                    QString::fromStdString(device.id));
    }
    const int index = preferredId.isEmpty() ? -1 : m_audioDeviceCombo->findData(preferredId);
    m_audioDeviceCombo->setCurrentIndex(index >= 0 ? index : 0);
    m_audioDeviceCombo->blockSignals(false);

    if (mixing) {
        m_audioDevice2Combo->addItem(tr("默认系统输出"), QString());
        for (const port::HydrocapDeviceInfo& device : m_audioDevices) {
            if (!device.isLoopback) {
                continue;
            }
            m_audioDevice2Combo->addItem(QString::fromStdString(device.displayName),
                                         QString::fromStdString(device.id));
        }
        const int index2 = keptSecond.isEmpty() ? -1 : m_audioDevice2Combo->findData(keptSecond);
        m_audioDevice2Combo->setCurrentIndex(index2 >= 0 ? index2 : 0);
    } else {
        m_audioDevice2Combo->addItem(tr("（仅混音时使用）"), QString());
        m_audioDevice2Combo->setCurrentIndex(0);
    }
    m_audioDevice2Combo->blockSignals(false);
}

void HydrocapSettingsDialog::chooseCountdownBackground()
{
    const QColor picked = pickColor(m_countdownBackground, this, tr("选择倒计时背景颜色"));
    if (!picked.isValid()) {
        return;
    }
    m_countdownBackground = picked;
    applyColorSwatch(m_countdownColorButton, tr("倒计时背景色"), m_countdownBackground);
}

void HydrocapSettingsDialog::chooseClickColor()
{
    editClickColor(m_clickColor, m_clickColorButton, tr("光圈颜色"));
}

void HydrocapSettingsDialog::chooseClickShadowColor()
{
    editClickColor(m_clickShadowColor, m_clickShadowColorButton, tr("柔边颜色"));
}

void HydrocapSettingsDialog::editClickColor(QColor& color, QPushButton* button, const QString& role)
{
    const QColor original = color;
    QColorDialog dialog(color, this);
    dialog.setOption(QColorDialog::DontUseNativeDialog);
    dialog.setWindowTitle(role);
    const auto apply = [this, &color, button, &role](const QColor& value) {
        if (value.isValid()) {
            color = value;
            applyColorSwatch(button, role, color);
            updateClickPreview();
        }
    };
    connect(&dialog, &QColorDialog::currentColorChanged, this, apply);
    if (dialog.exec() == QDialog::Accepted) {
        apply(dialog.selectedColor());
    } else {
        apply(original);
    }
}

void HydrocapSettingsDialog::updateClickPreview()
{
    const auto style = clickRingStyle(m_clickRadiusSpin->value(), m_clickWidthSpin->value(),
                                     m_clickDurationSpin->value(), m_clickColor, m_clickShadowColor);
    qint64 age = 0;
    if (m_clickPreviewClock.isValid()) {
        age = m_clickPreviewClock.elapsed();
        if (age >= style.durationMs) {
            m_clickPreviewClock.invalidate();
            m_clickPreviewTimer->stop();
            age = 0;
        }
    }

    QPixmap image(230, 154);
    image.fill(QColor(29, 34, 44));
    QPainter painter(&image);
    painter.fillRect(QRect(image.width() / 2, 0, image.width() / 2, image.height()),
                     QColor(229, 233, 239));
    if (m_clickHighlightCheck->isChecked()) {
        const qreal scale = std::min(1.0, 46.0 / (style.radiusPx + 5.0));
        const qreal sampleY = image.height() / 2.0;
        paintClickRing(painter, QPointF(image.width() / 4.0, sampleY), style, age, scale);
        paintClickRing(painter, QPointF(image.width() * 0.75, sampleY), style, age, scale);
    }
    painter.end();
    m_clickPreview->setPixmap(image);
}

HydrocapRecordingSettings HydrocapSettingsDialog::collect() const
{
    HydrocapRecordingSettings settings = m_initial;
    if (m_inheritSources != nullptr) {
        settings.inheritFullSources = m_inheritSources->isChecked();
    }
    settings.resolutionWidth = m_resolution->resolutionWidth();
    settings.resolutionHeight = m_resolution->resolutionHeight();
    settings.frameRate = m_fpsCombo->currentData().toInt();
    settings.quality = m_qualityCombo->currentData().toInt();
    settings.bitrateKbps = settings.quality == 0 ? m_bitrateSpin->value() : 0;
    settings.queueMemoryLimitMb = m_queueMemorySpin->value();
    settings.countdownSeconds = m_countdownCombo->currentData().toInt();
    settings.countdownBackground = m_countdownBackground;
    settings.container = m_containerCombo->currentData().toString();
    settings.minimizeMode = static_cast<HydrocapMinimizeMode>(m_minimizeCombo->currentData().toInt());
    settings.closeToTray = m_closeToTrayCheck->isChecked();

    settings.audioMode = static_cast<HydrocapAudioMode>(m_audioModeCombo->currentData().toInt());
    settings.audioDeviceId = m_audioDeviceCombo->currentData().toString();
    settings.audioDeviceId2 = m_audioDevice2Combo->currentData().toString();
    settings.volume = m_volumeSlider->value() / 100.0;
    settings.drawCursor = m_cursorCheck->isChecked();

    settings.recordInputActivity = m_inputActivityCheck->isChecked();
    settings.clickHighlight = m_clickHighlightCheck->isChecked();
    settings.showClickHighlightOnScreen = m_clickOnScreenCheck->isChecked();
    settings.clickHighlightRadius = m_clickRadiusSpin->value();
    settings.clickHighlightWidth = m_clickWidthSpin->value();
    settings.clickHighlightDurationMs = m_clickDurationSpin->value();
    settings.clickHighlightColor = m_clickColor;
    settings.clickHighlightShadowColor = m_clickShadowColor;
    settings.captureBackend =
        static_cast<config::HydrocapCaptureBackend>(m_backendCombo->currentData().toInt());
    settings.encoderPreference = static_cast<port::HydrocapEncoderPreference>(
        m_encoderCombo->currentData().toInt());

    settings.cameraEnabled = m_cameraCheck->isChecked();
    settings.cameraDeviceId = m_cameraDeviceCombo->currentData().toString();
    settings.cameraCorner =
        static_cast<HydrocapCameraCorner>(m_cameraCornerCombo->currentData().toInt());
    settings.cameraScale = m_cameraScaleSpin->value() / 100.0;
    settings.cameraMirror = m_cameraMirrorCheck->isChecked();
    settings.cameraPreview = m_cameraPreviewCheck->isChecked();
    settings.cameraClickThrough = m_cameraClickThroughCheck->isChecked();

    settings.floatingBarHighBand = m_highBandCheck->isEnabled() && m_highBandCheck->isChecked();
    settings.previewSnapping = m_previewSnappingCheck->isChecked();
    settings.previewOverlapSnapping = m_previewOverlapSnappingCheck->isChecked();
    settings.previewBackend =
        static_cast<HydrocapPreviewBackend>(m_previewBackendCombo->currentData().toInt());

    settings.directory = m_directoryEdit->text();
    settings.screenshotShortcut = m_screenshotShortcut->keySequence().toString(QKeySequence::PortableText);
    settings.recordingShortcut = m_recordingShortcut->keySequence().toString(QKeySequence::PortableText);
    settings.inputActivityShortcut = m_inputActivityShortcut->keySequence().toString(QKeySequence::PortableText);
    settings.nameTemplate = m_templateEdit->text();
    return settings;
}

HydrocapRecordingSettings HydrocapSettingsDialog::settings() const
{
    return collect();
}

} // namespace hydrocap::gui
