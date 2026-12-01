#pragma once

/**
 * @file wpsrecliparser.h
 * @brief 命令行解析：把 argv 变成"一个子命令 + 一份录制配置"。
 *
 * 这个文件刻意不碰设备、不碰会话、不碰文件系统以外的任何东西——它只做三件事：
 * 认子命令、校验取值、把参数翻译成 `WpsRecRecordingConfig`。这样"参数错了返回 2"
 * 这条需求可以完全用单元测试钉住，不需要屏幕也不需要 FFmpeg。
 *
 * 认不出来的东西一律报错，不静默忽略：CLI 的调用方是脚本，把写错的参数当成没写
 * 会产出"命令成功但结果不是要的"——那比失败难查得多。
 */

#include "ipc/wpsrecrecoverypolicy.h"
#include "wpsrec/config/wpsrecrecordingconfig.h"
#include "wpsrec/core/wpsrecresult.h"

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

namespace wpsrec::cli {

// 恢复策略的定义搬到了 src/ipc（GUI 的"发现未完成录制"提示与 CLI 共用同一套取值）。
// 这里引入名字是为了让配置字段与解析分支保持 `WpsRecRecoveryPolicy::Keep` 这种写法。
using ipc::WpsRecRecoveryPolicy;

/**
 * @brief 子命令。六个之间互斥，必须恰好指定一个。
 */
enum class WpsRecCliCommand : int {
    Version, /**< 打印版本号后退出。 */
    Record,  /**< 前台录制指定时长。 */
    Start,   /**< 起后台录制并立即返回。 */
    Stop,    /**< 停止后台录制。 */
    Status,  /**< 打印一行 JSON。 */
    Recover, /**< 给残留的 `.part` 收尾，策略由命令行决定。 */
};

/**
 * @brief 子命令转稳定字符串。
 * @param[in] command 子命令。
 * @return 小写短名，日志与错误信息用。
 */
[[nodiscard]] constexpr const char* commandName(WpsRecCliCommand command) noexcept
{
    switch (command) {
    case WpsRecCliCommand::Version: return "version";
    case WpsRecCliCommand::Record: return "record";
    case WpsRecCliCommand::Start: return "start";
    case WpsRecCliCommand::Stop: return "stop";
    case WpsRecCliCommand::Status: return "status";
    case WpsRecCliCommand::Recover: return "recover";
    }
    return "unknown";
}

/**
 * @brief 解析结果。
 */
struct WpsRecCliRequest {
    WpsRecCliCommand command{WpsRecCliCommand::Version}; /**< 子命令。 */

    /**
     * @brief 完整录制配置。
     * @note 只有 Record / Start 会用到；默认值已经按需求 §5.7.2 填好
     *       （1920x1080 / 30 fps / 画质档 / 无音频），`--output` 决定目录、文件名与容器。
     */
    config::WpsRecRecordingConfig config{};

    /**
     * @brief 解析期间做过的、需要告诉用户的自动调整。
     * @note 目前是两种：容器存不了用户指定的音频编码（已自动换掉）、纯音频容器
     *       （已自动关掉视频）。这类调整**不能静默**——用户以为录出来的是 aac、
     *       实际是 mp3，事后对不上会以为程序有 bug。由 CLI 在开始录制前打印。
     */
    std::vector<std::string> appliedNotices;

    /** @brief `--record` 的录制时长；其它子命令为 0。 */
    std::chrono::seconds duration{0};

    /** @brief `--verbose`：把逐条统计打到 stderr。 */
    bool verbose{false};

    /**
     * @brief `--worker`：本进程是被 `--start` 拉起来的后台录制者。
     * @note 内部参数，不在需求 §5.7.2 的参数表里；写错时按参数错误处理。
     */
    bool worker{false};

    /**
     * @brief `--pipe`：worker 监听的管道全名。
     * @note 由 `--start` 生成并传下来。worker 用它建管道，`--start` 用同一个名字等就绪。
     */
    std::string pipeName{};

    /**
     * @brief `--recover` 的策略；其它子命令不使用。
     * @note 默认 `Keep`：成品已存在时两份都留，只报告。想动手必须显式指定。
     */
    WpsRecRecoveryPolicy recoveryPolicy{WpsRecRecoveryPolicy::Keep};

    /** @brief `--recover` 的扫描目录（`--dir`），默认当前工作目录。 */
    std::filesystem::path recoveryDirectory{"."};
};

/**
 * @brief 解析命令行。
 * @param[in] args argv 的 UTF-8 形式，`args[0]` 是程序名（会被跳过）。
 * @return 成功时携带请求；失败时携带 `InvalidArgument`（退出码 2）或
 *         `NotSupported`（`--output` 的扩展名不是 mp4/mkv，退出码 4）。
 * @note `--output` 只给文件名时按**当前工作目录**解析；没给 `--output` 时目录就是当前
 *       工作目录、文件名用 `wpsrec_{date}_{time}` 模板。默认值都写在这里，入口不再各设一套。
 */
[[nodiscard]] WpsRecResult<WpsRecCliRequest> parseArguments(const std::vector<std::string>& args);

} // namespace wpsrec::cli
