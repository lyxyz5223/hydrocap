#include "gui/wpsrecmainwindow.h"

#include "gui/wpsrecsessioncontroller.h"
#include "runtime/wpsrecruntime.h"

#include <QCloseEvent>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QStandardPaths>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>

#include <filesystem>

namespace wpsrec::gui {
namespace {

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

} // namespace

QString defaultOutputDirectory()
{
    QString base = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    if (base.isEmpty()) {
        base = QDir::homePath();
    }
    return QDir(base).filePath(QStringLiteral("wpsrecorder"));
}

QString recoveryCommandHint(const QString& directory)
{
    // 路径加引号：Windows 下的视频库路径可能带空格，这条命令要能直接复制粘贴。
    return QStringLiteral("wpsrecorder_cli --recover --rename --dir \"%1\"")
        .arg(QDir::toNativeSeparators(directory));
}

WpsRecMainWindow::WpsRecMainWindow(runtime::WpsRecRuntime& runtime, QWidget* parent)
    : QMainWindow(parent)
{
    m_controller = new WpsRecSessionController(runtime, this);
    buildUi();
    connectSignals();

    m_directoryEdit->setText(QDir::toNativeSeparators(defaultOutputDirectory()));
    applyState(port::WpsRecSessionState::Idle);
}

WpsRecMainWindow::~WpsRecMainWindow() = default;

void WpsRecMainWindow::buildUi()
{
    setWindowTitle(tr("wpsrecorder — 屏幕录制"));
    setMinimumSize(620, 320);

    // 每个控件都挂一个 objectName：窗口层测试靠 findChild<T>(name) 定位它们
    // （成员是私有的，测试不该为此把界面结构暴露到头文件里），同时也是以后挂
    // QSS、写 UI 自动化脚本的锚点。名字用 camelCase，与成员名对应。
    auto* central = new QWidget(this);
    auto* root = new QVBoxLayout(central);
    root->setContentsMargins(24, 20, 24, 20);
    root->setSpacing(16);

    // ── 输出目录 ──────────────────────────────────────────────
    auto* directoryRow = new QHBoxLayout();
    auto* directoryLabel = new QLabel(tr("保存到"), central);
    m_directoryEdit = new QLineEdit(central);
    m_directoryEdit->setObjectName(QStringLiteral("directoryEdit"));
    m_directoryEdit->setPlaceholderText(tr("录制文件的存放目录"));
    m_browseButton = new QPushButton(tr("浏览…"), central);
    m_browseButton->setObjectName(QStringLiteral("browseButton"));
    directoryRow->addWidget(directoryLabel);
    directoryRow->addWidget(m_directoryEdit, 1);
    directoryRow->addWidget(m_browseButton);
    root->addLayout(directoryRow);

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
    elapsedFont.setPointSize(30);
    elapsedFont.setBold(true);
    m_elapsedLabel->setFont(elapsedFont);

    statusRow->addWidget(m_stateDot);
    statusRow->addWidget(m_stateText);
    statusRow->addStretch(1);
    statusRow->addWidget(m_elapsedLabel);
    root->addLayout(statusRow);

    m_metricsLabel = new QLabel(central);
    m_metricsLabel->setObjectName(QStringLiteral("metricsLabel"));
    m_metricsLabel->setText(tr("帧 0 · 丢帧 0 · 0.0 MB · 0.0 fps"));
    root->addWidget(m_metricsLabel);

    root->addStretch(1);

    // ── 按钮行 ────────────────────────────────────────────────
    auto* buttonRow = new QHBoxLayout();
    m_startButton = new QPushButton(tr("开始录制"), central);
    m_startButton->setObjectName(QStringLiteral("startButton"));
    m_startButton->setMinimumHeight(38);
    m_startButton->setDefault(true);
    m_stopButton = new QPushButton(tr("停止"), central);
    m_stopButton->setObjectName(QStringLiteral("stopButton"));
    m_stopButton->setMinimumHeight(38);
    m_openFolderButton = new QPushButton(tr("打开文件夹"), central);
    m_openFolderButton->setObjectName(QStringLiteral("openFolderButton"));
    m_openFolderButton->setMinimumHeight(38);

    buttonRow->addWidget(m_startButton, 1);
    buttonRow->addWidget(m_stopButton, 1);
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
}

void WpsRecMainWindow::connectSignals()
{
    connect(m_startButton, &QPushButton::clicked, this, &WpsRecMainWindow::startRecording);
    connect(m_stopButton, &QPushButton::clicked, this, &WpsRecMainWindow::stopRecording);
    connect(m_browseButton, &QPushButton::clicked, this, &WpsRecMainWindow::browseForDirectory);
    connect(m_openFolderButton, &QPushButton::clicked, this, &WpsRecMainWindow::openOutputFolder);

    connect(m_controller, &WpsRecSessionController::stateChanged, this,
            &WpsRecMainWindow::onStateChanged);
    connect(m_controller, &WpsRecSessionController::elapsedChanged, this,
            &WpsRecMainWindow::onElapsed);
    connect(m_controller, &WpsRecSessionController::metricsChanged, this,
            &WpsRecMainWindow::onMetrics);
    connect(m_controller, &WpsRecSessionController::finished, this, &WpsRecMainWindow::onFinished);
    connect(m_controller, &WpsRecSessionController::failed, this, &WpsRecMainWindow::onFailed);
}

void WpsRecMainWindow::startRecording()
{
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
    m_metricsLabel->setText(m_lastMetricsText);
    m_resultLabel->hide();
    m_openFolderButton->hide();

    // 先把"正在准备…"画出来。下面这一次调用在同一个线程里同步开设备、协商编码器、
    // 建封装器；内核发的 Preparing 是排队事件，要等它返回才会被处理，不在这里先切一次，
    // 用户点完按钮看到的就是一动不动的"就绪"，然后直接跳到"正在录制"。
    // ExcludeUserInputEvents：这期间不接受第二次点击，避免重入。
    applyState(port::WpsRecSessionState::Preparing);
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);

    const QString error = m_controller->start(makeConfig());
    if (!error.isEmpty()) {
        // 控制器已经把这次 start 的排队回调作废，状态只能由这里复位。
        applyState(port::WpsRecSessionState::Idle);
        QMessageBox::warning(this, tr("无法开始录制"), error);
    }
}

void WpsRecMainWindow::stopRecording()
{
    // 从这一刻起，到 finished / failed 到达为止，都不能开始下一次录制：控制器要等收尾
    // 线程 join 完、录制锁放掉才接得住 start()。收尾快时 Completed 那条状态事件会先到，
    // 它只说明内核收完尾了，不代表控制器已经空闲——见 applyState() 里的说明。
    m_teardownPending = true;

    // 收尾在后台线程跑，界面立刻回到"正在收尾…"；按钮由状态回调重新启用。
    m_stopButton->setEnabled(false);
    m_metricsLabel->setText(tr("正在收尾，请稍候…"));
    m_controller->stop();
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
    if (m_lastOutput.isEmpty()) {
        return;
    }
    const QFileInfo info(m_lastOutput);
    QDesktopServices::openUrl(QUrl::fromLocalFile(info.absolutePath()));
}

void WpsRecMainWindow::onStateChanged(port::WpsRecSessionState state)
{
    if (state == port::WpsRecSessionState::Failed) {
        // 失败之后控制器还要在后台 teardown（join 采集线程、关编码器、abort 封装），
        // 录制锁到那时才放。与点"停止"一样，这段时间不许开始下一次，关窗也别再问一遍。
        m_teardownPending = true;
    }
    applyState(state);
}

void WpsRecMainWindow::onElapsed(qint64 milliseconds)
{
    m_elapsedLabel->setText(formatElapsed(milliseconds));
}

void WpsRecMainWindow::onMetrics(quint64 frames, quint64 droppedFrames, double fps, quint64 bytes)
{
    m_lastMetricsText = tr("帧 %1 · 丢帧 %2 · %3 · %4 fps")
                            .arg(frames)
                            .arg(droppedFrames)
                            .arg(formatBytes(bytes))
                            .arg(fps, 0, 'f', 1);
    m_metricsLabel->setText(m_lastMetricsText);
}

void WpsRecMainWindow::onFinished(const QString& outputPath)
{
    // 走到这里说明控制器已经 join 了收尾线程、放掉了录制锁，下一次录制真的能开始了。
    m_teardownPending = false;

    m_lastOutput = outputPath;
    m_resultLabel->setText(tr("已保存：%1").arg(QDir::toNativeSeparators(outputPath)));
    m_resultLabel->show();
    m_openFolderButton->show();

    // 收尾期间那一行写的是"正在收尾，请稍候…"，现在结束了得把它换回最后一组统计，
    // 否则用户会看到一句永远停在"请稍候"的提示。
    if (!m_lastMetricsText.isEmpty()) {
        m_metricsLabel->setText(m_lastMetricsText);
    }
    applyState(port::WpsRecSessionState::Completed);
}

void WpsRecMainWindow::onFailed(const QString& message)
{
    // 失败之后控制器也已收尾完毕（可能没有收尾线程），按钮同样要放开。
    m_teardownPending = false;

    m_metricsLabel->setText(tr("已停止（失败）"));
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

    // `Completed` 只说明内核收完尾了，不代表控制器能接下一次录制：这条状态事件先于
    // `finished` 入队，此刻收尾线程还没 join、录制锁还攥在控制器手里。这时放开"开始"，
    // 用户点下去只会撞出"上一次录制还没有收尾完成"，紧接着又跳出一条"已保存"。
    // 所以能不能开始由 m_teardownPending 决定，只有 finished / failed 才把它清掉。
    m_startButton->setEnabled(!busy && !m_teardownPending);
    m_stopButton->setEnabled(canStop);
    m_directoryEdit->setEnabled(!busy && !m_teardownPending);
    m_browseButton->setEnabled(!busy && !m_teardownPending);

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

QString WpsRecMainWindow::outputDirectory() const
{
    const QString text = m_directoryEdit->text().trimmed();
    return text.isEmpty() ? defaultOutputDirectory() : text;
}

config::WpsRecRecordingConfig WpsRecMainWindow::makeConfig() const
{
    config::WpsRecRecordingConfig config;

    // 视频：主显示器整屏、30 fps 上限。区域录制与分辨率下拉属于设计 §7.1 的参数面板，
    // 本轮（B4）不做——默认值必须与 docs/02 §7 的口径一致，不能静默改目标。
    config.video.enabled = true;
    config.video.deviceId.clear();
    config.video.regionEnabled = false;
    config.video.drawCursor = true;
    config.video.format.frameRate = media::WpsRecRational{30, 1};
    config.video.encoder.quality = 23;
    config.video.encoder.preset = "veryfast";
    config.video.encoder.zeroLatency = true;

    // 音频：B4 不含音源选择。会话对 audio.enabled 的口径是"不静默退化"，
    // 所以这里明确关掉，而不是留一个"看起来该有声"的默认。
    config.audio.enabled = false;

    config.output.directory = std::filesystem::path(outputDirectory().toStdWString());
    config.output.nameTemplate = "wpsrec_{date}_{time}";
    config.output.container = "mp4";
    config.output.fastStart = true;

    return config;
}

void WpsRecMainWindow::closeEvent(QCloseEvent* event)
{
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

    // 同步收尾：关窗之后没有 UI 线程的活可干了，宁可多等一会儿也要把文件写完。
    m_controller->shutdown();
    event->accept();
}

} // namespace wpsrec::gui
