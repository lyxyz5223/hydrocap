#pragma once

/**
 * @file hydrocaplipipe.h
 * @brief 控制通道：一个命名管道，一次连接一问一答。
 *
 * 形状由需求 §7.3 与 D7 定：`\\.\pipe\hydrocap.<pid>.<id>`，行分隔的 JSON。
 * 为什么不做长连接：三次调用是三个进程，每个进程只问一句话，长连接要处理心跳、
 * 半关闭、重连——收益是零，复杂度全落在"偶尔才断"的路径上。
 *
 * 为什么请求用行分隔而不是定长：写侧只有我们，读侧按 `\n` 切足够；定长要处理
 * "长度写了一半"，反而多一条失败路径。
 */

#include "hydrocap/core/hydrocapresult.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace hydrocap::ipc {

/**
 * @brief 生成一个管道全名。
 * @param[in] pid 服务端进程号，用于让并发调试时能一眼看出归属。
 * @return 形如 `\\.\pipe\hydrocap.1234.5f3a`，恒不为空。
 */
[[nodiscard]] std::string makePipeName(std::uint32_t pid);

/**
 * @brief 发一次请求并读回一行响应。
 * @param[in] pipeName 管道全名。
 * @param[in] request  请求行（不含换行，函数自己补）。
 * @param[in] timeoutMs 整个调用的总预算：等空闲实例、送达请求、读回一行都算在里面。
 * @return 成功时携带响应行（已去掉 `\n`）；连不上返回 DeviceUnavailable，
 *         超时返回 Timeout，读写失败返回 IoError。
 * @note 读取走重叠 I/O：服务端接了连接却不回一行时，函数在预算用尽后返回 Timeout，
 *       不会一直等下去。
 */
[[nodiscard]] HydrocapResult<std::string> pipeRequest(const std::string& pipeName,
                                                    std::string_view request,
                                                    std::uint32_t timeoutMs);

/**
 * @brief 管道服务端：串行处理连接。
 * @note 不是线程安全的，调用方（worker）只在一个线程里用它。
 */
class HydrocapPipeServer {
public:
    /**
     * @brief 创建并开始监听。
     * @param[in] pipeName 管道全名。
     * @return 成功时携带服务端；失败返回 IoError。
     */
    [[nodiscard]] static HydrocapResult<std::unique_ptr<HydrocapPipeServer>> create(
        const std::string& pipeName);

    ~HydrocapPipeServer();

    HydrocapPipeServer(const HydrocapPipeServer&) = delete;
    HydrocapPipeServer& operator=(const HydrocapPipeServer&) = delete;

    /**
     * @brief 等一个连接并读一行请求。
     * @param[in] timeoutMs 等待客户端连接的时限（毫秒）。连接后的读取超时单独计时，
     *                       取此值与 250 毫秒中的较大值。
     * @return 成功时携带请求行。连接或读取超时返回 Timeout。
     * @note 读取超时会断开当前客户端并丢弃未完成的请求，下次调用可接收新连接。
     */
    [[nodiscard]] HydrocapResult<std::string> receive(std::uint32_t timeoutMs);

    /**
     * @brief 回一行并断开本次连接。
     * @param[in] line 响应内容（不含换行）。
     * @return 成功返回空状态。写入和等待客户端关闭连接共用 3 秒时限，超时返回 Timeout。
     *         写入失败返回 IoError，服务端未打开返回 FailedPrecondition。
     */
    HydrocapStatus reply(std::string_view line);

private:
    HydrocapPipeServer(void* handle, void* connectEvent) noexcept;

    /**
     * @brief 把"客户端半路消失"的实例复位，好让下一个客户端连得上。
     * @note 只置 `m_connected = false` 是不够的：Win32 要求换客户端之前必须
     *       DisconnectNamedPipe 复位实例，否则句柄一直停在"已连接"状态，
     *       下一次 ConnectNamedPipe 立刻返回 ERROR_PIPE_CONNECTED（假连接），
     *       ReadFile 又立刻报 ERROR_BROKEN_PIPE——控制通道就此永久失效。
     */
    void abandonClient() noexcept;

    void* m_pipe{nullptr};      /**< 管道句柄（HANDLE）。 */
    void* m_connectEvent{nullptr}; /**< 连接用的重叠事件（HANDLE）。 */
    bool m_connected{false};    /**< 当前是否有已连接的客户端。 */
};

} // namespace hydrocap::ipc
