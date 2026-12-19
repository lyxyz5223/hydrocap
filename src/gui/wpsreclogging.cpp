#include "gui/wpsreclogging.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QStandardPaths>
#include <QStringList>
#include <QThread>
#include <QtGlobal>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <exception>
#include <string>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#endif

#ifdef _MSC_VER
#include <crtdbg.h>
#endif

namespace wpsrec::gui {
namespace {

QFile* g_logFile = nullptr;
QMutex g_logMutex;
QtMessageHandler g_previousHandler = nullptr;
bool g_installed = false;
bool g_exitMarkerRegistered = false;
QString g_logPath;
std::atomic_bool g_crashReported{false};
thread_local bool t_inMessageHandler = false;

constexpr int g_keepLogCount = 30;

#ifdef Q_OS_WIN
wchar_t g_crashLogPath[32768];
void crashReportFromMessage(const char* message);
#endif

QString levelLabel(QtMsgType type)
{
    switch (type) {
    case QtDebugMsg:
        return QStringLiteral("DEBUG");
    case QtInfoMsg:
        return QStringLiteral("INFO ");
    case QtWarningMsg:
        return QStringLiteral("WARN ");
    case QtCriticalMsg:
        return QStringLiteral("ERROR");
    case QtFatalMsg:
        return QStringLiteral("FATAL");
    }
    return QStringLiteral("INFO ");
}

void writeNormalExitMarker()
{
    QMutexLocker locker(&g_logMutex);
    if (g_logFile == nullptr || !g_logFile->isOpen()) {
        return;
    }
    const QByteArray line =
        (QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"))
         + QStringLiteral(" [INFO ] [logging] 进程正常退出\r\n"))
            .toUtf8();
    g_logFile->write(line);
    g_logFile->flush();
}

void rotateOldLogs(const QDir& dir)
{
    const QStringList names = dir.entryList({QStringLiteral("wpsrecorder-*.log")},
                                            QDir::Files, QDir::Name);
    int excess = names.size() - (g_keepLogCount - 1);
    for (const QString& name : names) {
        if (excess <= 0) {
            break;
        }
        QFile::remove(dir.filePath(name));
        --excess;
    }
}

void messageHandler(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
    if (t_inMessageHandler) {
        if (g_previousHandler != nullptr) {
            g_previousHandler(type, context, message);
        }
        return;
    }
    t_inMessageHandler = true;

    QString text = message;
    text.replace(QLatin1Char('\n'), QStringLiteral("\n    "));
    QString line = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"));
    line += QStringLiteral(" [") + levelLabel(type) + QStringLiteral("] [T");
    line += QString::number(reinterpret_cast<quintptr>(QThread::currentThreadId()));
    line += QLatin1Char(']');
    if (context.category != nullptr && std::strcmp(context.category, "default") != 0) {
        line += QStringLiteral(" [") + QString::fromUtf8(context.category) + QLatin1Char(']');
    }
    if (context.file != nullptr) {
        const QString file = QString::fromUtf8(context.file).section(QLatin1Char('/'), -1);
        line += QLatin1Char(' ') + file;
        if (context.line > 0) {
            line += QLatin1Char(':') + QString::number(context.line);
        }
    }
    line += QLatin1Char(' ') + text + QStringLiteral("\r\n");

    const QByteArray bytes = line.toUtf8();
    {
        QMutexLocker locker(&g_logMutex);
        if (g_logFile != nullptr && g_logFile->isOpen()) {
            g_logFile->write(bytes);
            g_logFile->flush();
        }
    }

    t_inMessageHandler = false;

#ifdef Q_OS_WIN
    if (type == QtFatalMsg) {
        // qFatal 会紧跟着 abort；趁这里调用栈还在，先写一份带有消息的崩溃报告。
        const QByteArray description = message.toUtf8();
        crashReportFromMessage(description.constData());
    }
#endif
    if (g_previousHandler != nullptr) {
        g_previousHandler(type, context, message);
    }
}

#ifdef Q_OS_WIN

void crashWriteText(HANDLE file, const char* text)
{
    if (file == INVALID_HANDLE_VALUE || text == nullptr) {
        return;
    }
    DWORD written = 0;
    WriteFile(file, text, static_cast<DWORD>(std::strlen(text)), &written, nullptr);
}

void crashPrintf(HANDLE file, const char* format, ...)
{
    char buffer[2048];
    va_list args;
    va_start(args, format);
    const int length = std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    if (length > 0) {
        crashWriteText(file, buffer);
    }
}

void wideToUtf8(const wchar_t* text, char* output, int outputSize)
{
    if (output == nullptr || outputSize <= 0) {
        return;
    }
    output[0] = '\0';
    if (text != nullptr) {
        WideCharToMultiByte(CP_UTF8, 0, text, -1, output, outputSize, nullptr, nullptr);
    }
}

const char* exceptionLabel(DWORD code)
{
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
        return "访问冲突 (EXCEPTION_ACCESS_VIOLATION)";
    case EXCEPTION_IN_PAGE_ERROR:
        return "页错误 (EXCEPTION_IN_PAGE_ERROR)";
    case EXCEPTION_STACK_OVERFLOW:
        return "栈溢出 (EXCEPTION_STACK_OVERFLOW)";
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
        return "整数除零 (EXCEPTION_INT_DIVIDE_BY_ZERO)";
    case EXCEPTION_INT_OVERFLOW:
        return "整数溢出 (EXCEPTION_INT_OVERFLOW)";
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        return "非法指令 (EXCEPTION_ILLEGAL_INSTRUCTION)";
    case EXCEPTION_PRIV_INSTRUCTION:
        return "特权指令 (EXCEPTION_PRIV_INSTRUCTION)";
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
        return "浮点除零 (EXCEPTION_FLT_DIVIDE_BY_ZERO)";
    case EXCEPTION_DATATYPE_MISALIGNMENT:
        return "数据未对齐 (EXCEPTION_DATATYPE_MISALIGNMENT)";
    case EXCEPTION_GUARD_PAGE:
        return "保护页 (EXCEPTION_GUARD_PAGE)";
    case EXCEPTION_BREAKPOINT:
        return "断点 (EXCEPTION_BREAKPOINT)";
    default:
        return "未知异常";
    }
}

bool modulePathForAddress(void* address, wchar_t* path, int pathChars, DWORD64& base)
{
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                               | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(address), &module)
        == 0
        || module == nullptr) {
        return false;
    }
    base = reinterpret_cast<DWORD64>(module);
    const DWORD length = GetModuleFileNameW(module, path, static_cast<DWORD>(pathChars));
    return length > 0;
}

void crashWriteStack(HANDLE file)
{
    void* frames[64];
    const USHORT count = CaptureStackBackTrace(0, 64, frames, nullptr);
    crashPrintf(file, "\r\n---- 调用栈（%u 帧）----\r\n", static_cast<unsigned>(count));
    const HANDLE process = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    const BOOL symbols = SymInitialize(process, nullptr, TRUE);
    for (USHORT i = 0; i < count; ++i) {
        const DWORD64 address = reinterpret_cast<DWORD64>(frames[i]);
        wchar_t modulePath[1024];
        DWORD64 base = 0;
        if (modulePathForAddress(frames[i], modulePath, 1024, base)) {
            char utf8Path[2048];
            wideToUtf8(modulePath, utf8Path, sizeof(utf8Path));
            crashPrintf(file, "  #%02u %s+0x%llX", static_cast<unsigned>(i), utf8Path,
                        static_cast<unsigned long long>(address - base));
        } else {
            crashPrintf(file, "  #%02u 0x%llX", static_cast<unsigned>(i),
                        static_cast<unsigned long long>(address));
        }
        if (symbols) {
            alignas(SYMBOL_INFO) unsigned char symbolBuffer[sizeof(SYMBOL_INFO)
                                                            + MAX_SYM_NAME * sizeof(TCHAR)];
            ZeroMemory(symbolBuffer, sizeof(symbolBuffer));
            auto* symbol = reinterpret_cast<SYMBOL_INFO*>(symbolBuffer);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = MAX_SYM_NAME;
            DWORD64 displacement = 0;
            if (SymFromAddr(process, address, &displacement, symbol) != 0) {
                crashPrintf(file, " %s+0x%llX", symbol->Name,
                            static_cast<unsigned long long>(displacement));
            }
            IMAGEHLP_LINE64 lineInfo;
            ZeroMemory(&lineInfo, sizeof(lineInfo));
            lineInfo.SizeOfStruct = sizeof(lineInfo);
            DWORD lineDisplacement = 0;
            if (SymGetLineFromAddr64(process, address, &lineDisplacement, &lineInfo) != 0
                && lineInfo.FileName != nullptr) {
                crashPrintf(file, " (%s:%lu)", lineInfo.FileName,
                            static_cast<unsigned long>(lineInfo.LineNumber));
            }
        }
        crashWriteText(file, "\r\n");
    }
    if (symbols) {
        SymCleanup(process);
    }
}

void crashWriteRegisters(HANDLE file, const EXCEPTION_POINTERS* info)
{
    if (info == nullptr || info->ContextRecord == nullptr) {
        return;
    }
    const CONTEXT* context = info->ContextRecord;
    crashWriteText(file, "---- 寄存器 ----\r\n");
#if defined(_M_X64)
    crashPrintf(file, "RIP=0x%016llX RSP=0x%016llX RBP=0x%016llX\r\n",
                static_cast<unsigned long long>(context->Rip),
                static_cast<unsigned long long>(context->Rsp),
                static_cast<unsigned long long>(context->Rbp));
    crashPrintf(file, "RAX=0x%016llX RBX=0x%016llX RCX=0x%016llX RDX=0x%016llX\r\n",
                static_cast<unsigned long long>(context->Rax),
                static_cast<unsigned long long>(context->Rbx),
                static_cast<unsigned long long>(context->Rcx),
                static_cast<unsigned long long>(context->Rdx));
    crashPrintf(file, "RSI=0x%016llX RDI=0x%016llX R8 =0x%016llX R9 =0x%016llX\r\n",
                static_cast<unsigned long long>(context->Rsi),
                static_cast<unsigned long long>(context->Rdi),
                static_cast<unsigned long long>(context->R8),
                static_cast<unsigned long long>(context->R9));
#elif defined(_M_IX86)
    crashPrintf(file, "EIP=0x%08lX ESP=0x%08lX EBP=0x%08lX\r\n",
                static_cast<unsigned long>(context->Eip),
                static_cast<unsigned long>(context->Esp),
                static_cast<unsigned long>(context->Ebp));
    crashPrintf(file, "EAX=0x%08lX EBX=0x%08lX ECX=0x%08lX EDX=0x%08lX\r\n",
                static_cast<unsigned long>(context->Eax),
                static_cast<unsigned long>(context->Ebx),
                static_cast<unsigned long>(context->Ecx),
                static_cast<unsigned long>(context->Edx));
#endif
}

void crashWriteReport(const char* trigger, EXCEPTION_POINTERS* info, const char* detail)
{
    if (g_crashReported.exchange(true)) {
        return;
    }
    if (g_crashLogPath[0] == L'\0') {
        return;
    }
    HANDLE file = CreateFileW(g_crashLogPath, FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }

    SYSTEMTIME time;
    GetLocalTime(&time);
    crashWriteText(file, "\r\n================ 崩溃报告 ================\r\n");
    crashPrintf(file, "时间: %04u-%02u-%02u %02u:%02u:%02u.%03u\r\n",
                static_cast<unsigned>(time.wYear), static_cast<unsigned>(time.wMonth),
                static_cast<unsigned>(time.wDay), static_cast<unsigned>(time.wHour),
                static_cast<unsigned>(time.wMinute), static_cast<unsigned>(time.wSecond),
                static_cast<unsigned>(time.wMilliseconds));
    crashPrintf(file, "触发: %s\r\n", trigger);
    if (detail != nullptr && detail[0] != '\0') {
        crashPrintf(file, "说明: %s\r\n", detail);
    }
    crashPrintf(file, "进程: PID=%lu 线程=%lu\r\n",
                static_cast<unsigned long>(GetCurrentProcessId()),
                static_cast<unsigned long>(GetCurrentThreadId()));

    if (info != nullptr && info->ExceptionRecord != nullptr) {
        const EXCEPTION_RECORD* record = info->ExceptionRecord;
        crashPrintf(file, "异常代码: 0x%08lX %s\r\n",
                    static_cast<unsigned long>(record->ExceptionCode),
                    exceptionLabel(record->ExceptionCode));
        wchar_t modulePath[1024];
        DWORD64 base = 0;
        char utf8Path[2048];
        if (modulePathForAddress(record->ExceptionAddress, modulePath, 1024, base)) {
            wideToUtf8(modulePath, utf8Path, sizeof(utf8Path));
            crashPrintf(file, "异常地址: 0x%llX (%s+0x%llX)\r\n",
                        static_cast<unsigned long long>(
                            reinterpret_cast<DWORD64>(record->ExceptionAddress)),
                        utf8Path,
                        static_cast<unsigned long long>(
                            reinterpret_cast<DWORD64>(record->ExceptionAddress) - base));
        } else {
            crashPrintf(file, "异常地址: 0x%llX\r\n",
                        static_cast<unsigned long long>(
                            reinterpret_cast<DWORD64>(record->ExceptionAddress)));
        }
        if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION
            && record->NumberParameters >= 2) {
            const ULONG_PTR operation = record->ExceptionInformation[0];
            const char* action = operation == 0 ? "读取" : (operation == 1 ? "写入" : "执行");
            crashPrintf(file, "访问冲突: %s地址 0x%llX\r\n", action,
                        static_cast<unsigned long long>(record->ExceptionInformation[1]));
        }
    }
    crashWriteRegisters(file, info);
    crashWriteStack(file);
    crashWriteText(file, "---- 崩溃报告结束 ----\r\n");
    FlushFileBuffers(file);
    CloseHandle(file);
}

void crashReportFromMessage(const char* message)
{
    crashWriteReport("Qt qFatal", nullptr, message);
}

LONG WINAPI unhandledExceptionFilter(EXCEPTION_POINTERS* info)
{
    crashWriteReport("未处理的 Win32 异常", info, "进程即将终止；下面给出异常信息与调用栈。");
    return EXCEPTION_CONTINUE_SEARCH;
}

void terminateHandler()
{
    crashWriteReport("std::terminate（未捕获的 C++ 异常，或线程析构时仍可 join）", nullptr, nullptr);
    std::abort();
}

void signalHandler(int signalNumber)
{
    const char* name = "未知信号";
    switch (signalNumber) {
    case SIGABRT:
        name = "SIGABRT（qFatal / abort）";
        break;
    case SIGSEGV:
        name = "SIGSEGV（段错误）";
        break;
    case SIGFPE:
        name = "SIGFPE（算术异常）";
        break;
    case SIGILL:
        name = "SIGILL（非法指令）";
        break;
    default:
        break;
    }
    crashWriteReport("致命信号", nullptr, name);
    std::signal(signalNumber, SIG_DFL);
    std::raise(signalNumber);
    std::_Exit(128 + signalNumber);
}

#ifdef _MSC_VER
void invalidParameterHandler(const wchar_t* expression, const wchar_t* function,
                             const wchar_t* file, unsigned int line, uintptr_t)
{
    char buffer[2048];
    char functionText[512];
    char fileName[1024];
    wideToUtf8(function, functionText, sizeof(functionText));
    wideToUtf8(file, fileName, sizeof(fileName));
    std::snprintf(buffer, sizeof(buffer), "函数=%s 文件=%s:%u", functionText, fileName, line);
    (void)expression;
    crashWriteReport("CRT 无效参数处理", nullptr, buffer);
}

void purecallHandler()
{
    crashWriteReport("调用纯虚函数 (purecall)", nullptr, nullptr);
    std::abort();
}
#endif

void installCrashHandlers(const QString& path)
{
    const QString native = QDir::toNativeSeparators(path);
    const std::wstring wide = native.toStdWString();
    const size_t copyLength = std::min(wide.size(), size_t(32767));
    std::wmemcpy(g_crashLogPath, wide.c_str(), copyLength);
    g_crashLogPath[copyLength] = L'\0';

    SetUnhandledExceptionFilter(unhandledExceptionFilter);
    std::set_terminate(terminateHandler);
    std::signal(SIGABRT, signalHandler);
    std::signal(SIGSEGV, signalHandler);
    std::signal(SIGFPE, signalHandler);
    std::signal(SIGILL, signalHandler);
#ifdef _MSC_VER
    _set_invalid_parameter_handler(invalidParameterHandler);
    _set_purecall_handler(purecallHandler);
#endif
}

#else

void installCrashHandlers(const QString&)
{
    std::set_terminate([] {
        std::fputs("wpsrecorder: std::terminate\n", stderr);
        std::abort();
    });
}

#endif

} // namespace

void WpsRecLogging::install()
{
    if (g_installed) {
        return;
    }
    g_installed = true;

    QString directory = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    if (directory.isEmpty() && QCoreApplication::instance() != nullptr) {
        directory = QCoreApplication::applicationDirPath() + QStringLiteral("/logs");
    }
    if (directory.isEmpty()) {
        directory = QDir::tempPath() + QStringLiteral("/wpsrecorder-logs");
    }
    QDir().mkpath(directory);
    const QDir dir(directory);
    rotateOldLogs(dir);

    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    const QString fileName = QStringLiteral("wpsrecorder-%1-%2.log")
                                 .arg(stamp)
                                 .arg(QCoreApplication::applicationPid());
    g_logPath = dir.filePath(fileName);

    g_logFile = new QFile(g_logPath);
    if (g_logFile->open(QIODevice::WriteOnly | QIODevice::Append)) {
        if (g_logFile->size() == 0) {
            g_logFile->write("\xEF\xBB\xBF");
        }
    } else {
        delete g_logFile;
        g_logFile = nullptr;
    }

    installCrashHandlers(g_logPath);
    g_previousHandler = qInstallMessageHandler(messageHandler);
    if (!g_exitMarkerRegistered) {
        g_exitMarkerRegistered = true;
        std::atexit(writeNormalExitMarker);
    }

    qInfo().noquote() << QStringLiteral("[logging] 日志文件: %1")
                             .arg(QDir::toNativeSeparators(g_logPath));
    QStringList args;
    if (QCoreApplication::instance() != nullptr) {
        args = QCoreApplication::arguments();
    }
    qInfo().noquote() << QStringLiteral("[logging] 启动 wpsrecorder PID=%1 时间=%2")
                             .arg(QCoreApplication::applicationPid())
                             .arg(QDateTime::currentDateTime().toString(
                                 Qt::ISODateWithMs));
    qInfo().noquote() << QStringLiteral("[logging] 编译时间 %1 %2")
                             .arg(QStringLiteral(__DATE__), QStringLiteral(__TIME__));
    qInfo().noquote() << QStringLiteral("[logging] 工作目录: %1")
                             .arg(QDir::currentPath());
    qInfo().noquote() << QStringLiteral("[logging] 命令行: %1")
                             .arg(args.join(QLatin1Char(' ')));
}

QString WpsRecLogging::logPath()
{
    return g_logPath;
}

} // namespace wpsrec::gui
