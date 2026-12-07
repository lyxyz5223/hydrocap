#include "gui/wpsrecmainwindow.h"

#include "gui/wpsreccolorswatch.h"
#include "gui/wpsreccountdownoverlay.h"
#include "gui/wpsrecfloatingbar.h"
#include "gui/wpsrecframegrabber.h"
#include "gui/wpsrecicons.h"
#include "gui/wpsrecplayerpage.h"
#include "gui/wpsrecresolutionrow.h"
#include "gui/wpsrecsessioncontroller.h"
#include "gui/wpsrecsettings.h"
#include "gui/wpsrecsettingsdialog.h"
#include "gui/wpsrectaskbar.h"
#include "gui/wpsrecwindowband.h"
#include "gui/wpsrecwindowpickerdialog.h"
#include "gui/wpsrecwindowpickeroverlay.h"
#include "gui/wpsrecregionselector.h"
#include "gui/wpsrecscreengeometry.h"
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
#include <QCursor>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QEvent>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QFrame>
#include <QGroupBox>
#include <QGuiApplication>
#include <QHash>
#include <QIcon>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMetaObject>
#include <QMutex>
#include <QPainter>
#include <QPixmap>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QSystemTrayIcon>
#include <QTimer>

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>
#include <QThread>
#include <QToolButton>
#include <QProcess>
#include <QUrl>
#include <QtConcurrent/QtConcurrentRun>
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

/**
 * @brief 倒计时窗口钩子的回调 -> 窗口对象映射。
 * @note `SetWinEventHook` 只给一个函数指针，没有 user-data 参数；每个窗口对象挂一个
 *       钩子，所以用钩子句柄反查。回调可能来自系统的其他线程，读写这张表要加锁。
 */
QMutex g_countdownHookMutex;
QHash<HWINEVENTHOOK, WpsRecMainWindow*> g_countdownHookOwners;

/**
 * @brief 进程外 WinEvent 回调：目标窗口移动/缩放时让倒计时叠层跟上。
 * @note 只接 `EVENT_OBJECT_LOCATIONCHANGE` 的窗口本身（`OBJID_WINDOW` /
 *       `CHILDID_SELF`），子控件的位置变化不关心。回调里不做 Qt 操作，排队回
 *       GUI 线程再改控件；`WINEVENT_OUTOFCONTEXT` 本来就要求调用线程有消息循环。
 */
void CALLBACK onCountdownWindowEvent(HWINEVENTHOOK hook, DWORD event, HWND window,
                                     LONG idObject, LONG idChild, DWORD, DWORD)
{
    if (event != EVENT_OBJECT_LOCATIONCHANGE || idObject != OBJID_WINDOW
        || idChild != CHILDID_SELF || window == nullptr) {
        return;
    }

    WpsRecMainWindow* owner = nullptr;
    {
        QMutexLocker locker(&g_countdownHookMutex);
        owner = g_countdownHookOwners.value(hook, nullptr);
    }
    if (owner == nullptr) {
        return;
    }

    QMetaObject::invokeMethod(
        owner, "onCountdownWindowMoved", Qt::QueuedConnection,
        Q_ARG(qulonglong, static_cast<qulonglong>(reinterpret_cast<quintptr>(window))));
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
    // 窗口录制时目标可能被拖动/缩放，覆盖层要跟着走；200ms 一次足够跟手，也不至于
    // 像逐帧轮询那样白白占 CPU。
    m_annotationFollowTimer = new QTimer(this);
    m_annotationFollowTimer->setInterval(200);
    connect(m_annotationFollowTimer, &QTimer::timeout, this, [this] {
        if (m_annotationActive) {
            placeAnnotationWindows();
        }
    });
    refreshDevices();
    restoreDeviceSelection(loaded.settings);
    applyState(port::WpsRecSessionState::Idle);

    // 居中并夹到当前屏可用区：窗口位置不落盘，默认由 Qt/系统摆放时可能落在屏幕右下、
    // 右半边（含"高级/设置"按钮）在屏外。
    if (QScreen* screen = QGuiApplication::primaryScreen()) {
        const QRect area = screen->availableGeometry();
        const QSize wanted(qMin(width(), area.width() - 40), qMin(height(), area.height() - 40));
        resize(wanted);
        move(area.center() - QPoint(wanted.width() / 2, wanted.height() / 2));
    }

    // 配置文件读失败（不是"还没存过"）时要让人看见，否则用户改完参数重启发现没生效，
    // 只会怀疑是不是没点到保存。
    setHint(loaded.error);
}

WpsRecMainWindow::~WpsRecMainWindow()
{
    // 预览窗口没有父对象（见 syncPipWindow 的注释），这里显式释放，免得关掉主窗口后
    // 屏幕上还挂着一块它的画面。
    delete m_pipWindow;
    m_pipWindow = nullptr;
    // 后台截图可能还在用 runtime 抓帧；先等它结束再释放窗口与 runtime，
    // 否则任务线程会在退出时踩到已经销毁的对象。
    if (m_screenshotWatcher != nullptr && m_screenshotWatcher->isRunning()) {
        m_screenshotWatcher->waitForFinished();
    }
    // 后台 prepare 正在访问控制器；不等它结束就放控制器，任务线程会踩到已销毁对象。
    if (m_prepareWatcher != nullptr && m_prepareWatcher->isRunning()) {
        m_prepareWatcher->waitForFinished();
    }

    // 先摘 WinEvent 钩子：系统可能在回调里还拿着这个对象的指针，销毁控件之后
    // 再摘就更危险；摘钩子本身会等回调返回。
    stopCountdownWindowWatch();

    // 标注覆盖层与绘制工具条都是无父顶层窗口。先停跟随定时器，再显式收掉
    // 工具条，最后释放覆盖层，避免定时器或父子析构顺序摸到悬空指针。
    if (m_annotationFollowTimer != nullptr) {
        m_annotationFollowTimer->stop();
    }
    delete m_annotationToolbar;
    m_annotationToolbar = nullptr;
    if (m_annotation != nullptr) {
        m_annotation->end();
        m_annotation->hide();
        m_annotation.reset();
    }

    // 悬浮条与倒计时是**没有父窗口**的顶层工具窗（见 buildUi()/ensureFloatingBar()），
    // 不会随 QObject 父子关系自动删；这里显式收掉，避免退出后还留着两个空壳窗口。
    delete m_countdownOverlay;
    m_countdownOverlay = nullptr;
    delete m_floatingBar;
    m_floatingBar = nullptr;
}

void WpsRecMainWindow::buildUi()
{
    setWindowTitle(tr("wpsrecorder — 屏幕录制"));
    setMinimumSize(400, 330);
    // 简洁模式是一个小工具；先按 480 宽摆，内容不够时布局会自己撑开。
    // 高级模式在 setAdvancedMode() 里切到更大的尺寸。
    resize(480, 360);

    // 每个控件都挂一个 objectName：窗口层测试靠 findChild<T>(name) 定位它们
    // （成员是私有的，测试不该为此把界面结构暴露到头文件里），同时也是以后挂
    // QSS、写 UI 自动化脚本的锚点。名字用 camelCase，与成员名对应。
    auto* central = new QWidget(this);
    auto* root = new QVBoxLayout(central);
    root->setContentsMargins(18, 14, 18, 14);
    root->setSpacing(12);

    // ── 顶栏：标题 + 两个工具按钮 ──────────────────────────────
    // 简洁模式是一个小工具：这里不放任何录制参数，只留"切高级"和"设置"两个图标。
    auto* headerRow = new QHBoxLayout();
    auto* titleLabel = new QLabel(tr("屏幕录制"), central);
    QFont titleFont = titleLabel->font();
    titleFont.setPointSize(titleFont.pointSize() + 2);
    titleFont.setBold(true);
    titleLabel->setFont(titleFont);
    m_modeButton = new QToolButton(central);
    m_modeButton->setObjectName(QStringLiteral("modeButton"));
    m_modeButton->setToolButtonStyle(Qt::ToolButtonIconOnly);
    m_modeButton->setFixedSize(30, 30);
    m_modeButton->setIcon(icon(WpsRecIcon::Expand));
    m_modeButton->setToolTip(tr("切换到高级模式"));
    m_settingsButton = new QPushButton(central);
    m_settingsButton->setObjectName(QStringLiteral("settingsButton"));
    m_settingsButton->setIcon(icon(WpsRecIcon::Settings));
    m_settingsButton->setFixedSize(30, 30);
    m_settingsButton->setToolTip(tr("打开设置（帧率、画质、音源、输出等）"));
    headerRow->addWidget(titleLabel);
    headerRow->addStretch(1);
    headerRow->addWidget(m_modeButton);
    headerRow->addWidget(m_settingsButton);
    root->addLayout(headerRow);

    // ── 中部：左预览、右参数 ───────────────────────────────────
    // 高级模式参数行多，放进可滚动、可拖宽的右栏；预览占左边并随窗口一起放大。
    // 简洁模式只显示参数栏（预览整块隐藏）。
    auto* contentSplitter = new QSplitter(Qt::Horizontal, central);
    contentSplitter->setObjectName(QStringLiteral("contentSplitter"));
    contentSplitter->setChildrenCollapsible(false);
    m_contentSplitter = contentSplitter;

    m_previewBox = new QGroupBox(tr("预览"), contentSplitter);
    m_previewBox->setObjectName(QStringLiteral("previewBox"));
    auto* previewLayout = new QVBoxLayout(m_previewBox);
    m_previewLabel = new QLabel(m_previewBox);
    m_previewLabel->setObjectName(QStringLiteral("previewLabel"));
    m_previewLabel->setAlignment(Qt::AlignCenter);
    m_previewLabel->setMinimumSize(320, 180);
    m_previewLabel->setStyleSheet(QStringLiteral("background:#1b1b1d;color:#9e9e9e;border-radius:6px;"));
    m_previewLabel->setText(tr("点击「刷新预览」获取一帧画面"));
    m_previewLabel->installEventFilter(this);
    m_previewButton = new QPushButton(tr("刷新预览"), m_previewBox);
    m_previewButton->setObjectName(QStringLiteral("previewButton"));
    m_previewButton->setIcon(icon(WpsRecIcon::Eye));
    previewLayout->addWidget(m_previewLabel, 1);
    previewLayout->addWidget(m_previewButton);
    contentSplitter->addWidget(m_previewBox);

    // 参数面板
    auto* paramsBox = new QGroupBox(tr("录制设置"), central);
    auto* form = new QFormLayout(paramsBox);
    form->setLabelAlignment(Qt::AlignLeft);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    m_paramsForm = form;

    // 录制模式一行：下拉只切模式，"选择…"按模式决定框区域还是选窗口。
    m_targetCombo = new QComboBox(paramsBox);
    m_targetCombo->setObjectName(QStringLiteral("targetCombo"));
    m_targetCombo->setMinimumWidth(150);
    m_selectButton = new QPushButton(tr("选择…"), paramsBox);
    m_selectButton->setObjectName(QStringLiteral("selectTargetButton"));
    m_selectButton->setIcon(icon(WpsRecIcon::Crop));
    m_selectButton->setMinimumWidth(72);
    m_refreshTargetsButton = new QPushButton(tr("刷新"), paramsBox);
    m_refreshTargetsButton->setObjectName(QStringLiteral("refreshTargetsButton"));
    m_refreshTargetsButton->setIcon(icon(WpsRecIcon::Refresh));
    auto* modeRow = new QHBoxLayout();
    modeRow->setContentsMargins(0, 0, 0, 0);
    modeRow->setSpacing(6);
    modeRow->addWidget(m_targetCombo, 1);
    modeRow->addWidget(m_selectButton);
    modeRow->addWidget(m_refreshTargetsButton);
    form->addRow(tr("录制模式"), modeRow);

    m_resolutionRow = new WpsRecResolutionRow(paramsBox);
    form->addRow(tr("分辨率"), m_resolutionRow);

    // 原生/输出尺寸提示紧跟在"分辨率"下面，避免它孤零零漂在表单最底部。
    m_resolutionLabel = new QLabel(paramsBox);
    m_resolutionLabel->setObjectName(QStringLiteral("resolutionLabel"));
    m_resolutionLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_resolutionLabel->setMinimumWidth(80);
    m_resolutionLabel->setToolTip(
        tr("采集端按原始像素抓取画面，输出按\"分辨率\"缩放；区域框选仅改变采集范围。"));
    form->addRow(QString(), m_resolutionLabel);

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
    m_audioModeCombo->addItem(tr("不录制声音"), static_cast<int>(WpsRecAudioMode::None));
    m_audioModeCombo->addItem(tr("麦克风"), static_cast<int>(WpsRecAudioMode::Microphone));
    m_audioModeCombo->addItem(tr("系统声音"), static_cast<int>(WpsRecAudioMode::System));
    // 混音：两路同时采、在会话里相加成一条音轨（FR-B3-3）。放最后不影响旧配置里
    // 已存的 0/1/2 取值。
    m_audioModeCombo->addItem(tr("麦克风 + 系统声音"), static_cast<int>(WpsRecAudioMode::Mix));

    m_audioDeviceCombo = new QComboBox(paramsBox);
    m_audioDeviceCombo->setObjectName(QStringLiteral("audioDeviceCombo"));
    m_audioDeviceCombo->setEnabled(false);

    m_audioDevice2Combo = new QComboBox(paramsBox);
    m_audioDevice2Combo->setObjectName(QStringLiteral("audioDevice2Combo"));
    m_audioDevice2Combo->setEnabled(false);

    m_volumeSlider = new QSlider(Qt::Horizontal, paramsBox);
    m_volumeSlider->setObjectName(QStringLiteral("volumeSlider"));
    m_volumeSlider->setRange(0, 200);
    m_volumeSlider->setValue(100);
    m_volumeLabel = new QLabel(tr("100%"), paramsBox);
    m_volumeLabel->setObjectName(QStringLiteral("volumeLabel"));
    auto* volumeRow = new QHBoxLayout();
    volumeRow->addWidget(m_volumeSlider, 1);
    volumeRow->addWidget(m_volumeLabel);
    m_volumeRow = volumeRow;

    m_cursorCheck = new QCheckBox(tr("画面中显示鼠标指针"), paramsBox);
    m_cursorCheck->setObjectName(QStringLiteral("cursorCheck"));
    m_cursorCheck->setChecked(true);

    // 抓取方式：两种后端并存，用户可自行指定。
    // 默认"自动"：DXGI 能用就用，用不了静默回落 GDI。显式选 DXGI 而环境不支持时
    // 开始录制会明确报错而不是偷偷换回 GDI，否则"为什么还是这么卡"会查不出原因。
    m_backendCombo = new QComboBox(paramsBox);
    m_backendCombo->setObjectName(QStringLiteral("backendCombo"));
    m_backendCombo->addItem(tr("自动（优先系统捕获）"),
                            static_cast<int>(config::WpsRecCaptureBackend::Auto));
    m_backendCombo->addItem(tr("系统捕获 WGC（推荐）"),
                            static_cast<int>(config::WpsRecCaptureBackend::Wgc));
    m_backendCombo->addItem(tr("桌面复制 DXGI"),
                            static_cast<int>(config::WpsRecCaptureBackend::Dxgi));
    m_backendCombo->addItem(tr("GDI（兼容性优先）"),
                            static_cast<int>(config::WpsRecCaptureBackend::Gdi));
    m_backendCombo->setToolTip(
        tr("WGC 为系统提供的捕获接口，可降低双显卡、远程桌面和游戏画面出现黑屏的概率。\n"
           "DXGI 使用桌面复制，速度最快，但同一块屏幕同时最多支持 4 个程序复制，"
           "双显卡设备上也可能录出全黑画面。\n"
           "GDI 兼容性最好，但高分辨率下帧率较低。\n"
           "自动：依次尝试 WGC、DXGI、GDI，采用首个可用接口。"));

    // 编码方式：自动是"按目标负载选"，不是"永远选硬件"。软件编码器打开只要几十毫秒，
    // 硬件编码器每帧更快但初始化要 1~3 秒；30fps 档两者实际帧率相同（29.3 vs 29.5），
    // 所以默认软件优先。显式选了软件/硬件却一个都打不开时报告失败，不偷偷换另一类。
    m_encoderCombo = new QComboBox(paramsBox);
    m_encoderCombo->setObjectName(QStringLiteral("encoderCombo"));
    m_encoderCombo->addItem(tr("自动（30fps 软件优先，60fps 硬件优先）"),
                            static_cast<int>(port::WpsRecEncoderPreference::Auto));
    m_encoderCombo->addItem(tr("软件编码（启动较快，CPU 占用较高）"),
                            static_cast<int>(port::WpsRecEncoderPreference::Software));
    m_encoderCombo->addItem(tr("硬件编码（帧率稳定，启动较慢）"),
                            static_cast<int>(port::WpsRecEncoderPreference::Hardware));
    m_encoderCombo->setToolTip(
        tr("自动：30fps 常规录屏优先使用软件编码器（启动较快），60fps 优先使用硬件编码器。\n"
           "软件/硬件：显式指定；若所选类别中没有可用编码器，将报告错误，不会静默切换类别。"));

    // 点击高亮：勾选才出现光圈，半径与时长只有勾上才可调（关着调了也不生效，摆着只会误导）。
    m_clickHighlightCheck = new QCheckBox(tr("点击时显示光圈"), paramsBox);
    m_clickHighlightCheck->setObjectName(QStringLiteral("clickHighlightCheck"));
    m_clickHighlightCheck->setToolTip(tr("光圈的尺寸与持续时间可调整，并会一并录入视频"));
    m_clickRadiusSpin = new QSpinBox(paramsBox);
    m_clickRadiusSpin->setObjectName(QStringLiteral("clickRadiusSpin"));
    m_clickRadiusSpin->setRange(2, 400);
    m_clickRadiusSpin->setValue(WpsRecRecordingSettings{}.clickHighlightRadius);
    m_clickRadiusSpin->setSuffix(tr(" px"));
    m_clickRadiusSpin->setMinimumWidth(100);
    m_clickRadiusSpin->setToolTip(tr("光圈外圈半径（像素）"));
    m_clickRadiusSpin->setEnabled(false);
    m_clickDurationSpin = new QSpinBox(paramsBox);
    m_clickDurationSpin->setObjectName(QStringLiteral("clickDurationSpin"));
    m_clickDurationSpin->setRange(50, 5000);
    m_clickDurationSpin->setSingleStep(50);
    m_clickDurationSpin->setValue(500);
    m_clickDurationSpin->setSuffix(tr(" ms"));
    m_clickDurationSpin->setMinimumWidth(110);
    m_clickDurationSpin->setToolTip(tr("光圈从出现到完全消失的时间"));
    m_clickDurationSpin->setEnabled(false);
    m_clickColor = WpsRecRecordingSettings{}.clickHighlightColor;
    m_clickColorButton = new QPushButton(paramsBox);
    m_clickColorButton->setObjectName(QStringLiteral("clickColorButton"));
    m_clickColorButton->setFixedSize(44, 22);
    m_clickColorButton->setCursor(Qt::PointingHandCursor);
    applyColorSwatch(m_clickColorButton, tr("光圈颜色"), m_clickColor);
    m_clickColorButton->setEnabled(false);
    connect(m_clickColorButton, &QPushButton::clicked, this, [this] {
        const QColor picked = pickColor(m_clickColor, this, tr("选择光圈颜色"));
        if (!picked.isValid()) {
            return;
        }
        m_clickColor = picked;
        applyColorSwatch(m_clickColorButton, tr("光圈颜色"), m_clickColor);
        // 改颜色是"立刻看得见"的偏好，不等用户再点保存：面板上没有保存按钮，
        // 不落盘的话下次开窗又回到白色。
        (void)persistSettings();
    });
    m_clickShadowColor = WpsRecRecordingSettings{}.clickHighlightShadowColor;
    m_clickShadowColorButton = new QPushButton(paramsBox);
    m_clickShadowColorButton->setObjectName(QStringLiteral("clickShadowColorButton"));
    m_clickShadowColorButton->setFixedSize(44, 22);
    m_clickShadowColorButton->setCursor(Qt::PointingHandCursor);
    applyColorSwatch(m_clickShadowColorButton, tr("光圈阴影色"), m_clickShadowColor);
    m_clickShadowColorButton->setEnabled(false);
    m_clickShadowColorButton->setToolTip(
        tr("光圈背后的衬底色：当光圈与背景颜色相近时用于增强对比"));
    connect(m_clickShadowColorButton, &QPushButton::clicked, this, [this] {
        const QColor picked = pickColor(m_clickShadowColor, this, tr("选择光圈阴影颜色"));
        if (!picked.isValid()) {
            return;
        }
        m_clickShadowColor = picked;
        applyColorSwatch(m_clickShadowColorButton, tr("光圈阴影色"), m_clickShadowColor);
        (void)persistSettings();
    });
    auto* clickRadiusLabel = new QLabel(tr("半径"), paramsBox);
    auto* clickDurationLabel = new QLabel(tr("时长"), paramsBox);
    auto* clickRow = new QHBoxLayout();
    clickRow->addWidget(clickRadiusLabel);
    clickRow->addWidget(m_clickRadiusSpin);
    clickRow->addWidget(clickDurationLabel);
    clickRow->addWidget(m_clickDurationSpin);
    clickRow->addWidget(new QLabel(tr("颜色"), paramsBox));
    clickRow->addWidget(m_clickColorButton);
    clickRow->addWidget(m_clickShadowColorButton);
    clickRow->addStretch(1);
    m_clickRow = clickRow;

    m_countdownCombo = new QComboBox(paramsBox);
    m_countdownCombo->setObjectName(QStringLiteral("countdownCombo"));
    m_countdownCombo->setMinimumWidth(220);
    for (const int seconds : {0, 3, 5, 10}) {
        m_countdownCombo->addItem(seconds == 0 ? tr("立即开始") : tr("%1 秒").arg(seconds), seconds);
    }

    m_containerCombo = new QComboBox(paramsBox);
    m_containerCombo->setObjectName(QStringLiteral("containerCombo"));
    m_containerCombo->setMinimumWidth(220);
    // 条目从容器能力表生成，不在界面代码里另写一份清单：加一种格式只改表一处。
    // 显示名用大写（MP4/MKV…），data 里存容器名。
    for (const config::WpsRecContainerProfile* const* item = config::allContainers();
         *item != nullptr; ++item) {
        const QString name = QString::fromUtf8((*item)->name);
        m_containerCombo->addItem(name.toUpper(), name);
    }

    m_templateEdit = new QLineEdit(paramsBox);
    m_templateEdit->setObjectName(QStringLiteral("templateEdit"));
    m_templateEdit->setText(defaultNameTemplate());
    m_templateEdit->setMinimumWidth(260);
    m_templateEdit->setToolTip(tr("可用占位符：{date} 日期、{time} 时间"));

    m_directoryEdit = new QLineEdit(paramsBox);
    m_directoryEdit->setObjectName(QStringLiteral("directoryEdit"));
    m_directoryEdit->setMinimumWidth(260);
    m_directoryEdit->setPlaceholderText(tr("录制文件的存放目录"));
    m_browseButton = new QPushButton(tr("浏览…"), paramsBox);
    m_browseButton->setObjectName(QStringLiteral("browseButton"));
    auto* directoryRow = new QHBoxLayout();
    directoryRow->addWidget(m_directoryEdit, 1);
    directoryRow->addWidget(m_browseButton);
    m_directoryRow = directoryRow;

    form->addRow(tr("帧率"), m_fpsCombo);
    form->addRow(tr("画质"), m_qualityCombo);
    form->addRow(tr("码率"), m_bitrateSpin);
    form->addRow(tr("音源"), m_audioModeCombo);
    form->addRow(tr("设备"), m_audioDeviceCombo);
    form->addRow(tr("系统声音设备"), m_audioDevice2Combo);
    form->addRow(tr("增益"), volumeRow);
    form->addRow(QString(), m_cursorCheck);
    form->addRow(tr("采集方式"), m_backendCombo);
    form->addRow(tr("编码方式"), m_encoderCombo);
    form->addRow(QString(), m_clickHighlightCheck);
    form->addRow(tr("光圈"), clickRow);
    form->addRow(tr("倒计时"), m_countdownCombo);
    form->addRow(tr("视频格式"), m_containerCombo);
    form->addRow(tr("文件名"), m_templateEdit);
    form->addRow(tr("保存到"), directoryRow);

    // 参数面板放进滚动区：高级模式行多、小窗口时也不会把表单挤扁。
    m_paramsScroll = new QScrollArea(central);
    m_paramsScroll->setObjectName(QStringLiteral("paramsScroll"));
    m_paramsScroll->setWidgetResizable(true);
    m_paramsScroll->setFrameShape(QFrame::NoFrame);
    m_paramsScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_paramsScroll->setMinimumWidth(420);
    m_paramsScroll->setWidget(paramsBox);
    contentSplitter->addWidget(m_paramsScroll);
    contentSplitter->setStretchFactor(0, 3);
    contentSplitter->setStretchFactor(1, 2);
    contentSplitter->setSizes({520, 500});

    root->addWidget(contentSplitter, 1);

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
    m_startButton->setMinimumWidth(110);
    m_startButton->setDefault(true);
    m_startButton->setIcon(icon(WpsRecIcon::Record, QColor(0xe5, 0x39, 0x35)));
    m_pauseButton = new QPushButton(tr("暂停"), central);
    m_pauseButton->setObjectName(QStringLiteral("pauseButton"));
    m_pauseButton->setMinimumHeight(38);
    m_pauseButton->setMinimumWidth(72);
    m_pauseButton->setIcon(icon(WpsRecIcon::Pause));
    m_pauseButton->hide(); // 只有录制/暂停时出现；空闲时不占位置
    m_screenshotButton = new QPushButton(tr("截图"), central);
    m_screenshotButton->setObjectName(QStringLiteral("screenshotButton"));
    m_screenshotButton->setMinimumHeight(38);
    m_screenshotButton->setIcon(icon(WpsRecIcon::Camera));
    m_openFolderButton = new QPushButton(tr("打开文件夹"), central);
    m_openFolderButton->setObjectName(QStringLiteral("openFolderButton"));
    m_openFolderButton->setMinimumHeight(38);
    m_openFolderButton->setIcon(icon(WpsRecIcon::Folder));
    m_openFolderButton->setToolTip(tr("打开文件保存目录"));
    m_recordingListButton = new QPushButton(tr("录制历史"), central);
    m_recordingListButton->setObjectName(QStringLiteral("recordingListButton"));
    m_recordingListButton->setMinimumHeight(38);
    m_recordingListButton->setMinimumWidth(100);
    m_recordingListButton->setIcon(icon(WpsRecIcon::List));
    m_recordingListButton->setToolTip(tr("查看并回放已录制的文件"));

    // 简洁模式按钮靠左排；高级模式把截图/打开文件夹推到右边。
    buttonRow->addWidget(m_startButton);
    buttonRow->addWidget(m_pauseButton);
    buttonRow->addWidget(m_recordingListButton);
    buttonRow->addStretch(1);
    buttonRow->addWidget(m_screenshotButton);
    buttonRow->addWidget(m_openFolderButton);
    root->addLayout(buttonRow);

    // ── 结果 ──────────────────────────────────────────────────
    m_resultLabel = new QLabel(central);
    m_resultLabel->setObjectName(QStringLiteral("resultLabel"));
    m_resultLabel->setWordWrap(true);
    m_resultLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    root->addWidget(m_resultLabel);

    m_openFolderButton->hide();
    m_resultLabel->hide();

    setCentralWidget(central);

    // 预览自动刷新做防抖：切目标/改分辨率时连续几个信号只抓一帧。
    m_previewRefreshTimer = new QTimer(this);
    m_previewRefreshTimer->setSingleShot(true);
    m_previewRefreshTimer->setInterval(180);
    connect(m_previewRefreshTimer, &QTimer::timeout, this, &WpsRecMainWindow::refreshPreview);

    // 倒计时浮层是独立的置顶工具窗口。**不能给它主窗口当父窗口**：Windows 会把有
    // owner 的 tool window 跟着 owner 一起最小化，用户点最小化时倒计时也跟着消失。
    // 生命周期由析构函数手动管理（见 ~WpsRecMainWindow）。
    m_countdownOverlay = new WpsRecCountdownOverlay(nullptr);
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
    auto* historyAction = playerMenu->addAction(tr("录制历史"), this,
                                                &WpsRecMainWindow::showRecordingList);
    historyAction->setObjectName(QStringLiteral("recordingHistoryAction"));
    playerMenu->addAction(tr("打开录制…"), this, &WpsRecMainWindow::openRecordingFromDisk);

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
    connect(m_startButton, &QPushButton::clicked, this,
            &WpsRecMainWindow::onPrimaryButtonClicked);
    connect(m_pauseButton, &QPushButton::clicked, this, &WpsRecMainWindow::togglePause);
    connect(m_screenshotButton, &QPushButton::clicked, this, &WpsRecMainWindow::takeScreenshot);
    connect(m_browseButton, &QPushButton::clicked, this, &WpsRecMainWindow::browseForDirectory);
    connect(m_openFolderButton, &QPushButton::clicked, this, &WpsRecMainWindow::openOutputFolder);
    connect(m_selectButton, &QPushButton::clicked, this, &WpsRecMainWindow::chooseTarget);
    connect(m_clickHighlightCheck, &QCheckBox::toggled, this, [this](bool on) {
        // 关着的时候半径、时长与两个颜色都不可调：它们只对光圈有意义，能改却不起作用最容易
        // 让人误会（会以为自己已经设好了，录出来却没有）。
        m_clickRadiusSpin->setEnabled(on);
        m_clickDurationSpin->setEnabled(on);
        m_clickColorButton->setEnabled(on);
        m_clickShadowColorButton->setEnabled(on);
    });
    connect(m_previewButton, &QPushButton::clicked, this, &WpsRecMainWindow::refreshPreview);
    connect(m_refreshTargetsButton, &QPushButton::clicked, this, &WpsRecMainWindow::refreshDevices);
    connect(m_modeButton, &QToolButton::clicked, this, [this] {
        setAdvancedMode(!m_advancedMode);
        // 立刻落盘：用户切到高级模式后直接关窗/被强杀，下次也应回到高级模式。
        (void)persistSettings();
    });
    connect(m_settingsButton, &QPushButton::clicked, this, &WpsRecMainWindow::openSettings);
    connect(m_recordingListButton, &QPushButton::clicked, this,
            &WpsRecMainWindow::showRecordingList);
    connect(m_resolutionRow, &WpsRecResolutionRow::changed, this, [this] {
        updateResolutionHint();
        schedulePreviewRefresh();
    });

    connect(m_targetCombo, &QComboBox::currentIndexChanged, this, [this](int) {
        onTargetChanged();
        schedulePreviewRefresh();
    });
    connect(m_qualityCombo, &QComboBox::currentIndexChanged, this, [this](int index) {
        m_bitrateSpin->setEnabled(index == g_customQualityLevel);
    });
    connect(m_volumeSlider, &QSlider::valueChanged, this, [this](int value) {
        m_volumeLabel->setText(QStringLiteral("%1%").arg(value));
    });
    connect(m_audioModeCombo, &QComboBox::currentIndexChanged, this,
            // 切音源时把当前设备 id 传回去：混音与单路共用一条"选中哪个扬声器/麦克风"的
            // 记忆，切回来不该把用户刚选的设备丢掉。
            [this](int) {
                refreshAudioDeviceList(m_audioDeviceCombo->currentData().toString());
            });

    // 100ms 刷新一次，按真实时间计算剩余秒数；只改显示，不依赖 tick 次数。
    m_countdownTimer.setInterval(100);
    connect(&m_countdownTimer, &QTimer::timeout, this, &WpsRecMainWindow::tickCountdown);

    // 窗口位置跟随用 SetWinEventHook 的事件，不在这里建轮询定时器；挂/摘都在
    // startCountdownWindowWatch()/stopCountdownWindowWatch()。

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
    // 第二路的选中项由 refreshAudioDeviceList() 自己记（它在清空之前读 currentData()），
    // 这里只传第一路。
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
        // 每块屏就是一个"整屏录制"模式；data 仍是设备 id，采集层不用改。
        m_targetCombo->addItem(tr("整屏 · %1").arg(name), QString::fromStdString(device.id));
    }
    m_targetCombo->addItem(tr("区域（点击「选择」框选）"), QStringLiteral("region"));
    // 窗口不预先枚举：下拉里列一堆没标题的句柄对用户没意义，点「选择」时现取。
    m_targetCombo->addItem(tr("窗口（点击「选择」选取）"), QStringLiteral("window"));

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

    const QString preferredId2 = m_audioDevice2Combo->currentData().toString();

    m_audioDeviceCombo->blockSignals(true);
    m_audioDeviceCombo->clear();
    m_audioDevice2Combo->blockSignals(true);
    m_audioDevice2Combo->clear();

    // 第二路只在混音时才有意义：别的模式下整行都不显示，免得"选了个系统声设备
    // 却没生效"这种情况看起来像 bug。行的显隐统一走 setRowVisible（标签一起收），
    // 高级/简洁模式的判断交给 `m_advancedMode`。
    const bool mixing = mode == WpsRecAudioMode::Mix;
    if (m_paramsForm != nullptr) {
        m_paramsForm->setRowVisible(m_audioDevice2Combo, mixing && m_advancedMode);
    }

    if (mode == WpsRecAudioMode::None) {
        m_audioDeviceCombo->addItem(tr("（不录制声音）"), QString());
        m_audioDeviceCombo->setEnabled(false);
        m_audioDeviceCombo->blockSignals(false);
        m_audioDevice2Combo->setEnabled(false);
        m_audioDevice2Combo->blockSignals(false);
        return;
    }

    m_audioDeviceCombo->setEnabled(true);

    // 空 id 表示"系统默认设备"：会话层对空 deviceId 就是按默认设备解析的。
    // 混音时第一路固定是麦克风，回环那一路在下面那个下拉里。
    const bool wantLoopback = mode == WpsRecAudioMode::System;
    m_audioDeviceCombo->addItem(wantLoopback ? tr("默认系统输出") : tr("默认麦克风"),
                                QString());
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

    if (mixing) {
        m_audioDevice2Combo->setEnabled(true);
        // 第二路固定是回环（系统声）：validate() 要求一路输入一路回环。
        m_audioDevice2Combo->addItem(tr("默认系统输出"), QString());
        for (const port::WpsRecDeviceInfo& device : m_audioDevices) {
            if (!device.isLoopback) {
                continue;
            }
            const QString name = QString::fromUtf8(device.displayName.data(),
                                                   static_cast<int>(device.displayName.size()));
            m_audioDevice2Combo->addItem(name, QString::fromStdString(device.id));
        }
        if (!preferredId2.isEmpty()) {
            const int index = m_audioDevice2Combo->findData(preferredId2);
            if (index >= 0) {
                m_audioDevice2Combo->setCurrentIndex(index);
            }
        }
    } else {
        m_audioDevice2Combo->setEnabled(false);
        // 非混音时也放一个占位项：空下拉的 currentData() 是无效值，
        // collectSettings() 直接 toString() 会拿到空字符串，虽然恰好等于"默认"，
        // 但那是碰巧，不是设计。
        m_audioDevice2Combo->addItem(tr("（仅混音时使用）"), QString());
    }
    m_audioDevice2Combo->blockSignals(false);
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
    m_resolutionRow->setResolution(settings.resolutionWidth, settings.resolutionHeight);

    // 配置里存的是 CRF（0 表示自定义码率），下拉框按序号，得反查 `g_qualityLevels`。
    const int qualityLevel = qualityLevelForCrf(settings.quality);
    m_qualityCombo->setCurrentIndex(qualityLevel);
    m_bitrateSpin->setEnabled(qualityLevel == g_customQualityLevel);
    m_bitrateSpin->setValue(settings.bitrateKbps);
    m_queueMemoryLimitMb = settings.queueMemoryLimitMb;

    selectByData(m_audioModeCombo, static_cast<int>(settings.audioMode), 0);
    // 音源切换会重建设备列表（`currentIndexChanged` → `refreshAudioDeviceList`），
    // 所以第二路的选中项必须在这之后再塞回去，否则会被刚重建的列表冲掉。
    refreshAudioDeviceList(settings.audioDeviceId);
    if (settings.audioMode == WpsRecAudioMode::Mix && !settings.audioDeviceId2.isEmpty()) {
        const int index = m_audioDevice2Combo->findData(settings.audioDeviceId2);
        if (index >= 0) {
            m_audioDevice2Combo->setCurrentIndex(index);
        }
    }
    m_volumeSlider->setValue(qRound(settings.volume * 100.0));
    m_volumeLabel->setText(QStringLiteral("%1%").arg(m_volumeSlider->value()));
    m_cursorCheck->setChecked(settings.drawCursor);
    selectByData(m_backendCombo, static_cast<int>(settings.captureBackend), 0);
    selectByData(m_encoderCombo, static_cast<int>(settings.encoderPreference), 0);
    m_clickHighlightCheck->setChecked(settings.clickHighlight);
    m_clickRadiusSpin->setValue(settings.clickHighlightRadius);
    m_clickDurationSpin->setValue(settings.clickHighlightDurationMs);
    m_clickColor = settings.clickHighlightColor;
    applyColorSwatch(m_clickColorButton, tr("光圈颜色"), m_clickColor);
    m_clickShadowColor = settings.clickHighlightShadowColor;
    applyColorSwatch(m_clickShadowColorButton, tr("光圈阴影色"), m_clickShadowColor);
    // `setChecked()` 没改变状态时不会发 `toggled`，那几个控件的可用性得在这里对一次。
    m_clickRadiusSpin->setEnabled(settings.clickHighlight);
    m_clickDurationSpin->setEnabled(settings.clickHighlight);
    m_clickColorButton->setEnabled(settings.clickHighlight);
    m_clickShadowColorButton->setEnabled(settings.clickHighlight);
    selectByData(m_countdownCombo, settings.countdownSeconds, 0);
    m_countdownBackground = settings.countdownBackground;
    if (m_countdownOverlay != nullptr) {
        m_countdownOverlay->setBackgroundColor(m_countdownBackground);
    }
    selectByData(m_containerCombo, settings.container, 0);
    m_templateEdit->setText(settings.nameTemplate);
    m_directoryEdit->setText(QDir::toNativeSeparators(settings.directory));
    m_minimizeMode = settings.minimizeMode;
    m_floatingBarHighBand = settings.floatingBarHighBand && isWindowBandSupported();
    if (m_floatingBar != nullptr) {
        applyWindowBand(m_floatingBar, m_floatingBarHighBand);
    }
    setAdvancedMode(settings.advancedMode);

    // 画中画参数没有出现在主窗口面板里，但必须在这里接住：设置对话框改的是同一份
    // 配置，主窗口如果只保留默认值，下次 collectSettings() 就会把它覆盖回去。
    m_cameraEnabled = settings.cameraEnabled;
    m_cameraDeviceId = settings.cameraDeviceId;
    m_cameraMargin = settings.cameraMargin;
    m_cameraOptions.corner = settings.cameraCorner;
    m_cameraOptions.scale = settings.cameraScale;
    m_cameraOptions.margin = settings.cameraMargin;
    m_cameraOptions.mirror = settings.cameraMirror;
    m_cameraOptions.hasCustomRect = settings.cameraHasRect;
    m_cameraOptions.rectX = settings.cameraRectX;
    m_cameraOptions.rectY = settings.cameraRectY;
    m_cameraOptions.rectWidth = settings.cameraRectWidth;
    m_cameraPreview = settings.cameraPreview;
    m_cameraClickThrough = settings.cameraClickThrough;
    if (m_camera != nullptr) {
        m_camera->setOptions(m_cameraOptions);
    }
}

void WpsRecMainWindow::restoreDeviceSelection(const WpsRecRecordingSettings& settings)
{
    if (!settings.windowId.isEmpty()) {
        // 窗口优先。句柄跨进程重启就失效，所以这里只"试着恢复"：能拿到标题就说明还活着，
        // 拿不到就清掉句柄、明确要求重选——别让人以为还在录那个窗口。
        m_windowId = settings.windowId;
        m_captureMode = CaptureMode::Window;
        const int index = m_targetCombo->findData(QStringLiteral("window"));
        if (index >= 0) {
            m_targetCombo->setCurrentIndex(index);
        }
        const HWND window =
            reinterpret_cast<HWND>(static_cast<std::uintptr_t>(settings.windowId.toULongLong()));
        if (window == nullptr || IsWindow(window) == FALSE) {
            m_windowId.clear();
            setHint(tr("上次录制的窗口已关闭，请点击「选择」重新选取"));
        }
    } else if (settings.regionEnabled && !settings.region.isEmpty()) {
        m_region = settings.region;
        m_windowId.clear();
        m_captureMode = CaptureMode::Region;
        const int index = m_targetCombo->findData(QStringLiteral("region"));
        if (index >= 0) {
            m_targetCombo->setCurrentIndex(index);
        }
    } else {
        const int index = m_targetCombo->findData(settings.videoDeviceId);
        if (index >= 0) {
            m_targetCombo->setCurrentIndex(index);
        }
        m_captureMode = CaptureMode::Monitor;
        m_windowId.clear();
    }

    // 音频设备列表只在有声音时才枚举；按 id 选不中就保留"系统默认"那一项。
    if (settings.audioMode != WpsRecAudioMode::None) {
        refreshAudioDeviceList(settings.audioDeviceId);
        // 第二路（系统回环）同理：混音时才有它，选不中就留在"默认系统输出"。
        if (settings.audioMode == WpsRecAudioMode::Mix && !settings.audioDeviceId2.isEmpty()) {
            const int index = m_audioDevice2Combo->findData(settings.audioDeviceId2);
            if (index >= 0) {
                m_audioDevice2Combo->setCurrentIndex(index);
            }
        }
    }

    updateTargetModeUi();
    updateResolutionHint();
}

bool WpsRecMainWindow::persistSettings()
{
    // 存不下不影响录制，所以这里不弹窗、也不写提示行：写在这里的提示会被调用点后面的
    // `setHint()` 或者窗口析构抹掉，等于写了一条永远看不到的消息。怎么让人看见交给调用方。
    return m_settingsStore.save(collectSettings());
}

void WpsRecMainWindow::showSaveFailure(const QString& title)
{
    const QString detail = m_settingsStore.lastError();
    // 提示行留给"关掉弹框之后还能看到"；弹框负责确保用户当时就知道。
    setHint(tr("%1：%2").arg(title, detail));
    QMessageBox::warning(this, title,
                         tr("参数已生效，但未能写入配置文件：%1\n"
                            "下次启动将恢复为上一次保存的配置，请检查配置目录是否可写。")
                             .arg(detail));
}

void WpsRecMainWindow::onTargetChanged()
{
    const QString target = m_targetCombo->currentData().toString();
    if (target == QStringLiteral("region")) {
        m_captureMode = CaptureMode::Region;
    } else if (target == QStringLiteral("window")) {
        m_captureMode = CaptureMode::Window;
    } else {
        m_captureMode = CaptureMode::Monitor;
    }

    // 离开窗口模式就清掉旧句柄：否则"切到 2 号屏"后配置里还留着 windowId，
    // 下次启动 restoreDeviceSelection() 又按窗口恢复。
    if (m_captureMode != CaptureMode::Window) {
        m_windowId.clear();
    }

    updateTargetModeUi();
    updateResolutionHint();

    // 这里只提示下一步，**绝不**主动弹选择器：用户选模式时可能只是想先看看。
    // 只清理本函数写过的那两句，别把"参数未能保存"这类更重要的提示抹掉。
    if (!m_loadingTargets) {
        const QString areaHint = tr("点击「选择」框选要录制的区域");
        const QString windowHint = tr("点击「选择」选择要录制的窗口");
        const QString current = m_hintLabel->text();
        if (m_captureMode == CaptureMode::Region) {
            if (m_region.isEmpty()) {
                setHint(areaHint);
            } else if (current == areaHint || current == windowHint) {
                setHint(QString());
            }
        } else if (m_captureMode == CaptureMode::Window) {
            if (m_windowId.isEmpty()) {
                setHint(windowHint);
            } else if (current == areaHint || current == windowHint) {
                setHint(QString());
            }
        } else if (current == areaHint || current == windowHint) {
            setHint(QString());
        }
    }
}

void WpsRecMainWindow::chooseTarget()
{
    switch (m_captureMode) {
    case CaptureMode::Region: chooseRegion(); break;
    case CaptureMode::Window: chooseWindow(); break;
    case CaptureMode::Monitor: break; // "选择"按钮在整屏模式下禁用
    }
}

void WpsRecMainWindow::updateTargetModeUi()
{
    if (m_selectButton == nullptr) {
        return;
    }
    switch (m_captureMode) {
    case CaptureMode::Monitor:
        m_selectButton->setEnabled(false);
        m_selectButton->setText(tr("选择…"));
        m_selectButton->setIcon(icon(WpsRecIcon::Crop));
        m_selectButton->setToolTip(tr("整屏模式无需选择；请先将录制模式切换为区域或窗口"));
        break;
    case CaptureMode::Region:
        m_selectButton->setEnabled(true);
        m_selectButton->setText(tr("选择…"));
        m_selectButton->setIcon(icon(WpsRecIcon::Crop));
        m_selectButton->setToolTip(tr("框选要录制的区域"));
        break;
    case CaptureMode::Window:
        m_selectButton->setEnabled(true);
        m_selectButton->setText(tr("选择…"));
        m_selectButton->setIcon(icon(WpsRecIcon::Video));
        m_selectButton->setToolTip(tr("打开窗口列表，选择要录制的窗口"));
        break;
    }
}

void WpsRecMainWindow::chooseWindow()
{
    // "隐藏本程序窗口"现在在窗口列表里。勾选/取消时立即隐藏/恢复主窗口；
    // 列表和"点击选择…"共用这个状态；选完或取消后恢复。
    bool hideCurrent = false;
    bool mainHidden = false;
    const auto applyMainVisibility = [&](bool shouldHide) {
        if (shouldHide && !mainHidden && isVisible()) {
            hide();
            mainHidden = true;
        } else if (!shouldHide && mainHidden) {
            show();
            raise();
            activateWindow();
            mainHidden = false;
        }
    };

    quintptr selected = 0;
    // 列表的「点击选择…」用自定义 done() 结果关掉列表，再在列表之外开全屏点选；
    // 不用"藏起列表再嵌套 exec"——两个应用级模态窗口叠在一起容易抢不到焦点。
    constexpr int clickPickResult = QDialog::Accepted + 1;
    while (selected == 0) {
        WpsRecWindowPickerDialog dialog(nullptr);
        dialog.setHideCurrentWindow(hideCurrent);
        if (QScreen* screen = QGuiApplication::screenAt(QCursor::pos())) {
            dialog.move(screen->availableGeometry().center()
                        - QPoint(dialog.width() / 2, dialog.height() / 2));
        }

        QObject::connect(&dialog, &WpsRecWindowPickerDialog::hideCurrentChanged, &dialog,
                         [&](bool hide) {
                             hideCurrent = hide;
                             applyMainVisibility(hide);
                         });
        QObject::connect(&dialog, &WpsRecWindowPickerDialog::clickPickRequested, &dialog,
                         [&dialog, clickPickResult] { dialog.done(clickPickResult); });

        const int result = dialog.exec();
        if (result == QDialog::Accepted) {
            selected = dialog.selectedHandle();
            break;
        }
        if (result != clickPickResult) {
            break; // 取消
        }

        applyMainVisibility(hideCurrent);
        QVector<quintptr> blockers;
        if (!hideCurrent && isVisible()) {
            blockers.push_back(static_cast<quintptr>(winId()));
        }
        if (m_playerPage != nullptr && m_playerPage->isVisible()) {
            blockers.push_back(static_cast<quintptr>(m_playerPage->winId()));
        }

        WpsRecWindowPickerOverlay overlay(blockers, nullptr);
        if (overlay.exec() == QDialog::Accepted) {
            selected = overlay.selectedHandle();
        }
        // 浮层取消：循环会重新打开列表，用户可以继续从列表选或再点一次。
    }

    if (mainHidden) {
        show();
        raise();
        activateWindow();
    }

    const HWND window = reinterpret_cast<HWND>(selected);
    if (window == nullptr || IsWindow(window) == FALSE) {
        return;
    }

    m_windowId = QString::fromStdString(windowHandleToString(window));
    m_captureMode = CaptureMode::Window;
    m_region = QRect();

    // 下拉框切到"窗口"而不触发它的槽：目标已经定了，不必再走"模式变了"那一段。
    const int windowIndex = m_targetCombo->findData(QStringLiteral("window"));
    if (windowIndex >= 0) {
        m_targetCombo->blockSignals(true);
        m_targetCombo->setCurrentIndex(windowIndex);
        m_targetCombo->blockSignals(false);
    }

    updateTargetModeUi();
    updateResolutionHint();
    schedulePreviewRefresh();
    QString title = QString::fromStdString(windowTitleOf(window));    if (title.isEmpty()) {
        title = tr("（无标题）");
    }
    setHint(tr("已选择窗口「%1」。录制期间窗口被遮挡仍可录制；窗口最小化时画面将停止更新。").arg(title));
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
        setHint(tr("未选择区域"));
        return;
    }

    m_region = selected;
    m_captureMode = CaptureMode::Region;

    // 把下拉框切到"区域"而不触发它的槽（区域已经有了，不必再走"模式变了"那一段）。
    const int regionIndex = m_targetCombo->findData(QStringLiteral("region"));
    if (regionIndex >= 0) {
        m_targetCombo->blockSignals(true);
        m_targetCombo->setCurrentIndex(regionIndex);
        m_targetCombo->blockSignals(false);
    }

    updateTargetModeUi();
    updateResolutionHint();
    schedulePreviewRefresh();
    setHint(tr("已选择区域 %1 × %2").arg(m_region.width()).arg(m_region.height()));
}

void WpsRecMainWindow::refreshPreview()
{
    const bool automatic = sender() == m_previewRefreshTimer;
    if (!m_advancedMode || !isVisible() || m_previewLabel == nullptr) {
        return;
    }
    // 录制/保存期间不抢屏：预览是独立的一次性抓帧，会和采集线程抢同一块桌面。
    if (!m_startButton->isEnabled() || m_teardownPending) {
        return;
    }

    if (!automatic) {
        m_previewLabel->setText(tr("正在采集…"));
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    }

    const WpsRecGrabbedFrame grabbed = grabSingleFrame(m_runtime, currentVideoTrack());
    if (!grabbed.error.isEmpty()) {
        m_previewHasImage = false;
        m_previewLabel->setPixmap(QPixmap());
        if (automatic) {
            // 自动刷新失败（例如窗口模式还没选目标）不弹错误，只把提示留在预览框里；
            // 用户手动点"刷新预览"时再给出具体原因。
            m_previewLabel->setText(tr("点击「刷新预览」获取一帧画面"));
        } else {
            m_previewLabel->setText(tr("预览不可用"));
            setHint(grabbed.error);
        }
        return;
    }

    m_previewImage = grabbed.image;
    m_previewHasImage = true;
    updatePreviewPixmap();
}

void WpsRecMainWindow::updatePreviewPixmap()
{
    if (!m_previewHasImage || m_previewImage.isNull() || m_previewLabel == nullptr) {
        return;
    }
    const QSize target = m_previewLabel->contentsRect().size();
    if (target.isEmpty()) {
        return;
    }
    m_previewLabel->setPixmap(QPixmap::fromImage(
        m_previewImage.scaled(target, Qt::KeepAspectRatio, Qt::SmoothTransformation)));
}

void WpsRecMainWindow::schedulePreviewRefresh()
{
    if (m_previewRefreshTimer == nullptr || !m_advancedMode || !isVisible()) {
        return;
    }
    if (m_loadingTargets) {
        return;
    }
    if (!m_startButton->isEnabled() || m_teardownPending) {
        return;
    }
    m_previewRefreshTimer->start();
}

bool WpsRecMainWindow::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_previewLabel && event->type() == QEvent::Resize) {
        updatePreviewPixmap();
    }
    if (m_annotationActive
        && (watched == m_annotation.get() || watched == m_annotationToolbar)) {
        switch (event->type()) {
        case QEvent::Show:
        case QEvent::WindowActivate:
            // 画布或绘制工具栏一旦被激活，Windows 会把它抬到最前；
            // 这里立刻按“录制工具栏 > 绘制工具栏 > 画布”重新排一次。
            raiseOverlayStack();
            break;
        default:
            break;
        }
    }
    return QMainWindow::eventFilter(watched, event);
}

void WpsRecMainWindow::showEvent(QShowEvent* event)
{
    QMainWindow::showEvent(event);
    if (!m_advancedMode) {
        return;
    }
    if (m_previewHasImage) {
        updatePreviewPixmap();
    } else {
        schedulePreviewRefresh();
    }
}

void WpsRecMainWindow::ensureCameraOverlay()
{
    if (!m_cameraEnabled) {
        return;
    }
    if (m_camera == nullptr) {
        m_camera = std::make_shared<WpsRecCameraOverlay>();
        connect(m_camera.get(), &WpsRecCameraOverlay::errorOccurred, this,
                [this](const QString& message) {
                    if (!m_cameraEnabled) {
                        return;
                    }
                    syncPipWindow();
                    if (m_recordingWindowStateEntered) {
                        // 录制已经进入正式状态：这里只提示，不打断录制，也不调用 stopRecording()。
                        setHint(tr("摄像头画中画不可用：%1。本次录制将继续，但输出画面不包含摄像头图像。")
                                    .arg(message));
                    } else {
                        setHint(tr("摄像头画中画不可用：%1").arg(message));
                    }
                });
    }
    m_camera->setOptions(m_cameraOptions);
}

bool WpsRecMainWindow::startCameraOverlay()
{
    if (!m_cameraEnabled) {
        stopCameraOverlay();
        return true;
    }
    ensureCameraOverlay();
    // 摄像头已经在跑（设置页的预览开过）时下面会直接返回，所以预览窗口必须在这之前同步：
    // 它该出现和收起的时机是"录制开始/结束"，跟摄像头设备的生命周期不是一回事。
    syncPipWindow();
    if (!m_camera->running()) {
        const WpsRecStatus status =
            m_camera->start(m_cameraDeviceId.toStdString(), m_cameraOptions);
        if (failed(status)) {
            return false;
        }
    }

    // 准备阶段必须等第一帧：设备打开了但一帧都没出，录制开始后画中画就是黑的。
    // 等待期间只处理必要的 Qt 事件，不接受用户输入；取帧与 RGB 转换在采集线程，
    // 主线程只收成品 QImage，所以这里不会像旧实现那样把倒计时拖慢。
    QElapsedTimer clock;
    clock.start();
    constexpr int kFirstFrameTimeoutMs = 3000;
    while (clock.elapsed() < kFirstFrameTimeoutMs) {
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 20);
        if (!m_camera->lastError().isEmpty()) {
            m_camera->stop();
            syncPipWindow();
            return false;
        }
        if (!m_camera->latestImage().isNull()) {
            syncPipWindow();
            return true;
        }
        QThread::msleep(10);
    }

    m_camera->stop();
    syncPipWindow();
    return false;
}

void WpsRecMainWindow::stopCameraOverlay()
{
    if (m_camera != nullptr) {
        m_camera->stop();
    }
    // 预览只是"录制时看一眼"，录制结束就收起来，免得留在屏幕上挡东西。
    if (m_pipWindow != nullptr) {
        m_pipWindow->hide();
    }
}

void WpsRecMainWindow::syncPipWindow()
{
    const bool wanted = m_cameraPreview && m_cameraEnabled && m_camera != nullptr
                        && m_camera->running();
    if (!wanted) {
        if (m_pipWindow != nullptr) {
            m_pipWindow->hide();
        }
        return;
    }

    if (m_pipWindow == nullptr) {
        // 不挂父窗口：录制时主窗口会被收起（最小化到托盘），Qt 会连带把同一父窗口下的
        // Tool 窗口一起隐藏，于是"屏幕上显示画中画"永远看不到。生命周期自己管。
        m_pipWindow = new WpsRecPipWindow(nullptr);
        m_pipWindow->setImageProvider([this] {
            return m_camera == nullptr ? QImage{} : m_camera->latestImage();
        });
        connect(m_pipWindow, &WpsRecPipWindow::geometryEdited, this,
                &WpsRecMainWindow::onPipGeometryEdited);
        connect(m_pipWindow, &WpsRecPipWindow::clickThroughChanged, this, [this](bool enabled) {
            m_cameraClickThrough = enabled;
            m_cameraOptions.hasCustomRect = true;
            m_camera->setOptions(m_cameraOptions);
            (void)persistSettings();
        });
        connect(m_pipWindow, &WpsRecPipWindow::hideRequested, this, [this] {
            if (m_pipWindow != nullptr) {
                m_pipWindow->hide();
            }
            setHint(tr("画中画预览已隐藏。在设置里重新勾选“录制时显示画中画”可以再打开。"));
        });
    }

    // 位置：上次拖到哪就放回哪；没拖过则按角落与比例摆一次，之后用户拖它就变成自定义。
    const QRect frame = countdownTargetRect();
    if (m_cameraOptions.hasCustomRect) {
        m_pipWindow->applyNormalizedRect(
            frame, QRectF(m_cameraOptions.rectX, m_cameraOptions.rectY, m_cameraOptions.rectWidth,
                          0.0));
    } else {
        const QImage image = m_camera->latestImage();
        const WpsRecCameraRect box = computeCameraRect(
            std::max(1, frame.width()), std::max(1, frame.height()),
            image.isNull() ? 16 : image.width(), image.isNull() ? 9 : image.height(),
            m_cameraOptions);
        m_pipWindow->setGeometry(frame.x() + box.x, frame.y() + box.y, std::max(64, box.width),
                                 std::max(36, box.height));
    }
    m_pipWindow->setClickThrough(m_cameraClickThrough);
    m_pipWindow->show();
    m_pipWindow->raise();
}

void WpsRecMainWindow::onPipGeometryEdited()
{
    if (m_pipWindow == nullptr || m_camera == nullptr) {
        return;
    }
    const QRect frame = countdownTargetRect();
    const QRectF rect = m_pipWindow->normalizedRect(frame);
    if (!rect.isValid() || rect.width() <= 0.0) {
        return;
    }
    m_cameraOptions.hasCustomRect = true;
    m_cameraOptions.rectX = std::clamp(rect.x(), 0.0, 1.0);
    m_cameraOptions.rectY = std::clamp(rect.y(), 0.0, 1.0);
    m_cameraOptions.rectWidth = std::clamp(rect.width(), 0.05, 0.8);
    m_camera->setOptions(m_cameraOptions);
}

void WpsRecMainWindow::takeScreenshot()
{
    if (m_screenshotInFlight) {
        setHint(tr("正在保存上一张截图，请稍候…"));
        return;
    }

    const QString directory = outputDirectory();
    if (directory.isEmpty() || !QDir().mkpath(directory)) {
        setHint(tr("无法创建保存目录：%1").arg(QDir::toNativeSeparators(directory)));
        return;
    }

    setHint(tr("正在截图…"));

    // 录制中优先取链路上的最近一帧：不新建采集源、不碰视频处理线程。
    // 没在录制时才退回一次性抓帧，而且同样放到后台线程里做。
    const bool useTap = m_frameTap != nullptr
                        && m_controller->isBusy() && !m_countdownTimer.isActive();
    auto tap = m_frameTap;
    runtime::WpsRecRuntime* runtime = &m_runtime;
    const config::WpsRecVideoTrackConfig video = currentVideoTrack();

    if (m_screenshotWatcher == nullptr) {
        m_screenshotWatcher = new QFutureWatcher<ScreenshotOutcome>(this);
        connect(m_screenshotWatcher, &QFutureWatcher<ScreenshotOutcome>::finished, this,
                &WpsRecMainWindow::onScreenshotFinished);
    }

    m_screenshotInFlight = true;
    m_screenshotWatcher->setFuture(QtConcurrent::run(
        [tap, useTap, runtime, video, directory]() -> ScreenshotOutcome {
            WpsRecGrabbedFrame grabbed;
            if (useTap) {
                if (tap == nullptr) {
                    return {QString{}, QStringLiteral("录制画面取样点不可用")};
                }
                std::optional<media::WpsRecVideoFrame> frame;
                // 刚开始录制时链路里可能还没有第一帧，短暂等待，避免用户点得太早直接失败。
                for (int attempt = 0; attempt < 100 && !frame.has_value(); ++attempt) {
                    frame = tap->latest();
                    if (!frame.has_value()) {
                        QThread::msleep(20);
                    }
                }
                if (!frame.has_value()) {
                    return {QString{}, QStringLiteral("录制画面尚未就绪")};
                }
                grabbed = frameToImage(*frame);
            } else {
                grabbed = grabSingleFrame(*runtime, video);
            }
            if (!grabbed.error.isEmpty()) {
                return {QString{}, grabbed.error};
            }
            const QString path = defaultScreenshotPath(directory);
            const QString error = saveFrameAsPng(grabbed.image, path);
            return {path, error};
        }));
}

void WpsRecMainWindow::onScreenshotFinished()
{
    m_screenshotInFlight = false;
    if (m_screenshotWatcher == nullptr) {
        return;
    }
    const ScreenshotOutcome outcome = m_screenshotWatcher->result();
    if (!outcome.error.isEmpty()) {
        setHint(tr("截图失败：%1").arg(outcome.error));
        return;
    }
    setHint(tr("截图已保存：%1").arg(QDir::toNativeSeparators(outcome.path)));
}

void WpsRecMainWindow::toggleAnnotation(bool enabled)
{
    if (enabled) {
        if (m_annotation == nullptr) {
            m_annotation = std::make_shared<WpsRecAnnotationOverlay>();
            m_annotation->installEventFilter(this);
            m_annotation->setTool(m_annotationTool);
            m_annotation->setColor(m_annotationColor);
            m_annotation->setWidthPixels(m_annotationWidth);
            connect(m_annotation.get(), &WpsRecAnnotationOverlay::closeRequested, this, [this] {
                if (m_floatingBar != nullptr) {
                    m_floatingBar->setAnnotationActive(false);
                }
                toggleAnnotation(false);
            });
            connect(m_annotation.get(), &WpsRecAnnotationOverlay::strokesChanged, this,
                    [this] { syncAnnotationToolbar(); });
        }
        if (m_annotationToolbar == nullptr) {
            // 绘制工具必须是独立顶层窗口：它要能像录制工具一样用原生 startSystemMove()
            // 拖动，不能挂到全屏画布下面当子控件。层次由 raiseOverlayStack() 统一维护：
            // 录制工具在最上、绘制工具居中、画布在最下。
            m_annotationToolbar = new WpsRecAnnotationToolbar(nullptr);
            m_annotationToolbar->installEventFilter(this);
            connect(m_annotationToolbar, &WpsRecAnnotationToolbar::toolChanged, this,
                    [this](WpsRecAnnotationTool tool) {
                        m_annotationTool = tool;
                        if (m_annotation != nullptr) {
                            m_annotation->setTool(tool);
                        }
                    });
            connect(m_annotationToolbar, &WpsRecAnnotationToolbar::colorChanged, this,
                    [this](const QColor& color) {
                        m_annotationColor = color;
                        if (m_annotation != nullptr) {
                            m_annotation->setColor(color);
                        }
                    });
            connect(m_annotationToolbar, &WpsRecAnnotationToolbar::widthChanged, this,
                    [this](int width) {
                        m_annotationWidth = std::clamp(width, 1, 40);
                        if (m_annotation != nullptr) {
                            m_annotation->setWidthPixels(m_annotationWidth);
                        }
                    });
            connect(m_annotationToolbar, &WpsRecAnnotationToolbar::undoRequested, this, [this] {
                if (m_annotation == nullptr) {
                    return;
                }
                m_annotation->undo();
                syncAnnotationToolbar();
            });
            connect(m_annotationToolbar, &WpsRecAnnotationToolbar::clearRequested, this, [this] {
                if (m_annotation == nullptr) {
                    return;
                }
                m_annotation->clear();
                syncAnnotationToolbar();
            });
            connect(m_annotationToolbar, &WpsRecAnnotationToolbar::closeRequested, this, [this] {
                if (m_floatingBar != nullptr) {
                    m_floatingBar->setAnnotationActive(false);
                }
                toggleAnnotation(false);
            });
        }
        if (m_annotation == nullptr) {
            return;
        }

        m_annotationActive = true;
        m_annotation->begin();
        syncAnnotationToolbar();
        // 先在隐藏状态摆好覆盖层与工具条，再一起显示，避免工具条在 (0,0) 闪一下。
        placeAnnotationWindows();
        m_annotation->show();
        m_annotation->raise();
        m_annotation->activateWindow();
        m_annotationToolbar->show();
        m_annotationToolbar->raise();
        if (m_floatingBar != nullptr) {
            m_floatingBar->raise();
        }
        raiseOverlayStack();

        if (m_annotationFollowTimer != nullptr) {
            if (m_captureMode == CaptureMode::Window) {
                m_annotationFollowTimer->start();
            } else {
                m_annotationFollowTimer->stop();
            }
        }
        if (m_floatingBar != nullptr) {
            m_floatingBar->setAnnotationActive(true);
        }
        setHint(tr("标注已启用：可直接在画面上绘制；按 Esc 或悬浮条「画笔」按钮退出。"));
        return;
    }

    m_annotationActive = false;
    if (m_annotationFollowTimer != nullptr) {
        m_annotationFollowTimer->stop();
    }
    if (m_annotation != nullptr) {
        m_annotation->end();
        m_annotation->hide();
    }
    if (m_annotationToolbar != nullptr) {
        m_annotationToolbar->hide();
    }
    if (m_floatingBar != nullptr) {
        m_floatingBar->setAnnotationActive(false);
    }
}

void WpsRecMainWindow::raiseOverlayStack()
{
#ifdef _WIN32
    if (!m_annotationActive || m_annotation == nullptr || !m_annotation->isVisible()) {
        return;
    }
    auto bringToFront = [](QWidget* widget) {
        if (widget == nullptr || !widget->isVisible()) {
            return;
        }
        // 这几个窗口都是独立的原生置顶窗口。Qt 的 raise() 只调整 Qt 记录的层次，
        // 覆盖层被点击激活后仍会跑到最前；这里用 Win32 明确排一次 z 序。
        SetWindowPos(reinterpret_cast<HWND>(widget->winId()), HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    };
    // 从下往上抬：画布 → 绘制工具 → 录制工具，最后一次 SetWindowPos 在最上面。
    bringToFront(m_annotation.get());
    bringToFront(m_annotationToolbar);
    bringToFront(m_floatingBar);
#endif
}

void WpsRecMainWindow::placeAnnotationWindows()
{
    if (m_annotation == nullptr || m_annotationToolbar == nullptr) {
        return;
    }
    QRect target = countdownTargetRect();
    if (target.width() < 32 || target.height() < 32) {
        if (QScreen* screen = QGuiApplication::screenAt(QCursor::pos())) {
            target = screen->availableGeometry();
        }
    }
    if (target.width() < 32 || target.height() < 32) {
        return;
    }
    m_annotation->setGeometry(target);

    // 绘制工具是独立顶层窗口，位置用屏幕坐标。只在首次显示时摆到顶部居中，
    // 之后窗口跟随/用户拖动都保留用户自己的位置。
    const bool firstShow = !m_annotationToolbar->isVisible();
    if (firstShow) {
        m_annotationToolbar->adjustSize();
        const int x = target.left()
                      + std::max(8, (target.width() - m_annotationToolbar->width()) / 2);
        int y = target.top() + 10;
        // 录制工具也在目标顶部居中：绘制工具让到它下面，避免两者叠在一起。
        if (m_floatingBar != nullptr && m_floatingBar->isVisible()) {
            y = std::max(y, m_floatingBar->frameGeometry().bottom() + 8);
        }
        y = std::min(y, target.bottom() - m_annotationToolbar->height());
        m_annotationToolbar->move(x, y);
    }
    if (m_annotationActive && firstShow) {
        raiseOverlayStack();
    }
}

void WpsRecMainWindow::syncAnnotationToolbar()
{
    if (m_annotationToolbar == nullptr || m_annotation == nullptr) {
        return;
    }
    m_annotationToolbar->setTool(m_annotationTool);
    m_annotationToolbar->setColor(m_annotationColor);
    m_annotationToolbar->setWidthPixels(m_annotationWidth);
    m_annotationToolbar->setCanUndo(m_annotation->strokeCount() > 0);
    m_annotationToolbar->setCanClear(m_annotation->hasStrokes());
}

void WpsRecMainWindow::onPrimaryButtonClicked()
{
    if (m_startButton->property("stopMode").toBool()) {
        stopRecording();
        return;
    }
    startRecording();
}

void WpsRecMainWindow::setPrimaryStopMode(bool stop)
{
    m_startButton->setProperty("stopMode", stop);
    m_startButton->setText(stop ? tr("停止") : tr("开始录制"));
    m_startButton->setIcon(stop ? icon(WpsRecIcon::Stop)
                                : icon(WpsRecIcon::Record, QColor(0xe5, 0x39, 0x35)));
    m_startButton->setToolTip(stop ? tr("停止录制") : tr("开始录制"));
}

void WpsRecMainWindow::startPreparing()
{
    // 先把"准备中"画出来，再启动设备：摄像头枚举/协商仍会同步几分钟之一秒到几秒，
    // 但帧转换在采集线程；真正的编码器/封装器准备放到后台线程，窗口不会再被卡住。
    applyState(port::WpsRecSessionState::Preparing);
    // "参数未能保存"这类提示比"正在准备"更重要，已经有内容时不要覆盖它。
    if (m_hintLabel->text().isEmpty()) {
        setHint(tr("正在准备编码器…"));
    }
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);

    // 准备阶段就要启动摄像头：录制开始时如果设备还没出帧，画中画会先空着一段。
    // 取帧与 RGB 转换都在 WpsRecCameraOverlay 的采集线程里完成，主线程只接收成品
    // QImage，所以随后的准备和倒计时不会被逐帧转换阻塞。
    if (!startCameraOverlay()) {
        const QString detail = m_camera != nullptr ? m_camera->lastError() : QString();
        stopCameraOverlay();
        if (m_clickHook != nullptr) {
            m_clickHook->detach();
        }
        applyState(port::WpsRecSessionState::Idle);
        setHint(tr("摄像头画中画启动失败，本次录制未开始。"));
        QMessageBox::warning(
            this, tr("无法开始录制"),
            tr("摄像头画中画无法启动：%1。\n本次录制未开始，请检查摄像头后重试。")
                .arg(detail.isEmpty() ? tr("摄像头没有输出画面") : detail));
        return;
    }

    // prepare 会打开采集源、协商编码器、写封装器文件头，耗时由设备和编码器决定，
    // 没有可靠上界。放到后台线程，UI 期间仍可重绘/响应关闭请求。
    m_prepareInFlight = true;
    m_prepareWatcher = new QFutureWatcher<QString>(this);
    connect(m_prepareWatcher, &QFutureWatcher<QString>::finished, this,
            &WpsRecMainWindow::onPrepareFinished);
    const config::WpsRecRecordingConfig config = makeConfig();
    m_prepareWatcher->setFuture(
        QtConcurrent::run([this, config] { return m_controller->prepare(config); }));
}

void WpsRecMainWindow::onPrepareFinished()
{
    if (m_prepareWatcher == nullptr) {
        return;
    }
    QFutureWatcher<QString>* watcher = m_prepareWatcher;
    m_prepareWatcher = nullptr;
    m_prepareInFlight = false;
    const QString error = watcher->result();
    watcher->deleteLater();

    if (!error.isEmpty()) {
        stopCameraOverlay();
        if (m_clickHook != nullptr) {
            m_clickHook->detach();
        }
        applyState(port::WpsRecSessionState::Idle);
        QMessageBox::warning(this, tr("无法开始录制"), error);
        return;
    }
    continueAfterPrepare();
}

void WpsRecMainWindow::continueAfterPrepare()
{
    // 准备成功之后、倒计时开始之前就收起窗口：倒计时属于录制流程，用户勾了“开始录制时
    // 隐藏窗口”，却在倒计时这几秒里还看得见主窗口，既像设置没生效，也让倒计时期间的主
    // 窗口有机会被后面的采集/预览带进去。悬浮条和倒计时浮层都是独立顶层窗，不受影响；
    // 取消倒计时会走 restoreWindowAfterRecording() 把窗口放回来。
    // 归零必须同时写悬浮条：悬浮条在倒计时开始前就显示出来了，只改主窗口标签的
    // 话它会一直显示上一段的时长，直到倒计时结束才被 beginRecording() 覆盖。
    m_elapsedLabel->setText(QStringLiteral("00:00:00"));
    if (m_floatingBar != nullptr) {
        m_floatingBar->setElapsedText(QStringLiteral("00:00:00"));
    }
    enterRecordingWindowState();

    const int countdown = m_countdownCombo->currentData().toInt();
    if (countdown <= 0) {
        beginRecording();
        return;
    }

    // 倒计时由入口自己做：会话层的 countdown 字段不生效（见 wpsrecrecordingconfig.h）。
    // 按真实经过时间算剩余秒数，而不是每次 timeout 减一：定时器事件迟到时，
    // 减一法会让 3-2-1 忽快忽慢，甚至看起来"一下跳完"。
    m_countdownTotal = countdown;
    m_countdownLeft = countdown;
    if (m_countdownOverlay != nullptr) {
        // 叠在要录的那块区域中央；它自己用 WDA 排除了捕获，不会录进成片。
        m_countdownOverlay->start(countdownTargetRect(), countdown);
    }
    // 只有窗口会被用户拖动/缩放；全屏和区域模式目标固定，钩子函数自己会判断模式。
    startCountdownWindowWatch();

    // 计时从浮层真正显示出来之后才开始：首次 show/raise + WDA 设置本身可能占用
    // 几百毫秒，先启动时钟会把第一个数字（比如 3）吃掉，用户看到的就是 3 一闪而过。
    m_countdownClock.start();
    m_countdownTimer.start();

    // 必须在 timer 启动之后再 applyState：applyState() 靠 isActive() 判断“倒计时中”，
    // 进而把主按钮切成“停止”并锁住参数；先 apply 会让用户点第二下变成重新开始。
    applyState(port::WpsRecSessionState::Idle);
    m_stateText->setText(tr("%1 秒后开始…").arg(m_countdownLeft));
    m_stateDot->setStyleSheet(QStringLiteral("background:#fb8c00;border-radius:7px;"));
}

void WpsRecMainWindow::startRecording()
{
    // 托盘那条"开始录制"与按钮连的是同一个槽，但按钮有 applyState() 在忙时禁用，
    // 托盘 action 没有这层保护。没有这个守卫，录制中从托盘点一次就会撞上控制器的
    // "上一次录制还在保存，请稍候"，beginRecording() 据此把界面复位成"就绪"——
    // 按钮全亮、参数可改，而录制、计时、悬浮条都还在跑。
    // 倒计时这一段要单独挡：这段时间控制器还没 start()，isBusy() 与 m_teardownPending
    // 都是 false，只看它们挡不住。不挡的话，从托盘再点一次会重新拉起计数器——
    // 10 秒数到 2 秒时误点，就会退回 10 秒。
    if (m_prepareInFlight) {
        setHint(tr("正在准备编码器，请稍候…"));
        return;
    }
    if (m_countdownTimer.isActive()) {
        setHint(tr("正在倒计时，点击「停止」可取消"));
        return;
    }
    if (m_controller->isBusy() || m_teardownPending) {
        setHint(tr("正在录制，请先停止当前录制"));
        return;
    }

    // 模式选了区域/窗口但还没选：不弹选择器（那是"选择"按钮的事），也不偷偷按整屏录。
    if (m_captureMode == CaptureMode::Region && m_region.isEmpty()) {
        setHint(tr("请先点击「选择」框选录制区域"));
        return;
    }
    if (m_captureMode == CaptureMode::Window) {
        const HWND window = m_windowId.isEmpty()
            ? nullptr
            : reinterpret_cast<HWND>(static_cast<std::uintptr_t>(m_windowId.toULongLong()));
        if (window == nullptr || IsWindow(window) == FALSE) {
            setHint(tr("请先点击「选择」选取仍处于打开状态的窗口"));
            return;
        }
    }

    QString directory = outputDirectory();
    if (directory.isEmpty()) {
        QMessageBox::warning(this, tr("无法开始录制"), tr("请先选择保存目录"));
        return;
    }
    if (!QDir().mkpath(directory)) {
        QMessageBox::warning(this, tr("无法开始录制"),
                             tr("目录不存在且创建失败：%1").arg(QDir::toNativeSeparators(directory)));
        return;
    }

    // 每次录制从一张白纸开始：上一次的箭头留到这一次会莫名其妙地烧进画面。
    // 覆盖层在 prepare 之前就建好并挂进处理器链，录制中再点“标”才能立刻生效。
    if (m_annotation == nullptr) {
        m_annotation = std::make_shared<WpsRecAnnotationOverlay>();
        m_annotation->installEventFilter(this);
        m_annotation->setTool(m_annotationTool);
        m_annotation->setColor(m_annotationColor);
        m_annotation->setWidthPixels(m_annotationWidth);
        connect(m_annotation.get(), &WpsRecAnnotationOverlay::closeRequested, this, [this] {
            if (m_floatingBar != nullptr) {
                m_floatingBar->setAnnotationActive(false);
            }
            toggleAnnotation(false);
        });
        connect(m_annotation.get(), &WpsRecAnnotationOverlay::strokesChanged, this,
                [this] { syncAnnotationToolbar(); });
    }
    if (m_annotationActive) {
        toggleAnnotation(false);
    }
    m_annotation->reset();
    m_processorChain.reset();
    if (m_frameTap != nullptr) {
        m_frameTap->clear();
    }

    m_elapsedLabel->setText(QStringLiteral("00:00:00"));
    m_lastMetricsText = tr("帧 0 · 丢帧 0 · 0.0 MB · 0.0 fps");
    setMetricsText(m_lastMetricsText);
    m_resultLabel->hide();
    setHint(QString());

    // 点击开始这一刻的取值就是"用户认下的参数"，先落盘：即使随后录制崩了、进程被强杀，
    // 下次启动也还是这一套，不必重填。
    // 必须放在清提示之后：保存失败的那句话写在前面，会被上面这一行 `setHint(QString())` 抹掉。
    if (!persistSettings()) {
        showSaveFailure(tr("参数未能保存"));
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
            setHint(tr("点击高亮无法启用（鼠标钩子安装失败），录制未开始。"
                       "可取消勾选「点击高亮」后重试。"));
            QMessageBox::warning(this, tr("无法开始录制"),
                                 tr("鼠标钩子安装失败，点击高亮无法启用。\n"
                                    "请取消勾选「点击高亮」后重试。"));
            return;
        }
    } else if (m_clickHook != nullptr) {
        // 这一轮没勾高亮：上一次可能还挂着（例如倒计时取消那条路走过的补挂）。
        // 不摘的话它还会往热点表里写，而这次没有采集源在读它。
        m_clickHook->detach();
    }

    // 无论有没有倒计时，顺序都必须一样：启动设备 → prepare 成功 → 收起窗口 → 开始倒计时/录制。
    // 立即开始模式以前直接进 beginRecording()，窗口在 start() 内部 prepare 之前就被收掉了，
    // 用户会看到窗口先消失、然后干等编码器；这里先把准备做完再收窗口。
    // prepare 在后台线程，返回后由 onPrepareFinished() 接上倒计时或立即开始。
    startPreparing();
}

void WpsRecMainWindow::startCountdownWindowWatch()
{
    stopCountdownWindowWatch();
    if (m_captureMode != CaptureMode::Window || m_windowId.isEmpty()) {
        return;
    }

    const HWND window =
        reinterpret_cast<HWND>(static_cast<std::uintptr_t>(m_windowId.toULongLong()));
    if (window == nullptr || IsWindow(window) == FALSE) {
        return;
    }

    DWORD processId = 0;
    (void)GetWindowThreadProcessId(window, &processId);
    if (processId == 0) {
        return;
    }

    // 进程外钩子：只要目标进程里有窗口位置变化就回调，不需要我们自己轮询。
    // 线程 id 传 0 = 该进程所有线程；EVENT_OBJECT_LOCATIONCHANGE 覆盖拖动和缩放。
    const HWINEVENTHOOK hook = SetWinEventHook(
        EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, nullptr,
        onCountdownWindowEvent, processId, 0, WINEVENT_OUTOFCONTEXT);
    if (hook == nullptr) {
        // 挂不上就保持倒计时当前的位置，不退回轮询：用户明确要求事件驱动。
        return;
    }

    m_countdownWindowHook = reinterpret_cast<quintptr>(hook);
    m_countdownWatchedWindow = reinterpret_cast<quintptr>(window);
    QMutexLocker locker(&g_countdownHookMutex);
    g_countdownHookOwners.insert(hook, this);
}

void WpsRecMainWindow::stopCountdownWindowWatch()
{
    m_countdownWatchedWindow = 0;
    if (m_countdownWindowHook == 0) {
        return;
    }

    const HWINEVENTHOOK hook = reinterpret_cast<HWINEVENTHOOK>(m_countdownWindowHook);
    m_countdownWindowHook = 0;
    {
        // 先断映射再摘钩子：这样即使系统已经派发了一个排队回调，也只会查到空。
        QMutexLocker locker(&g_countdownHookMutex);
        g_countdownHookOwners.remove(hook);
    }
    (void)UnhookWinEvent(hook);
}

void WpsRecMainWindow::onCountdownWindowMoved(qulonglong window)
{
    if (m_countdownOverlay == nullptr || !m_countdownTimer.isActive()
        || m_captureMode != CaptureMode::Window || m_countdownWatchedWindow == 0
        || static_cast<quintptr>(window) != m_countdownWatchedWindow) {
        return;
    }
    m_countdownOverlay->setTargetRect(countdownTargetRect());
}

void WpsRecMainWindow::tickCountdown()
{
    const qint64 elapsedMs = m_countdownClock.isValid() ? m_countdownClock.elapsed() : 0;
    // 向下取整：经过 0–999ms 仍显示 3，1000ms 才显示 2，3000ms 显示 0。
    // 若向上取整，第一个 100ms 刷新就会把 3 直接减成 2，用户几乎看不到 3。
    const int remaining =
        std::max(0, m_countdownTotal - static_cast<int>(elapsedMs / 1000));
    if (remaining > 0) {
        if (remaining == m_countdownLeft) {
            return;
        }
        m_countdownLeft = remaining;
        m_stateText->setText(tr("%1 秒后开始…").arg(m_countdownLeft));
        if (m_countdownOverlay != nullptr) {
            m_countdownOverlay->setSeconds(m_countdownLeft);
        }
        return;
    }

    m_countdownLeft = 0;
    m_countdownClock.invalidate();
    m_countdownTimer.stop();
    stopCountdownWindowWatch();
    if (m_countdownOverlay != nullptr) {
        m_countdownOverlay->finish();
    }
    beginRecording();
}

void WpsRecMainWindow::beginRecording()
{
    stopCountdownWindowWatch();
    if (m_countdownOverlay != nullptr) {
        m_countdownOverlay->finish();
    }
    // 倒计时结束时先把计时器归零，再显示工具栏：上一次停止后标签里还留着上一段的
    // 时长，而工具栏一出现就会把那个值同步过去，用户会以为这次从上一段接着录。
    m_elapsedLabel->setText(QStringLiteral("00:00:00"));
    // 先把"正在准备…"画出来。下面这一次调用在同一个线程里同步开设备、协商编码器、
    // 建封装器；内核发的 Preparing 是排队事件，要等它返回才会被处理，不在这里先切一次，
    // 用户点完按钮看到的就是一动不动的"就绪"，然后直接跳到"正在录制"。
    // ExcludeUserInputEvents：这期间不接受第二次点击，避免重入。
    applyState(port::WpsRecSessionState::Preparing);
    // 编码方式是"硬件"时，或者"自动"下选了 60fps（自动会走硬件），准备阶段会花几秒
    // 初始化硬件编码器；这段时间界面仍是同步等待，把原因写进提示行，别让人以为程序死了。
    // 提示行里已经有内容时（例如"参数未能保存"）不覆盖它——那条信息更重要。
    const auto encoderPreference =
        m_encoderCombo != nullptr
            ? static_cast<port::WpsRecEncoderPreference>(m_encoderCombo->currentData().toInt())
            : port::WpsRecEncoderPreference::Auto;
    const int selectedFps = m_fpsCombo != nullptr ? m_fpsCombo->currentData().toInt() : 0;
    const bool hardwareLikely = encoderPreference == port::WpsRecEncoderPreference::Hardware
        || (encoderPreference == port::WpsRecEncoderPreference::Auto && selectedFps > 30);
    bool hardwareHintShown = false;
    if (hardwareLikely && m_hintLabel->text().isEmpty()) {
        setHint(tr("正在启动硬件编码器（首次可能需要数秒）…"));
        hardwareHintShown = true;
    }
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);

    // 钩子已经在 startRecording() 里挂好了（倒计时之前，见那里的说明）。这里只负责
    // 在 start() 失败时把它摘掉：这次没开始，留着它只会一路往热点表里写。
    const bool wantHighlight = m_clickHighlightCheck->isChecked();

    // 在 start() **之前**就把窗口收掉/最小化：start() 一返回采集线程就已经在出帧了，
    // 等 Recording 状态事件再收，前几帧会把主窗口录进去。失败时下面会恢复。
    // 有倒计时的那条路已经在倒计时开始前收过了，这里不能重复收：重复摆悬浮条会覆盖
    // 用户在倒计时里拖动的位置。
    if (!m_recordingWindowStateEntered) {
        enterRecordingWindowState();
    }
    if (m_floatingBar != nullptr) {
        m_floatingBar->setElapsedText(QStringLiteral("00:00:00"));
    }

    const QString error = m_controller->start(makeConfig());
    if (!error.isEmpty()) {
        // 控制器已经把这次 start 的排队回调作废，状态只能由这里复位。
        stopCameraOverlay();
        if (wantHighlight && m_clickHook != nullptr) {
            m_clickHook->detach();
        }
        if (m_floatingBar != nullptr) {
            m_floatingBar->hide();
        }
        restoreWindowAfterRecording();
        applyState(port::WpsRecSessionState::Idle);
        QMessageBox::warning(this, tr("无法开始录制"), error);
        return;
    }
    // 只收掉自己加的那条（以及高亮模式下可能残留的钩子提示）；"参数未能保存"这类
    // 提示要留到用户看见为止。
    if (hardwareHintShown || wantHighlight) {
        setHint(QString());
    }

    // 摄像头已经在 prepare 阶段启动；这里不再重复 start，避免重新打开设备把
    // 已经稳定的画中画清掉。
}

void WpsRecMainWindow::stopRecording()
{
    // prepare 在后台线程里开着设备/编码器，此时没有可取消的会话；让用户等到完成或
    // 失败，避免在控制器仍被后台线程访问时去 discard/stop。
    if (m_prepareInFlight) {
        setHint(tr("正在准备编码器，请稍候…"));
        return;
    }
    // 倒计时阶段按"停止"= 取消这一次开始。
    // 钩子已经在 beginRecording() 之前挂上了（为了不丢开抓前的点击），这里必须摘掉：
    // 视频根本没开始，留着它只会一路往热点表里写，下次开录时表里躺着这轮的点击。
    if (m_countdownTimer.isActive()) {
        m_countdownTimer.stop();
        m_countdownClock.invalidate();
        stopCountdownWindowWatch();
        // 倒计时开始前已经打开了设备/编码器，取消时一并释放，否则会一直占着
        // 摄像头/麦克风和硬件编码器，下一次开始也会被自己挡住。
        m_controller->discardPrepared();
        stopCameraOverlay();
        toggleAnnotation(false);
        if (m_countdownOverlay != nullptr) {
            m_countdownOverlay->finish();
        }
        // 倒计时开始前已经把主窗口收起来了（见 startRecording），取消时必须把它放回来：
        // 否则用户按了“取消”，窗口还藏在托盘里，只剩一条悬浮条。
        if (m_floatingBar != nullptr) {
            m_floatingBar->hide();
        }
        restoreWindowAfterRecording();
        if (m_clickHook != nullptr) {
            m_clickHook->detach();
        }
        applyState(port::WpsRecSessionState::Idle);
        setHint(tr("已取消"));
        return;
    }

    // 从这一刻起，到 finished / failed 到达为止，都不能开始下一次录制：控制器要等后台
    // 保存线程 join 完、录制锁放掉才接得住 start()。保存很快时 Completed 那条状态事件
    // 会先到，它只说明内核写完了文件，不代表控制器已经空闲——见 applyState() 里的说明。
    m_teardownPending = true;

    // 停止之后不会再有帧进入合成器，设备可以立刻放掉；编码器/封装器的收尾仍由控制器负责。
    stopCameraOverlay();
    toggleAnnotation(false);

    // 立刻摘钩子，不等 finished：从这一刻到文件写完（含换封装）可能有好几百毫秒，
    // 这期间的点击还会往热点表里写。表容量是 8，塞满了会把下一轮开头的点击挤掉。
    // `detach()` 幂等，onFinished / onFailed 里再调一次没有副作用。
    if (m_clickHook != nullptr) {
        m_clickHook->detach();
    }

    // 停止一按就收起悬浮条、把主窗口摆回用户面前，再去等保存：保存可能要几百毫秒到
    // 几秒，让用户对着一个点不动的悬浮条干等，不如直接看到主窗口里的进度提示。
    if (m_floatingBar != nullptr) {
        m_floatingBar->hide();
    }
    bringWindowBackForSaving();

    // 保存跑在后台线程里，界面先显示"正在保存"；按钮由状态回调重新启用。
    m_startButton->setEnabled(false);
    m_pauseButton->setEnabled(false);
    setMetricsText(tr("正在保存录制，请稍候…"));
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
    // 有成品时直接让资源管理器把那个文件选中：按"打开文件夹"的人十有八九是在找刚录的那一个，
    // 打开目录之后还要在一堆 wpsrec_YYYYMMDD_HHMMSS.mp4 里靠时间戳挨个认。
    // 文件被移走/删掉时（onFinished 之后用户可能已经整理过）就退回开目录，不报错——
    // 这时"目录在哪"仍然是有用的答案。
    if (!m_lastOutput.isEmpty()) {
        const QFileInfo info(m_lastOutput);
        if (info.exists()) {
            const QString native = QDir::toNativeSeparators(info.absoluteFilePath());
            // 路径里带空格时必须整体作为一个参数传：分开传的话 explorer 会在第一个空格处
            // 截断，然后打开一个不存在的路径。
            if (QProcess::startDetached(QStringLiteral("explorer.exe"),
                                        {QStringLiteral("/select,") + native})) {
                return;
            }
        }
    }

    const QString directory = outputDirectory();
    if (directory.isEmpty()) {
        setHint(tr("尚未设置保存目录"));
        return;
    }
    // 还没录过时目录可能不存在：先建出来，否则资源管理器会打开失败，用户以为按钮坏了。
    if (!QDir().mkpath(directory)) {
        setHint(tr("无法创建保存目录：%1").arg(QDir::toNativeSeparators(directory)));
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(directory));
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
    // 从对话框选中的文件同样要能剪：这一页是唯一的剪辑入口，能力不能按"从哪条路进来"
    // 分成两种。这里传的工厂可能是 nullptr（裁剪版构建），页面自己会把入口关掉。
    m_playerPage->setPostProcessFactory(m_runtime.postProcess.get());
    m_playerPage->openFile(file);
}

void WpsRecMainWindow::ensureFloatingBar()
{
    if (m_floatingBar != nullptr) {
        return;
    }
    // 同样不给主窗口当父窗口：有 owner 的 tool window 会跟着主窗口一起最小化，
    // 用户点最小化后连"停止"都找不到。生命周期由析构函数手动管理。
    m_floatingBar = new WpsRecFloatingBar(nullptr);
    // 录制中主窗口可能已被收起（托盘/最小化），悬浮条是用户唯一能点到的入口，
    // 所以截图也挂在这里；takeScreenshot() 自己会写提示，不依赖主窗口可见。
    connect(m_floatingBar, &WpsRecFloatingBar::screenshotRequested, this,
            &WpsRecMainWindow::takeScreenshot);
    connect(m_floatingBar, &WpsRecFloatingBar::annotationToggled, this,
            &WpsRecMainWindow::toggleAnnotation);
    connect(m_floatingBar, &WpsRecFloatingBar::pauseToggled, this,
            &WpsRecMainWindow::togglePause);

    connect(m_floatingBar, &WpsRecFloatingBar::stopRequested, this,
            &WpsRecMainWindow::stopRecording);
    connect(m_floatingBar, &WpsRecFloatingBar::restoreRequested, this,
            &WpsRecMainWindow::restoreWindow);
}

void WpsRecMainWindow::placeFloatingBarInTarget()
{
    if (m_floatingBar == nullptr) {
        return;
    }

    QRect target = countdownTargetRect();
    if (target.isEmpty()) {
        // 目标暂时读不到（窗口已关/屏幕切换中）时至少放到当前鼠标所在的屏幕。
        QScreen* screen = QGuiApplication::screenAt(QCursor::pos());
        if (screen == nullptr) {
            screen = QGuiApplication::primaryScreen();
        }
        if (screen != nullptr) {
            target = screen->availableGeometry();
        }
    }
    if (target.isEmpty()) {
        return;
    }

    m_floatingBar->adjustSize();
    const QSize size = m_floatingBar->size();

    // 先按目标区域摆，再约束到屏幕工作区：任务栏、自动隐藏任务栏滑出的位置都要让开，
    // 否则悬浮条会被任务栏盖住，"停止"就点不到了。
    QScreen* screen = QGuiApplication::screenAt(target.center());
    if (screen == nullptr) {
        screen = QGuiApplication::primaryScreen();
    }
    const QRect available = screen != nullptr ? screen->availableGeometry() : QRect();
    const WpsRecTaskbarInfo taskbar = queryTaskbar(screen);
    const QRect placed = placeFloatingBar(target, size, available, taskbar);
    if (placed.isValid()) {
        m_floatingBar->move(placed.topLeft());
        return;
    }

    int x = target.left() + (target.width() - size.width()) / 2;
    int y = target.top() + 12;
    m_floatingBar->move(x, y);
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
        // 失败之后控制器还要在后台 teardown（join 采集线程、关编码器、abort 封装器），
        // 录制锁到那时才放。与点"停止"一样，这段时间不许开始下一次，关窗也别再问一遍。
        m_teardownPending = true;

        // 悬浮条与主窗口也按"停止"同一套处理：teardown 同样要几百毫秒到几秒，
        // 挂着一条点不动的悬浮条、窗口还不见，用户会以为程序死了。恢复统计行与
        // 失败提示仍等 onFailed()——那时后台已经收完尾。
        if (m_floatingBar != nullptr) {
            m_floatingBar->hide();
        }
        bringWindowBackForSaving();
    }

    m_paused = state == port::WpsRecSessionState::Paused;

    switch (state) {
    case port::WpsRecSessionState::Recording:
        // 窗口已经在 beginRecording() 里按设置收掉了（必须在 start() 之前，否则前几帧
        // 会把主窗口录进去）。这里只同步悬浮条外观。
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

void WpsRecMainWindow::setAdvancedMode(bool advanced)
{
    const bool modeChanged = advanced != m_advancedMode;
    m_advancedMode = advanced;
    if (m_modeButton != nullptr) {
        m_modeButton->setToolButtonStyle(Qt::ToolButtonIconOnly);
        m_modeButton->setText(QString());
        m_modeButton->setIcon(icon(advanced ? WpsRecIcon::Minimize : WpsRecIcon::Expand));
        m_modeButton->setToolTip(advanced ? tr("切换到简洁模式") : tr("切换到高级模式"));
    }
    if (m_paramsForm == nullptr) {
        return;
    }

    // 简洁模式只留：分辨率、倒计时、容器（以及顶栏的目标/区域/窗口、按钮、状态、录制历史）。
    // 其余是"偶尔改一次"的参数，收进设置窗口；高级模式全部展开。
    m_paramsForm->setRowVisible(m_fpsCombo, advanced);
    m_paramsForm->setRowVisible(m_qualityCombo, advanced);
    m_paramsForm->setRowVisible(m_bitrateSpin, advanced);
    m_paramsForm->setRowVisible(m_audioModeCombo, advanced);
    m_paramsForm->setRowVisible(m_audioDeviceCombo, advanced);
    // 第二路只在"混音"时出现：简洁模式下整行收起，高级模式下也由音源决定显不显示。
    if (m_audioDevice2Combo != nullptr) {
        m_paramsForm->setRowVisible(m_audioDevice2Combo,
                                    advanced && m_audioModeCombo->currentData().toInt()
                                                    == static_cast<int>(WpsRecAudioMode::Mix));
    }
    if (m_volumeRow != nullptr) {
        m_paramsForm->setRowVisible(m_volumeRow, advanced);
    }
    m_paramsForm->setRowVisible(m_cursorCheck, advanced);
    m_paramsForm->setRowVisible(m_backendCombo, advanced);
    m_paramsForm->setRowVisible(m_encoderCombo, advanced);
    m_paramsForm->setRowVisible(m_clickHighlightCheck, advanced);
    if (m_clickRow != nullptr) {
        m_paramsForm->setRowVisible(m_clickRow, advanced);
    }
    m_paramsForm->setRowVisible(m_templateEdit, advanced);
    if (m_directoryRow != nullptr) {
        m_paramsForm->setRowVisible(m_directoryRow, advanced);
    }

    // 截图按钮在简洁模式也显示（见 setAdvancedMode），这里同步更新那条注释描述。
    // 简洁模式不显示预览、刷新目标、原生分辨率提示、上次成品入口和菜单栏——
    // 用户要的只有：录制/暂停/停止、截图、格式、区域、分辨率、倒计时、录制历史、设置、状态/计时。
    if (m_previewBox != nullptr) {
        m_previewBox->setVisible(advanced);
    }
    if (m_refreshTargetsButton != nullptr) {
        m_refreshTargetsButton->setVisible(advanced);
    }
    if (m_resolutionLabel != nullptr && m_paramsForm != nullptr) {
        m_paramsForm->setRowVisible(m_resolutionLabel, advanced);
    }
    if (m_screenshotButton != nullptr) {
        // 截图不依赖高级模式：简洁模式同样要能截。用户在小工具窗口里点一下就能存图，
        // 不必先切到高级模式再切回来。
        m_screenshotButton->setVisible(true);
    }
    if (menuBar() != nullptr) {
        menuBar()->setVisible(advanced);
    }

    // 打开文件夹是"保存目录"的入口，跟有没有成品无关：没有成品也应该能先看看文件放哪。
    // 简洁模式用图标按钮（文字会撑爆 480 宽的小工具），高级模式显示文字。
    const bool hasOutput = !m_lastOutput.isEmpty();
    if (m_openFolderButton != nullptr) {
        m_openFolderButton->setVisible(true);
        m_openFolderButton->setText(tr("打开文件夹"));
        m_openFolderButton->setToolTip(tr("打开文件保存目录"));
        m_openFolderButton->setAccessibleName(tr("打开文件夹"));
    }
    if (m_resultLabel != nullptr) {
        m_resultLabel->setVisible(advanced && hasOutput);
    }

    if (!advanced && m_previewRefreshTimer != nullptr) {
        m_previewRefreshTimer->stop();
    }
    if (advanced) {
        if (m_previewHasImage) {
            updatePreviewPixmap();
        } else {
            schedulePreviewRefresh();
        }
    }

    // 简洁模式内容少，窗口跟着收紧；高级模式再展开。只在模式真的切换时改尺寸，
    // 否则"打开设置并确定"会把用户手动调过的窗口大小重置。
    if (modeChanged) {
        if (advanced) {
            resize(qMax(width(), 1000), qMax(height(), 800));
            if (m_contentSplitter != nullptr) {
                m_contentSplitter->setSizes({600, 380});
            }
        } else {
            resize(480, 360);
        }
    }
}

void WpsRecMainWindow::enterRecordingWindowState()
{
    // 悬浮条先出来：它起不来时不能把窗口藏掉，否则用户既看不到画面也点不到"停止"。
    // 显示之前先按录制区域摆好，避免它落在上次拖动的位置。
    if (m_floatingBar != nullptr) {
        placeFloatingBarInTarget();
        m_floatingBar->show();
        // 实验开关：把悬浮条放到更高的 window band，压过任务栏。接口失败时保持普通置顶，
        // 位置仍由上面的工作区避让保证可见。
        applyWindowBand(m_floatingBar, m_floatingBarHighBand);
    }
    // 即使下面因为窗口本就不可见而提前返回，也记成"已进入"：调用方（beginRecording）
    // 据此不再重复摆悬浮条。
    m_recordingWindowStateEntered = true;
    if (!isVisible()) {
        // 测试/无窗口场景：只维护悬浮条，不动窗口显隐。
        return;
    }

    switch (m_minimizeMode) {
    case WpsRecMinimizeMode::None: {
        // 留在屏幕上，但排除出捕获：否则录制画面里会有一个自己的窗口。
        const HWND handle = reinterpret_cast<HWND>(winId());
        m_excludedFromCapture = handle != nullptr
            && SetWindowDisplayAffinity(handle, WDA_EXCLUDEFROMCAPTURE) != FALSE;
        break;
    }
    case WpsRecMinimizeMode::Taskbar:
        showMinimized();
        break;
    case WpsRecMinimizeMode::Tray:
        m_hiddenByRecording = true;
        hide();
        break;
    }
}

void WpsRecMainWindow::restoreWindowAfterRecording()
{
    if (m_excludedFromCapture) {
        const HWND handle = reinterpret_cast<HWND>(winId());
        if (handle != nullptr) {
            (void)SetWindowDisplayAffinity(handle, WDA_NONE);
        }
        m_excludedFromCapture = false;
    }

    const bool wasHidden = m_hiddenByRecording;
    m_hiddenByRecording = false;
    m_recordingWindowStateEntered = false;
    if (wasHidden || isMinimized()) {
        restoreWindow();
    }
}

void WpsRecMainWindow::bringWindowBackForSaving()
{
    // 窗口在录制开始时可能被藏起来或最小化了（见 enterRecordingWindowState）。
    // 先补一次"排除出捕获"：采集线程此刻还在退出的路上，刚显示出来的窗口会被抓进最后几帧。
    // Tray/Taskbar 模式录制时窗口本来是藏着的，靠"看不见"躲开采集；一旦提前显示就得靠 WDA。
    // 清理留给 restoreWindowAfterRecording()——那时采集线程已经 join，窗口再被录到也无所谓。
    if (!m_excludedFromCapture) {
        const HWND handle = reinterpret_cast<HWND>(winId());
        m_excludedFromCapture = handle != nullptr
            && SetWindowDisplayAffinity(handle, WDA_EXCLUDEFROMCAPTURE) != FALSE;
    }

    const bool wasHidden = m_hiddenByRecording;
    m_hiddenByRecording = false;
    if (wasHidden || isMinimized()) {
        restoreWindow();
    } else if (isVisible()) {
        // 一直留在屏幕上（最小化方式为"不处理"）时也提到前台：否则"正在保存"可能被
        // 别的窗口盖着，用户只看到悬浮条消失，以为程序卡住了。
        raise();
        activateWindow();
    }
}

QRect WpsRecMainWindow::countdownTargetRect() const
{
    const QVector<WpsRecScreenMap> maps = screenMaps();
    if (m_captureMode == CaptureMode::Window && !m_windowId.isEmpty()) {
        const HWND window = reinterpret_cast<HWND>(
            static_cast<std::uintptr_t>(m_windowId.toULongLong()));
        RECT client{};
        POINT origin{};
        if (window != nullptr && GetClientRect(window, &client) != FALSE
            && ClientToScreen(window, &origin) != FALSE) {
            // 窗口录制抓的是客户区；倒计时叠层与悬浮条也必须对准客户区，否则会偏到
            // 标题栏/边框上，看起来像"没跟着窗口走"。
            const QRect physical(origin.x, origin.y, client.right - client.left,
                                 client.bottom - client.top);
            const QRect logical = physicalToLogical(physical, maps);
            if (!logical.isEmpty()) {
                return logical;
            }
        }
        // 客户区读不到（窗口正在销毁等）再退回整窗，至少还有个大致位置。
        RECT rect{};
        if (window != nullptr && GetWindowRect(window, &rect) != FALSE) {
            const QRect logical = physicalToLogical(
                QRect(rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top), maps);
            if (!logical.isEmpty()) {
                return logical;
            }
        }
    } else if (m_captureMode == CaptureMode::Region && !m_region.isEmpty()) {
        const QRect logical = physicalToLogical(m_region, maps);
        if (!logical.isEmpty()) {
            return logical;
        }
    } else {
        const QString target = m_targetCombo->currentData().toString();
        const QString prefix = QStringLiteral("monitor:");
        if (target.startsWith(prefix)) {
            bool ok = false;
            const int index = target.mid(prefix.size()).toInt(&ok);
            const QList<QScreen*> screens = QGuiApplication::screens();
            if (ok && index >= 0 && index < screens.size()) {
                return screens[index]->geometry();
            }
        }
        if (QScreen* screen = QGuiApplication::screenAt(QCursor::pos())) {
            return screen->geometry();
        }
    }
    return {};
}

void WpsRecMainWindow::openSettings()
{
    WpsRecSettingsDialog dialog(m_runtime, collectSettings(), this);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    const WpsRecRecordingSettings edited = dialog.settings();
    applySettings(edited);
    // applySettings 不重建设备列表（构造时设备还没枚举完）；设置窗口里改的音频设备要单独选回去。
    if (edited.audioMode != WpsRecAudioMode::None) {
        refreshAudioDeviceList(edited.audioDeviceId);
    }
    updateResolutionHint();
    if (!persistSettings()) {
        showSaveFailure(tr("设置未能保存"));
    } else {
        setHint(tr("设置已保存"));
    }
}

void WpsRecMainWindow::showRecordingList()
{
    if (m_playerPage == nullptr) {
        m_playerPage = new WpsRecPlayerPage(this);
    }
    // 列表就在播放器左侧：打开它不会开始播放，点列表项也不会把列表关掉。
    m_playerPage->setRecordingsDirectory(outputDirectory());
    // 这一页同时是剪辑页：从「录制历史」进去也得能剪，否则同一条链路会有两种能力。
    m_playerPage->setPostProcessFactory(m_runtime.postProcess.get());
    m_playerPage->showRecordingList();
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
    // 走到这里说明控制器已经 join 了保存线程、放掉了录制锁，下一次录制真的能开始了。
    m_teardownPending = false;
    m_paused = false;
    if (m_frameTap != nullptr) {
        m_frameTap->clear();
    }
    stopCameraOverlay();
    toggleAnnotation(false);
    if (m_countdownOverlay != nullptr) {
        m_countdownOverlay->finish();
    }
    // 钩子跟录制同生共死：不收的话，停止之后每次点击还会往热点表里写，
    // 下一次开录前那几帧就会带上"上次的点击"。detach 幂等，重复调没有副作用。
    if (m_clickHook != nullptr) {
        m_clickHook->detach();
    }

    if (m_floatingBar != nullptr) {
        m_floatingBar->hide();
    }
    restoreWindowAfterRecording();

    m_lastOutput = outputPath;
    m_resultLabel->setText(tr("已保存：%1").arg(QDir::toNativeSeparators(outputPath)));
    // 简洁模式不显示成品路径；回放走「录制历史」。
    m_resultLabel->setVisible(m_advancedMode);

    // 保存期间那一行写的是"正在保存录制，请稍候…"，现在结束了得把它换回最后一组统计，
    // 否则用户会看到一句永远停在"请稍候"的提示。
    if (!m_lastMetricsText.isEmpty()) {
        setMetricsText(m_lastMetricsText);
    }
    applyState(port::WpsRecSessionState::Completed);

    // 录完就地弹出剪辑页：刚录的素材最想做的第一件事几乎总是掐掉开头等命中和结尾那句
    // "谢谢"，让人再去翻「录制历史」是多绕一步。失败/取消路径上 outputPath 为空，这里
    // 直接不弹。`exists()` 那半句同样必要：`openFile()` 对不存在的路径会弹一个模态框，
    // 而"路径在手但文件还没落盘"的会话（以及测试里的假会话）走到这里会因此卡住整窗。
    if (!outputPath.isEmpty() && QFileInfo::exists(outputPath)) {
        if (m_playerPage == nullptr) {
            m_playerPage = new WpsRecPlayerPage(this);
        }
        // 复用同一个页面对象：它在窗口选择器里已经被登记为"不录"的窗口（
        // selectWindow() 里按 isVisible() 过滤），所以自动弹出也照样不会把自己录进画面。
        m_playerPage->setRecordingsDirectory(outputDirectory());
        m_playerPage->setPostProcessFactory(m_runtime.postProcess.get());
        m_playerPage->openFile(outputPath);
        m_playerPage->showEditPanel();
    }
}

void WpsRecMainWindow::onFailed(const QString& message)
{
    // 失败之后控制器也已保存完毕（可能没有保存线程），按钮同样要放开。
    m_teardownPending = false;
    m_paused = false;
    if (m_frameTap != nullptr) {
        m_frameTap->clear();
    }
    stopCameraOverlay();
    toggleAnnotation(false);
    if (m_countdownOverlay != nullptr) {
        m_countdownOverlay->finish();
    }
    if (m_clickHook != nullptr) {
        m_clickHook->detach();
    }

    if (m_floatingBar != nullptr) {
        m_floatingBar->hide();
    }
    restoreWindowAfterRecording();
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
    case port::WpsRecSessionState::Finalizing: m_stateText->setText(tr("正在保存…")); break;
    case port::WpsRecSessionState::Completed: m_stateText->setText(tr("已完成")); break;
    case port::WpsRecSessionState::Failed: m_stateText->setText(tr("失败")); break;
    }

    m_stateDot->setStyleSheet(
        QStringLiteral("background:%1;border-radius:7px;").arg(QString::fromUtf8(stateColor(state))));

    const bool busy = state == port::WpsRecSessionState::Preparing
                      || state == port::WpsRecSessionState::Recording
                      || state == port::WpsRecSessionState::Paused
                      || state == port::WpsRecSessionState::Finalizing;
    // 倒计时期间也要锁住目标与参数：它们决定这一轮到底录哪块区域。目标已经
    // 通过 applyState() 在倒计时开始时固定，之后不再轮询重算。
    const bool editable = !busy && !m_teardownPending && !m_countdownTimer.isActive();

    // `Completed` 只说明内核收完尾了，不代表控制器能接下一次录制：这条状态事件先于
    // `finished` 入队，此刻保存线程还没 join、录制锁还攥在控制器手里。这时放开"开始"，
    // 用户点下去只会撞出"上一次录制还在保存，请稍候"，紧接着又跳出一条"已保存"。
    // 所以能不能开始由 m_teardownPending 决定，只有 finished / failed 才把它清掉。
    //
    // 主按钮一钮两用：空闲时是"开始录制"，倒计时/录制/暂停/保存时是"停止"。
    // 暂停按钮只在录制/暂停时出现，空闲时不占位置。
    const bool countingDown = m_countdownTimer.isActive();
    const bool stopMode = countingDown || state == port::WpsRecSessionState::Preparing
                          || state == port::WpsRecSessionState::Recording
                          || state == port::WpsRecSessionState::Paused
                          || state == port::WpsRecSessionState::Finalizing;
    const bool canPause = state == port::WpsRecSessionState::Recording
                          || state == port::WpsRecSessionState::Paused;
    setPrimaryStopMode(stopMode);
    if (countingDown) {
        m_startButton->setEnabled(true);
    } else if (stopMode) {
        // 保存/准备阶段不再接受第二次停止；真正在录或暂停时主按钮负责停止。
        m_startButton->setEnabled(state == port::WpsRecSessionState::Recording
                                  || state == port::WpsRecSessionState::Paused);
    } else {
        m_startButton->setEnabled(editable);
    }
    m_pauseButton->setVisible(canPause);
    m_pauseButton->setEnabled(canPause);
    const bool paused = state == port::WpsRecSessionState::Paused;
    m_pauseButton->setText(paused ? tr("继续") : tr("暂停"));
    m_pauseButton->setIcon(icon(paused ? WpsRecIcon::Play : WpsRecIcon::Pause));

    // 录制期间参数与目标都锁住：它们只在 create() 时被读一次，改了也不会生效，
    // 让它可编辑只会让人以为"改了就能用"。
    for (QWidget* widget :
         {static_cast<QWidget*>(m_directoryEdit), static_cast<QWidget*>(m_browseButton),
          static_cast<QWidget*>(m_targetCombo),
          static_cast<QWidget*>(m_refreshTargetsButton), static_cast<QWidget*>(m_fpsCombo),
          static_cast<QWidget*>(m_qualityCombo), static_cast<QWidget*>(m_audioModeCombo),
          static_cast<QWidget*>(m_cursorCheck), static_cast<QWidget*>(m_countdownCombo),
          static_cast<QWidget*>(m_containerCombo), static_cast<QWidget*>(m_templateEdit),
          static_cast<QWidget*>(m_previewButton), static_cast<QWidget*>(m_resolutionRow),
          static_cast<QWidget*>(m_settingsButton), static_cast<QWidget*>(m_modeButton)}) {
        widget->setEnabled(editable);
    }
    // "选择"按钮的可用性由录制模式决定（整屏禁用），不能跟其它控件一起统一放开；
    // 录制/保存期间再加一层总闸。
    updateTargetModeUi();
    if (!editable) {
        m_selectButton->setEnabled(false);
    }
    m_bitrateSpin->setEnabled(editable && m_qualityCombo->currentIndex() == g_customQualityLevel);
    m_volumeSlider->setEnabled(editable);
    m_audioDeviceCombo->setEnabled(
        editable && static_cast<WpsRecAudioMode>(m_audioModeCombo->currentData().toInt())
                        != WpsRecAudioMode::None);
    m_audioDevice2Combo->setEnabled(
        editable && static_cast<WpsRecAudioMode>(m_audioModeCombo->currentData().toInt())
                        == WpsRecAudioMode::Mix);
    // 录制中不让人打开录制历史/播放器：播放器窗口本身会出现在录制画面里。
    m_recordingListButton->setEnabled(editable);

    // 截图随时可点：它走的是独立的抓帧路径，不占录制锁。只有保存那一小段关掉，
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
    QString base;
    if (m_captureMode == CaptureMode::Window) {
        if (m_windowId.isEmpty()) {
            base = tr("窗口（未选择）");
        } else {
            const QString title = QString::fromStdString(
                windowTitleOf(reinterpret_cast<void*>(static_cast<std::uintptr_t>(
                    m_windowId.toULongLong()))));
            base = title.isEmpty() ? tr("窗口（已失效，点击「选择」重新选择）")
                                   : tr("窗口 %1").arg(title);
        }
    } else if (m_captureMode == CaptureMode::Region) {
        base = m_region.isEmpty() ? tr("区域（未框选）")
                                  : tr("区域 %1 × %2").arg(m_region.width()).arg(m_region.height());
    } else {
        const QString id = m_targetCombo->currentData().toString();
        for (const port::WpsRecDeviceInfo& device : m_videoDevices) {
            if (QString::fromStdString(device.id) == id) {
                base = tr("整屏 %1 × %2").arg(device.width).arg(device.height);
                break;
            }
        }
        if (base.isEmpty()) {
            base = tr("跟随所选显示器");
        }
    }

    // 输出分辨率与采集尺寸分开写：用户选 1920×1080 时，采集仍是整屏/区域，
    // 只是会话层会插一个缩放处理器。把两者混成一句话最容易让人以为"采集变小了"。
    const int outWidth = m_resolutionRow != nullptr ? m_resolutionRow->resolutionWidth() : 0;
    const int outHeight = m_resolutionRow != nullptr ? m_resolutionRow->resolutionHeight() : 0;
    if (outWidth > 0 && outHeight > 0) {
        base = tr("%1 → 输出 %2 × %3").arg(base).arg(outWidth).arg(outHeight);
    } else {
        base = tr("%1（原始输出）").arg(base);
    }
    m_resolutionLabel->setText(base);
    m_resolutionLabel->setToolTip(base);
}

WpsRecRecordingSettings WpsRecMainWindow::collectSettings() const
{
    WpsRecRecordingSettings settings;

    // 录制模式三选一：整屏（当前显示器）/ 区域 / 窗口。只有当前模式那一项进配置，
    // 另外两项清空——配置文件里不能同时出现 windowId 和 regionEnabled。
    const bool windowMode = m_captureMode == CaptureMode::Window;
    const bool regionMode = m_captureMode == CaptureMode::Region;
    settings.windowId = windowMode ? m_windowId : QString();
    settings.regionEnabled = regionMode && !m_region.isEmpty();
    settings.region = settings.regionEnabled ? m_region : QRect();
    settings.videoDeviceId = (windowMode || regionMode)
                                 ? QString()
                                 : m_targetCombo->currentData().toString();

    settings.frameRate = m_fpsCombo->currentData().toInt();
    settings.resolutionWidth = m_resolutionRow->resolutionWidth();
    settings.resolutionHeight = m_resolutionRow->resolutionHeight();
    settings.quality = m_qualityCombo->currentData().toInt(); // 项数据就是 CRF，见 buildUi()
    settings.bitrateKbps = m_bitrateSpin->value();
    settings.queueMemoryLimitMb = m_queueMemoryLimitMb;
    settings.drawCursor = m_cursorCheck->isChecked();
    settings.captureBackend = static_cast<config::WpsRecCaptureBackend>(
        m_backendCombo->currentData().toInt());
    settings.encoderPreference = static_cast<port::WpsRecEncoderPreference>(
        m_encoderCombo->currentData().toInt());
    settings.clickHighlight = m_clickHighlightCheck->isChecked();
    settings.clickHighlightRadius = m_clickRadiusSpin->value();
    settings.clickHighlightDurationMs = m_clickDurationSpin->value();
    settings.clickHighlightColor = m_clickColor;
    settings.clickHighlightShadowColor = m_clickShadowColor;

    settings.audioMode = static_cast<WpsRecAudioMode>(m_audioModeCombo->currentData().toInt());
    settings.audioDeviceId = m_audioDeviceCombo->currentData().toString();
    settings.audioDeviceId2 = m_audioDevice2Combo->currentData().toString();
    settings.volume = m_volumeSlider->value() / 100.0;

    settings.directory = outputDirectory();
    settings.nameTemplate = m_templateEdit->text();
    settings.container = m_containerCombo->currentData().toString();
    settings.countdownSeconds = m_countdownCombo->currentData().toInt();
    settings.countdownBackground = m_countdownBackground;
    settings.minimizeMode = m_minimizeMode;
    settings.advancedMode = m_advancedMode;
    settings.floatingBarHighBand = m_floatingBarHighBand;
    settings.cameraEnabled = m_cameraEnabled;
    settings.cameraDeviceId = m_cameraDeviceId;
    settings.cameraCorner = m_cameraOptions.corner;
    settings.cameraScale = m_cameraOptions.scale;
    settings.cameraPreview = m_cameraPreview;
    settings.cameraClickThrough = m_cameraClickThrough;
    settings.cameraHasRect = m_cameraOptions.hasCustomRect;
    settings.cameraRectX = m_cameraOptions.rectX;
    settings.cameraRectY = m_cameraOptions.rectY;
    settings.cameraRectWidth = m_cameraOptions.rectWidth;
    settings.cameraMargin = m_cameraMargin;
    settings.cameraMirror = m_cameraOptions.mirror;

    return settings;
}

config::WpsRecRecordingConfig WpsRecMainWindow::makeConfig() const
{
    config::WpsRecRecordingConfig config = collectSettings().toConfig();
    if (m_processorChain == nullptr) {
        // 处理器链在 prepare 之前建一次：倒计时期间用户就能打开标注，等 start 再建
        // 就晚了——会话在 prepare 时已经把 overlay 收下了。
        std::vector<std::shared_ptr<port::IWpsRecVideoProcessor>> processors;
        if (m_cameraEnabled && m_camera != nullptr) {
            processors.push_back(m_camera);
        }
        if (m_annotation != nullptr) {
            // 即使此刻没开标注也挂上：录制中随时可以点“标”，链里没有它就画不进画面。
            processors.push_back(m_annotation);
        }
        // 截帧取样点总是放在最后：它记下的是最终送编码的那一帧，截图与成片才一致。
        if (m_frameTap == nullptr) {
            m_frameTap = std::make_shared<WpsRecFrameTap>();
        }
        processors.push_back(m_frameTap);
        m_processorChain = std::make_shared<WpsRecVideoProcessorChain>(std::move(processors));
    }
    if (m_processorChain != nullptr) {
        config.videoOverlay = m_processorChain;
    }
    return config;
}

config::WpsRecVideoTrackConfig WpsRecMainWindow::currentVideoTrack() const
{
    // 复用同一张映射表：预览/截图与录制看到的必须是同一个目标，否则"预览里是对的、
    // 录出来是另一块屏"这种问题根本查不出来。
    return collectSettings().toConfig().video;
}

void WpsRecMainWindow::closeEvent(QCloseEvent* event)
{
    // 准备在后台线程进行，此时拆窗口会让工作线程访问已销毁的控制器；先拒绝关闭。
    if (m_prepareInFlight) {
        setHint(tr("正在准备编码器，请稍候再关闭。"));
        event->ignore();
        return;
    }
    // 倒计时还没结束就关窗：直接取消，不要留下一个还在跑的定时器。
    if (m_countdownTimer.isActive()) {
        m_countdownTimer.stop();
        m_countdownClock.invalidate();
    }
    stopCountdownWindowWatch();
    if (m_countdownOverlay != nullptr) {
        m_countdownOverlay->finish();
    }
    // 关窗时无论录制有没有正常收尾，摄像头句柄都要放掉：Qt Multimedia 的后端
    // 是进程级的，不 stop 会让下一次启动枚举到一个被自己占着的设备。
    stopCameraOverlay();
    toggleAnnotation(false);

    // 已经确认过停止（点过"停止"，或录制刚失败）就不再问一遍：这一问的措辞是
    // "当前正在录制，停止并退出？"，可用户此刻看到的是"正在保存…"。
    // 判据只能是 m_teardownPending：内核在保存期间的状态是 Finalizing，isBusy() 照样为真。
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
                             tr("本次参数未能写入配置文件：%1\n"
                                "下次启动将恢复为上一次保存的配置。")
                                 .arg(m_settingsStore.lastError()));
    }

    // 同步保存：关窗之后没有 UI 线程的活可干了，宁可多等一会儿也要把文件写完。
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
