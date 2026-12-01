#include "gui/wpsrecsettingsdialog.h"

#include "gui/wpsrecresolutionrow.h"
#include "runtime/wpsrecruntime.h"

#include "wpsrec/port/iwpsrecdeviceenumerator.h"

#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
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
    setMinimumWidth(520);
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
    m_bitrateSpin->setValue(std::max(m_initial.bitrateKbps, 500));
    m_bitrateSpin->setSuffix(tr(" kbps"));
    const auto syncBitrate = [this] {
        m_bitrateSpin->setEnabled(m_qualityCombo->currentData().toInt() == 0);
    };
    connect(m_qualityCombo, &QComboBox::currentIndexChanged, this, syncBitrate);
    syncBitrate();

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
    const auto applyCountdownSwatch = [this] {
        m_countdownColorButton->setStyleSheet(
            QStringLiteral("QPushButton { background-color: %1; border: 1px solid #8a8a8a;"
                           " border-radius: 3px; }")
                .arg(m_countdownBackground.name()));
        m_countdownColorButton->setToolTip(
            tr("倒计时浮层的背景色：%1").arg(m_countdownBackground.name()));
    };
    applyCountdownSwatch();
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
        tr("录制开始时主窗口的去向。不最小化时窗口仍会用 WDA 排除出捕获。"));

    recordForm->addRow(tr("分辨率"), m_resolution);
    recordForm->addRow(tr("帧率"), m_fpsCombo);
    recordForm->addRow(tr("画质"), m_qualityCombo);
    recordForm->addRow(tr("码率"), m_bitrateSpin);
    recordForm->addRow(tr("倒计时"), countdownRow);
    recordForm->addRow(tr("容器"), m_containerCombo);
    recordForm->addRow(tr("开始时"), m_minimizeCombo);
    tabs->addTab(recordPage, tr("录制"));

    // ── 音视频 ────────────────────────────────────────────────────────
    auto* avPage = new QWidget(tabs);
    auto* avForm = new QFormLayout(avPage);
    avForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    m_audioModeCombo = new QComboBox(avPage);
    m_audioModeCombo->setObjectName(QStringLiteral("settingsAudioModeCombo"));
    m_audioModeCombo->addItem(tr("不录声音"), kAudioNone);
    m_audioModeCombo->addItem(tr("麦克风"), kAudioMic);
    m_audioModeCombo->addItem(tr("系统声音"), kAudioSystem);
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
    refreshAudioDeviceList(m_initial.audioDeviceId);

    m_volumeSlider = new QSlider(Qt::Horizontal, avPage);
    m_volumeSlider->setObjectName(QStringLiteral("settingsVolumeSlider"));
    m_volumeSlider->setRange(0, 200);
    m_volumeSlider->setValue(qRound(m_initial.volume * 100.0));
    m_volumeLabel = new QLabel(QStringLiteral("%1%").arg(m_volumeSlider->value()), avPage);
    m_volumeLabel->setObjectName(QStringLiteral("settingsVolumeLabel"));
    auto* volumeRow = new QHBoxLayout();
    volumeRow->addWidget(m_volumeSlider, 1);
    volumeRow->addWidget(m_volumeLabel);

    m_cursorCheck = new QCheckBox(tr("画面里包含鼠标指针"), avPage);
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
    auto* clickRadiusLabel = new QLabel(tr("半径"), avPage);
    auto* clickDurationLabel = new QLabel(tr("时长"), avPage);
    auto* clickRow = new QHBoxLayout();
    clickRow->addWidget(clickRadiusLabel);
    clickRow->addWidget(m_clickRadiusSpin);
    clickRow->addWidget(clickDurationLabel);
    clickRow->addWidget(m_clickDurationSpin);
    clickRow->addStretch(1);
    const auto syncClick = [this] {
        m_clickRadiusSpin->setEnabled(m_clickHighlightCheck->isChecked());
        m_clickDurationSpin->setEnabled(m_clickHighlightCheck->isChecked());
    };
    connect(m_clickHighlightCheck, &QCheckBox::toggled, this, syncClick);
    syncClick();

    m_backendCombo = new QComboBox(avPage);
    m_backendCombo->setObjectName(QStringLiteral("settingsBackendCombo"));
    m_backendCombo->addItem(tr("自动（优先 DXGI）"),
                            static_cast<int>(config::WpsRecCaptureBackend::Auto));
    m_backendCombo->addItem(tr("GDI（兼容性优先）"),
                            static_cast<int>(config::WpsRecCaptureBackend::Gdi));
    m_backendCombo->addItem(tr("DXGI（更快）"),
                            static_cast<int>(config::WpsRecCaptureBackend::Dxgi));
    selectByData(m_backendCombo, static_cast<int>(m_initial.captureBackend), 0);

    m_encoderCombo = new QComboBox(avPage);
    m_encoderCombo->setObjectName(QStringLiteral("settingsEncoderCombo"));
    m_encoderCombo->addItem(tr("自动（30fps 软件优先，60fps 硬件优先）"),
                            static_cast<int>(port::WpsRecEncoderPreference::Auto));
    m_encoderCombo->addItem(tr("软件编码（启动快）"),
                            static_cast<int>(port::WpsRecEncoderPreference::Software));
    m_encoderCombo->addItem(tr("硬件编码（帧率稳）"),
                            static_cast<int>(port::WpsRecEncoderPreference::Hardware));
    selectByData(m_encoderCombo, static_cast<int>(m_initial.encoderPreference), 0);

    avForm->addRow(tr("音源"), m_audioModeCombo);
    avForm->addRow(tr("设备"), m_audioDeviceCombo);
    avForm->addRow(tr("增益"), volumeRow);
    avForm->addRow(QString(), m_cursorCheck);
    avForm->addRow(QString(), m_clickHighlightCheck);
    avForm->addRow(tr("光圈"), clickRow);
    avForm->addRow(tr("抓取方式"), m_backendCombo);
    avForm->addRow(tr("编码方式"), m_encoderCombo);
    tabs->addTab(avPage, tr("音视频"));

    // ── 输出 ──────────────────────────────────────────────────────────
    auto* outputPage = new QWidget(tabs);
    auto* outputForm = new QFormLayout(outputPage);
    outputForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    m_directoryEdit = new QLineEdit(m_initial.directory, outputPage);
    m_directoryEdit->setObjectName(QStringLiteral("settingsDirectoryEdit"));
    m_browseButton = new QPushButton(tr("浏览…"), outputPage);
    m_browseButton->setObjectName(QStringLiteral("settingsBrowseButton"));
    auto* directoryRow = new QHBoxLayout();
    directoryRow->addWidget(m_directoryEdit, 1);
    directoryRow->addWidget(m_browseButton);

    m_templateEdit = new QLineEdit(m_initial.nameTemplate, outputPage);
    m_templateEdit->setObjectName(QStringLiteral("settingsTemplateEdit"));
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
    onAudioModeChanged();
}

void WpsRecSettingsDialog::onAudioModeChanged()
{
    const bool needsDevice = m_audioModeCombo->currentData().toInt() != kAudioNone;
    m_audioDeviceCombo->setEnabled(needsDevice);
    refreshAudioDeviceList(m_audioDeviceCombo->currentData().toString());
}

void WpsRecSettingsDialog::refreshAudioDeviceList(const QString& preferredId)
{
    const bool loopback = m_audioModeCombo->currentData().toInt() == kAudioSystem;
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
}

void WpsRecSettingsDialog::chooseCountdownBackground()
{
    const QColor picked =
        QColorDialog::getColor(m_countdownBackground, this, tr("选择倒计时背景颜色"));
    if (!picked.isValid()) {
        return;
    }
    m_countdownBackground = picked;
    m_countdownColorButton->setStyleSheet(
        QStringLiteral("QPushButton { background-color: %1; border: 1px solid #8a8a8a;"
                       " border-radius: 3px; }")
            .arg(m_countdownBackground.name()));
    m_countdownColorButton->setToolTip(
        tr("倒计时浮层的背景色：%1").arg(m_countdownBackground.name()));
}

WpsRecRecordingSettings WpsRecSettingsDialog::collect() const
{
    WpsRecRecordingSettings settings = m_initial;
    settings.resolutionWidth = m_resolution->resolutionWidth();
    settings.resolutionHeight = m_resolution->resolutionHeight();
    settings.frameRate = m_fpsCombo->currentData().toInt();
    settings.quality = m_qualityCombo->currentData().toInt();
    settings.bitrateKbps = settings.quality == 0 ? m_bitrateSpin->value() : 0;
    settings.countdownSeconds = m_countdownCombo->currentData().toInt();
    settings.countdownBackground = m_countdownBackground;
    settings.container = m_containerCombo->currentData().toString();
    settings.minimizeMode = static_cast<WpsRecMinimizeMode>(m_minimizeCombo->currentData().toInt());

    settings.audioMode = static_cast<WpsRecAudioMode>(m_audioModeCombo->currentData().toInt());
    settings.audioDeviceId = m_audioDeviceCombo->currentData().toString();
    settings.volume = m_volumeSlider->value() / 100.0;
    settings.drawCursor = m_cursorCheck->isChecked();

    settings.clickHighlight = m_clickHighlightCheck->isChecked();
    settings.clickHighlightRadius = m_clickRadiusSpin->value();
    settings.clickHighlightDurationMs = m_clickDurationSpin->value();
    settings.captureBackend =
        static_cast<config::WpsRecCaptureBackend>(m_backendCombo->currentData().toInt());
    settings.encoderPreference = static_cast<port::WpsRecEncoderPreference>(
        m_encoderCombo->currentData().toInt());

    settings.directory = m_directoryEdit->text();
    settings.nameTemplate = m_templateEdit->text();
    return settings;
}

WpsRecRecordingSettings WpsRecSettingsDialog::settings() const
{
    return collect();
}

} // namespace wpsrec::gui
