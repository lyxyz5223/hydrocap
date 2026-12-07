#include "gui/wpsrecsettingsdialog.h"

#include "gui/wpsreccolorswatch.h"
#include "gui/wpsrecresolutionrow.h"
#include "gui/wpsrecwindowband.h"
#include "runtime/wpsrecruntime.h"

#include "wpsrec/port/iwpsrecdeviceenumerator.h"

#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QCameraDevice>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMediaDevices>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QTabWidget>
#include <QVBoxLayout>

#include <algorithm>

namespace wpsrec::gui {
namespace {

/** @brief 音源模式下拉的 data 值。 */
constexpr int kAudioNone = static_cast<int>(WpsRecAudioMode::None);
constexpr int kAudioMic = static_cast<int>(WpsRecAudioMode::Microphone);
constexpr int kAudioSystem = static_cast<int>(WpsRecAudioMode::System);
constexpr int kAudioMix = static_cast<int>(WpsRecAudioMode::Mix);

/** @brief 在 combo 里按 data 选中；找不到就选第 fallback 项。 */
void selectByData(QComboBox* combo, const QVariant& data, int fallback)
{
    const int index = combo->findData(data);
    combo->setCurrentIndex(index >= 0 ? index : fallback);
}

} // namespace

WpsRecSettingsDialog::WpsRecSettingsDialog(runtime::WpsRecRuntime& runtime,
                                           const WpsRecRecordingSettings& settings,
                                           QWidget* parent)
    : QDialog(parent)
    , m_runtime(runtime)
    , m_initial(settings)
{
    setWindowTitle(tr("录制设置"));
    setMinimumSize(760, 620);
    resize(800, 660);
    buildUi();
}

void WpsRecSettingsDialog::buildUi()
{
    auto* root = new QVBoxLayout(this);
    auto* tabs = new QTabWidget(this);
    tabs->setObjectName(QStringLiteral("settingsTabs"));

    // ── 录制 ──────────────────────────────────────────────────────────
    auto* recordPage = new QWidget(tabs);
    auto* recordForm = new QFormLayout(recordPage);
    recordForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    m_resolution = new WpsRecResolutionRow(recordPage);
    m_resolution->setResolution(m_initial.resolutionWidth, m_initial.resolutionHeight);

    m_fpsCombo = new QComboBox(recordPage);
    m_fpsCombo->setObjectName(QStringLiteral("settingsFpsCombo"));
    for (const int fps : g_frameRates) {
        m_fpsCombo->addItem(tr("%1 fps").arg(fps), fps);
    }
    selectByData(m_fpsCombo, m_initial.frameRate, 0);

    m_qualityCombo = new QComboBox(recordPage);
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
    m_queueMemorySpin->setSpecialValueText(tr("不限制（按帧数）"));
    m_queueMemorySpin->setValue(std::clamp(m_initial.queueMemoryLimitMb, 0, 4096));
    m_queueMemorySpin->setToolTip(
        tr("待编码帧队列的内存上限。0 表示不限制，只按帧数（最多 12 帧）；"
           "设置后按字节丢最旧帧，内存有界但可能多丢帧。"));

    m_countdownCombo = new QComboBox(recordPage);
    m_countdownCombo->setObjectName(QStringLiteral("settingsCountdownCombo"));
    for (const int seconds : {0, 3, 5, 10}) {
        m_countdownCombo->addItem(seconds == 0 ? tr("立即开始") : tr("%1 秒").arg(seconds),
                                  seconds);
    }
    selectByData(m_countdownCombo, m_initial.countdownSeconds, 0);

    m_countdownBackground = m_initial.countdownBackground;
    m_countdownColorButton = new QPushButton(recordPage);
    m_countdownColorButton->setObjectName(QStringLiteral("settingsCountdownColorButton"));
    m_countdownColorButton->setFixedSize(52, 24);
    m_countdownColorButton->setCursor(Qt::PointingHandCursor);
    applyColorSwatch(m_countdownColorButton, tr("倒计时背景色"), m_countdownBackground);
    connect(m_countdownColorButton, &QPushButton::clicked, this,
            &WpsRecSettingsDialog::chooseCountdownBackground);
    auto* countdownRow = new QHBoxLayout();
    countdownRow->addWidget(m_countdownCombo, 1);
    countdownRow->addWidget(new QLabel(tr("背景"), recordPage));
    countdownRow->addWidget(m_countdownColorButton);

    m_containerCombo = new QComboBox(recordPage);
    m_containerCombo->setObjectName(QStringLiteral("settingsContainerCombo"));
    for (const config::WpsRecContainerProfile* const* item = config::allContainers();
         *item != nullptr; ++item) {
        const QString name = QString::fromUtf8((*item)->name);
        m_containerCombo->addItem(name.toUpper(), name);
    }
    selectByData(m_containerCombo, m_initial.container, 0);

    m_minimizeCombo = new QComboBox(recordPage);
    m_minimizeCombo->setObjectName(QStringLiteral("settingsMinimizeCombo"));
    m_minimizeCombo->addItem(tr("不自动最小化"), static_cast<int>(WpsRecMinimizeMode::None));
    m_minimizeCombo->addItem(tr("最小化到任务栏"), static_cast<int>(WpsRecMinimizeMode::Taskbar));
    m_minimizeCombo->addItem(tr("隐藏到托盘"), static_cast<int>(WpsRecMinimizeMode::Tray));
    selectByData(m_minimizeCombo, static_cast<int>(m_initial.minimizeMode), 2);
    m_minimizeCombo->setToolTip(
        tr("录制开始时主窗口的处理方式。未选择最小化时，窗口仍会通过 WDA 排除出捕获。"));

    const bool highBandSupported = isWindowBandSupported();
    m_highBandCheck = new QCheckBox(
        highBandSupported ? tr("使用更高的窗口层级（实验功能，默认关闭）")
                          : tr("使用更高的窗口层级（系统不支持）"),
        recordPage);
    m_highBandCheck->setObjectName(QStringLiteral("settingsHighBandCheck"));
    m_highBandCheck->setChecked(highBandSupported && m_initial.floatingBarHighBand);
    m_highBandCheck->setEnabled(highBandSupported);
    m_highBandCheck->setToolTip(
        highBandSupported
            ? tr("尝试让悬浮条显示在任务栏之上。该接口未公开，可能随系统版本变化；失败时仍按工作区避让。")
            : tr("当前系统版本不提供该接口，选项不可用。"));

    recordForm->addRow(tr("分辨率"), m_resolution);
    recordForm->addRow(tr("帧率"), m_fpsCombo);
    recordForm->addRow(tr("画质"), m_qualityCombo);
    recordForm->addRow(tr("码率"), m_bitrateSpin);
    recordForm->addRow(tr("队列内存上限"), m_queueMemorySpin);
    recordForm->addRow(tr("倒计时"), countdownRow);
    recordForm->addRow(tr("容器"), m_containerCombo);
    recordForm->addRow(tr("开始录制时"), m_minimizeCombo);
    recordForm->addRow(QString(), m_highBandCheck);
    tabs->addTab(recordPage, tr("录制"));

    // ── 音视频 ────────────────────────────────────────────────────────
    auto* avPage = new QWidget(tabs);
    auto* avForm = new QFormLayout(avPage);
    avForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    m_audioModeCombo = new QComboBox(avPage);
    m_audioModeCombo->setObjectName(QStringLiteral("settingsAudioModeCombo"));
    m_audioModeCombo->addItem(tr("不录制声音"), kAudioNone);
    m_audioModeCombo->addItem(tr("麦克风"), kAudioMic);
    m_audioModeCombo->addItem(tr("系统声音"), kAudioSystem);
    m_audioModeCombo->addItem(tr("麦克风 + 系统声音"), kAudioMix);
    selectByData(m_audioModeCombo, static_cast<int>(m_initial.audioMode), 0);

    m_audioDeviceCombo = new QComboBox(avPage);
    m_audioDeviceCombo->setObjectName(QStringLiteral("settingsAudioDeviceCombo"));
    m_audioDevices.clear();
    if (m_runtime.devices != nullptr) {
        const auto devices = m_runtime.devices->audioDevices();
        if (devices.ok()) {
            m_audioDevices = QVector<port::WpsRecDeviceInfo>(devices.value().begin(),
                                                            devices.value().end());
        }
    }

    // 混音第二路（系统回环）的设备：只有选了混音才显示。填充放到 addRow 之后
    // （见 avForm->addRow 那几行），因为 setRowVisible 要求控件已经在表单里。
    m_audioDevice2Combo = new QComboBox(avPage);
    m_audioDevice2Combo->setObjectName(QStringLiteral("settingsAudioDevice2Combo"));

    m_volumeSlider = new QSlider(Qt::Horizontal, avPage);
    m_volumeSlider->setObjectName(QStringLiteral("settingsVolumeSlider"));
    m_volumeSlider->setRange(0, 200);
    m_volumeSlider->setValue(qRound(m_initial.volume * 100.0));
    m_volumeLabel = new QLabel(QStringLiteral("%1%").arg(m_volumeSlider->value()), avPage);
    m_volumeLabel->setObjectName(QStringLiteral("settingsVolumeLabel"));
    auto* volumeRow = new QHBoxLayout();
    volumeRow->addWidget(m_volumeSlider, 1);
    volumeRow->addWidget(m_volumeLabel);

    m_cursorCheck = new QCheckBox(tr("画面中显示鼠标指针"), avPage);
    m_cursorCheck->setObjectName(QStringLiteral("settingsCursorCheck"));
    m_cursorCheck->setChecked(m_initial.drawCursor);

    m_clickHighlightCheck = new QCheckBox(tr("点击时显示光圈"), avPage);
    m_clickHighlightCheck->setObjectName(QStringLiteral("settingsClickHighlightCheck"));
    m_clickHighlightCheck->setChecked(m_initial.clickHighlight);
    m_clickRadiusSpin = new QSpinBox(avPage);
    m_clickRadiusSpin->setObjectName(QStringLiteral("settingsClickRadiusSpin"));
    m_clickRadiusSpin->setRange(2, 400);
    m_clickRadiusSpin->setValue(m_initial.clickHighlightRadius);
    m_clickRadiusSpin->setSuffix(tr(" px"));
    m_clickRadiusSpin->setMinimumWidth(100);
    m_clickRadiusSpin->setToolTip(tr("光圈外圈半径（像素）"));
    m_clickDurationSpin = new QSpinBox(avPage);
    m_clickDurationSpin->setObjectName(QStringLiteral("settingsClickDurationSpin"));
    m_clickDurationSpin->setRange(50, 5000);
    m_clickDurationSpin->setSingleStep(50);
    m_clickDurationSpin->setValue(m_initial.clickHighlightDurationMs);
    m_clickDurationSpin->setSuffix(tr(" ms"));
    m_clickDurationSpin->setMinimumWidth(110);
    m_clickColor = m_initial.clickHighlightColor;
    m_clickColorButton = new QPushButton(avPage);
    m_clickColorButton->setObjectName(QStringLiteral("settingsClickColorButton"));
    m_clickColorButton->setFixedSize(52, 24);
    m_clickColorButton->setCursor(Qt::PointingHandCursor);
    applyColorSwatch(m_clickColorButton, tr("光圈颜色"), m_clickColor);
    connect(m_clickColorButton, &QPushButton::clicked, this,
            &WpsRecSettingsDialog::chooseClickColor);
    m_clickShadowColor = m_initial.clickHighlightShadowColor;
    m_clickShadowColorButton = new QPushButton(avPage);
    m_clickShadowColorButton->setObjectName(QStringLiteral("settingsClickShadowColorButton"));
    m_clickShadowColorButton->setFixedSize(52, 24);
    m_clickShadowColorButton->setCursor(Qt::PointingHandCursor);
    applyColorSwatch(m_clickShadowColorButton, tr("光圈阴影色"), m_clickShadowColor);
    connect(m_clickShadowColorButton, &QPushButton::clicked, this,
            &WpsRecSettingsDialog::chooseClickShadowColor);
    auto* clickRadiusLabel = new QLabel(tr("半径"), avPage);
    auto* clickDurationLabel = new QLabel(tr("时长"), avPage);
    auto* clickRow = new QHBoxLayout();
    clickRow->addWidget(clickRadiusLabel);
    clickRow->addWidget(m_clickRadiusSpin);
    clickRow->addWidget(clickDurationLabel);
    clickRow->addWidget(m_clickDurationSpin);
    clickRow->addWidget(new QLabel(tr("颜色"), avPage));
    clickRow->addWidget(m_clickColorButton);
    clickRow->addWidget(m_clickShadowColorButton);
    clickRow->addStretch(1);
    const auto syncClick = [this] {
        const bool on = m_clickHighlightCheck->isChecked();
        m_clickRadiusSpin->setEnabled(on);
        m_clickDurationSpin->setEnabled(on);
        // 颜色跟着开关一起灰掉：光圈关着时改颜色不会进画面，能改却不起作用最容易让人误会。
        m_clickColorButton->setEnabled(on);
        m_clickShadowColorButton->setEnabled(on);
    };
    connect(m_clickHighlightCheck, &QCheckBox::toggled, this, syncClick);
    syncClick();

    m_backendCombo = new QComboBox(avPage);
    m_backendCombo->setObjectName(QStringLiteral("settingsBackendCombo"));
    m_backendCombo->addItem(tr("自动（优先系统捕获）"),
                            static_cast<int>(config::WpsRecCaptureBackend::Auto));
    m_backendCombo->addItem(tr("系统捕获 WGC（推荐）"),
                            static_cast<int>(config::WpsRecCaptureBackend::Wgc));
    m_backendCombo->addItem(tr("桌面复制 DXGI"),
                            static_cast<int>(config::WpsRecCaptureBackend::Dxgi));
    m_backendCombo->addItem(tr("GDI（兼容性优先）"),
                            static_cast<int>(config::WpsRecCaptureBackend::Gdi));
    selectByData(m_backendCombo, static_cast<int>(m_initial.captureBackend), 0);

    m_encoderCombo = new QComboBox(avPage);
    m_encoderCombo->setObjectName(QStringLiteral("settingsEncoderCombo"));
    m_encoderCombo->addItem(tr("自动（30fps 软件优先，60fps 硬件优先）"),
                            static_cast<int>(port::WpsRecEncoderPreference::Auto));
    m_encoderCombo->addItem(tr("软件编码（启动较快）"),
                            static_cast<int>(port::WpsRecEncoderPreference::Software));
    m_encoderCombo->addItem(tr("硬件编码（帧率稳定）"),
                            static_cast<int>(port::WpsRecEncoderPreference::Hardware));
    selectByData(m_encoderCombo, static_cast<int>(m_initial.encoderPreference), 0);

    // 摄像头画中画（FR-A2）：采集用 Qt Multimedia，会话侧只看到合成器接口，所以
    // 这里的设备枚举也走 Qt，和上面的音频设备不是同一套 id。
    m_cameraCheck = new QCheckBox(tr("启用摄像头画中画"), avPage);
    m_cameraCheck->setObjectName(QStringLiteral("settingsCameraCheck"));
    m_cameraCheck->setChecked(m_initial.cameraEnabled);

    m_cameraDeviceCombo = new QComboBox(avPage);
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

    m_cameraCornerCombo = new QComboBox(avPage);
    m_cameraCornerCombo->setObjectName(QStringLiteral("settingsCameraCornerCombo"));
    m_cameraCornerCombo->addItem(tr("右下角"),
                                 static_cast<int>(WpsRecCameraCorner::BottomRight));
    m_cameraCornerCombo->addItem(tr("左下角"),
                                 static_cast<int>(WpsRecCameraCorner::BottomLeft));
    m_cameraCornerCombo->addItem(tr("右上角"),
                                 static_cast<int>(WpsRecCameraCorner::TopRight));
    m_cameraCornerCombo->addItem(tr("左上角"),
                                 static_cast<int>(WpsRecCameraCorner::TopLeft));
    selectByData(m_cameraCornerCombo, static_cast<int>(m_initial.cameraCorner), 0);

    m_cameraScaleSpin = new QSpinBox(avPage);
    m_cameraScaleSpin->setObjectName(QStringLiteral("settingsCameraScaleSpin"));
    m_cameraScaleSpin->setRange(5, 80);
    m_cameraScaleSpin->setSuffix(tr(" %"));
    m_cameraScaleSpin->setValue(
        std::clamp(static_cast<int>(std::lround(m_initial.cameraScale * 100.0)), 5, 80));
    m_cameraScaleSpin->setToolTip(tr("画中画宽度占录制画面的比例；高度按摄像头画面宽高比计算。"));

    m_cameraMirrorCheck = new QCheckBox(tr("左右镜像"), avPage);
    m_cameraMirrorCheck->setObjectName(QStringLiteral("settingsCameraMirrorCheck"));
    m_cameraMirrorCheck->setChecked(m_initial.cameraMirror);

    m_cameraPreviewCheck = new QCheckBox(tr("录制时在屏幕上显示画中画"), avPage);
    m_cameraPreviewCheck->setObjectName(QStringLiteral("settingsCameraPreviewCheck"));
    m_cameraPreviewCheck->setChecked(m_initial.cameraPreview);
    m_cameraPreviewCheck->setToolTip(
        tr("显示的是一个可拖动、可缩放的窗口，摆在哪里、多大，录制进去的画中画就跟着变。\n"
           "它不参与录制内容，只是让你看见位置。"));
    m_cameraPreviewCheck->setEnabled(m_initial.cameraEnabled);

    m_cameraClickThroughCheck = new QCheckBox(tr("画中画窗口鼠标穿透"), avPage);
    m_cameraClickThroughCheck->setObjectName(QStringLiteral("settingsCameraClickThroughCheck"));
    m_cameraClickThroughCheck->setChecked(m_initial.cameraClickThrough);
    m_cameraClickThroughCheck->setToolTip(
        tr("穿透后鼠标点在画中画上会落到下面的窗口里，不挡操作；\n"
           "穿透状态下它自己不接收右键，要关掉只能回到这里。"));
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

    avForm->addRow(tr("音源"), m_audioModeCombo);
    avForm->addRow(tr("设备"), m_audioDeviceCombo);
    avForm->addRow(tr("系统声音设备"), m_audioDevice2Combo);
    avForm->addRow(tr("增益"), volumeRow);
    avForm->addRow(QString(), m_cursorCheck);
    avForm->addRow(QString(), m_clickHighlightCheck);
    avForm->addRow(tr("光圈"), clickRow);
    avForm->addRow(tr("采集方式"), m_backendCombo);
    avForm->addRow(tr("编码方式"), m_encoderCombo);
    avForm->addRow(QString(), m_cameraCheck);
    avForm->addRow(tr("摄像头"), m_cameraDeviceCombo);
    avForm->addRow(tr("画中画位置"), m_cameraCornerCombo);
    avForm->addRow(tr("画中画大小"), m_cameraScaleSpin);
    avForm->addRow(QString(), m_cameraMirrorCheck);
    avForm->addRow(QString(), m_cameraPreviewCheck);
    avForm->addRow(QString(), m_cameraClickThroughCheck);
    tabs->addTab(avPage, tr("音视频"));

    // 表单已经把两个音频下拉都装进去了，这时才能按初始取值建列表：
    // `setRowVisible()` 对"还不在表单里的控件"是不生效的。
    refreshAudioDeviceList(m_initial.audioDeviceId);
    if (m_initial.audioMode == WpsRecAudioMode::Mix && !m_initial.audioDeviceId2.isEmpty()) {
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
    m_browseButton = new QPushButton(tr("浏览…"), outputPage);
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

    root->addWidget(tabs, 1);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    buttons->setObjectName(QStringLiteral("settingsButtons"));
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    root->addWidget(buttons);

    connect(m_audioModeCombo, &QComboBox::currentIndexChanged, this,
            &WpsRecSettingsDialog::onAudioModeChanged);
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

void WpsRecSettingsDialog::onAudioModeChanged()
{
    const int mode = m_audioModeCombo->currentData().toInt();
    const bool needsDevice = mode != kAudioNone;
    m_audioDeviceCombo->setEnabled(needsDevice);
    m_audioDevice2Combo->setEnabled(mode == kAudioMix);
    refreshAudioDeviceList(m_audioDeviceCombo->currentData().toString());
}

void WpsRecSettingsDialog::refreshAudioDeviceList(const QString& preferredId)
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
    for (const port::WpsRecDeviceInfo& device : m_audioDevices) {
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
        for (const port::WpsRecDeviceInfo& device : m_audioDevices) {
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

void WpsRecSettingsDialog::chooseCountdownBackground()
{
    const QColor picked = pickColor(m_countdownBackground, this, tr("选择倒计时背景颜色"));
    if (!picked.isValid()) {
        return;
    }
    m_countdownBackground = picked;
    applyColorSwatch(m_countdownColorButton, tr("倒计时背景色"), m_countdownBackground);
}

void WpsRecSettingsDialog::chooseClickColor()
{
    const QColor picked = pickColor(m_clickColor, this, tr("选择光圈颜色"));
    if (!picked.isValid()) {
        return;
    }
    m_clickColor = picked;
    applyColorSwatch(m_clickColorButton, tr("光圈颜色"), m_clickColor);
}

void WpsRecSettingsDialog::chooseClickShadowColor()
{
    const QColor picked = pickColor(m_clickShadowColor, this, tr("选择光圈阴影颜色"));
    if (!picked.isValid()) {
        return;
    }
    m_clickShadowColor = picked;
    applyColorSwatch(m_clickShadowColorButton, tr("光圈阴影色"), m_clickShadowColor);
}

WpsRecRecordingSettings WpsRecSettingsDialog::collect() const
{
    WpsRecRecordingSettings settings = m_initial;
    settings.resolutionWidth = m_resolution->resolutionWidth();
    settings.resolutionHeight = m_resolution->resolutionHeight();
    settings.frameRate = m_fpsCombo->currentData().toInt();
    settings.quality = m_qualityCombo->currentData().toInt();
    settings.bitrateKbps = settings.quality == 0 ? m_bitrateSpin->value() : 0;
    settings.queueMemoryLimitMb = m_queueMemorySpin->value();
    settings.countdownSeconds = m_countdownCombo->currentData().toInt();
    settings.countdownBackground = m_countdownBackground;
    settings.container = m_containerCombo->currentData().toString();
    settings.minimizeMode = static_cast<WpsRecMinimizeMode>(m_minimizeCombo->currentData().toInt());

    settings.audioMode = static_cast<WpsRecAudioMode>(m_audioModeCombo->currentData().toInt());
    settings.audioDeviceId = m_audioDeviceCombo->currentData().toString();
    settings.audioDeviceId2 = m_audioDevice2Combo->currentData().toString();
    settings.volume = m_volumeSlider->value() / 100.0;
    settings.drawCursor = m_cursorCheck->isChecked();

    settings.clickHighlight = m_clickHighlightCheck->isChecked();
    settings.clickHighlightRadius = m_clickRadiusSpin->value();
    settings.clickHighlightDurationMs = m_clickDurationSpin->value();
    settings.clickHighlightColor = m_clickColor;
    settings.clickHighlightShadowColor = m_clickShadowColor;
    settings.captureBackend =
        static_cast<config::WpsRecCaptureBackend>(m_backendCombo->currentData().toInt());
    settings.encoderPreference = static_cast<port::WpsRecEncoderPreference>(
        m_encoderCombo->currentData().toInt());

    settings.cameraEnabled = m_cameraCheck->isChecked();
    settings.cameraDeviceId = m_cameraDeviceCombo->currentData().toString();
    settings.cameraCorner =
        static_cast<WpsRecCameraCorner>(m_cameraCornerCombo->currentData().toInt());
    settings.cameraScale = m_cameraScaleSpin->value() / 100.0;
    settings.cameraMirror = m_cameraMirrorCheck->isChecked();
    settings.cameraPreview = m_cameraPreviewCheck->isChecked();
    settings.cameraClickThrough = m_cameraClickThroughCheck->isChecked();

    settings.floatingBarHighBand = m_highBandCheck->isEnabled() && m_highBandCheck->isChecked();

    settings.directory = m_directoryEdit->text();
    settings.nameTemplate = m_templateEdit->text();
    return settings;
}

WpsRecRecordingSettings WpsRecSettingsDialog::settings() const
{
    return collect();
}

} // namespace wpsrec::gui
