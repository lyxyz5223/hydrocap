#include "gui/hydrocaplogging.h"

#include "gui/hydrocapcrashhandler.h"
#include "logging/hydrocaplog.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QStandardPaths>
#include <QStringList>
#include <QtGlobal>

#include <atomic>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace hydrocap::gui {
namespace {

std::atomic<QtMessageHandler> g_previousHandler{nullptr};
thread_local bool g_inMessageHandler = false;
constexpr int g_keepLogCount = 30;
constexpr std::size_t g_maxCategoryLength = 96;

logging::Level levelFor(QtMsgType type) noexcept
{
    switch (type) {
    case QtDebugMsg: return logging::Level::Debug;
    case QtInfoMsg: return logging::Level::Info;
    case QtWarningMsg: return logging::Level::Warn;
    case QtCriticalMsg:
    case QtFatalMsg: return logging::Level::Error;
    }
    return logging::Level::Info;
}

bool processStillRunning(quint32 pid)
{
#ifdef Q_OS_WIN
    // 单实例检查前另一进程可能还在录制。无法确认已退出时，宁可多留一份。
    const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (process == nullptr) return GetLastError() != ERROR_INVALID_PARAMETER;
    const bool running = WaitForSingleObject(process, 0) != WAIT_OBJECT_0;
    CloseHandle(process);
    return running;
#else
    return pid == QCoreApplication::applicationPid();
#endif
}

// 分类名可以由任意调用方传入，不能原样写进日志的 [%n] 字段：只保留可打印 ASCII，
// 并把 ']' 也替换掉，避免换行或提前闭合字段伪造日志行；空名与 Qt 的 "default" 沿用
// 原来的回退名 "qt"。限长与 FFmpeg 桥的分类一致（96 个字符）。
std::string categoryFor(const QMessageLogContext& context)
{
    if (context.category == nullptr) return "qt";
    const std::string_view name{context.category};
    if (name.empty() || name == "default") return "qt";
    std::string category;
    category.reserve(std::min(name.size(), g_maxCategoryLength));
    for (const char raw : name) {
        if (category.size() >= g_maxCategoryLength) break;
        const auto ch = static_cast<unsigned char>(raw);
        const bool printable = ch >= 0x20 && ch < 0x7f;
        category.push_back(printable && ch != static_cast<unsigned char>(']')
                               ? static_cast<char>(ch)
                               : '?');
    }
    return category;
}

void rotateOldLogs(const QDir& dir)
{
    // 只清理本程序产生的时间戳-PID 日志及 spdlog 的数字轮转副本。
    const QRegularExpression pattern(QStringLiteral(R"(^hydrocap-[0-9]{8}-[0-9]{6}-([0-9]+)(?:\.[12])?\.log$)"));
    const auto names = dir.entryList({QStringLiteral("hydrocap-*.log")},
                                     QDir::Files | QDir::NoSymLinks);
    std::vector<QFileInfo> history;
    history.reserve(static_cast<std::size_t>(names.size()));
    for (const auto& name : names) {
        if (!pattern.match(name).hasMatch()) continue;
        history.emplace_back(dir.filePath(name));
    }
    // QDir 的 Time 排序方向依赖默认顺序约定；这里显式按修改时间从新到旧排序。
    std::sort(history.begin(), history.end(), [](const QFileInfo& left, const QFileInfo& right) {
        const auto leftTime = left.lastModified();
        const auto rightTime = right.lastModified();
        if (leftTime != rightTime) return leftTime > rightTime;
        return left.fileName() > right.fileName();
    });
    int retained = 0;
    for (const auto& item : history) {
        const auto name = item.fileName();
        const auto match = pattern.match(name);
        if (++retained < g_keepLogCount) continue;
        const auto pid = match.captured(1).toUInt();
        if (pid && !processStillRunning(pid)) QFile::remove(dir.filePath(name));
    }
}

void messageHandler(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
    if (type == QtFatalMsg) reportQtFatal(message);
    // 保存安装时的上一个处理器。为空或就是自己时不转发：前者无处理对象，后者直接
    // 调用会绕开 Qt 的分发并无限递归。
    const auto previous = g_previousHandler.load();
    const bool forward = previous != nullptr && previous != messageHandler;
    if (g_inMessageHandler) {
        // 递归保护只阻止再次进入统一日志。Qt 6.7 的 qt_message_print 在处理器重入时
        // 会直接写 stderr、根本不调用本函数，所以真实 Qt 消息到不了这里；若宿主直接
        // 重入调用本处理器，仍把消息交还给 previous，避免它的诊断被吞掉。
        if (forward) previous(type, context, message);
        return;
    }
    QScopedValueRollback<bool> guard(g_inMessageHandler, true);
    const auto level = levelFor(type);
    // 与 FFmpeg 桥同理：后端不接受该级别时不构造 QString、不拼前缀、不做 std::string
    // 转换；previous 处理器的转发不经过级别过滤，始终照常执行。
    if (logging::detail::accepts(level)) {
        const auto category = categoryFor(context);
        QString text = message;
        text.replace(QLatin1Char('\n'), QStringLiteral("\n    "));
        if (context.file) {
            const QString file = QDir::fromNativeSeparators(QString::fromUtf8(context.file))
                                     .section(QLatin1Char('/'), -1);
            text.prepend(file + QLatin1Char(':') + QString::number(context.line) + QLatin1Char(' '));
        }
        logging::write(level, category, text.toStdString());
    }
    // 保留原调试器/宿主处理器，但避免转发环路。
    if (forward) previous(type, context, message);
}

} // namespace

HydrocapLogging::HydrocapLogging(QString directory)
{
    if (directory.isEmpty()) directory = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    if (directory.isEmpty() && QCoreApplication::instance()) {
        directory = QCoreApplication::applicationDirPath() + QStringLiteral("/logs");
    }
    if (directory.isEmpty()) directory = QDir::tempPath() + QStringLiteral("/hydrocap-logs");
    QDir().mkpath(directory);
    const QDir dir(directory);
    rotateOldLogs(dir);

    const auto now = QDateTime::currentDateTime();
    const auto pid = QCoreApplication::applicationPid();
    m_logPath = dir.filePath(QStringLiteral("hydrocap-%1-%2.log")
                                 .arg(now.toString(QStringLiteral("yyyyMMdd-HHmmss"))).arg(pid));
    logging::Options options;
    options.file = m_logPath.toStdWString();
#ifdef QT_DEBUG
    options.level = logging::Level::Debug;
#endif
    m_session = std::make_unique<logging::Session>(std::move(options));
    g_previousHandler.store(qInstallMessageHandler(messageHandler));

    const auto startup = [](const QString& message) {
        logging::write(logging::Level::Info, "logging", message.toStdString());
    };
    startup(QStringLiteral("日志文件: %1").arg(QDir::toNativeSeparators(m_logPath)));
    startup(QStringLiteral("启动 hydrocap PID=%1 时间=%2").arg(pid).arg(now.toString(Qt::ISODateWithMs)));
    startup(QStringLiteral("编译时间 %1 %2").arg(QStringLiteral(__DATE__), QStringLiteral(__TIME__)));
    startup(QStringLiteral("工作目录: %1").arg(QDir::currentPath()));
    if (QCoreApplication::instance()) {
        startup(QStringLiteral("命令行: %1").arg(QCoreApplication::arguments().join(QLatin1Char(' '))));
    }
    logging::flush(); // 启动阶段即使异常退出，也有进程标识可供关联。
}

HydrocapLogging::~HydrocapLogging()
{
    qInstallMessageHandler(g_previousHandler.load());
    // 窗口和运行时已析构。先排空积压以保留退出标记，随后 Session 析构收尾。
    logging::flush();
    logging::write(logging::Level::Info, "logging", "进程正常退出");
}

} // namespace hydrocap::gui
