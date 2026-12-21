#include "gui/hydrocapcrashhandler.h"

#include <QDir>
#include <QString>

#include <algorithm>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <exception>
#include <string>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif

#ifdef _MSC_VER
#include <crtdbg.h>
#endif

namespace hydrocap::gui {
namespace {

#ifdef Q_OS_WIN

// 崩溃路径约束：故障线程只做“占用请求槽 + 通知 + 等待”，不分配内存、不调用 CRT/DbgHelp/
// 加载器 API。格式化与写盘全部在安装时预创建的普通报告线程上完成；它使用自己的完整线程栈，
// 只调用 Win32（CreateFileW/WriteFile/VirtualQuery/GetMappedFileNameW 等）。因此：
//   * 栈溢出时报告线程不依赖故障线程残存的应急栈，故障线程也不会再开任何缓冲区；
//   * 不枚举模块、不加载符号、不申请堆，崩溃发生在加载器锁或堆锁内也能写报告；
//   * 报告里的调用栈只是原始地址 + 模块基址/偏移，符号化留待离线用 PDB 完成。
constexpr DWORD kMaxFrames = 64;
constexpr SIZE_T kReporterStackBytes = 128 * 1024;
constexpr DWORD kReportWaitMilliseconds = 10000;
constexpr int kModulePathChars = 2048;
constexpr int kModulePathUtf8Bytes = 6144;

wchar_t g_crashLogPath[32768];

HANDLE g_reportRequestEvent = nullptr;
HANDLE g_reportDoneEvent = nullptr;
HANDLE g_reporterThread = nullptr;

// g_reportBusy：一次报告尝试期间的递归/重入闸门，尝试结束（成功或失败）即清零。
// g_reportSucceeded：仅当整份报告写完、FlushFileBuffers 且 CloseHandle 都成功后才置 1。
// 两者分开后，CreateFileW 等失败不会吞掉后续崩溃（例如 terminate 写失败后 abort 触发的 SIGABRT）。
volatile LONG g_reportBusy = 0;
volatile LONG g_reportSucceeded = 0;
volatile LONG g_reporterResult = 0;

struct CrashRequest {
    const char* trigger;
    const char* detail;
    const EXCEPTION_POINTERS* exceptionPointers;
    DWORD threadId;
    BOOL stackOverflow;
    USHORT frameCount;
    void* frames[kMaxFrames];
};

// 同一时刻至多一个尝试（g_reportBusy 保护）；只在故障线程等待报告线程期间被读写。
CrashRequest g_request = {};

struct FixedText {
    char* buffer;
    size_t capacity;
    size_t length;

    void appendChar(char value)
    {
        if (buffer == nullptr || capacity == 0 || length + 1 >= capacity) {
            return;
        }
        buffer[length++] = value;
        buffer[length] = '\0';
    }

    void append(const char* text)
    {
        if (text == nullptr) {
            return;
        }
        while (*text != '\0') {
            appendChar(*text++);
        }
    }

    void appendUnsigned(unsigned long long value, unsigned int base, unsigned int minDigits)
    {
        char digits[24];
        unsigned int count = 0;
        do {
            const unsigned int digit = static_cast<unsigned int>(value % base);
            value /= base;
            digits[count++] = static_cast<char>(digit < 10 ? ('0' + digit) : ('A' + digit - 10));
        } while (value != 0 && count < sizeof(digits));
        while (count < minDigits && count < sizeof(digits)) {
            digits[count++] = '0';
        }
        while (count > 0) {
            appendChar(digits[--count]);
        }
    }
};

void setText(char* buffer, size_t capacity, const char* text)
{
    if (buffer == nullptr || capacity == 0) {
        return;
    }
    size_t index = 0;
    if (text != nullptr) {
        while (index + 1 < capacity && text[index] != '\0') {
            buffer[index] = text[index];
            ++index;
        }
    }
    buffer[index] = '\0';
}

// 报告线程上的有界缓冲写入器：不调用 stdio/CRT，也不做任何堆分配。
struct ReportWriter {
    HANDLE file;
    char buffer[2048];
    size_t length;
    bool ok;

    explicit ReportWriter(HANDLE handle) : file(handle), length(0), ok(true) {}

    void flush()
    {
        if (!ok || length == 0) {
            length = 0;
            return;
        }
        const char* cursor = buffer;
        size_t remaining = length;
        length = 0;
        while (remaining > 0) {
            DWORD written = 0;
            const DWORD chunk = static_cast<DWORD>(remaining);
            if (WriteFile(file, cursor, chunk, &written, nullptr) == 0 || written == 0
                || written > chunk) {
                ok = false;
                return;
            }
            cursor += written;
            remaining -= written;
        }
    }

    void appendChar(char value)
    {
        if (!ok) {
            return;
        }
        if (length == sizeof(buffer)) {
            flush();
            if (!ok) {
                return;
            }
        }
        buffer[length++] = value;
    }

    void append(const char* text)
    {
        if (!ok || text == nullptr) {
            return;
        }
        while (*text != '\0') {
            appendChar(*text++);
        }
    }

    void appendUnsigned(unsigned long long value, unsigned int base, unsigned int minDigits)
    {
        char digits[24];
        unsigned int count = 0;
        do {
            const unsigned int digit = static_cast<unsigned int>(value % base);
            value /= base;
            digits[count++] = static_cast<char>(digit < 10 ? ('0' + digit) : ('A' + digit - 10));
        } while (value != 0 && count < sizeof(digits));
        while (count < minDigits && count < sizeof(digits)) {
            digits[count++] = '0';
        }
        while (count > 0) {
            appendChar(digits[--count]);
        }
    }

    void appendDec(unsigned long long value) { appendUnsigned(value, 10, 1); }
    void appendHex(unsigned long long value, unsigned int minDigits)
    {
        appendUnsigned(value, 16, minDigits);
    }
};

// 把宽字符串转为 NUL 结尾的 UTF-8；检查返回值，失败时输出置空并返回 false，调用方回落到
// 地址/安全占位文本。cbMultiByte 传 outputSize-1，成功后再显式补 NUL。
bool wideToUtf8(const wchar_t* text, char* output, int outputSize)
{
    if (output == nullptr || outputSize <= 0) {
        return false;
    }
    output[0] = '\0';
    if (text == nullptr || outputSize == 1) {
        return false;
    }
    const int written = WideCharToMultiByte(CP_UTF8, 0, text, -1, output, outputSize - 1,
                                            nullptr, nullptr);
    if (written <= 0) {
        output[0] = '\0';
        return false;
    }
    output[outputSize - 1] = '\0';
    output[written - 1] = '\0';
    return true;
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

// 只用内存管理器的查询：VirtualQuery 得到映像基址，GetMappedFileNameW 把地址映射到文件路径。
// 不使用 GetModuleHandleEx/GetModuleFileName（会碰加载器锁），也不枚举模块或加载 DbgHelp。
bool moduleForAddress(void* address, wchar_t* path, int pathChars, DWORD64& base, DWORD64& offset)
{
    if (address == nullptr || path == nullptr || pathChars <= 0) {
        return false;
    }
    path[0] = L'\0';
    MEMORY_BASIC_INFORMATION memory = {};
    if (VirtualQuery(address, &memory, sizeof(memory)) == 0 || memory.Type != MEM_IMAGE
        || memory.AllocationBase == nullptr) {
        return false;
    }
    base = reinterpret_cast<DWORD64>(memory.AllocationBase);
    offset = reinterpret_cast<DWORD64>(address) - base;
    const DWORD length = GetMappedFileNameW(GetCurrentProcess(), address, path,
                                            static_cast<DWORD>(pathChars));
    if (length == 0 || length >= static_cast<DWORD>(pathChars)) {
        path[0] = L'\0'; // 路径不可用，但模块基址/偏移仍然有效
    } else {
        path[length] = L'\0';
    }
    return true;
}

void writeAddress(ReportWriter& out, void* address)
{
    out.append("0x");
    out.appendHex(reinterpret_cast<DWORD64>(address), 16);
    wchar_t modulePath[kModulePathChars];
    DWORD64 base = 0;
    DWORD64 offset = 0;
    if (!moduleForAddress(address, modulePath, kModulePathChars, base, offset)) {
        return;
    }
    out.append(" (模块基址=0x");
    out.appendHex(base, 16);
    out.append(" 偏移=+0x");
    out.appendHex(offset, 1);
    if (modulePath[0] != L'\0') {
        char utf8Path[kModulePathUtf8Bytes];
        out.append(" 模块=");
        if (wideToUtf8(modulePath, utf8Path, kModulePathUtf8Bytes)) {
            out.append(utf8Path);
        } else {
            out.append("<模块路径无法解码为 UTF-8>");
        }
    }
    out.append(")");
}

void writeRegisters(ReportWriter& out, const CONTEXT* context)
{
    if (context == nullptr) {
        return;
    }
    out.append("---- 寄存器 ----\r\n");
#if defined(_M_X64)
    out.append("RIP=0x");
    out.appendHex(context->Rip, 16);
    out.append(" RSP=0x");
    out.appendHex(context->Rsp, 16);
    out.append(" RBP=0x");
    out.appendHex(context->Rbp, 16);
    out.append("\r\nRAX=0x");
    out.appendHex(context->Rax, 16);
    out.append(" RBX=0x");
    out.appendHex(context->Rbx, 16);
    out.append(" RCX=0x");
    out.appendHex(context->Rcx, 16);
    out.append(" RDX=0x");
    out.appendHex(context->Rdx, 16);
    out.append("\r\nRSI=0x");
    out.appendHex(context->Rsi, 16);
    out.append(" RDI=0x");
    out.appendHex(context->Rdi, 16);
    out.append(" R8 =0x");
    out.appendHex(context->R8, 16);
    out.append(" R9 =0x");
    out.appendHex(context->R9, 16);
    out.append("\r\n");
#elif defined(_M_IX86)
    out.append("EIP=0x");
    out.appendHex(context->Eip, 8);
    out.append(" ESP=0x");
    out.appendHex(context->Esp, 8);
    out.append(" EBP=0x");
    out.appendHex(context->Ebp, 8);
    out.append("\r\nEAX=0x");
    out.appendHex(context->Eax, 8);
    out.append(" EBX=0x");
    out.appendHex(context->Ebx, 8);
    out.append(" ECX=0x");
    out.appendHex(context->Ecx, 8);
    out.append(" EDX=0x");
    out.appendHex(context->Edx, 8);
    out.append("\r\n");
#endif
}

void writeException(ReportWriter& out, const EXCEPTION_POINTERS* info)
{
    if (info == nullptr) {
        return;
    }
    const EXCEPTION_RECORD* record = info->ExceptionRecord;
    if (record != nullptr) {
        out.append("异常代码: 0x");
        out.appendHex(static_cast<unsigned long long>(record->ExceptionCode), 8);
        out.append(" ");
        out.append(exceptionLabel(record->ExceptionCode));
        out.append("\r\n异常地址: ");
        writeAddress(out, record->ExceptionAddress);
        out.append("\r\n");
        if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION
            && record->NumberParameters >= 2) {
            const ULONG_PTR operation = record->ExceptionInformation[0];
            const char* action = operation == 0 ? "读取" : (operation == 1 ? "写入" : "执行");
            out.append("访问冲突: ");
            out.append(action);
            out.append("地址 0x");
            out.appendHex(static_cast<unsigned long long>(record->ExceptionInformation[1]), 16);
            out.append("\r\n");
        }
    }
    writeRegisters(out, info->ContextRecord);
}

void writeStack(ReportWriter& out, const CrashRequest& request)
{
    out.append("\r\n---- 调用栈（");
    out.appendDec(request.frameCount);
    out.append(" 帧，仅原始地址）----\r\n");
    if (request.stackOverflow) {
        out.append("  （栈溢出：故障线程上不再回溯栈帧，请结合上方 RIP/RSP 与模块基址离线解析）\r\n");
    }
    for (DWORD i = 0; i < request.frameCount && i < kMaxFrames; ++i) {
        out.append("  #");
        out.appendHex(i, 2);
        out.append(" ");
        writeAddress(out, request.frames[i]);
        out.append("\r\n");
    }
}

// 只在预创建的报告线程上执行。任何写失败都会返回 false（不置“已成功写出”），后续崩溃可重试。
bool writeCrashReportFile(const CrashRequest& request)
{
    if (g_crashLogPath[0] == L'\0') {
        return false;
    }
    HANDLE file = CreateFileW(g_crashLogPath, FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }

    ReportWriter out(file);
    out.append("\r\n================ 崩溃报告 ================\r\n");
    SYSTEMTIME time = {};
    GetLocalTime(&time);
    out.append("时间: ");
    out.appendUnsigned(time.wYear, 10, 4);
    out.append("-");
    out.appendUnsigned(time.wMonth, 10, 2);
    out.append("-");
    out.appendUnsigned(time.wDay, 10, 2);
    out.append(" ");
    out.appendUnsigned(time.wHour, 10, 2);
    out.append(":");
    out.appendUnsigned(time.wMinute, 10, 2);
    out.append(":");
    out.appendUnsigned(time.wSecond, 10, 2);
    out.append(".");
    out.appendUnsigned(time.wMilliseconds, 10, 3);
    out.append("\r\n触发: ");
    out.append(request.trigger != nullptr ? request.trigger : "(未知触发)");
    if (request.detail != nullptr && request.detail[0] != '\0') {
        out.append("\r\n说明: ");
        out.append(request.detail);
    }
    out.append("\r\n进程: PID=");
    out.appendDec(GetCurrentProcessId());
    out.append(" 线程=");
    out.appendDec(request.threadId);
    out.append("\r\n");
    writeException(out, request.exceptionPointers);
    writeStack(out, request);
    out.append("---- 崩溃报告结束 ----\r\n");
    out.flush();
    const BOOL flushed = FlushFileBuffers(file);
    const BOOL closed = CloseHandle(file);
    return out.ok && flushed != 0 && closed != 0;
}

DWORD WINAPI reportThreadMain(LPVOID)
{
    for (;;) {
        const DWORD wait = WaitForSingleObject(g_reportRequestEvent, INFINITE);
        if (wait == WAIT_FAILED) {
            return 0;
        }
        if (wait != WAIT_OBJECT_0) {
            continue;
        }
        const bool written = writeCrashReportFile(g_request);
        InterlockedExchange(&g_reporterResult, written ? 1L : 0L);
        SetEvent(g_reportDoneEvent);
    }
}

bool ensureReporter()
{
    if (g_reportRequestEvent == nullptr) {
        g_reportRequestEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (g_reportRequestEvent == nullptr) {
            return false;
        }
    }
    if (g_reportDoneEvent == nullptr) {
        g_reportDoneEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (g_reportDoneEvent == nullptr) {
            CloseHandle(g_reportRequestEvent);
            g_reportRequestEvent = nullptr;
            return false;
        }
    }
    if (g_reporterThread == nullptr) {
        g_reporterThread = CreateThread(nullptr, kReporterStackBytes, reportThreadMain, nullptr, 0,
                                        nullptr);
        if (g_reporterThread == nullptr) {
            return false;
        }
    }
    return true;
}

// 在触发线程上把栈帧写到全局数组（最多 512 字节，无局部数组）。若栈已损坏则吞掉嵌套异常，
// 让报告线程仍能写出异常码/地址/寄存器。
USHORT captureFrames(void** frames, DWORD maxFrames)
{
#ifdef _MSC_VER
    __try {
        return CaptureStackBackTrace(0, maxFrames, frames, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
#else
    return CaptureStackBackTrace(0, maxFrames, frames, nullptr);
#endif
}

// 故障线程入口。所有触发路径（SEH、terminate、SIGABRT、purecall、无效参数、qFatal）共用：
//   1. g_reportSucceeded 已置位 → 已有完整报告，直接返回（qFatal→abort→SIGABRT 去重）；
//   2. g_reportBusy 已置位 → 递归/重入，直接返回，不覆盖请求槽；
//   3. 否则占住 busy、填请求、唤醒报告线程并等它完成；失败只清 busy，不置成功，后续可重试。
void crashWriteReport(const char* trigger, EXCEPTION_POINTERS* info, const char* detail)
{
    if (InterlockedCompareExchange(&g_reportSucceeded, 0, 0) != 0) {
        return;
    }
    if (InterlockedExchange(&g_reportBusy, 1) != 0) {
        return;
    }
    if (InterlockedCompareExchange(&g_reportSucceeded, 0, 0) != 0) {
        InterlockedExchange(&g_reportBusy, 0);
        return;
    }
    if (g_reporterThread == nullptr || g_reportRequestEvent == nullptr
        || g_reportDoneEvent == nullptr) {
        InterlockedExchange(&g_reportBusy, 0);
        return;
    }

    g_request.trigger = trigger;
    g_request.detail = detail;
    g_request.exceptionPointers = info;
    g_request.threadId = GetCurrentThreadId();
    const EXCEPTION_RECORD* record = info != nullptr ? info->ExceptionRecord : nullptr;
    const bool stackOverflow = record != nullptr && record->ExceptionCode == EXCEPTION_STACK_OVERFLOW;
    g_request.stackOverflow = stackOverflow ? TRUE : FALSE;
    g_request.frameCount = 0;
    if (!stackOverflow) {
        // 正常异常与中止路径：在触发线程上只把帧地址写进全局槽，不需要局部 frames[64]。
        // 栈溢出时故障线程的应急栈极小，CaptureStackBackTrace 可能再次溢出，因此跳过回溯，
        // 报告中的异常地址/RIP/RSP/寄存器仍由报告线程从 EXCEPTION_POINTERS 读取。
        g_request.frameCount = captureFrames(g_request.frames, kMaxFrames);
    }

    InterlockedExchange(&g_reporterResult, 0);
    SetEvent(g_reportRequestEvent);
    const DWORD waitResult = WaitForSingleObject(g_reportDoneEvent, kReportWaitMilliseconds);
    if (waitResult == WAIT_OBJECT_0) {
        if (InterlockedCompareExchange(&g_reporterResult, 0, 0) == 1) {
            InterlockedExchange(&g_reportSucceeded, 1);
        }
        InterlockedExchange(&g_reportBusy, 0); // 失败也清忙：后续崩溃路径（如 abort→SIGABRT）可重试
    }
    // 等待超时/失败：报告线程可能仍在使用 g_request，故意保持 busy=1，避免覆盖请求或再次等待。
    // 调用方仍按原路径终止进程，不会被报告线程无限期阻塞。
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
    // 只注册了 SIGABRT（qFatal / abort）。若 qFatal 已完整写出报告，这里因 g_reportSucceeded
    // 直接跳过写入，避免重复；写失败时这里会重试一次，然后仍终止进程。
    if (signalNumber == SIGABRT) {
        crashWriteReport("致命信号", nullptr, "SIGABRT（qFatal / abort）");
    }
    std::signal(signalNumber, SIG_DFL);
    std::raise(signalNumber);
    std::_Exit(128 + signalNumber);
}

#ifdef _MSC_VER
void invalidParameterHandler(const wchar_t* expression, const wchar_t* function,
                             const wchar_t* file, unsigned int line, uintptr_t)
{
    (void)expression;
    char detail[2048];
    detail[0] = '\0';
    FixedText text{detail, sizeof(detail), 0};
    text.append("函数=");
    char functionText[512];
    if (wideToUtf8(function, functionText, static_cast<int>(sizeof(functionText)))) {
        text.append(functionText);
    } else {
        text.append(function != nullptr ? "<函数名无法解码>" : "<未知函数>");
    }
    text.append(" 文件=");
    char fileName[1024];
    if (wideToUtf8(file, fileName, static_cast<int>(sizeof(fileName)))) {
        text.append(fileName);
    } else {
        text.append(file != nullptr ? "<文件名无法解码>" : "<未知文件>");
    }
    text.append(":");
    text.appendUnsigned(line, 10, 1);
    crashWriteReport("CRT 无效参数处理", nullptr, detail);
    // 明确终止：本处理器已按“崩溃”写入报告；若返回，CRT 会继续执行，之后真正的崩溃就没有报告了。
    std::abort();
}

void purecallHandler()
{
    crashWriteReport("调用纯虚函数 (purecall)", nullptr, nullptr);
    std::abort();
}
#endif

void installNativeHandlers(const QString& path)
{
    const QString native = QDir::toNativeSeparators(path);
    const std::wstring wide = native.toStdWString();
    const size_t copyLength = std::min(wide.size(), size_t(32767));
    std::wmemcpy(g_crashLogPath, wide.c_str(), copyLength);
    g_crashLogPath[copyLength] = L'\0';

    ensureReporter();

    SetUnhandledExceptionFilter(unhandledExceptionFilter);
    std::set_terminate(terminateHandler);
    // 不注册 SIGSEGV/SIGFPE/SIGILL：MS CRT 的 _XcptFilter 会先把访问违例等映射成这些 CRT 信号并
    // 调用 std::signal 处理器；那里没有异常地址/CONTEXT，随后重置为 SIG_DFL 再 raise 还会丢掉
    // SEH 上下文与 WER 转储机会。只让未处理异常过滤器（SEH）处理硬件异常，这里保留中止类信号。
    std::signal(SIGABRT, signalHandler);
#ifdef _MSC_VER
    _set_invalid_parameter_handler(invalidParameterHandler);
    _set_purecall_handler(purecallHandler);
#endif
}

#else

void installNativeHandlers(const QString&)
{
    std::set_terminate([] {
        std::fputs("hydrocap: std::terminate\n", stderr);
        std::abort();
    });
}

#endif

} // namespace

void installCrashHandlers(const QString& path)
{
    installNativeHandlers(path);
}

void reportQtFatal(const QString& message) noexcept
{
#ifdef Q_OS_WIN
    // qFatal 即将 abort，不等异步日志线程，不经 Qt 日志处理器二次分发。
    char detail[4096];
    detail[0] = '\0';
    const qsizetype total = message.size();
    constexpr qsizetype kLimit = 1024;
    int units = total > kLimit ? static_cast<int>(kLimit) : static_cast<int>(total);
    if (total > kLimit && units > 0 && message.at(units - 1).isHighSurrogate()) {
        --units; // 截断点落在代理对中间时丢掉高代理项，不产生半个码点
    }
    if (units > 0) {
        const int written = WideCharToMultiByte(CP_UTF8, 0,
                                                reinterpret_cast<LPCWCH>(message.constData()), units,
                                                detail,
                                                static_cast<int>(sizeof(detail) - 1), nullptr,
                                                nullptr);
        if (written > 0) {
            detail[written] = '\0';
        } else {
            setText(detail, sizeof(detail), "<qFatal 消息无法转换为 UTF-8>");
        }
    }
    crashWriteReport("Qt qFatal", nullptr, detail[0] != '\0' ? detail : nullptr);
#else
    (void)message;
#endif
}

} // namespace hydrocap::gui
