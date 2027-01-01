// 命名管道一问一答的测试。
//
// worker 每 200 ms 调一次 receive()、超时就用 CancelIoEx 取消挂起的连接。这条路径
// 出问题时的表现是"偶发收不到 --stop"，只在压力下复现，所以要把超时后**继续可用**
// 也写成断言：取消之后没有等 I/O 完成的话，下一次连接会被旧操作的完成信号顶掉。

#include "ipc/hydrocaplipipe.h"

#include <gtest/gtest.h>

#include <windows.h>

#include <chrono>
#include <string>
#include <thread>

namespace hydrocap::ipc {
namespace {

/**
 * @brief 一个只在本进程内唯一的管道名。
 * @return 形如 `\\.\pipe\hydrocap.test.<pid>.<n>`。
 */
std::string uniquePipeName()
{
    static LONG s_counter = 0;
    const LONG sequence = InterlockedIncrement(&s_counter);
    return "\\\\.\\pipe\\hydrocap.test." + std::to_string(::GetCurrentProcessId()) + "."
        + std::to_string(sequence);
}

/**
 * @brief 管道名全是 ASCII，逐字符扩宽即可。
 */
std::wstring widen(const std::string& text)
{
    return std::wstring(text.begin(), text.end());
}

/**
 * @brief 在后台线程发一次请求，把应答或失败原因带回来。
 */
class ClientCall {
public:
    ClientCall(std::string name, std::string request, std::uint32_t timeoutMs)
        : m_thread{[this, name = std::move(name), request = std::move(request), timeoutMs] {
            const auto response = pipeRequest(name, request, timeoutMs);
            m_ok = response.ok();
            m_code = m_ok ? HydrocapErrorCode::Ok : response.status().code();
            m_text = m_ok ? response.value() : std::string{response.status().message()};
        }}
    {
    }

    ~ClientCall()
    {
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }

    ClientCall(const ClientCall&) = delete;
    ClientCall& operator=(const ClientCall&) = delete;

    /** @brief 等客户端结束。 */
    void join()
    {
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }

    /** @brief 是否成功拿到应答。 @return true 表示成功。 */
    [[nodiscard]] bool ok() const noexcept { return m_ok; }
    /** @brief 失败时的错误码。 @return 成功时为 Ok。 */
    [[nodiscard]] HydrocapErrorCode code() const noexcept { return m_code; }
    /** @brief 应答或错误文本。 @return 文本。 */
    [[nodiscard]] const std::string& text() const noexcept { return m_text; }

private:
    std::thread m_thread;
    bool m_ok{false};
    HydrocapErrorCode m_code{HydrocapErrorCode::Ok};
    std::string m_text;
};

TEST(PipeTest, RequestAndResponseRoundTrip)
{
    const std::string name = uniquePipeName();
    auto server = HydrocapPipeServer::create(name);
    ASSERT_TRUE(server.ok()) << server.status().message();

    ClientCall client{name, R"({"cmd":"status"})", 3000};
    const auto received = server.value()->receive(3000);
    ASSERT_TRUE(received.ok()) << received.status().message();
    EXPECT_EQ(received.value(), R"({"cmd":"status"})");

    ASSERT_TRUE(server.value()->reply(R"({"state":"recording"})").ok());
    client.join();
    EXPECT_TRUE(client.ok());
    EXPECT_EQ(client.text(), R"({"state":"recording"})");
}

TEST(PipeTest, TimeoutLeavesTheServerUsableForTheNextClient)
{
    const std::string name = uniquePipeName();
    auto server = HydrocapPipeServer::create(name);
    ASSERT_TRUE(server.ok()) << server.status().message();

    // 第一次：没有客户端，必须超时返回而不是挂死。
    const auto timedOut = server.value()->receive(100);
    ASSERT_FALSE(timedOut.ok());
    EXPECT_EQ(timedOut.status().code(), HydrocapErrorCode::Timeout);

    // 第二次：取消过挂起的连接之后，同一个 server 仍然要能接住新客户端。
    ClientCall client{name, R"({"cmd":"stop"})", 3000};
    const auto received = server.value()->receive(3000);
    ASSERT_TRUE(received.ok()) << received.status().message();
    EXPECT_EQ(received.value(), R"({"cmd":"stop"})");
    ASSERT_TRUE(server.value()->reply(R"({"ok":true})").ok());
    client.join();
    EXPECT_TRUE(client.ok());
    EXPECT_EQ(client.text(), R"({"ok":true})");
}

TEST(PipeTest, ConsecutiveRequestsOnTheSameServer)
{
    const std::string name = uniquePipeName();
    auto server = HydrocapPipeServer::create(name);
    ASSERT_TRUE(server.ok()) << server.status().message();

    for (int round = 0; round < 3; ++round) {
        const std::string request = "{\"round\":" + std::to_string(round) + "}";
        ClientCall client{name, request, 3000};
        const auto received = server.value()->receive(3000);
        ASSERT_TRUE(received.ok()) << "round " << round << ": " << received.status().message();
        EXPECT_EQ(received.value(), request);
        ASSERT_TRUE(server.value()->reply("{\"ok\":true}").ok()) << "round " << round;
        client.join();
        ASSERT_TRUE(client.ok()) << "round " << round << ": " << client.text();
    }
}

TEST(PipeTest, ClientThatVanishesMidRequestLeavesTheServerUsable)
{
    const std::string name = uniquePipeName();
    auto server = HydrocapPipeServer::create(name);
    ASSERT_TRUE(server.ok()) << server.status().message();

    // 客户端连上、只写了半行就消失：被 Ctrl+C / 被杀掉的 --status 就是这个样子。
    // 服务端会读到 ERROR_BROKEN_PIPE。
    {
        const HANDLE client = ::CreateFileW(widen(name).c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                                            nullptr, OPEN_EXISTING, 0, nullptr);
        ASSERT_NE(client, INVALID_HANDLE_VALUE);
        DWORD written = 0;
        const char partial[]{'{', '"', 'c', 'm', 'd', '"', ':'};
        ASSERT_NE(::WriteFile(client, partial, sizeof(partial), &written, nullptr), FALSE);
        ::CloseHandle(client);
    }

    const auto broken = server.value()->receive(3000);
    ASSERT_FALSE(broken.ok());
    EXPECT_EQ(broken.status().code(), HydrocapErrorCode::IoError);

    // 回归：以前这里只置 m_connected = false，没 DisconnectNamedPipe。实例一直停在
    // "已连接"，下一次 ConnectNamedPipe 立刻假成功、ReadFile 立刻报 broken pipe——
    // 控制通道永久失效，录制只能靠任务管理器结束。
    ClientCall next{name, R"({"cmd":"status"})", 3000};
    const auto received = server.value()->receive(3000);
    ASSERT_TRUE(received.ok()) << received.status().message();
    EXPECT_EQ(received.value(), R"({"cmd":"status"})");
    ASSERT_TRUE(server.value()->reply(R"({"ok":true})").ok());
    next.join();
    EXPECT_TRUE(next.ok()) << next.text();
}

TEST(PipeTest, EmptyPipeNameIsRejectedInsteadOfTouchingTheWrongPipe)
{
    const auto response = pipeRequest("", R"({"cmd":"status"})", 100);
    ASSERT_FALSE(response.ok());
    EXPECT_EQ(response.status().code(), HydrocapErrorCode::InvalidArgument);
}

TEST(PipeTest, MissingPipeReportsTimeoutInsteadOfBlockingForever)
{
    const auto response = pipeRequest(uniquePipeName(), R"({"cmd":"status"})", 200);
    ASSERT_FALSE(response.ok());
    EXPECT_EQ(response.status().code(), HydrocapErrorCode::Timeout);
}

TEST(PipeTest, ClientGivesUpWhenTheServerAcceptsButNeverAnswers)
{
    const std::string name = uniquePipeName();
    auto server = HydrocapPipeServer::create(name);
    ASSERT_TRUE(server.ok()) << server.status().message();

    // 服务端接住连接、收到请求，然后一声不响。--stop/--status 卡住就是这个样子：
    // 以前 timeoutMs 只管到 WaitNamedPipe 为止，读响应是同步的，服务端不回就永远等。
    const auto start = std::chrono::steady_clock::now();
    ClientCall client{name, R"({"cmd":"stop"})", 300};
    const auto received = server.value()->receive(3000);
    ASSERT_TRUE(received.ok()) << received.status().message();
    EXPECT_EQ(received.value(), R"({"cmd":"stop"})");
    client.join();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);

    EXPECT_FALSE(client.ok());
    EXPECT_EQ(client.code(), HydrocapErrorCode::Timeout) << client.text();
    EXPECT_LT(elapsed.count(), 3000) << "预算 300 ms，实际等了 " << elapsed.count() << " ms";
}

TEST(PipeTest, ServerTimesOutSilentClientAndStaysUsable)
{
    const std::string name = uniquePipeName();
    auto server = HydrocapPipeServer::create(name);
    ASSERT_TRUE(server.ok()) << server.status().message();

    // 恶意或挂死的客户端连上管道后不发任何字节（也没有换行）。
    const HANDLE silentClient = ::CreateFileW(
        widen(name).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(silentClient, INVALID_HANDLE_VALUE);

    const auto start = std::chrono::steady_clock::now();
    const auto timedOut = server.value()->receive(250);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    ::CloseHandle(silentClient);

    ASSERT_FALSE(timedOut.ok());
    EXPECT_EQ(timedOut.status().code(), HydrocapErrorCode::Timeout);
    EXPECT_LT(elapsed.count(), 2000) << "静默客户端应尽快超时释放，实际耗时 " << elapsed.count() << " ms";

    // 超时丢弃坏客户端后，服务端必须立即恢复可服务状态。
    ClientCall next{name, R"({"cmd":"status"})", 3000};
    const auto received = server.value()->receive(3000);
    ASSERT_TRUE(received.ok()) << received.status().message();
    EXPECT_EQ(received.value(), R"({"cmd":"status"})");
    ASSERT_TRUE(server.value()->reply(R"({"state":"recording"})").ok());
    next.join();
    EXPECT_TRUE(next.ok()) << next.text();
    EXPECT_EQ(next.text(), R"({"state":"recording"})");
}

TEST(PipeTest, ServerDoesNotHangForeverWhenClientNeverReadsReply)
{
    const std::string name = uniquePipeName();
    auto server = HydrocapPipeServer::create(name);
    ASSERT_TRUE(server.ok()) << server.status().message();

    // 恶意/卡死客户端发完请求行后永远不读响应也不关句柄；reply() 必须在超时内返回。
    const HANDLE stalledClient = ::CreateFileW(
        widen(name).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(stalledClient, INVALID_HANDLE_VALUE);
    const std::string request = "{\"cmd\":\"status\"}\n";
    DWORD written = 0;
    ASSERT_NE(::WriteFile(stalledClient, request.data(), static_cast<DWORD>(request.size()),
                          &written, nullptr),
              FALSE);

    const auto received = server.value()->receive(3000);
    ASSERT_TRUE(received.ok()) << received.status().message();

    const auto start = std::chrono::steady_clock::now();
    const HydrocapStatus replied = server.value()->reply(R"({"state":"recording"})");
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    ::CloseHandle(stalledClient);

    EXPECT_EQ(replied.code(), HydrocapErrorCode::Timeout) << replied.message();
    EXPECT_LT(elapsed.count(), 5000)
        << "reply() 不应在卡死客户端上无限阻塞，实际耗时 " << elapsed.count() << " ms";

    // 断开坏客户端后，下一个正常客户端仍可收发。
    ClientCall next{name, R"({"cmd":"status"})", 3000};
    const auto nextReq = server.value()->receive(3000);
    ASSERT_TRUE(nextReq.ok()) << nextReq.status().message();
    ASSERT_TRUE(server.value()->reply(R"({"state":"idle"})").ok());
    next.join();
    EXPECT_TRUE(next.ok()) << next.text();
    EXPECT_EQ(next.text(), R"({"state":"idle"})");
}

} // namespace
} // namespace hydrocap::ipc
