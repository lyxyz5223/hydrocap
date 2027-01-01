#include "ipc/hydrocaplipipe.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <system_error>

namespace hydrocap::ipc {
namespace {

/**
 * @brief 把 UTF-8 管道名转成宽字符。
 * @param[in] name 管道全名。
 * @return 宽字符路径；转换失败时为空。
 */
std::wstring toWide(const std::string& name)
{
    if (name.empty()) {
        return {};
    }
    const int required = MultiByteToWideChar(CP_UTF8, 0, name.data(),
                                             static_cast<int>(name.size()), nullptr, 0);
    if (required <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(required), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), wide.data(),
                        required);
    return wide;
}

/**
 * @brief 构造一条 Win32 错误状态。
 * @param[in] what    正在做什么。
 * @param[in] code    GetLastError() 的取值。
 * @param[in] category 归到哪个错误码。
 * @return 带系统原文的状态。
 */
HydrocapStatus win32Error(std::string_view what, DWORD code, HydrocapErrorCode category)
{
    std::string message(what);
    message.append(": ");
    message.append(std::system_category().message(static_cast<int>(code)));
    return HydrocapStatus{category, std::move(message)};
}

using Clock = std::chrono::steady_clock;

/**
 * @brief 距离截止时刻还剩多少毫秒。
 * @param[in] deadline 截止时刻。
 * @return 剩余毫秒；已经过期返回 0，交给 WaitForSingleObject 立即判一次。
 */
DWORD remainingMs(Clock::time_point deadline)
{
    const auto left =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
    return left.count() > 0 ? static_cast<DWORD>(left.count()) : 0;
}

/** @brief 一次重叠 I/O 的结局。 */
enum class TransferState { Completed, TimedOut, Failed };

/**
 * @brief 等一次已经挂起的重叠 I/O 走完；预算用尽就取消，并等取消真正完成。
 * @param[in] pipe       管道句柄。
 * @param[in] overlapped 这次操作的 OVERLAPPED（栈上，事件由调用方复用）。
 * @param[in] event      `overlapped.hEvent`。
 * @param[in] deadline   截止时刻。
 * @param[out] transferred 实际传输字节数。
 * @param[out] error     失败时的 GetLastError()。
 * @return Completed / TimedOut / Failed。
 * @note 取消后必须等 I/O 真正完成再返回：overlapped 在栈上、事件在本次调用内复用，
 *       直接返回会让内核在函数返回之后往已失效的栈帧写完成状态。
 */
TransferState awaitTransfer(HANDLE pipe, OVERLAPPED& overlapped, HANDLE event,
                            Clock::time_point deadline, DWORD& transferred, DWORD& error)
{
    const DWORD waited = WaitForSingleObject(event, remainingMs(deadline));
    if (waited == WAIT_OBJECT_0) {
        if (GetOverlappedResult(pipe, &overlapped, &transferred, FALSE) != FALSE) {
            return TransferState::Completed;
        }
        const DWORD code = GetLastError();
        if (code == ERROR_OPERATION_ABORTED) {
            return TransferState::TimedOut;
        }
        error = code;
        return TransferState::Failed;
    }
    if (waited != WAIT_TIMEOUT) {
        error = GetLastError();
        return TransferState::Failed;
    }
    CancelIoEx(pipe, &overlapped);
    DWORD cancelled = 0;
    (void)GetOverlappedResult(pipe, &overlapped, &cancelled, TRUE);
    return TransferState::TimedOut;
}

/**
 * @brief 在已连接的管道上发一行、读回一行，全程受同一个截止时刻约束。
 * @param[in] pipe     已连接的重叠句柄。
 * @param[in] event    手动重置事件，供 OVERLAPPED 使用。
 * @param[in] request  请求行（不含换行）。
 * @param[in] deadline 截止时刻。
 * @return 成功时携带响应行（已去掉换行）；超时返回 Timeout，读写失败返回 IoError。
 */
HydrocapResult<std::string> exchange(HANDLE pipe, HANDLE event, std::string_view request,
                                   Clock::time_point deadline)
{
    std::string payload{request};
    payload.push_back('\n');

    OVERLAPPED sending{};
    sending.hEvent = event;
    ResetEvent(event);
    DWORD written = 0;
    if (WriteFile(pipe, payload.data(), static_cast<DWORD>(payload.size()), &written, &sending)
        == FALSE) {
        const DWORD code = GetLastError();
        if (code != ERROR_IO_PENDING) {
            return win32Error("cannot send the request", code, HydrocapErrorCode::IoError);
        }
        DWORD failure = 0;
        const TransferState state = awaitTransfer(pipe, sending, event, deadline, written, failure);
        if (state == TransferState::TimedOut) {
            return HydrocapStatus{HydrocapErrorCode::Timeout,
                                "the server did not take the request in time"};
        }
        if (state == TransferState::Failed) {
            return win32Error("cannot send the request", failure, HydrocapErrorCode::IoError);
        }
    }
    if (written != payload.size()) {
        return HydrocapStatus{HydrocapErrorCode::IoError, "the request was only partially written"};
    }

    std::string response;
    char buffer[4096]{};
    while (true) {
        OVERLAPPED receiving{};
        receiving.hEvent = event;
        ResetEvent(event);
        DWORD read = 0;
        if (ReadFile(pipe, buffer, sizeof(buffer), &read, &receiving) == FALSE) {
            const DWORD code = GetLastError();
            if (code != ERROR_IO_PENDING) {
                if (code == ERROR_BROKEN_PIPE || code == ERROR_PIPE_NOT_CONNECTED) {
                    break; // 服务端写完就断了：按已经读到的部分继续判
                }
                return win32Error("cannot read the response", code, HydrocapErrorCode::IoError);
            }
            DWORD failure = 0;
            const TransferState state =
                awaitTransfer(pipe, receiving, event, deadline, read, failure);
            if (state == TransferState::TimedOut) {
                return HydrocapStatus{HydrocapErrorCode::Timeout,
                                    "the server did not answer in time"};
            }
            if (state == TransferState::Failed) {
                if (failure == ERROR_BROKEN_PIPE || failure == ERROR_PIPE_NOT_CONNECTED) {
                    break;
                }
                return win32Error("cannot read the response", failure, HydrocapErrorCode::IoError);
            }
        }
        if (read == 0) {
            break; // 服务端断开
        }
        response.append(buffer, read);
        if (response.find('\n') != std::string::npos) {
            break;
        }
        if (response.size() > 64U * 1024U) {
            return HydrocapStatus{HydrocapErrorCode::IoError, "the response is unreasonably large"};
        }
    }

    const std::size_t newline = response.find('\n');
    if (newline == std::string::npos) {
        if (response.empty()) {
            return HydrocapStatus{HydrocapErrorCode::IoError, "the control pipe returned nothing"};
        }
        return response;
    }
    response.resize(newline);
    if (!response.empty() && response.back() == '\r') {
        response.pop_back();
    }
    return response;
}

} // namespace

std::string makePipeName(std::uint32_t pid)
{
    // 用进程号 + 单调计数器拼名字：同一台机器上多个 --start 各自有独立管道，
    // 不会因为重名互相顶掉；进程号也让人一眼看出是哪个 worker。
    static LONG s_counter = 0;
    const LONG sequence = InterlockedIncrement(&s_counter);
    char buffer[96]{};
    std::snprintf(buffer, sizeof(buffer), "\\\\.\\pipe\\hydrocap.%lu.%lx",
                  static_cast<unsigned long>(pid), static_cast<unsigned long>(sequence));
    return buffer;
}

HydrocapResult<std::string> pipeRequest(const std::string& pipeName, std::string_view request,
                                      std::uint32_t timeoutMs)
{
    const std::wstring wide = toWide(pipeName);
    if (wide.empty()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "管道名无法转换：" + pipeName};
    }

    // timeoutMs 是整个调用的总预算：连上、送达、读回一行都算在里面。以前只有
    // WaitNamedPipe 吃这个参数，之后的写入和读取都是同步的——服务端接了却不回
    // 一行时，--stop 传的 20 秒、--status 传的 3 秒全都不起作用，进程会一直卡着。
    const Clock::time_point deadline =
        Clock::now() + std::chrono::milliseconds{timeoutMs};

    // WaitNamedPipe 的语义值得记一笔：它在**超时内没有空闲实例**时返回 FALSE，
    // 而服务端正忙时恰恰是这个状态。所以这里按"等不到就报超时"，由调用方决定
    // 是降级读数还是重试，不在这里死等。
    if (WaitNamedPipeW(wide.c_str(), remainingMs(deadline)) == FALSE) {
        return win32Error("cannot wait for the control pipe " + pipeName, GetLastError(),
                          HydrocapErrorCode::Timeout);
    }

    // FILE_FLAG_OVERLAPPED：预算要覆盖读取，而同步句柄上的 ReadFile 没法取消。
    const HANDLE pipe = CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                    OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        return win32Error("cannot open the control pipe " + pipeName, GetLastError(),
                          HydrocapErrorCode::DeviceUnavailable);
    }

    const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (event == nullptr) {
        const DWORD code = GetLastError();
        CloseHandle(pipe);
        return win32Error("cannot create the pipe event", code, HydrocapErrorCode::IoError);
    }

    HydrocapResult<std::string> result = exchange(pipe, event, request, deadline);
    CloseHandle(event);
    CloseHandle(pipe);
    return result;
}

HydrocapResult<std::unique_ptr<HydrocapPipeServer>> HydrocapPipeServer::create(
    const std::string& pipeName)
{
    const std::wstring wide = toWide(pipeName);
    if (wide.empty()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "管道名无法转换：" + pipeName};
    }

    // FILE_FLAG_OVERLAPPED 同时服务于 ConnectNamedPipe、ReadFile 与 WriteFile：
    // 同步句柄在客户端静默或卡死时无法超时取消，worker 需要每 200 ms 回去刷新 session.json。
    const HANDLE pipe = CreateNamedPipeW(
        wide.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 4096, 4096, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        return win32Error("cannot create the control pipe " + pipeName, GetLastError(),
                          HydrocapErrorCode::IoError);
    }

    const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (event == nullptr) {
        const DWORD code = GetLastError();
        CloseHandle(pipe);
        return win32Error("cannot create the pipe event", code, HydrocapErrorCode::IoError);
    }

    return std::unique_ptr<HydrocapPipeServer>{new HydrocapPipeServer{pipe, event}};
}

HydrocapPipeServer::HydrocapPipeServer(void* handle, void* connectEvent) noexcept
    : m_pipe{handle}
    , m_connectEvent{connectEvent}
{
}

HydrocapPipeServer::~HydrocapPipeServer()
{
    if (m_pipe != nullptr) {
        DisconnectNamedPipe(static_cast<HANDLE>(m_pipe));
        CloseHandle(static_cast<HANDLE>(m_pipe));
    }
    if (m_connectEvent != nullptr) {
        CloseHandle(static_cast<HANDLE>(m_connectEvent));
    }
}

void HydrocapPipeServer::abandonClient() noexcept
{
    if (m_pipe != nullptr) {
        // 客户端已经走了，DisconnectNamedPipe 会把缓冲里剩下的半行丢掉并复位实例；
        // 它此时返回 ERROR_PIPE_NOT_CONNECTED 是正常现象，不需要处理。
        (void)DisconnectNamedPipe(static_cast<HANDLE>(m_pipe));
    }
    m_connected = false;
}

HydrocapResult<std::string> HydrocapPipeServer::receive(std::uint32_t timeoutMs)
{
    if (m_pipe == nullptr || m_connectEvent == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "the pipe server is not open"};
    }
    const HANDLE pipe = static_cast<HANDLE>(m_pipe);
    const HANDLE event = static_cast<HANDLE>(m_connectEvent);

    if (!m_connected) {
        OVERLAPPED overlapped{};
        overlapped.hEvent = event;
        ResetEvent(event);
        if (ConnectNamedPipe(pipe, &overlapped) == FALSE) {
            const DWORD code = GetLastError();
            if (code == ERROR_PIPE_CONNECTED) {
                // 客户端在我们调用 ConnectNamedPipe 之前就接上了，这是正常竞态。
                m_connected = true;
            } else if (code == ERROR_IO_PENDING) {
                const DWORD waited = WaitForSingleObject(event, timeoutMs);
                if (waited != WAIT_OBJECT_0) {
                    // 超时：取消后必须等这次 I/O 真正完成才能返回。overlapped 在栈上、
                    // 事件是长期复用的成员——直接 return 会让内核在函数返回之后把完成
                    // 状态写进已经失效的栈帧，而下一次 receive() 又 ResetEvent 同一个
                    // 事件，旧操作的完成信号会被误认成"新客户端连上了"。worker 每 200 ms
                    // 走一遍这里，这条竞态是常态而不是理论风险。
                    CancelIoEx(pipe, &overlapped);
                    DWORD cancelled = 0;
                    (void)GetOverlappedResult(pipe, &overlapped, &cancelled, TRUE);
                    return HydrocapStatus{HydrocapErrorCode::Timeout, "no client connected"};
                }
                DWORD transferred = 0;
                if (GetOverlappedResult(pipe, &overlapped, &transferred, FALSE) == FALSE) {
                    const DWORD failure = GetLastError();
                    if (failure == ERROR_OPERATION_ABORTED) {
                        return HydrocapStatus{HydrocapErrorCode::Timeout, "no client connected"};
                    }
                    return win32Error("cannot accept the client", failure,
                                      HydrocapErrorCode::IoError);
                }
                m_connected = true;
            } else {
                // 232（ERROR_NO_DATA，"管道正在被关闭"）：客户端连上之后、服务端还没
                // accept 就走了。实测这时缓冲里它写的半行仍然读得到，所以按"已连接"往下
                // 读；读不到就由下面的分支当作"客户端走了"复位实例。
                // 其余两种码同样意味着对端已经不在，交给同一个分支处理。
                if (code == ERROR_NO_DATA || code == ERROR_BROKEN_PIPE
                    || code == ERROR_PIPE_NOT_CONNECTED) {
                    m_connected = true;
                } else {
                    return win32Error("cannot accept the client", code,
                                      HydrocapErrorCode::IoError);
                }
            }
        } else {
            m_connected = true;
        }
    }

    const auto readDeadline =
        Clock::now() + std::chrono::milliseconds{std::max<std::uint32_t>(timeoutMs, 250U)};
    std::string request;
    char buffer[1024]{};
    while (true) {
        OVERLAPPED overlapped{};
        overlapped.hEvent = event;
        ResetEvent(event);
        DWORD read = 0;
        if (ReadFile(pipe, buffer, sizeof(buffer), &read, &overlapped) == FALSE) {
            const DWORD code = GetLastError();
            if (code == ERROR_IO_PENDING) {
                DWORD error = 0;
                const TransferState state =
                    awaitTransfer(pipe, overlapped, event, readDeadline, read, error);
                if (state == TransferState::TimedOut) {
                    abandonClient();
                    return HydrocapStatus{HydrocapErrorCode::Timeout,
                                          "timed out waiting for the client request"};
                }
                if (state == TransferState::Failed) {
                    abandonClient();
                    if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED
                        || error == ERROR_NO_DATA) {
                        return HydrocapStatus{HydrocapErrorCode::IoError, "the client went away"};
                    }
                    return win32Error("cannot read the request", error, HydrocapErrorCode::IoError);
                }
            } else if (code == ERROR_BROKEN_PIPE || code == ERROR_PIPE_NOT_CONNECTED
                       || code == ERROR_NO_DATA) {
                abandonClient();
                return HydrocapStatus{HydrocapErrorCode::IoError, "the client went away"};
            } else {
                abandonClient();
                return win32Error("cannot read the request", code, HydrocapErrorCode::IoError);
            }
        }
        if (read == 0) {
            abandonClient();
            return HydrocapStatus{HydrocapErrorCode::IoError, "the client went away"};
        }
        request.append(buffer, read);
        const std::size_t newline = request.find('\n');
        if (newline != std::string::npos) {
            request.resize(newline);
            if (!request.empty() && request.back() == '\r') {
                request.pop_back();
            }
            return request;
        }
        if (request.size() > 64U * 1024U) {
            abandonClient();
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "the request is too large"};
        }
    }
}

HydrocapStatus HydrocapPipeServer::reply(std::string_view line)
{
    if (m_pipe == nullptr || m_connectEvent == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "the pipe server is not open"};
    }
    const HANDLE pipe = static_cast<HANDLE>(m_pipe);
    const HANDLE event = static_cast<HANDLE>(m_connectEvent);

    const auto writeDeadline = Clock::now() + std::chrono::milliseconds{3000};
    std::string payload{line};
    payload.push_back('\n');
    OVERLAPPED overlapped{};
    overlapped.hEvent = event;
    ResetEvent(event);
    DWORD written = 0;
    BOOL ok = WriteFile(pipe, payload.data(), static_cast<DWORD>(payload.size()), &written,
                        &overlapped);
    DWORD writeError = ok == FALSE ? GetLastError() : ERROR_SUCCESS;
    bool timedOut = false;
    if (ok == FALSE && writeError == ERROR_IO_PENDING) {
        const TransferState state =
            awaitTransfer(pipe, overlapped, event, writeDeadline, written, writeError);
        ok = state == TransferState::Completed ? TRUE : FALSE;
        if (state == TransferState::TimedOut) {
            timedOut = true;
        }
    }
    if (ok != FALSE) {
        // 不用无超时的 FlushFileBuffers：对端若永远不读响应，FlushFileBuffers 会永久挂死。
        // 协议是一问一答（客户端读完响应即 CloseHandle），挂一次带截止时刻的重叠 1 字节读：
        // 正常客户端读完关句柄时立即返回 ERROR_BROKEN_PIPE；卡死的客户端在 writeDeadline 到点取消。
        char eofProbe = 0;
        OVERLAPPED eofOverlapped{};
        eofOverlapped.hEvent = event;
        ResetEvent(event);
        DWORD probeRead = 0;
        if (ReadFile(pipe, &eofProbe, 1, &probeRead, &eofOverlapped) == FALSE
            && GetLastError() == ERROR_IO_PENDING) {
            DWORD probeError = ERROR_SUCCESS;
            const TransferState probeState =
                awaitTransfer(pipe, eofOverlapped, event, writeDeadline, probeRead, probeError);
            if (probeState == TransferState::TimedOut) {
                timedOut = true;
            }
        }
    }
    DisconnectNamedPipe(pipe);
    m_connected = false;

    if (timedOut) {
        return HydrocapStatus{HydrocapErrorCode::Timeout,
                              "timed out waiting for the client to receive the response"};
    }
    if (ok == FALSE) {
        return win32Error("cannot send the response", writeError, HydrocapErrorCode::IoError);
    }
    if (written != payload.size()) {
        return HydrocapStatus{HydrocapErrorCode::IoError, "the response was only partially written"};
    }
    return {};
}

} // namespace hydrocap::ipc
