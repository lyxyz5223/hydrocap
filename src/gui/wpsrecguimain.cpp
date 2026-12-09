/**
 * @file wpsrecguimain.cpp
 * @brief GUI 入口：窗口单实例 → 装配后端 → 收拾上次的残局 → 开窗。
 *
 * 这里不拼任何录制流程。窗口拿到的只有一个"能造会话"的工厂；
 * 采集、编码、封装、保存全在实现层，与 CLI 用的是同一套。
 *
 * 两把锁分工明确（见 ipc/wpsreclisessionlock.h）：
 *   * `Local\wpsrecorder.gui`     —— 本进程从启动持有到退出，只挡第二个窗口；
 *   * `Local\wpsrecorder.session` —— 录制独占，由 `WpsRecSessionController` 在 start/stop
 *     之间持有。入口只在"启动时把残留 .part 补写完整"这一小段借用一下。
 */

#include "gui/wpsrecicons.h"
#include "gui/wpsrecmainwindow.h"
#include "gui/wpsrecsettingsstore.h"
#include "ipc/wpsreclirecovery.h"
#include "ipc/wpsreclisessionlock.h"
#include "runtime/wpsrecruntime.h"

#include <QApplication>
#include <QDir>
#include <QMessageBox>
#include <QObject>

#include <filesystem>
#include <utility>

namespace {

/**
 * @brief 启动时把上次留下的 `.part` 补写完整，并把结果告诉用户。
 * @param[in] directory 输出目录。
 * @param[in] muxers    封装器工厂。
 * @note 策略固定 `Keep`：程序无法判断"两份同名文件"里哪份是用户要的，冲突只报告、
 *       不动任何文件。要处理冲突得显式跑 `wpsrecorder_cli --recover <策略>`。
 * @note 调用方必须已经拿着录制锁：没有它，这里可能把"另一进程正在写的那份 `.part`"
 *       当成残骸挪走。
 */
void recoverLeftovers(const QString& directory, wpsrec::port::IWpsRecMuxerFactory& muxers)
{
    const wpsrec::ipc::WpsRecRecoveryReport report = wpsrec::ipc::recoverStaleParts(
        std::filesystem::path(directory.toStdWString()), muxers,
        wpsrec::ipc::WpsRecRecoveryPolicy::Keep, nullptr);

    if (report.recovered == 0 && report.conflicts == 0 && report.failed == 0) {
        return;
    }

    QString text = QObject::tr("检测到上次录制未正常结束：\n\n已修复 %1 个\n"
                               "与已有文件冲突、两份都保留 %2 个\n修复失败 %3 个")
                       .arg(report.recovered)
                       .arg(report.conflicts)
                       .arg(report.failed);
    if (report.conflicts > 0) {
        // 这条命令能跑，正是因为本窗口空闲时不再占着录制锁。
        // 目录必须带上：`--recover` 的 `--dir` 默认是当前工作目录，写漏了用户敲的就是
        // 另一个目录，只会看到 recovered=0，那些 .part 还留在默认输出目录里。
        text += QObject::tr("\n\n冲突项可通过命令行处理，例如：\n%1")
                    .arg(wpsrec::gui::recoveryCommandHint(directory));
    }
    QMessageBox::information(nullptr, QObject::tr("wpsrecorder"), text);
}

/**
 * @brief 启动时的残留检查：拿不到录制锁就跳过。
 * @param[in] directory 输出目录。
 * @param[in] muxers    封装器工厂。
 */
void recoverIfIdle(const QString& directory, wpsrec::port::IWpsRecMuxerFactory& muxers)
{
    wpsrec::ipc::WpsRecSessionLock lock;
    switch (lock.acquire()) {
    case wpsrec::ipc::WpsRecSessionLock::Outcome::Acquired:
        recoverLeftovers(directory, muxers);
        break;
    case wpsrec::ipc::WpsRecSessionLock::Outcome::Busy:
        // 有别的录制在跑（多半是 `wpsrecorder_cli --start`）。此刻扫 `.part` 只会
        // 把它正在写的那份当残骸，什么也不做才是对的。
        break;
    case wpsrec::ipc::WpsRecSessionLock::Outcome::Failed:
        QMessageBox::warning(nullptr, QObject::tr("wpsrecorder"),
                             QObject::tr("无法确认是否已有录制在运行（错误码 %1），"
                                         "已跳过上次残留文件的检查。")
                                 .arg(static_cast<int>(lock.lastError())));
        break;
    }
}

} // namespace

int main(int argc, char* argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("wpsrecorder"));
    // 不设 applicationDisplayName：Qt 在 Windows 上会把它缀到每个顶层窗口标题后面，
    // 窗口标题本身已经写着 wpsrecorder，结果就是"wpsrecorder — 屏幕录制 - wpsrecorder"。
    QApplication::setOrganizationName(QStringLiteral("wpsrec"));
    // 程序图标：设成"应用程序级"的那一份，所有顶层窗口（主窗口、悬浮条、标注层、
    // 倒计时叠层、对话框）自动继承，不必一个个 setWindowIcon。
    // 与 exe 里的图标资源是同一张图（assets/wpsrecappicon.*，同一个脚本生成）。
    QApplication::setWindowIcon(wpsrec::gui::appIcon());

    // 输入类控件统一给足高度与内边距：默认尺寸在高 DPI 下连一行中文都显示不全，
    // 用户根本没法确认自己填了什么。下拉弹层再单独放宽，长设备名/长容器名才能看全。
    app.setStyleSheet(QStringLiteral(
        "QLineEdit, QComboBox, QSpinBox, QDoubleSpinBox { min-height: 28px; }"
        "QLineEdit { padding: 2px 6px; }"
        "QComboBox { min-width: 120px; padding: 1px 6px; }"
        "QComboBox QAbstractItemView { min-width: 280px; }"
        // 不要在 QSpinBox 上设 padding：样式表会重算子控件矩形，编辑框会盖住上下箭头，
        // 点击箭头落进输入框，表现为"点加号没反应、点减号位置乱跳"。
        "QSpinBox, QDoubleSpinBox { min-width: 96px; }"
        "QPushButton { min-height: 28px; }"));

    // 窗口单实例。它和"录制独占"是两件事：这里只回答"是不是已经开了一个窗口"。
    wpsrec::ipc::WpsRecSessionLock windowLock;
    switch (windowLock.acquire(wpsrec::ipc::kGuiMutexName)) {
    case wpsrec::ipc::WpsRecSessionLock::Outcome::Acquired:
        break;
    case wpsrec::ipc::WpsRecSessionLock::Outcome::Busy:
        QMessageBox::information(nullptr, QObject::tr("wpsrecorder"),
                                 QObject::tr("wpsrecorder 已在运行。\n"
                                             "请切换到已运行的窗口。"));
        return 0;
    case wpsrec::ipc::WpsRecSessionLock::Outcome::Failed:
        // 建不出互斥体和"已经有一个窗口"是两回事，提示必须分开。
        QMessageBox::critical(nullptr, QObject::tr("wpsrecorder"),
                              QObject::tr("无法建立单实例锁（错误码 %1）。")
                                  .arg(static_cast<int>(windowLock.lastError())));
        return 1;
    }

    // 点击高亮：一张表，两个使用者。
    //   * 窗口的鼠标钩子往里写（钩子必须装在 UI 线程上，那条线程有消息循环）；
    //   * 采集源从里读（渲染光圈）。
    // 所以表的生命周期要在两者之外——入口里建、入口里活到事件循环结束，中间只借引用。
    // 建立顺序：先有表 → 再造 runtime 时把指针交给采集工厂 → 最后把引用交给窗口。
    // 漏掉中间那一步的话，钩子写得再对，采集源读的还是它自己那张空表，光圈一个都画不出来。
    wpsrec::capture::WpsRecClickHotspot clickHotspot;
    wpsrec::capture::WpsRecClickHighlightHooks clickHooks;
    clickHooks.hotspot = &clickHotspot;

    auto created = wpsrec::runtime::createRuntime(std::move(clickHooks));
    if (!created.ok()) {
        QMessageBox::critical(nullptr, QObject::tr("wpsrecorder"),
                              QObject::tr("初始化录制后端失败：%1")
                                  .arg(QString::fromUtf8(created.status().message().data(),
                                                         int(created.status().message().size()))));
        return 1;
    }
    auto runtime = std::move(created).value();

    // 启动时的残留扫描必须扫"参数面板里那个目录"，不是默认目录：用户上次可能已经改到
    // 另一块盘。两者不一致时，默认目录扫出 0 个、真正留残骸的目录一次都没被看过。
    // 只读一次：这里要用 `directory` 扫残留，窗口要用同一份值回填面板。读两遍不只是多一次
    // IO，万一两遍之间别人改过文件，扫描的目录和面板上显示的目录就会不是同一个。
    wpsrec::gui::WpsRecSettingsStore settingsStore;
    wpsrec::gui::WpsRecLoadedSettings loaded;
    loaded.settings = settingsStore.load();
    loaded.error = settingsStore.lastError();
    const QString directory = loaded.settings.directory;
    const bool directoryReady = QDir().mkpath(directory) || QDir(directory).exists();
    if (!directoryReady) {
        // 不装作没事：扫描一个不存在的目录恒为 0，用户要等到点"开始"才知道写不进去。
        QMessageBox::warning(nullptr, QObject::tr("wpsrecorder"),
                             QObject::tr("无法创建保存目录：%1\n"
                                         "请在窗口中选择可写目录。")
                                 .arg(QDir::toNativeSeparators(directory)));
    } else {
        recoverIfIdle(directory, *runtime->muxers);
    }

    wpsrec::gui::WpsRecMainWindow window(*runtime, settingsStore, loaded, clickHotspot);
    window.show();

    return QApplication::exec();
}
