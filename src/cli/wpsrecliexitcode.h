#pragma once

/**
 * @file wpsrecliexitcode.h
 * @brief CLI 退出码：需求文档 §5.7.5 那张表在代码里只允许有这一份。
 *
 * 为什么单独一个头：退出码是**对外契约**，评测脚本按下标判断成败。散在 main、worker、
 * 参数解析里迟早会出现"同一个原因两处映射不同"，而那种错误在脚本里表现为
 * "偶尔失败"，最难查。所有返回值都必须经过 exitCodeFor()。
 */

#include "wpsrec/core/wpsrecstatus.h"

namespace wpsrec::cli {

/**
 * @brief 进程退出码。
 * @note 1 不在需求表里，但进程失败时不能返回 0；无法归类的内部错误走这一档。
 */
enum class WpsRecExitCode : int {
    Ok = 0,                /**< 成功。 */
    Failure = 1,           /**< 未归类的失败（实现 bug、异常）。 */
    Usage = 2,             /**< 参数错误：未知子命令、取值越界、缺必填项。 */
    DeviceUnavailable = 3, /**< 无可用屏幕 / 麦克风 / 回环设备，或设备被独占。 */
    OutputFailed = 4,      /**< 目录不可写、磁盘满、容器不支持。 */
    StateConflict = 5,     /**< 重复 --start、无录制时 --stop、单实例冲突。 */
    Interrupted = 130,     /**< Ctrl+C 之后已优雅收尾。 */
};

/**
 * @brief 退出码转整数。
 * @param[in] code 退出码。
 * @return 交给进程退出用的整数。
 */
[[nodiscard]] constexpr int exitValue(WpsRecExitCode code) noexcept
{
    return static_cast<int>(code);
}

/**
 * @brief 把会话/采集/封装层的错误码映射成退出码。
 * @param[in] status 失败状态；成功时返回 Ok。
 * @return 对应的进程退出码。
 * @note 映射依据需求 §5.7.5 的"触发场景"一列，不是按错误码名字猜的：
 *       FailedPrecondition 与 AlreadyExists 都归"状态冲突"（重复 start、单实例冲突）；
 *       NotSupported 归"输出失败"（容器/编码不受支持时产物出不来）；
 *       DeviceBusy 与 DeviceUnavailable 同类（设备被独占）。
 */
[[nodiscard]] inline WpsRecExitCode exitCodeFor(const WpsRecStatus& status) noexcept
{
    if (status.ok()) {
        return WpsRecExitCode::Ok;
    }
    switch (status.code()) {
    case WpsRecErrorCode::Ok: return WpsRecExitCode::Ok;
    case WpsRecErrorCode::InvalidArgument: return WpsRecExitCode::Usage;
    case WpsRecErrorCode::DeviceUnavailable:
    case WpsRecErrorCode::DeviceBusy: return WpsRecExitCode::DeviceUnavailable;
    case WpsRecErrorCode::FailedPrecondition:
    case WpsRecErrorCode::AlreadyExists: return WpsRecExitCode::StateConflict;
    case WpsRecErrorCode::NotSupported:
    case WpsRecErrorCode::PermissionDenied:
    case WpsRecErrorCode::EncodeFailed:
    case WpsRecErrorCode::MuxFailed:
    case WpsRecErrorCode::IoError: return WpsRecExitCode::OutputFailed;
    case WpsRecErrorCode::Cancelled: return WpsRecExitCode::Interrupted;
    case WpsRecErrorCode::Timeout:
    case WpsRecErrorCode::Internal: return WpsRecExitCode::Failure;
    }
    return WpsRecExitCode::Failure;
}

/**
 * @brief 取退出码的可读说明，写 stderr 用。
 * @param[in] code 退出码。
 * @return 静态存储期的说明文本。
 */
[[nodiscard]] constexpr const char* exitCodeText(WpsRecExitCode code) noexcept
{
    switch (code) {
    case WpsRecExitCode::Ok: return "ok";
    case WpsRecExitCode::Failure: return "internal failure";
    case WpsRecExitCode::Usage: return "invalid arguments";
    case WpsRecExitCode::DeviceUnavailable: return "capture device unavailable";
    case WpsRecExitCode::OutputFailed: return "output failed";
    case WpsRecExitCode::StateConflict: return "recording state conflict";
    case WpsRecExitCode::Interrupted: return "interrupted";
    }
    return "unknown";
}

} // namespace wpsrec::cli
