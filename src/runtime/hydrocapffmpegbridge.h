#pragma once

namespace hydrocap::runtime {

/**
 * @brief 把 FFmpeg 的日志回调接到本进程的异步日志后端。
 *
 * 进程内只安装一次。原生探测代码仍可通过 av_log_set_level 暂时静默；
 * 是否写入文件、是否输出到控制台由统一日志过滤决定。没有日志会话时丢弃，
 * 不写 stderr。必须在第一次创建 FFmpeg 上下文前调用。
 */
void installFfmpegLogBridge() noexcept;

} // namespace hydrocap::runtime
