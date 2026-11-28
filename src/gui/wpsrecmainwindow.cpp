#include "gui/wpsrecmainwindow.h"

#include "gui/wpsrecfloatingbar.h"
#include "gui/wpsrecframegrabber.h"
#include "gui/wpsrecplayerpage.h"
#include "gui/wpsrecsessioncontroller.h"
#include "gui/wpsrecsettings.h"
#include "gui/wpsrecregionselector.h"
#include "runtime/wpsrecruntime.h"

#include "capture/wpsrecmousehook.h"
#include "capture/wpsrecwindowgrabber.h"

#include <windows.h>

#include <QAction>
#include <QCheckBox>
#include <QColor>
#include <QCloseEvent>
#include <QComboBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFormLayout>
#include <QGroupBox>
#include <QIcon>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPainter>
#include <QPixmap>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QSystemTrayIcon>
#include <QUrl>
#include <QVariant>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <utility>

namespace wpsrec::gui {
namespace {

/**
 * @brief 取当前前台窗口。
 * @return 句柄；**没有前台窗口**（会话切换中、锁屏、刚启动还没窗口）时返回空。
 * @note 桌面获得焦点时返回的**不是空**，而是 Progman（"Program Manager"）的句柄。
 *       所以要挡的不是"空句柄"，而是"Progman"——见 `chooseWindow()` 里那段判断。
 *       反过来也别指望这里返回空来兜底：把空句柄当"用户点了桌面"，会让提示语张冠李戴。
 */
const void* foregroundWindowHandle()
{
    return static_cast<const void*>(GetForegroundWindow());
}

/**
 * @brief 判断句柄是不是"系统外壳的那几块"（桌面、任务栏）。
 * @param[in] handle 窗口句柄。
 * @return true 表示这个"窗口"其实是桌面或任务栏。
 * @note 录它没有意义（壁纸、一条任务栏），但它是个合法窗口，`PrintWindow` 也不会失败，
 *       所以只能在选的时候挡掉。
 *
 *       几个类名的来历：
 *       - `Progman`：桌面窗口本身；`WorkerW` 是开启"显示桌面图标"时它的兄弟/父层，
 *         桌面获得焦点时这两者都可能出现在 `GetForegroundWindow()` 里（**不是**返回空）。
 *       - `Shell_TrayWnd`：任务栏；点任务栏空白处时它就是前台窗口。
 *       - `Shell_SecondaryTrayWnd`：副屏上的任务栏。
 */
bool isShellChrome(const void* handle)
{
    if (handle == nullptr) {
        return false;
    }
    const HWND window = static_cast<HWND>(const_cast<void*>(handle));
    wchar_t className[64]{};
    if (GetClassNameW(window, className, static_cast<int>(std::size(className))) == 0) {
        return false;
    }
    return wcscmp(className, L"Progman") == 0 || wcscmp(className, L"WorkerW") == 0
           || wcscmp(className, L"Shell_TrayWnd") == 0
           || wcscmp(className, L"Shell_SecondaryTrayWnd") == 0;
}

/**
 * @brief 句柄转十进制字符串，与 `WpsRecVideoTrackConfig::windowId` 同一口径。
 * @param[in] handle 窗口句柄。
 * @return 十进制文本（十进制而不是十六进制：配置里两种都认，十进制写出去更不容易被
 *         手改坏，也省掉 `0x` 前缀的歧义）。
 */
std::string windowHandleToString(const void* handle)
{
    return std::to_string(reinterpret_cast<std::uintptr_t>(handle));
}

/**
 * @brief 取窗口标题（UTF-8），取不到时给一句占位。
 * @param[in] handle 窗口句柄。
 * @return 标题文本。
 */
std::string windowTitleOf(const void* handle)
{
    const HWND window = static_cast<HWND>(const_cast<void*>(handle));
    const int length = GetWindowTextLengthW(window);
    if (length <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(length) + 1U, L'\0');
    const int copied = GetWindowTextW(window, wide.data(), length + 1);
    if (copied <= 0) {
        return {};
    }
    wide.resize(static_cast<std::size_t>(copied));
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide.data(), copied, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) {
        return {};
    }
    std::string utf8(static_cast<std::size_t>(bytes), '\0');
    (void)WideCharToMultiByte(CP_UTF8, 0, wide.data(), copied, utf8.data(), bytes, nullptr, nullptr);
    return utf8;
}

/**
 * @brief 状态灯的颜色。
 * @param[in] state 会话状态。
 * @return CSS 颜色，静态存储期。
 * @note 只有颜色在这里：文案必须走 `tr()`，而 `tr()` 的实参是字面量才能被 lupdate
 *       抽出来，所以文案留在 `applyState()` 的 switch 里，不做成表。
 */
const char* stateColor(port::WpsRecSessionState state)
{
    switch (state) {
    case port::WpsRecSessionState::Idle: return "#9e9e9e";
    case port::WpsRecSessionState::Preparing: return "#fb8c00";
    case port::WpsRecSessionState::Recording: return "#e53935";
    case port::WpsRecSessionState::Paused: return "#fb8c00";
    case port::WpsRecSessionState::Finalizing: return "#fb8c00";
    case port::WpsRecSessionState::Completed: return "#43a047";
    case port::WpsRecSessionState::Failed: return "#d32f2f";
    }
    return "#9e9e9e";
}

/**
 * @brief 毫秒转 `hh:mm:ss`。
 * @param[in] milliseconds 已录制毫秒数。
 * @return 定宽文本。
 */
QString formatElapsed(qint64 milliseconds)
{
    if (milliseconds < 0) {
        milliseconds = 0;
    }
    const qint64 total = milliseconds / 1000;
    return QString::asprintf("%02lld:%02lld:%02lld", static_cast<long long>(total / 3600),
                             static_cast<long long>((total / 60) % 60),
                             static_cast<long long>(total % 60));
}

/**
 * @brief 字节转人类可读的 MB / GB。
 * @param[in] bytes 字节数。
 * @return 形如 `12.3 MB`。
 */
QString formatBytes(quint64 bytes)
{
    const double megabytes = static_cast<double>(bytes) / (1024.0 * 1024.0);
    if (megabytes >= 1024.0) {
        return QString::asprintf("%.2f GB", megabytes / 1024.0);
    }
    return QString::asprintf("%.1f MB", megabytes);
}

/**
 * @brief 生成一个红色圆点图标（托盘用）。
 * @return 32×32 的图标；系统托盘在没有图标时会退化成一个空白方块。
 */
QIcon makeRecordingIcon(const QColor& color)
{
    QPixmap pixmap(32, 32);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(Qt::NoPen);
    painter.setBrush(color);
    painter.drawEllipse(QRectF(4, 4, 24, 24));
    return QIcon(pixmap);
}

} // namespace

QString recoveryCommandHint(const QString& directory)
{
    // 路径加引号：Windows 下的视频库路径可能带空格，这条命令要能直接复制粘贴。
    return QStringLiteral("wpsrecorder_cli --recover --rename --dir \"%1\"")
        .arg(QDir::toNativeSeparators(directory));
}

WpsRecMainWindow::WpsRecMainWindow(runtime::WpsRecRuntime& runtime, WpsRecSettingsStore settingsStore,
                                   WpsRecLoadedSettings loaded,
                                   capture::WpsRecClickHotspot& clickHotspot, QWidget* parent)
    : QMainWindow(parent)
    , m_runtime(runtime)
    , m_settingsStore(std::move(settingsStore))
    , m_clickHotspot(clickHotspot)
{
    m_controller = new WpsRecSessionController(runtime, this);
    buildUi();
    buildMenu();
    buildTray();
    connectSignals();

    // 先填那些不依赖设备枚举的控件，再枚举设备，最后按 id 恢复目标与音频设备——
    // 顺序反过来的话，`refreshDevices()` 会把刚选好的目标换回默认项。
    applySettings(loaded.settings);
    ensureFloatingBar();
    refreshDevices();
    restoreDeviceSelection(loaded.settings);
    applyState(port::WpsRecSessionState::Idle);

    // 配置文件读失败（不是"还没存过"）时要让人看见，否则用户改完参数重启发现没生效，
    // 只会怀疑是不是没点到保存。
    setHint(loaded.error);
}

WpsRecMainWindow::~WpsRecMainWindow() = default;

void WpsRecMainWindow::buildUi()
{
    setWindowTitle(tr("wpsrecorder — 屏幕录制"));
    setMinimumSize(880, 560);

    // 每个控件都挂一个 objectName：窗口层测试靠 findChild<T>(name) 定位它们
    // （成员是私有的，测试不该为此把界面结构暴露到头文件里），同时也是以后挂
    // QSS、写 UI 自动化脚本的锚点。名字用 camelCase，与成员名对应。
    auto* central = new QWidget(this);
    auto* root = new QVBoxLayout(central);
    root->setContentsMargins(18, 14, 18, 14);
    root->setSpacing(12);

    // ── 录制目标 ──────────────────────────────────────────────
    auto* targetRow = new QHBoxLayout();
    auto* targetLabel = new QLabel(tr("录制目标"), central);
    m_targetCombo = new QComboBox(central);
    m_targetCombo->setObjectName(QStringLiteral("targetCombo"));
    m_targetCombo->setMinimumWidth(240);
    m_regionButton = new QPushButton(tr("重新框选…"), central);
    m_regionButton->setObjectName(QStringLiteral("regionButton"));
    m_windowButton = new QPushButton(tr("选窗口…"), central);
    m_windowButton->setObjectName(QStringLiteral("windowButton"));
    m_windowButton->setToolTip(
        tr("录点下去那一刻正对着的窗口；被别的窗口挡住也能录。窗口最小化时画面会冻住。"));
    m_refreshTargetsButton = new QPushButton(tr("刷新"), central);
    m_refreshTargetsButton->setObjectName(QStringLiteral("refreshTargetsButton"));
    m_resolutionLabel = new QLabel(central);
    m_resolutionLabel->setObjectName(QStringLiteral("resolutionLabel"));
    m_resolutionLabel->setToolTip(
        tr("采集端只能按原始像素抓屏，不支持缩放。想要更小的画面请用区域框选。"));

    targetRow->addWidget(targetLabel);
    targetRow->addWidget(m_targetCombo);
    targetRow->addWidget(m_regionButton);
    targetRow->addWidget(m_windowButton);
    targetRow->addWidget(m_refreshTargetsButton);
    targetRow->addSpacing(8);
    targetRow->addWidget(m_resolutionLabel, 1);
    root->addLayout(targetRow);

    // ── 中部：左预览、右参数 ───────────────────────────────────
    auto* middleRow = new QHBoxLayout();
    middleRow->setSpacing(16);

    auto* previewBox = new QGroupBox(tr("预览"), central);
    auto* previewLayout = new QVBoxLayout(previewBox);
    m_previewLabel = new QLabel(previewBox);
    m_previewLabel->setObjectName(QStringLiteral("previewLabel"));
    m_previewLabel->setAlignment(Qt::AlignCenter);
    m_previewLabel->setMinimumSize(360, 200);
    m_previewLabel->setStyleSheet(QStringLiteral("background:#1b1b1d;color:#9e9e9e;border-radius:6px;"));
    m_previewLabel->setText(tr("点\"刷新预览\"抓一帧看看"));
    m_previewButton = new QPushButton(tr("刷新预览"), previewBox);
    m_previewButton->setObjectName(QStringLiteral("previewButton"));
    previewLayout->addWidget(m_previewLabel, 1);
    previewLayout->addWidget(m_previewButton);
    middleRow->addWidget(previewBox, 1);

    // 参数面板
    auto* paramsBox = new QGroupBox(tr("录制参数"), central);
    auto* form = new QFormLayout(paramsBox);
    form->setLabelAlignment(Qt::AlignLeft);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    m_fpsCombo = new QComboBox(paramsBox);
    m_fpsCombo->setObjectName(QStringLiteral("fpsCombo"));
    // 候选值与默认项都从 `g_frameRates` / `g_defaultFrameRate` 取，不写死序号：
    // 插一个帧率进表，序号会整体挪位，而写死的 3 不报错，只会把默认换成别的帧率。
    for (const int fps : g_frameRates) {
        m_fpsCombo->addItem(tr("%1 fps").arg(fps), fps);
    }
    m_fpsCombo->setCurrentIndex(m_fpsCombo->findData(g_defaultFrameRate));

    m_qualityCombo = new QComboBox(paramsBox);
    m_qualityCombo->setObjectName(QStringLiteral("qualityCombo"));
    // 档位顺序与每档的 CRF 都来自 `g_qualityLevels`：项数据就是 CRF，取值时不必再查表。
    // 文案留在窗口里，因为 `tr()` 要落在窗口这个翻译上下文上。
    // 这里必须用 C 数组推长度：`std::array<QString, N>` 的元素个数写在类型里，
    // 少写一个标签会被值初始化成空 QString，编译和"size() 相等"的断言都过得去，
    // 界面上就多一个空白项。C 数组的长度由初始化器决定，`std::size` 才查得出来。
    const QString qualityLabels[]{
        tr("高质量"), tr("标准"), tr("小体积"), tr("自定义码率")};
    static_assert(std::size(qualityLabels) == g_qualityLevels.size(),
                  "档位文案与 CRF 表条数必须一致");
    for (std::size_t i = 0; i < g_qualityLevels.size(); ++i) {
        m_qualityCombo->addItem(qualityLabels[i], g_qualityLevels[i]);
    }
    m_qualityCombo->setCurrentIndex(g_defaultQualityLevel);

    m_bitrateSpin = new QSpinBox(paramsBox);
    m_bitrateSpin->setObjectName(QStringLiteral("bitrateSpin"));
    m_bitrateSpin->setRange(500, 100000);
    m_bitrateSpin->setSingleStep(500);
    m_bitrateSpin->setValue(g_defaultBitrateKbps);
    m_bitrateSpin->setSuffix(tr(" kbps"));
    m_bitrateSpin->setEnabled(false); // 只有"自定义码率"才启用

    m_audioModeCombo = new QComboBox(paramsBox);
    m_audioModeCombo->setObjectName(QStringLiteral("audioModeCombo"));
    m_audioModeCombo->addItem(tr("不录声音"), static_cast<int>(WpsRecAudioMode::None));
    m_audioModeCombo->addItem(tr("麦克风"), static_cast<int>(WpsRecAudioMode::Microphone));
    m_audioModeCombo->addItem(tr("系统声音"), static_cast<int>(WpsRecAudioMode::System));

    m_audioDeviceCombo = new QComboBox(paramsBox);
    m_audioDeviceCombo->setObjectName(QStringLiteral("audioDeviceCombo"));
    m_audioDeviceCombo->setEnabled(false);

    m_volumeSlider = new QSlider(Qt::Horizontal, paramsBox);
    m_volumeSlider->setObjectName(QStringLiteral("volumeSlider"));
    m_volumeSlider->setRange(0, 200);
    m_volumeSlider->setValue(100);
    m_volumeLabel = new QLabel(tr("100%"), paramsBox);
    m_volumeLabel->setObjectName(QStringLiteral("volumeLabel"));
    auto* volumeRow = new QHBoxLayout();
    volumeRow->addWidget(m_volumeSlider, 1);
    volumeRow->addWidget(m_volumeLabel);

    m_cursorCheck = new QCheckBox(tr("画面里包含鼠标指针"), paramsBox);
    m_cursorCheck->setObjectName(QStringLiteral("cursorCheck"));
    m_cursorCheck->setChecked(true);

    // 点击高亮：勾选才出现光圈，半径与时长只有勾上才可调（关着调了也不生效，摆着只会误导）。
    m_clickHighlightCheck = new QCheckBox(tr("点击时显示光圈"), paramsBox);
    m_clickHighlightCheck->setObjectName(QStringLiteral("clickHighlightCheck"));
    m_clickHighlightCheck->setToolTip(tr("光圈的尺寸与持续时间可以调，它会一起录进视频"));
    m_clickRadiusSpin = new QSpinBox(paramsBox);
    m_clickRadiusSpin->setObjectName(QStringLiteral("clickRadiusSpin"));
    m_clickRadiusSpin->setRange(2, 400);
    m_clickRadiusSpin->setValue(72);
    m_clickRadiusSpin->setSuffix(tr(" px"));
    m_clickRadiusSpin->setToolTip(tr("光圈的直径"));
    m_clickRadiusSpin->setEnabled(false);
    m_clickDurationSpin = new QSpinBox(paramsBox);
    m_clickDurationSpin->setObjectName(QStringLiteral("clickDurationSpin"));
    m_clickDurationSpin->setRange(50, 5000);
    m_clickDurationSpin->setSingleStep(50);
    m_clickDurationSpin->setValue(500);
    m_clickDurationSpin->setSuffix(tr(" ms"));
    m_clickDurationSpin->setToolTip(tr("光圈从出现到完全消失的时间"));
    m_clickDurationSpin->setEnabled(false);
    auto* clickRow = new QHBoxLayout();
    clickRow->addWidget(m_clickRadiusSpin);
    clickRow->addWidget(m_clickDurationSpin);
    clickRow->addStretch(1);

    m_countdownCombo = new QComboBox(paramsBox);
    m_countdownCombo->setObjectName(QStringLiteral("countdownCombo"));
    for (const int seconds : {0, 3, 5, 10}) {
        m_countdownCombo->addItem(seconds == 0 ? tr("立即开始") : tr("%1 秒").arg(seconds), seconds);
    }

    m_containerCombo = new QComboBox(paramsBox);
    m_containerCombo->setObjectName(QStringLiteral("containerCombo"));
    m_containerCombo->addItem(QStringLiteral("MP4"), QStringLiteral("mp4"));
    m_containerCombo->addItem(QStringLiteral("MKV"), QStringLiteral("mkv"));

    m_templateEdit = new QLineEdit(paramsBox);
    m_templateEdit->setObjectName(QStringLiteral("templateEdit"));
    m_templateEdit->setText(defaultNameTemplate());
    m_templateEdit->setToolTip(tr("可用占位符：{date} 日期、{time} 时间"));

    m_directoryEdit = new QLineEdit(paramsBox);
    m_directoryEdit->setObjectName(QStringLiteral("directoryEdit"));
    m_directoryEdit->setPlaceholderText(tr("录制文件的存放目录"));
    m_browseButton = new QPushButton(tr("浏览…"), paramsBox);
    m_browseButton->setObjectName(QStringLiteral("browseButton"));
    auto* directoryRow = new QHBoxLayout();
    directoryRow->addWidget(m_directoryEdit, 1);
    directoryRow->addWidget(m_browseButton);

    form->addRow(tr("帧率"), m_fpsCombo);
    form->addRow(tr("画质"), m_qualityCombo);
    form->addRow(tr("码率"), m_bitrateSpin);
    form->addRow(tr("音源"), m_audioModeCombo);
    form->addRow(tr("设备"), m_audioDeviceCombo);
    form->addRow(tr("增益"), volumeRow);
    form->addRow(QString(), m_cursorCheck);
    form->addRow(QString(), m_clickHighlightCheck);
    form->addRow(tr("光圈"), clickRow);
    form->addRow(tr("倒计时"), m_countdownCombo);
    form->addRow(tr("容器"), m_containerCombo);
    form->addRow(tr("文件名"), m_templateEdit);
    form->addRow(tr("保存到"), directoryRow);
    middleRow->addWidget(paramsBox, 1);

    root->addLayout(middleRow, 1);

    // ── 状态区：灯 + 文案 + 计时 ──────────────────────────────
    auto* statusRow = new QHBoxLayout();
    statusRow->setSpacing(10);

    m_stateDot = new QLabel(central);
    m_stateDot->setObjectName(QStringLiteral("stateDot"));
    m_stateDot->setFixedSize(14, 14);
    m_stateText = new QLabel(central);
    m_stateText->setObjectName(QStringLiteral("stateText"));
    QFont stateFont = m_stateText->font();
    stateFont.setPointSize(stateFont.pointSize() + 2);
    stateFont.setBold(true);
    m_stateText->setFont(stateFont);

    m_elapsedLabel = new QLabel(QStringLiteral("00:00:00"), central);
    m_elapsedLabel->setObjectName(QStringLiteral("elapsedLabel"));
    QFont elapsedFont = m_elapsedLabel->font();
    elapsedFont.setFamily(QStringLiteral("Consolas"));
    elapsedFont.setStyleHint(QFont::Monospace);
    elapsedFont.setPointSize(26);
    elapsedFont.setBold(true);
    m_elapsedLabel->setFont(elapsedFont);

    statusRow->addWidget(m_stateDot);
    statusRow->addWidget(m_stateText);
    statusRow->addStretch(1);
    statusRow->addWidget(m_elapsedLabel);
    root->addLayout(statusRow);

    m_metricsLabel = new QLabel(central);
    m_metricsLabel->setObjectName(QStringLiteral("metricsLabel"));
    setMetricsText(tr("帧 0 · 丢帧 0 · 0.0 MB · 0.0 fps"));
    root->addWidget(m_metricsLabel);

    m_hintLabel = new QLabel(central);
    m_hintLabel->setObjectName(QStringLiteral("hintLabel"));
    m_hintLabel->setWordWrap(true);
    m_hintLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    root->addWidget(m_hintLabel);

    // ── 按钮行 ────────────────────────────────────────────────
    auto* buttonRow = new QHBoxLayout();
    m_startButton = new QPushButton(tr("开始录制"), central);
    m_startButton->setObjectName(QStringLiteral("startButton"));
    m_startButton->setMinimumHeight(38);
    m_startButton->setDefault(true);
    m_pauseButton = new QPushButton(tr("暂停"), central);
    m_pauseButton->setObjectName(QStringLiteral("pauseButton"));
    m_pauseButton->setMinimumHeight(38);
    m_stopButton = new QPushButton(tr("停止"), central);
    m_stopButton->setObjectName(QStringLiteral("stopButton"));
    m_stopButton->setMinimumHeight(38);
    m_screenshotButton = new QPushButton(tr("截图"), central);
    m_screenshotButton->setObjectName(QStringLiteral("screenshotButton"));
    m_screenshotButton->setMinimumHeight(38);
    m_openFolderButton = new QPushButton(tr("打开文件夹"), central);
    m_openFolderButton->setObjectName(QStringLiteral("openFolderButton"));
    m_openFolderButton->setMinimumHeight(38);
    m_playButton = new QPushButton(tr("播放"), central);
    m_playButton->setObjectName(QStringLiteral("playButton"));
    m_playButton->setMinimumHeight(38);

    buttonRow->addWidget(m_startButton, 1);
    buttonRow->addWidget(m_pauseButton);
    buttonRow->addWidget(m_stopButton, 1);
    buttonRow->addWidget(m_screenshotButton);
    buttonRow->addWidget(m_playButton);
    buttonRow->addWidget(m_openFolderButton);
    root->addLayout(buttonRow);

    // ── 结果 ──────────────────────────────────────────────────
    m_resultLabel = new QLabel(central);
    m_resultLabel->setObjectName(QStringLiteral("resultLabel"));
    m_resultLabel->setWordWrap(true);
    m_resultLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    root->addWidget(m_resultLabel);

    m_openFolderButton->hide();
    m_playButton->hide();
    m_resultLabel->hide();

    setCentralWidget(central);
}

void WpsRecMainWindow::buildMenu()
{
    QMenu* fileMenu = menuBar()->addMenu(tr("文件"));
    auto* openAction = fileMenu->addAction(tr("打开录制…"), this,
                                           &WpsRecMainWindow::openRecordingFromDisk);
    openAction->setObjectName(QStringLiteral("openRecordingAction"));
    fileMenu->addAction(tr("打开保存目录"), this, &WpsRecMainWindow::openOutputFolder);
    fileMenu->addSeparator();
    fileMenu->addAction(tr("退出"), this, &QWidget::close);

    QMenu* playerMenu = menuBar()->addMenu(tr("播放器"));
    playerMenu->addAction(tr("播放最近一次录制"), this, &WpsRecMainWindow::showPlayer);

    QMenu* helpMenu = menuBar()->addMenu(tr("帮助"));
    helpMenu->addAction(tr("关于"), this, [this] {
        QMessageBox::about(this, tr("关于 wpsrecorder"),
                           tr("屏幕录制器\n录制链路与会话内核见 docs/02 设计文档。"));
    });
}

void WpsRecMainWindow::buildTray()
{
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        // 没有托盘也能用：录制期间窗口隐藏时，悬浮条仍然能停止与恢复窗口。
        return;
    }

    m_tray = new QSystemTrayIcon(makeRecordingIcon(QColor(0x9e, 0x9e, 0x9e)), this);
    m_tray->setToolTip(tr("wpsrecorder"));

    auto* menu = new QMenu(this);
    menu->addAction(tr("显示窗口"), this, &WpsRecMainWindow::restoreWindow);
    menu->addSeparator();
    menu->addAction(tr("开始录制"), this, &WpsRecMainWindow::startRecording);
    menu->addAction(tr("停止录制"), this, &WpsRecMainWindow::stopRecording);
    menu->addSeparator();
    menu->addAction(tr("退出"), this, &QWidget::close);
    m_tray->setContextMenu(menu);

    connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::DoubleClick || reason == QSystemTrayIcon::Trigger) {
            restoreWindow();
        }
    });
    m_tray->show();
}

void WpsRecMainWindow::connectSignals()
{
    connect(m_startButton, &QPushButton::clicked, this, &WpsRecMainWindow::startRecording);
    connect(m_pauseButton, &QPushButton::clicked, this, &WpsRecMainWindow::togglePause);
    connect(m_stopButton, &QPushButton::clicked, this, &WpsRecMainWindow::stopRecording);
    connect(m_screenshotButton, &QPushButton::clicked, this, &WpsRecMainWindow::takeScreenshot);
    connect(m_browseButton, &QPushButton::clicked, this, &WpsRecMainWindow::browseForDirectory);
    connect(m_openFolderButton, &QPushButton::clicked, this, &WpsRecMainWindow::openOutputFolder);
    connect(m_playButton, &QPushButton::clicked, this, &WpsRecMainWindow::showPlayer);
    connect(m_regionButton, &QPushButton::clicked, this, &WpsRecMainWindow::chooseRegion);
    connect(m_windowButton, &QPushButton::clicked, this, &WpsRecMainWindow::chooseWindow);
    connect(m_clickHighlightCheck, &QCheckBox::toggled, this, [this](bool on) {
        // 关着的时候半径与时长不可调：它们只对光圈有意义，能改却不起作用最容易让人误会。
        m_clickRadiusSpin->setEnabled(on);
        m_clickDurationSpin->setEnabled(on);
    });
    connect(m_previewButton, &QPushButton::clicked, this, &WpsRecMainWindow::refreshPreview);
    connect(m_refreshTargetsButton, &QPushButton::clicked, this, &WpsRecMainWindow::refreshDevices);

    connect(m_targetCombo, &QComboBox::currentIndexChanged, this,
            [this](int) { onTargetChanged(); });
    connect(m_qualityCombo, &QComboBox::currentIndexChanged, this, [this](int index) {
        m_bitrateSpin->setEnabled(index == g_customQualityLevel);
    });
    connect(m_volumeSlider, &QSlider::valueChanged, this, [this](int value) {
        m_volumeLabel->setText(QStringLiteral("%1%").arg(value));
    });
    connect(m_audioModeCombo, &QComboBox::currentIndexChanged, this,
            [this](int) { refreshAudioDeviceList(); });

    m_countdownTimer.setInterval(1000);
    connect(&m_countdownTimer, &QTimer::timeout, this, &WpsRecMainWindow::tickCountdown);

    connect(m_controller, &WpsRecSessionController::stateChanged, this,
            &WpsRecMainWindow::onStateChanged);
    connect(m_controller, &WpsRecSessionController::elapsedChanged, this,
            &WpsRecMainWindow::onElapsed);
    connect(m_controller, &WpsRecSessionController::metricsChanged, this,
            &WpsRecMainWindow::onMetrics);
    connect(m_controller, &WpsRecSessionController::finished, this, &WpsRecMainWindow::onFinished);
    connect(m_controller, &WpsRecSessionController::failed, this, &WpsRecMainWindow::onFailed);
}

void WpsRecMainWindow::refreshDevices()
{
    // 记住当前选中的目标：刷新设备不该把用户刚选的屏换掉。
    const QString previousId = m_targetCombo->currentData().toString();
    const QString previousAudio = m_audioDeviceCombo->currentData().toString();

    m_loadingTargets = true;
    m_targetCombo->blockSignals(true);
    m_targetCombo->clear();

    m_videoDevices.clear();
    if (m_runtime.devices != nullptr) {
        const auto devices = m_runtime.devices->videoDevices();
        if (devices.ok()) {
            // std::vector → QVector：Qt 没有从 std::vector 的赋值运算符。
            const auto& list = devices.value();
            m_videoDevices = QVector<port::WpsRecDeviceInfo>(list.begin(), list.end());
        }
    }

    for (const port::WpsRecDeviceInfo& device : m_videoDevices) {
        const QString name = QString::fromUtf8(device.displayName.data(),
                                               static_cast<int>(device.displayName.size()));
        m_targetCombo->addItem(name, QString::fromStdString(device.id));
    }
    m_targetCombo->addItem(tr("自定义区域…"), QStringLiteral("region"));
    // "窗口…"不预先枚举窗口：下拉里列一堆没标题的句柄对用户没意义，改成点按钮时现取。
    m_targetCombo->addItem(tr("窗口…（点\"选窗口…\"指定）"), QStringLiteral("window"));

    int restored = -1;
    for (int index = 0; index < m_targetCombo->count(); ++index) {
        if (m_targetCombo->itemData(index).toString() == previousId) {
            restored = index;
            break;
        }
    }
    if (restored < 0) {
        // 没有记录就选默认设备（枚举器把主屏标成 isDefault）；一个设备都没有时落到
        // "自定义区域"，至少让人有办法录。
        restored = 0;
        for (int index = 0; index < m_videoDevices.size(); ++index) {
            if (m_videoDevices.at(index).isDefault) {
                restored = index;
                break;
            }
        }
    }
    m_targetCombo->setCurrentIndex(restored);
    m_targetCombo->blockSignals(false);

    m_audioDevices.clear();
    if (m_runtime.devices != nullptr) {
        const auto devices = m_runtime.devices->audioDevices();
        if (devices.ok()) {
            const auto& list = devices.value();
            m_audioDevices = QVector<port::WpsRecDeviceInfo>(list.begin(), list.end());
        }
    }
    refreshAudioDeviceList(previousAudio);

    onTargetChanged();
    m_loadingTargets = false;
}

void WpsRecMainWindow::refreshAudioDeviceList(const QString& preferredId)
{
    const auto mode = static_cast<WpsRecAudioMode>(m_audioModeCombo->currentData().toInt());

    m_audioDeviceCombo->blockSignals(true);
    m_audioDeviceCombo->clear();

    if (mode == WpsRecAudioMode::None) {
        m_audioDeviceCombo->addItem(tr("（不录声音）"), QString());
        m_audioDeviceCombo->setEnabled(false);
        m_audioDeviceCombo->blockSignals(false);
        return;
    }

    m_audioDeviceCombo->setEnabled(true);

    // 空 id 表示"系统默认设备"：会话层对空 deviceId 就是按默认设备解析的。
    m_audioDeviceCombo->addItem(mode == WpsRecAudioMode::System ? tr("默认系统输出")
                                                               : tr("默认麦克风"),
                                QString());

    const bool wantLoopback = mode == WpsRecAudioMode::System;
    for (const port::WpsRecDeviceInfo& device : m_audioDevices) {
        if (device.isLoopback != wantLoopback) {
            continue;
        }
        const QString name = QString::fromUtf8(device.displayName.data(),
                                               static_cast<int>(device.displayName.size()));
        m_audioDeviceCombo->addItem(name, QString::fromStdString(device.id));
    }

    if (!preferredId.isEmpty()) {
        const int index = m_audioDeviceCombo->findData(preferredId);
        if (index >= 0) {
            m_audioDeviceCombo->setCurrentIndex(index);
        }
    }
    m_audioDeviceCombo->blockSignals(false);
}

void WpsRecMainWindow::applySettings(const WpsRecRecordingSettings& settings)
{
    // 每个下拉框都按"认得就用、不认得退回默认项"处理：currentIndex 留在 -1 的话，
    // 界面上那一栏是空白，`currentData()` 给出无效值，点开始才会报一个和界面无关的错。
    const auto selectByData = [](QComboBox* combo, const QVariant& item, int fallback) {
        const int index = combo->findData(item);
        combo->setCurrentIndex(index >= 0 ? index : fallback);
    };

    // 回退项也按数据查：写死的 3 在别人往帧率表里插一项之后就不再是 30 fps 了。
    selectByData(m_fpsCombo, settings.frameRate,
                 std::max(m_fpsCombo->findData(g_defaultFrameRate), 0));

    // 配置里存的是 CRF（0 表示自定义码率），下拉框按序号，得反查 `g_qualityLevels`。
    const int qualityLevel = qualityLevelForCrf(settings.quality);
    m_qualityCombo->setCurrentIndex(qualityLevel);
    m_bitrateSpin->setEnabled(qualityLevel == g_customQualityLevel);
    m_bitrateSpin->setValue(settings.bitrateKbps);

    selectByData(m_audioModeCombo, static_cast<int>(settings.audioMode), 0);
    m_volumeSlider->setValue(qRound(settings.volume * 100.0));
    m_volumeLabel->setText(QStringLiteral("%1%").arg(m_volumeSlider->value()));
    m_cursorCheck->setChecked(settings.drawCursor);
    m_clickHighlightCheck->setChecked(settings.clickHighlight);
    m_clickRadiusSpin->setValue(settings.clickHighlightRadius);
    m_clickDurationSpin->setValue(settings.clickHighlightDurationMs);
    // `setChecked()` 没改变状态时不会发 `toggled`，那两个数字框的可用性得在这里对一次。
    m_clickRadiusSpin->setEnabled(settings.clickHighlight);
    m_clickDurationSpin->setEnabled(settings.clickHighlight);
    selectByData(m_countdownCombo, settings.countdownSeconds, 0);
    selectByData(m_containerCombo, settings.container, 0);
    m_templateEdit->setText(settings.nameTemplate);
    m_directoryEdit->setText(QDir::toNativeSeparators(settings.directory));
}

void WpsRecMainWindow::restoreDeviceSelection(const WpsRecRecordingSettings& settings)
{
    if (!settings.windowId.isEmpty()) {
        // 窗口优先。句柄跨进程重启就失效，所以这里只"试着恢复"：能拿到标题就说明还活着，
        // 拿不到就把下拉框留在默认项上，并把提示写清楚——别让人以为还在录那个窗口。
        m_windowId = settings.windowId;
        m_regionMode = false;
        const int index = m_targetCombo->findData(QStringLiteral("window"));
        if (index >= 0) {
            m_targetCombo->setCurrentIndex(index);
        }
        const HWND window =
            reinterpret_cast<HWND>(static_cast<std::uintptr_t>(settings.windowId.toULongLong()));
        if (window == nullptr || IsWindow(window) == FALSE) {
            setHint(tr("上次录的窗口已经关了，请重新点\"选窗口…\""));
        }
    } else if (settings.regionEnabled && !settings.region.isEmpty()) {
        m_region = settings.region;
        m_windowId.clear();
        const int index = m_targetCombo->findData(QStringLiteral("region"));
        if (index >= 0) {
            m_targetCombo->setCurrentIndex(index);
        }
        m_regionMode = true;
    } else {
        const int index = m_targetCombo->findData(settings.videoDeviceId);
        if (index >= 0) {
            m_targetCombo->setCurrentIndex(index);
        }
        m_regionMode = false;
        m_windowId.clear();
    }

    // 音频设备列表只在有声音时才枚举；按 id 选不中就保留"系统默认"那一项。
    if (settings.audioMode != WpsRecAudioMode::None) {
        refreshAudioDeviceList(settings.audioDeviceId);
    }

    updateResolutionHint();
}

bool WpsRecMainWindow::persistSettings()
{
    // 存不下不影响录制，所以这里不弹窗、也不写提示行：写在这里的提示会被调用点后面的
    // `setHint()` 或者窗口析构抹掉，等于写了一条永远看不到的消息。怎么让人看见交给调用方。
    return m_settingsStore.save(collectSettings());
}

void WpsRecMainWindow::onTargetChanged()
{
    const QString target = m_targetCombo->currentData().toString();
    const bool region = target == QStringLiteral("region");
    if (region && m_region.isEmpty() && !m_loadingTargets) {
        // 选了"自定义区域"但还没框过：立刻让用户去框。取消就退回到第一块屏，
        // 不能停在一个"没有区域却声称是区域模式"的状态上。
        setHint(tr("拖动鼠标框出要录的区域，Esc 取消"));
        const QRect selected = selectCaptureRegion(this);
        if (selected.isEmpty()) {
            m_targetCombo->blockSignals(true);
            m_targetCombo->setCurrentIndex(0);
            m_targetCombo->blockSignals(false);
            m_regionMode = false;
            setHint(tr("没有选中区域，已退回整屏"));
            updateResolutionHint();
            return;
        }
        m_region = selected;
    }

    m_regionMode = region;
    // 只要当前选中的不是"窗口"，就把上一次选的窗口清掉。早先只清 region 那一种，于是
    // "从窗口切到 2 号屏"之后 m_windowId 还留着、配置里继续写它，录的仍是那个窗口——
    // 用户看到的下拉框在 2 号屏上，录出来却是别的窗口。
    // 判据看下拉框自己的选中项，而不是 `region` 这个局部量：那只是"是不是区域模式"。
    if (target != QStringLiteral("window")) {
        m_windowId.clear();
    }
    updateResolutionHint();
}

void WpsRecMainWindow::chooseWindow()
{
    // 先把窗口藏起来再取前台窗口：不藏的话点完按钮，前台窗口还是本程序自己。
    const bool wasVisible = isVisible();
    if (wasVisible) {
        hide();
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    }

    const void* foreground = foregroundWindowHandle();

    if (wasVisible) {
        show();
        raise();
        activateWindow();
    }

    if (foreground == nullptr) {
        setHint(tr("没取到前台窗口，请先把要录的窗口切到最前面再点一次"));
        return;
    }

    // 桌面 / 任务栏获得焦点时前台窗口是 Progman、WorkerW 或 Shell_TrayWnd（不是空句柄）。
    // 录它们只会得到壁纸或一条任务栏，而且 `PrintWindow` 也不会失败，所以必须在这里挡掉。
    if (isShellChrome(foreground)) {
        setHint(tr("桌面和任务栏不是可录的窗口，请先把要录的窗口切到最前面再点一次"));
        return;
    }

    if (foreground == reinterpret_cast<const void*>(winId())) {
        setHint(tr("不能录本程序自己的窗口（录制期间它会自动隐藏）"));
        return;
    }

    m_windowId = QString::fromStdString(windowHandleToString(foreground));
    m_regionMode = false;
    m_region = QRect();

    // 下拉框切到"窗口…"而不触发它的槽：目标已经定了，不必再走"请框选/请选窗口"那一段。
    const int windowIndex = m_targetCombo->findData(QStringLiteral("window"));
    if (windowIndex >= 0) {
        m_targetCombo->blockSignals(true);
        m_targetCombo->setCurrentIndex(windowIndex);
        m_targetCombo->blockSignals(false);
    }

    updateResolutionHint();
    QString title = QString::fromStdString(windowTitleOf(foreground));
    if (title.isEmpty()) {
        title = tr("（无标题）");
    }
    setHint(tr("已选窗口「%1」。录制时窗口被遮挡也照样能录；最小化时画面会冻住。").arg(title));
}

void WpsRecMainWindow::chooseRegion()
{
    // 先把主窗口藏起来，否则遮罩下面压着的是自己的窗口，框不准。
    const bool wasVisible = isVisible();
    if (wasVisible) {
        hide();
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    }

    const QRect selected = selectCaptureRegion(this);

    if (wasVisible) {
        show();
        raise();
    }

    if (selected.isEmpty()) {
        setHint(tr("没有选中区域"));
        return;
    }

    m_region = selected;
    m_regionMode = true;

    // 把下拉框切到"自定义区域"而不触发它的槽（区域已经有了，不必再框一次）。
    const int regionIndex = m_targetCombo->findData(QStringLiteral("region"));
    if (regionIndex >= 0) {
        m_targetCombo->blockSignals(true);
        m_targetCombo->setCurrentIndex(regionIndex);
        m_targetCombo->blockSignals(false);
    }

    updateResolutionHint();
    setHint(tr("已选择区域 %1 × %2").arg(m_region.width()).arg(m_region.height()));
}

void WpsRecMainWindow::refreshPreview()
{
    m_previewLabel->setText(tr("正在抓取…"));
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);

    const WpsRecGrabbedFrame grabbed = grabSingleFrame(m_runtime, currentVideoTrack());
    if (!grabbed.error.isEmpty()) {
        m_previewLabel->setPixmap(QPixmap());
        m_previewLabel->setText(tr("预览不可用"));
        setHint(grabbed.error);
        return;
    }

    const QSize target = m_previewLabel->size();
    m_previewLabel->setPixmap(QPixmap::fromImage(
        grabbed.image.scaled(target, Qt::KeepAspectRatio, Qt::SmoothTransformation)));
}

void WpsRecMainWindow::takeScreenshot()
{
    const QString directory = outputDirectory();
    if (directory.isEmpty() || !QDir().mkpath(directory)) {
        setHint(tr("无法创建保存目录：%1").arg(QDir::toNativeSeparators(directory)));
        return;
    }

    setHint(tr("正在截图…"));
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);

    const WpsRecGrabbedFrame grabbed = grabSingleFrame(m_runtime, currentVideoTrack());
    if (!grabbed.error.isEmpty()) {
        setHint(tr("截图失败：%1").arg(grabbed.error));
        return;
    }

    const QString path = defaultScreenshotPath(directory);
    const QString error = saveFrameAsPng(grabbed.image, path);
    if (!error.isEmpty()) {
        setHint(tr("截图失败：%1").arg(error));
        return;
    }
    setHint(tr("截图已保存：%1").arg(QDir::toNativeSeparators(path)));
}

void WpsRecMainWindow::startRecording()
{
    // 托盘那条"开始录制"与按钮连的是同一个槽，但按钮有 applyState() 在忙时禁用，
    // 托盘 action 没有这层保护。没有这个守卫，录制中从托盘点一次就会撞上控制器的
    // "上一次录制还没有收尾完成"，beginRecording() 据此把界面复位成"就绪"——
    // 按钮全亮、参数可改，而录制、计时、悬浮条都还在跑。
    // 倒计时这一段要单独挡：这段时间控制器还没 start()，isBusy() 与 m_teardownPending
    // 都是 false，只看它们挡不住。不挡的话，从托盘再点一次会重新拉起计数器——
    // 10 秒数到 2 秒时误点，就会退回 10 秒。
    if (m_countdownTimer.isActive()) {
        setHint(tr("正在倒计时，点\"停止\"可以取消"));
        return;
    }
    if (m_controller->isBusy() || m_teardownPending) {
        setHint(tr("正在录制，先停止当前录制"));
        return;
    }

    const QString directory = outputDirectory();
    if (directory.isEmpty()) {
        QMessageBox::warning(this, tr("无法开始录制"), tr("请先选择保存目录"));
        return;
    }
    if (!QDir().mkpath(directory)) {
        QMessageBox::warning(this, tr("无法开始录制"),
                             tr("目录不存在且创建失败：%1").arg(QDir::toNativeSeparators(directory)));
        return;
    }

    m_elapsedLabel->setText(QStringLiteral("00:00:00"));
    m_lastMetricsText = tr("帧 0 · 丢帧 0 · 0.0 MB · 0.0 fps");
    setMetricsText(m_lastMetricsText);
    m_resultLabel->hide();
    m_openFolderButton->hide();
    m_playButton->hide();
    setHint(QString());

    // 点击开始这一刻的取值就是"用户认下的参数"，先落盘：即使随后录制崩了、进程被强杀，
    // 下次启动也还是这一套，不必重填。
    // 必须放在清提示之后：保存失败的那句话写在前面，会被上面这一行 `setHint(QString())` 抹掉。
    if (!persistSettings()) {
        setHint(tr("参数未能保存：%1").arg(m_settingsStore.lastError()));
    }
    if (m_floatingBar != nullptr) {
        m_floatingBar->setPaused(false);
    }

    // 钩子挂在这里而不是 beginRecording() 里：倒计时可能长达 10 秒，用户在这段时间里
    // 往往就开始操作了。挂到倒计时结束，那 10 秒的点击一个都记不到——而"开抓前挂好"
    // 这件事本身也只能在这里做到，因为 start() 一返回采集线程就已经在出帧了。
    //
    // 挂不上就**不开始**：配置里 clickHighlight 是开着的，照常录下去而画面里一个光圈
    // 都没有，比明确报错更糟。先 detach（attach 失败可能已经挂了一半），再复位。
    if (m_clickHighlightCheck->isChecked()) {
        if (m_clickHook == nullptr) {
            m_clickHook = std::make_unique<capture::WpsRecMouseHook>();
        }
        // attach() 幂等：上一次因为 start() 失败而被摘掉之后，这里照常重挂；
        // 万一它还挂着（同一张表），也直接返回成功。
        const WpsRecStatus hooked = m_clickHook->attach(m_clickHotspot);
        if (failed(hooked)) {
            m_clickHook->detach();
            setHint(tr("点击高亮启不来（装不上鼠标钩子），没有开始录制。"
                       "可以取消勾选「点击高亮」再试。"));
            QMessageBox::warning(this, tr("无法开始录制"),
                                 tr("装不上鼠标钩子，点击高亮开不了。\n"
                                    "请取消勾选「点击高亮」后再试。"));
            return;
        }
    } else if (m_clickHook != nullptr) {
        // 这一轮没勾高亮：上一次可能还挂着（例如倒计时取消那条路走过的补挂）。
        // 不摘的话它还会往热点表里写，而这次没有采集源在读它。
        m_clickHook->detach();
    }

    const int countdown = m_countdownCombo->currentData().toInt();
    if (countdown <= 0) {
        beginRecording();
        return;
    }

    // 倒计时由入口自己做：会话层的 countdown 字段不生效（见 wpsrecrecordingconfig.h）。
    m_countdownLeft = countdown;
    m_startButton->setEnabled(false);
    // 倒计时期间会话状态还是 Idle，applyState() 按"没在录"把"停止"禁掉了；但这一刻
    // 它是唯一的取消入口，所以显式放开——点它走 stopRecording() 的取消分支。
    m_stopButton->setEnabled(true);
    m_stateText->setText(tr("%1 秒后开始…").arg(m_countdownLeft));
    m_stateDot->setStyleSheet(QStringLiteral("background:#fb8c00;border-radius:7px;"));
    m_countdownTimer.start();
}

void WpsRecMainWindow::tickCountdown()
{
    --m_countdownLeft;
    if (m_countdownLeft > 0) {
        m_stateText->setText(tr("%1 秒后开始…").arg(m_countdownLeft));
        return;
    }

    m_countdownTimer.stop();
    beginRecording();
}

void WpsRecMainWindow::beginRecording()
{
    // 先把"正在准备…"画出来。下面这一次调用在同一个线程里同步开设备、协商编码器、
    // 建封装器；内核发的 Preparing 是排队事件，要等它返回才会被处理，不在这里先切一次，
    // 用户点完按钮看到的就是一动不动的"就绪"，然后直接跳到"正在录制"。
    // ExcludeUserInputEvents：这期间不接受第二次点击，避免重入。
    applyState(port::WpsRecSessionState::Preparing);
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);

    // 钩子已经在 startRecording() 里挂好了（倒计时之前，见那里的说明）。这里只负责
    // 在 start() 失败时把它摘掉：这次没开始，留着它只会一路往热点表里写。
    const bool wantHighlight = m_clickHighlightCheck->isChecked();

    const QString error = m_controller->start(makeConfig());
    if (!error.isEmpty()) {
        // 控制器已经把这次 start 的排队回调作废，状态只能由这里复位。
        if (wantHighlight && m_clickHook != nullptr) {
            m_clickHook->detach();
        }
        applyState(port::WpsRecSessionState::Idle);
        QMessageBox::warning(this, tr("无法开始录制"), error);
        return;
    }
    if (wantHighlight) {
        setHint(QString());
    }
}

void WpsRecMainWindow::stopRecording()
{
    // 倒计时阶段按"停止"= 取消这一次开始。
    // 钩子已经在 beginRecording() 之前挂上了（为了不丢开抓前的点击），这里必须摘掉：
    // 视频根本没开始，留着它只会一路往热点表里写，下次开录时表里躺着这轮的点击。
    if (m_countdownTimer.isActive()) {
        m_countdownTimer.stop();
        if (m_clickHook != nullptr) {
            m_clickHook->detach();
        }
        applyState(port::WpsRecSessionState::Idle);
        setHint(tr("已取消"));
        return;
    }

    // 从这一刻起，到 finished / failed 到达为止，都不能开始下一次录制：控制器要等收尾
    // 线程 join 完、录制锁放掉才接得住 start()。收尾快时 Completed 那条状态事件会先到，
    // 它只说明内核收完尾了，不代表控制器已经空闲——见 applyState() 里的说明。
    m_teardownPending = true;

    // 立刻摘钩子，不等 finished：从这一刻到收尾完成（含 remux）可能有好几百毫秒，
    // 这期间的点击还会往热点表里写。表容量是 8，塞满了会把下一轮开头的点击挤掉。
    // `detach()` 幂等，onFinished / onFailed 里再调一次没有副作用。
    if (m_clickHook != nullptr) {
        m_clickHook->detach();
    }

    // 收尾在后台线程跑，界面立刻回到"正在收尾…"；按钮由状态回调重新启用。
    m_stopButton->setEnabled(false);
    m_pauseButton->setEnabled(false);
    setMetricsText(tr("正在收尾，请稍候…"));
    m_controller->stop();
}

void WpsRecMainWindow::togglePause()
{
    const QString error = m_paused ? m_controller->resume() : m_controller->pause();
    if (!error.isEmpty()) {
        QMessageBox::warning(this, tr("无法切换暂停"), error);
    }
}

void WpsRecMainWindow::browseForDirectory()
{
    const QString directory = QFileDialog::getExistingDirectory(
        this, tr("选择保存目录"), outputDirectory(), QFileDialog::ShowDirsOnly);
    if (!directory.isEmpty()) {
        m_directoryEdit->setText(QDir::toNativeSeparators(directory));
    }
}

void WpsRecMainWindow::openOutputFolder()
{
    if (!m_lastOutput.isEmpty()) {
        const QFileInfo info(m_lastOutput);
        QDesktopServices::openUrl(QUrl::fromLocalFile(info.absolutePath()));
        return;
    }
    const QString directory = outputDirectory();
    if (!directory.isEmpty()) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(directory));
    }
}

void WpsRecMainWindow::showPlayer()
{
    if (m_lastOutput.isEmpty()) {
        QMessageBox::information(this, tr("播放"), tr("还没有录好的文件"));
        return;
    }
    if (m_playerPage == nullptr) {
        m_playerPage = new WpsRecPlayerPage(this);
    }
    m_playerPage->openFile(m_lastOutput);
}

void WpsRecMainWindow::openRecordingFromDisk()
{
    const QString file = QFileDialog::getOpenFileName(
        this, tr("打开录制"), outputDirectory(), tr("视频 (*.mp4 *.mkv);;所有文件 (*)"));
    if (file.isEmpty()) {
        return;
    }
    if (m_playerPage == nullptr) {
        m_playerPage = new WpsRecPlayerPage(this);
    }
    m_playerPage->openFile(file);
}

void WpsRecMainWindow::ensureFloatingBar()
{
    if (m_floatingBar != nullptr) {
        return;
    }
    m_floatingBar = new WpsRecFloatingBar(this);
    connect(m_floatingBar, &WpsRecFloatingBar::pauseToggled, this,
            &WpsRecMainWindow::togglePause);
    connect(m_floatingBar, &WpsRecFloatingBar::stopRequested, this,
            &WpsRecMainWindow::stopRecording);
    connect(m_floatingBar, &WpsRecFloatingBar::restoreRequested, this,
            &WpsRecMainWindow::restoreWindow);
}

void WpsRecMainWindow::restoreWindow()
{
    showNormal();
    raise();
    activateWindow();
}

void WpsRecMainWindow::onStateChanged(port::WpsRecSessionState state)
{
    if (state == port::WpsRecSessionState::Failed) {
        // 失败之后控制器还要在后台 teardown（join 采集线程、关编码器、abort 封装），
        // 录制锁到那时才放。与点"停止"一样，这段时间不许开始下一次，关窗也别再问一遍。
        m_teardownPending = true;
    }

    m_paused = state == port::WpsRecSessionState::Paused;

    switch (state) {
    case port::WpsRecSessionState::Recording:
        // 开始录了就把主窗口收起来：它自己也在屏幕上，不藏就会一起被录进去。
        // 只有窗口本来就显示着才藏——测试与"从命令行起 GUI 但没开窗"的场景下，
        // 不该凭空弹出一个悬浮条。
        if (isVisible()) {
            // 顺序不能反：先让悬浮条出来，确认它真的可见了再藏窗口。
            // 反过来的话，一旦悬浮条起不来，用户既看不到窗口也点不到"停止"。
            m_floatingBar->show();
            if (m_floatingBar->isVisible()) {
                m_hiddenByRecording = true;
                hide();
            }
        }
        // 悬浮条的外观跟着状态走，**不能**写在上面那个 if 里：点过"停止"以外的恢复
        // 路径上窗口是隐藏的（录制一开始就 hide 了），写进 if 就会漏掉这一跳——
        // 悬浮条停在"已暂停/继续"，而 m_paused 已经是 false。用户再点一次"继续"，
        // togglePause() 读到的却是 false，于是又 pause 一次。
        syncFloatingBar(state);
        break;
    case port::WpsRecSessionState::Paused:
        syncFloatingBar(state);
        break;
    default:
        break;
    }

    if (m_tray != nullptr) {
        const bool recording = state == port::WpsRecSessionState::Recording
                               || state == port::WpsRecSessionState::Paused;
        m_tray->setIcon(makeRecordingIcon(
            QColor(QString::fromUtf8(stateColor(state)))));
        m_tray->setToolTip(recording ? tr("wpsrecorder — 正在录制") : tr("wpsrecorder"));
    }

    applyState(state);
}

void WpsRecMainWindow::syncFloatingBar(port::WpsRecSessionState state)
{
    if (m_floatingBar == nullptr) {
        return;
    }
    m_floatingBar->setElapsedText(m_elapsedLabel->text());
    m_floatingBar->setPaused(state == port::WpsRecSessionState::Paused);
}

void WpsRecMainWindow::onElapsed(qint64 milliseconds)
{
    const QString text = formatElapsed(milliseconds);
    m_elapsedLabel->setText(text);
    if (m_floatingBar != nullptr) {
        m_floatingBar->setElapsedText(text);
    }
}

void WpsRecMainWindow::onMetrics(quint64 frames, quint64 droppedFrames, double fps, quint64 bytes)
{
    m_lastMetricsText = tr("帧 %1 · 丢帧 %2 · %3 · %4 fps")
                            .arg(frames)
                            .arg(droppedFrames)
                            .arg(formatBytes(bytes))
                            .arg(fps, 0, 'f', 1);
    setMetricsText(m_lastMetricsText);
}

void WpsRecMainWindow::onFinished(const QString& outputPath)
{
    // 走到这里说明控制器已经 join 了收尾线程、放掉了录制锁，下一次录制真的能开始了。
    m_teardownPending = false;
    m_paused = false;
    // 钩子跟录制同生共死：不收的话，停止之后每次点击还会往热点表里写，
    // 下一次开录前那几帧就会带上"上次的点击"。detach 幂等，重复调没有副作用。
    if (m_clickHook != nullptr) {
        m_clickHook->detach();
    }

    if (m_floatingBar != nullptr) {
        m_floatingBar->hide();
    }
    if (m_hiddenByRecording) {
        m_hiddenByRecording = false;
        restoreWindow();
    }

    m_lastOutput = outputPath;
    m_resultLabel->setText(tr("已保存：%1").arg(QDir::toNativeSeparators(outputPath)));
    m_resultLabel->show();
    m_openFolderButton->show();
    m_playButton->show();

    // 收尾期间那一行写的是"正在收尾，请稍候…"，现在结束了得把它换回最后一组统计，
    // 否则用户会看到一句永远停在"请稍候"的提示。
    if (!m_lastMetricsText.isEmpty()) {
        setMetricsText(m_lastMetricsText);
    }
    applyState(port::WpsRecSessionState::Completed);
}

void WpsRecMainWindow::onFailed(const QString& message)
{
    // 失败之后控制器也已收尾完毕（可能没有收尾线程），按钮同样要放开。
    m_teardownPending = false;
    m_paused = false;
    if (m_clickHook != nullptr) {
        m_clickHook->detach();
    }

    if (m_floatingBar != nullptr) {
        m_floatingBar->hide();
    }
    if (m_hiddenByRecording) {
        m_hiddenByRecording = false;
        restoreWindow();
    }

    setMetricsText(tr("已停止（失败）"));
    applyState(port::WpsRecSessionState::Failed);
    QMessageBox::warning(this, tr("录制失败"), message);
}

void WpsRecMainWindow::applyState(port::WpsRecSessionState state)
{
    // 文案必须在这里逐条写 tr()：lupdate 只认字面量实参，放进静态表就抽不出来。
    switch (state) {
    case port::WpsRecSessionState::Idle: m_stateText->setText(tr("就绪")); break;
    case port::WpsRecSessionState::Preparing: m_stateText->setText(tr("正在准备…")); break;
    case port::WpsRecSessionState::Recording: m_stateText->setText(tr("正在录制")); break;
    case port::WpsRecSessionState::Paused: m_stateText->setText(tr("已暂停")); break;
    case port::WpsRecSessionState::Finalizing: m_stateText->setText(tr("正在收尾…")); break;
    case port::WpsRecSessionState::Completed: m_stateText->setText(tr("已完成")); break;
    case port::WpsRecSessionState::Failed: m_stateText->setText(tr("失败")); break;
    }

    m_stateDot->setStyleSheet(
        QStringLiteral("background:%1;border-radius:7px;").arg(QString::fromUtf8(stateColor(state))));

    const bool busy = state == port::WpsRecSessionState::Preparing
                      || state == port::WpsRecSessionState::Recording
                      || state == port::WpsRecSessionState::Paused
                      || state == port::WpsRecSessionState::Finalizing;
    const bool canStop = state == port::WpsRecSessionState::Recording
                         || state == port::WpsRecSessionState::Paused;
    const bool editable = !busy && !m_teardownPending;

    // `Completed` 只说明内核收完尾了，不代表控制器能接下一次录制：这条状态事件先于
    // `finished` 入队，此刻收尾线程还没 join、录制锁还攥在控制器手里。这时放开"开始"，
    // 用户点下去只会撞出"上一次录制还没有收尾完成"，紧接着又跳出一条"已保存"。
    // 所以能不能开始由 m_teardownPending 决定，只有 finished / failed 才把它清掉。
    m_startButton->setEnabled(editable);
    m_stopButton->setEnabled(canStop);
    m_pauseButton->setEnabled(canStop);
    m_pauseButton->setText(state == port::WpsRecSessionState::Paused ? tr("继续") : tr("暂停"));

    // 录制期间参数与目标都锁住：它们只在 create() 时被读一次，改了也不会生效，
    // 让它可编辑只会让人以为"改了就能用"。
    for (QWidget* widget :
         {static_cast<QWidget*>(m_directoryEdit), static_cast<QWidget*>(m_browseButton),
          static_cast<QWidget*>(m_targetCombo), static_cast<QWidget*>(m_regionButton),
          static_cast<QWidget*>(m_refreshTargetsButton), static_cast<QWidget*>(m_fpsCombo),
          static_cast<QWidget*>(m_qualityCombo), static_cast<QWidget*>(m_audioModeCombo),
          static_cast<QWidget*>(m_cursorCheck), static_cast<QWidget*>(m_countdownCombo),
          static_cast<QWidget*>(m_containerCombo), static_cast<QWidget*>(m_templateEdit),
          static_cast<QWidget*>(m_previewButton)}) {
        widget->setEnabled(editable);
    }
    m_bitrateSpin->setEnabled(editable && m_qualityCombo->currentIndex() == g_customQualityLevel);
    m_volumeSlider->setEnabled(editable);
    m_audioDeviceCombo->setEnabled(
        editable && static_cast<WpsRecAudioMode>(m_audioModeCombo->currentData().toInt())
                        != WpsRecAudioMode::None);

    // 截图随时可点：它走的是独立的抓帧路径，不占录制锁。只有收尾那一小段关掉，
    // 免得和重新发布产物抢同一块屏幕的拷贝。
    m_screenshotButton->setEnabled(!m_teardownPending);

    switch (state) {
    case port::WpsRecSessionState::Recording:
        setWindowTitle(tr("wpsrecorder — 正在录制"));
        break;
    case port::WpsRecSessionState::Paused:
        setWindowTitle(tr("wpsrecorder — 已暂停"));
        break;
    default:
        setWindowTitle(tr("wpsrecorder — 屏幕录制"));
        break;
    }
}

void WpsRecMainWindow::setMetricsText(const QString& text)
{
    m_metricsLabel->setText(text);
}

void WpsRecMainWindow::setHint(const QString& text)
{
    m_hintLabel->setText(text);
    m_hintLabel->setVisible(!text.isEmpty());
}

QString WpsRecMainWindow::outputDirectory() const
{
    const QString text = m_directoryEdit->text().trimmed();
    return text.isEmpty() ? defaultOutputDirectory() : text;
}

void WpsRecMainWindow::updateResolutionHint()
{
    if (!m_windowId.isEmpty()) {
        m_resolutionLabel->setText(tr("窗口 %1").arg(QString::fromStdString(
            windowTitleOf(reinterpret_cast<void*>(static_cast<std::uintptr_t>(
                m_windowId.toULongLong()))))));
        return;
    }
    if (m_regionMode) {
        m_resolutionLabel->setText(tr("区域 %1 × %2").arg(m_region.width()).arg(m_region.height()));
        return;
    }

    const QString id = m_targetCombo->currentData().toString();
    for (const port::WpsRecDeviceInfo& device : m_videoDevices) {
        if (QString::fromStdString(device.id) == id) {
            m_resolutionLabel->setText(tr("原生 %1 × %2").arg(device.width).arg(device.height));
            return;
        }
    }
    m_resolutionLabel->setText(tr("跟随所选显示器"));
}

WpsRecRecordingSettings WpsRecMainWindow::collectSettings() const
{
    WpsRecRecordingSettings settings;

    // 三个目标互斥，只剩一个进配置。窗口优先于区域、区域优先于显示器——顺序与采集工厂
    // 一致，这样"面板上显示的目标"和"实际录的东西"永远是同一个。
    //
    // 早先这里只清了 videoDeviceId，于是"先框一块区域、再点选窗口"会把 windowId 与
    // regionEnabled=true 同时写进配置：工厂按窗口处理、录出来是对的，但配置文件自相矛盾，
    // 下次启动 restoreDeviceSelection() 先恢复窗口、再把区域丢掉，用户看到的和上次不是一回事。
    const bool windowMode = !m_windowId.isEmpty();
    settings.windowId = m_windowId;
    settings.regionEnabled = !windowMode && m_regionMode && !m_region.isEmpty();
    settings.region = settings.regionEnabled ? m_region : QRect();
    settings.videoDeviceId = (windowMode || settings.regionEnabled)
                                 ? QString()
                                 : m_targetCombo->currentData().toString();

    settings.frameRate = m_fpsCombo->currentData().toInt();
    settings.quality = m_qualityCombo->currentData().toInt(); // 项数据就是 CRF，见 buildUi()
    settings.bitrateKbps = m_bitrateSpin->value();
    settings.drawCursor = m_cursorCheck->isChecked();
    settings.clickHighlight = m_clickHighlightCheck->isChecked();
    settings.clickHighlightRadius = m_clickRadiusSpin->value();
    settings.clickHighlightDurationMs = m_clickDurationSpin->value();

    settings.audioMode = static_cast<WpsRecAudioMode>(m_audioModeCombo->currentData().toInt());
    settings.audioDeviceId = m_audioDeviceCombo->currentData().toString();
    settings.volume = m_volumeSlider->value() / 100.0;

    settings.directory = outputDirectory();
    settings.nameTemplate = m_templateEdit->text();
    settings.container = m_containerCombo->currentData().toString();
    settings.countdownSeconds = m_countdownCombo->currentData().toInt();

    return settings;
}

config::WpsRecRecordingConfig WpsRecMainWindow::makeConfig() const
{
    return collectSettings().toConfig();
}

config::WpsRecVideoTrackConfig WpsRecMainWindow::currentVideoTrack() const
{
    // 复用同一张映射表：预览/截图与录制看到的必须是同一个目标，否则"预览里是对的、
    // 录出来是另一块屏"这种问题根本查不出来。
    return collectSettings().toConfig().video;
}

void WpsRecMainWindow::closeEvent(QCloseEvent* event)
{
    // 倒计时还没结束就关窗：直接取消，不要留下一个还在跑的定时器。
    if (m_countdownTimer.isActive()) {
        m_countdownTimer.stop();
    }

    // 已经确认过停止（点过"停止"，或录制刚失败）就不再问一遍：这一问的措辞是
    // "当前正在录制，停止并退出？"，可用户此刻看到的是"正在收尾…"。
    // 判据只能是 m_teardownPending：内核在收尾期间的状态是 Finalizing，isBusy() 照样为真。
    if (!m_teardownPending && m_controller->isBusy()) {
        const auto answer = QMessageBox::question(this, tr("正在录制"),
                                                  tr("当前正在录制，停止并退出？"),
                                                  QMessageBox::Yes | QMessageBox::No,
                                                  QMessageBox::No);
        if (answer != QMessageBox::Yes) {
            event->ignore();
            return;
        }
    }

    // 关窗是最后一次能写配置的时机：用户可能只改了参数、一次也没录。
    // 提示行随窗口一起消失，所以这里只能弹框：存不下就意味着这次的参数下次不会在。
    if (!persistSettings()) {
        QMessageBox::warning(this, tr("参数未能保存"),
                             tr("这次的参数没能写进配置文件：%1\n"
                                "下次启动会回到上一次保存的那一套。")
                                 .arg(m_settingsStore.lastError()));
    }

    // 同步收尾：关窗之后没有 UI 线程的活可干了，宁可多等一会儿也要把文件写完。
    m_controller->shutdown();

    if (m_floatingBar != nullptr) {
        m_floatingBar->hide();
    }
    if (m_tray != nullptr) {
        m_tray->hide();
    }
    event->accept();
}

} // namespace wpsrec::gui
