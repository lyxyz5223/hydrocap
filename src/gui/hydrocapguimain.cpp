/**
 * @file hydrocapguimain.cpp
 * @brief GUI 入口：窗口单实例 → 装配后端 → 收拾上次的残局 → 开窗。
 *
 * 这里不拼任何录制流程。窗口拿到的只有一个"能造会话"的工厂；
 * 采集、编码、封装、保存全在实现层，与 CLI 用的是同一套。
 *
 * 两把锁分工明确（见 ipc/hydrocaplisessionlock.h）：
 *   * `Local\hydrocap.gui`     —— 本进程从启动持有到退出，只挡第二个窗口；
 *   * `Local\hydrocap.session` —— 录制独占，由 `HydrocapSessionController` 在 start/stop
 *     之间持有。入口只在"启动时把残留 .part 补写完整"这一小段借用一下。
 */

#include "gui/hydrocapcrashhandler.h"
#include "gui/hydrocapicons.h"
#include "gui/hydrocaplogging.h"
#include "gui/hydrocapmainwindow.h"
#include "gui/hydrocapsettingsstore.h"
#include "ipc/hydrocaplirecovery.h"
#include "ipc/hydrocaplisessionlock.h"
#include "runtime/hydrocapruntime.h"

#include <QApplication>
#include <QDir>
#include "hydrocaperrornotice.h"
#include <QMessageBox>
#include <QObject>
#include <QPalette>

#include <filesystem>
#include <utility>

namespace {

struct StartupNotice {
    bool present{false};
    QString summary;
    QString details;
};

/**
 * @brief 启动时把上次留下的 `.part` 补写完整，并把结果告诉用户。
 * @param[in] directory 输出目录。
 * @param[in] muxers    封装器工厂。
 * @note 策略固定 `Keep`：程序无法判断"两份同名文件"里哪份是用户要的，冲突只报告、
 *       不动任何文件。要处理冲突得显式跑 `hydrocap_cli --recover <策略>`。
 * @note 调用方必须已经拿着录制锁：没有它，这里可能把"另一进程正在写的那份 `.part`"
 *       当成残骸挪走。
 */
StartupNotice recoverLeftovers(const QString& directory,
                               hydrocap::port::IHydrocapMuxerFactory& muxers)
{
    const hydrocap::ipc::HydrocapRecoveryReport report = hydrocap::ipc::recoverStaleParts(
        std::filesystem::path(directory.toStdWString()), muxers,
        hydrocap::ipc::HydrocapRecoveryPolicy::Keep, nullptr);

    if (report.recovered == 0 && report.conflicts == 0 && report.failed == 0) {
        return {};
    }

    // 消息条收起只有一行：状态分三档，完整统计放在展开内容里。
    QString status;
    if (report.failed == 0 && report.conflicts == 0) {
        status = QObject::tr("全部修复成功");
    } else if (report.recovered > 0 || report.conflicts > 0) {
        status = QObject::tr("部分修复失败");
    } else {
        status = QObject::tr("全部修复失败");
    }

    StartupNotice notice;
    notice.present = true;
    notice.summary = QObject::tr("检测到非正常退出，%1").arg(status);
    notice.details = QObject::tr("已修复 %1 个\n"
                                 "与已有文件冲突、两份都保留 %2 个\n"
                                 "修复失败 %3 个")
                         .arg(report.recovered)
                         .arg(report.conflicts)
                         .arg(report.failed);
    if (report.conflicts > 0) {
        // 这条命令能跑，正是因为本窗口空闲时不再占着录制锁。
        // 目录必须带上：`--recover` 的 `--dir` 默认是当前工作目录，写漏了用户敲的就是
        // 另一个目录，只会看到 recovered=0，那些 .part 还留在默认输出目录里。
        notice.details += QObject::tr("\n\n冲突项可通过命令行处理，例如：\n%1")
                    .arg(hydrocap::gui::recoveryCommandHint(directory));
    }
    return notice;
}

/**
 * @brief 启动时的残留检查：拿不到录制锁就跳过。
 * @param[in] directory 输出目录。
 * @param[in] muxers    封装器工厂。
 */
StartupNotice recoverIfIdle(const QString& directory,
                            hydrocap::port::IHydrocapMuxerFactory& muxers)
{
    hydrocap::ipc::HydrocapSessionLock lock;
    switch (lock.acquire()) {
    case hydrocap::ipc::HydrocapSessionLock::Outcome::Acquired:
        return recoverLeftovers(directory, muxers);
    case hydrocap::ipc::HydrocapSessionLock::Outcome::Busy:
        // 有别的录制在跑（多半是 `hydrocap_cli --start`）。此刻扫 `.part` 只会
        // 把它正在写的那份当残骸，什么也不做才是对的。
        break;
    case hydrocap::ipc::HydrocapSessionLock::Outcome::Failed:
        hydrocap::gui::showBlockingErrorNotice(nullptr, QObject::tr("hydrocap"),
                             QObject::tr("无法确认是否已有录制在运行（错误码 %1），"
                                         "已跳过上次残留文件的检查。")
                                 .arg(static_cast<int>(lock.lastError())));
        break;
    }
    return {};
}

} // namespace

int main(int argc, char* argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("hydrocap"));
    // 不设 applicationDisplayName：Qt 在 Windows 上会把它缀到每个顶层窗口标题后面，
    // 窗口标题本身已经写着 hydrocap，结果就是"hydrocap — 屏幕录制 - hydrocap"。
    QApplication::setOrganizationName(QStringLiteral("hydrocap"));
    // 尽可能早地装上日志：之后启动、录制、剪辑各阶段的 qInfo/qWarning 都会落盘，
    // 崩溃时也会往同一个文件追加调用栈。
    const hydrocap::gui::HydrocapLogging logging;
    hydrocap::gui::installCrashHandlers(logging.logPath());
    // 程序图标：设成"应用程序级"的那一份，所有顶层窗口（主窗口、悬浮条、标注层、
    // 倒计时叠层、对话框）自动继承，不必一个个 setWindowIcon。
    // 与 exe 里的图标资源是同一张图（assets/hydrocapappicon.*，同一个脚本生成）。
    QApplication::setWindowIcon(hydrocap::gui::appIcon());

    // 预览调整框一直使用系统样式的 Highlight。将同一个色值用于应用内的所有强调状态。
    auto theme = QApplication::palette();
    const QColor accent = theme.color(QPalette::Active, QPalette::Highlight);
    const QColor accentText = theme.color(QPalette::Active, QPalette::HighlightedText);
    for (const auto group : {QPalette::Active, QPalette::Inactive}) {
        theme.setColor(group, QPalette::Highlight, accent);
        theme.setColor(group, QPalette::HighlightedText, accentText);
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
        theme.setColor(group, QPalette::Accent, accent);
#endif
    }
    QApplication::setPalette(theme);
    const QString accentChannels = QStringLiteral("%1, %2, %3").arg(accent.red()).arg(accent.green()).arg(accent.blue());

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
        // 扁平按钮统一外观：静态时完全透明、无边框；悬停出现一块圆角填充，按下加深，
        // 选中/开关用主色实底。所有 HydrocapIconButton / HydrocapIconToolButton /
        // HydrocapFlatButton / HydrocapFlatToolButton（以及 QDialogButtonBox 等内部按钮）
        // 都走这套规则，调用点不再各写各的样式表。深色工具条上的按钮另带 hydrocapDark
        // 属性，悬停改用白色半透明。
        "QPushButton { min-height: 28px; padding: 4px 12px; border: none; border-radius: 6px;"
        " background: transparent; }"
        "QToolButton { border: none; border-radius: 6px; background: transparent; }"
        "QPushButton[hydrocapIcon=\"true\"], QToolButton[hydrocapIcon=\"true\"] { padding: 0px; border-radius: 8px; }"
        // 悬停才显示填充；焦点不改变底色，否则点击后（或录制结束后焦点转移时）
        // 会有一个按钮一直挂着灰底，看起来像被选中。
        "QPushButton:hover:enabled, QToolButton:hover:enabled {"
        " background: rgba(0, 0, 0, 18); }"
        "QPushButton:pressed, QToolButton:pressed { background: rgba(0, 0, 0, 36); }"
        "QPushButton[hydrocapPrimary=\"true\"] { background: rgba(%1, 40); }"
        "QPushButton[hydrocapPrimary=\"true\"]:hover:enabled { background: rgba(%1, 64); }"
        "QPushButton[hydrocapPrimary=\"true\"]:pressed { background: rgba(%1, 88); }"
        "QPushButton[hydrocapPrimary=\"true\"]:disabled { background: rgba(%1, 20); }"
        // 浅色底上的选中状态用主色半透明填充，深色图标依然清楚；深色工具条另用实底。
        "QPushButton:checked, QToolButton:checked { background: rgba(%1, 42); }"
        "QPushButton:checked:hover:enabled, QToolButton:checked:hover:enabled { background: rgba(%1, 66); }"
        "QPushButton:checked:pressed, QToolButton:checked:pressed { background: rgba(%1, 92); }"
        "QPushButton:disabled, QToolButton:disabled { background: transparent; color: rgba(0, 0, 0, 95); }"
        // 来源列表每一行的可见/锁定按钮是靠图标表达状态的开关，选中状态不能染成主色底。
        "QToolButton[hydrocapRowToggle=\"true\"]:checked { background: transparent; }"
        "QToolButton[hydrocapRowToggle=\"true\"]:checked:hover:enabled {"
        " background: rgba(0, 0, 0, 18); }"
        "QToolButton[hydrocapRowToggle=\"true\"]:checked:pressed {"
        " background: rgba(0, 0, 0, 36); }"
        "QPushButton[hydrocapDark=\"true\"]:hover:enabled, QToolButton[hydrocapDark=\"true\"]:hover:enabled {"
        " background: rgba(255, 255, 255, 22); }"
        "QPushButton[hydrocapDark=\"true\"]:pressed, QToolButton[hydrocapDark=\"true\"]:pressed {"
        " background: rgba(255, 255, 255, 40); }"
        "QPushButton[hydrocapDark=\"true\"]:checked, QToolButton[hydrocapDark=\"true\"]:checked {"
        " background: palette(highlight); color: palette(highlighted-text); }"
        "QPushButton[hydrocapDark=\"true\"]:checked:hover:enabled, QToolButton[hydrocapDark=\"true\"]:checked:hover:enabled {"
        " background: %2; }"
        "QPushButton[hydrocapDark=\"true\"]:checked:pressed, QToolButton[hydrocapDark=\"true\"]:checked:pressed {"
        " background: %3; }"
        "QPushButton[hydrocapDark=\"true\"]:disabled, QToolButton[hydrocapDark=\"true\"]:disabled {"
        " color: rgba(255, 255, 255, 110); }")
        .arg(accentChannels, accent.darker(115).name(), accent.darker(130).name()));

    // 窗口单实例。它和"录制独占"是两件事：这里只回答"是不是已经开了一个窗口"。
    hydrocap::ipc::HydrocapSessionLock windowLock;
    switch (windowLock.acquire(hydrocap::ipc::kGuiMutexName)) {
    case hydrocap::ipc::HydrocapSessionLock::Outcome::Acquired:
        break;
    case hydrocap::ipc::HydrocapSessionLock::Outcome::Busy:
        QMessageBox::information(nullptr, QObject::tr("hydrocap"),
                                 QObject::tr("hydrocap 已在运行。\n"
                                             "请切换到已运行的窗口。"));
        return 0;
    case hydrocap::ipc::HydrocapSessionLock::Outcome::Failed:
        // 建不出互斥体和"已经有一个窗口"是两回事，提示必须分开。
        hydrocap::gui::showBlockingErrorNotice(nullptr, QObject::tr("hydrocap"),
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
    hydrocap::capture::HydrocapClickHotspot clickHotspot;
    hydrocap::capture::HydrocapClickHighlightHooks clickHooks;
    clickHooks.hotspot = &clickHotspot;

    auto created = hydrocap::runtime::createRuntime(std::move(clickHooks));
    if (!created.ok()) {
        hydrocap::gui::showBlockingErrorNotice(nullptr, QObject::tr("hydrocap"),
                              QObject::tr("无法启动录制功能：%1")
                                  .arg(QString::fromUtf8(created.status().message().data(),
                                                         int(created.status().message().size()))));
        return 1;
    }
    auto runtime = std::move(created).value();

    // 启动时的残留扫描必须扫"参数面板里那个目录"，不是默认目录：用户上次可能已经改到
    // 另一块盘。两者不一致时，默认目录扫出 0 个、真正留残骸的目录一次都没被看过。
    // 只读一次：这里要用 `directory` 扫残留，窗口要用同一份值回填面板。读两遍不只是多一次
    // IO，万一两遍之间别人改过文件，扫描的目录和面板上显示的目录就会不是同一个。
    hydrocap::gui::HydrocapSettingsStore settingsStore;
    hydrocap::gui::HydrocapLoadedSettings loaded;
    loaded.settings = settingsStore.load();
    loaded.error = settingsStore.lastError();
    const QString directory = loaded.settings.directory;
    const bool directoryReady = QDir().mkpath(directory) || QDir(directory).exists();
    if (!directoryReady) {
        // 不装作没事：扫描一个不存在的目录恒为 0，用户要等到点"开始"才知道写不进去。
        hydrocap::gui::showBlockingErrorNotice(nullptr, QObject::tr("hydrocap"),
                             QObject::tr("无法创建保存目录：%1\n"
                                         "请在窗口中选择可写目录。")
                                 .arg(QDir::toNativeSeparators(directory)));
    }

    hydrocap::gui::HydrocapMainWindow window(*runtime, settingsStore, loaded, clickHotspot);
    window.show();
    if (directoryReady) {
        const StartupNotice notice = recoverIfIdle(directory, *runtime->muxers);
        if (notice.present) {
            // 窗口已经显示，消息条才有宿主可依附。
            hydrocap::gui::showExpandableErrorNotice(&window, notice.summary, notice.details);
        }
    }

    return QApplication::exec();
}
