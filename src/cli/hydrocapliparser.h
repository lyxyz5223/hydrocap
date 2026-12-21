#pragma once

/**
 * @file hydrocapliparser.h
 * @brief 命令行解析：把 argv 变成"一个子命令 + 一份录制配置"。
 *
 * 这个文件刻意不碰设备、不碰会话、不碰文件系统以外的任何东西——它只做三件事：
 * 认子命令、校验取值、把参数翻译成 `HydrocapRecordingConfig`。这样"参数错了返回 2"
 * 这条需求可以完全用单元测试钉住，不需要屏幕也不需要 FFmpeg。
 *
 * 认不出来的东西一律报错，不静默忽略：CLI 的调用方是脚本，把写错的参数当成没写
 * 会产出"命令成功但结果不是要的"——那比失败难查得多。
 */

#include "ipc/hydrocaprecoverypolicy.h"
#include "hydrocap/config/hydrocaprecordingconfig.h"
#include "hydrocap/core/hydrocapresult.h"
#include "hydrocap/media/hydrocaptimebase.h"
#include "hydrocap/port/ihydrocaplogger.h"

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

namespace hydrocap::cli {

// 恢复策略的定义搬到了 src/ipc（GUI 的"发现未完成录制"提示与 CLI 共用同一套取值）。
// 这里引入名字是为了让配置字段与解析分支保持 `HydrocapRecoveryPolicy::Keep` 这种写法。
using ipc::HydrocapRecoveryPolicy;

/**
 * @brief 互斥的子命令。
 *
 * 除设备查询和录制生命周期外，还有三个剪辑命令（FR-B5-3/4/5）：
 * 裁剪首尾、按时间点拆分、多段合并。剪辑组不碰录制锁，录制进程在跑时也能剪
 * 已有文件——这也是把它们做成独立子命令、而不是挂在 `--record` 上的原因。
 */
enum class HydrocapCliCommand : int {
    Help,
    Devices,
    Version, /**< 打印版本号后退出。 */
    Record,  /**< 前台录制指定时长。 */
    Start,   /**< 起后台录制并立即返回。 */
    Stop,    /**< 停止后台录制。 */
    Status,  /**< 打印一行 JSON。 */
    Recover, /**< 给残留的 `.part` 收尾，策略由命令行决定。 */
    Trim,    /**< 掐掉首尾，保留 `--begin` ~ `--end` 一段。 */
    Split,   /**< 在若干时间点切成若干段。 */
    Join,    /**< 把多段参数一致的文件拼成一条。 */
};

/**
 * @brief 子命令转稳定字符串。
 * @param[in] command 子命令。
 * @return 小写短名，日志与错误信息用。
 */
[[nodiscard]] constexpr const char* commandName(HydrocapCliCommand command) noexcept
{
    switch (command) {
    case HydrocapCliCommand::Help: return "help";
    case HydrocapCliCommand::Devices: return "devices";
    case HydrocapCliCommand::Version: return "version";
    case HydrocapCliCommand::Record: return "record";
    case HydrocapCliCommand::Start: return "start";
    case HydrocapCliCommand::Stop: return "stop";
    case HydrocapCliCommand::Status: return "status";
    case HydrocapCliCommand::Recover: return "recover";
    case HydrocapCliCommand::Trim: return "trim";
    case HydrocapCliCommand::Split: return "split";
    case HydrocapCliCommand::Join: return "join";
    }
    return "unknown";
}

/**
 * @brief 该子命令是否属于剪辑组。
 * @param[in] command 子命令。
 * @return true 表示 Trim / Split / Join。
 */
[[nodiscard]] constexpr bool isEditCommand(HydrocapCliCommand command) noexcept
{
    return command == HydrocapCliCommand::Trim || command == HydrocapCliCommand::Split
           || command == HydrocapCliCommand::Join;
}

/**
 * @brief 解析结果。
 */
struct HydrocapCliRequest {
    HydrocapCliCommand command{HydrocapCliCommand::Version}; /**< 子命令。 */
    bool showHelp{false}; /**< 仅显示 command 对应的帮助，绝不执行命令。 */
    std::string helpText; /**< CLI11 按命令注册信息生成的帮助。 */
    bool json{false}; /**< devices 的机器可读输出。 */

    /**
     * @brief 完整录制配置。
     * @note 只有 Record / Start 会用到；默认值已经按需求 §5.7.2 填好
     *       （1920x1080 / 30 fps / 画质档 / 无音频），`--output` 决定目录、文件名与容器。
     */
    config::HydrocapRecordingConfig config{};

    /**
     * @brief 解析期间做过的、需要告诉用户的自动调整。
     * @note 目前是两种：容器存不了用户指定的音频编码（已自动换掉）、纯音频容器
     *       （已自动关掉视频）。这类调整**不能静默**——用户以为录出来的是 aac、
     *       实际是 mp3，事后对不上会以为程序有 bug。由 CLI 在开始录制前打印。
     */
    std::vector<std::string> appliedNotices;

    /** @brief 前台录制时长；record 省略时为 0，持续到 Ctrl+C。 */
    std::chrono::seconds duration{0};

    /**
     * @brief `-v/--verbose`：把终端诊断门槛提高到 Debug（等同 `--log-level debug`）。
     * @note record 同时输出逐条录制统计，trim/split/join 同时输出剪辑进度；
     *       其它执行子命令只影响诊断日志，不改变标准输出的结果。
     */
    bool verbose{false};
    bool quiet{false}; /**< 仅显示结果和必要错误，不关闭文件日志。 */
    port::HydrocapLogLevel logLevel{port::HydrocapLogLevel::Warn};
    port::HydrocapLogLevel consoleLevel{port::HydrocapLogLevel::Warn};
    std::filesystem::path logFile; /**< 前台默认不写文件，后台默认写独立运行日志。 */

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
    HydrocapRecoveryPolicy recoveryPolicy{HydrocapRecoveryPolicy::Keep};

    /** @brief `--recover` 的扫描目录（`--dir`），默认当前工作目录。 */
    std::filesystem::path recoveryDirectory{"."};

    // ── 剪辑组的参数（Trim / Split / Join） ────────────────────────────────
    //
    // 它们与 `config` 分开放：剪辑不录制，把输入输出塞进录制配置只会让
    // "这份 config 到底描述什么"变得含糊——录制配置里有 nameTemplate、区域、
    // 音频设备，对剪辑一个都用不上。

    /**
     * @brief 剪辑的输入文件（`--input`）。
     * @note Trim / Split 各要一个；Join 用 `--input` 可以重复给，那是分段列表。
     */
    std::vector<std::filesystem::path> inputs;

    /** @brief 剪辑的输出文件（`--output`）；Join / Trim 必填。 */
    std::filesystem::path editOutput;

    /**
     * @brief 剪辑输出的容器名（由 `editOutput` 的扩展名解析）。
     * @note 解析时校验一次、执行时直接用，避免"CLI 认、转码器不认"两套判断。
     */
    std::string editContainer;

    /**
     * @brief 拆分的落点目录（`--out-dir`）；Split 必填。
     * @note 拆分产出多个文件，名字由输入文件名推导（`<stem>_part1` 起），所以给目录
     *       而不是给文件名：让用户自己拼 N 个名字只会拼错。
     */
    std::filesystem::path splitDirectory;

    /** @brief 裁剪起点（`--begin`），默认 0。 */
    media::HydrocapMediaTime trimBegin{0};

    /**
     * @brief 裁剪终点（`--end`），默认 0 表示到结尾。
     * @note 与 port::HydrocapTranscodeRequest 的约定一致：0 是"不设终点"，不是"零长度"。
     */
    media::HydrocapMediaTime trimEnd{0};

    /**
     * @brief 拆分时间点（`--at`，可重复），升序。
     * @note 每个点都是"从这里切开"，不是"这一段有多长"：`--at 30 --at 60` 得到
     *       [0,30) / [30,60) / [60,结尾)。把它想成刀口位置，才不用在脑子里做加法。
     */
    std::vector<media::HydrocapMediaTime> splitPoints;
};

/**
 * @brief 解析命令行。
 * @param[in] args argv 的 UTF-8 形式，`args[0]` 是程序名（会被跳过）。
 * @return 成功时携带请求；失败时携带 `InvalidArgument`（退出码 2）或
 *         `NotSupported`（`--output` 的扩展名不是 mp4/mkv，退出码 4）。
 * @note `--output` 只给文件名时按**当前工作目录**解析；没给 `--output` 时目录就是当前
 *       工作目录、文件名用 `hydrocap_{date}_{time}` 模板。默认值都写在这里，入口不再各设一套。
 */
[[nodiscard]] HydrocapResult<HydrocapCliRequest> parseArguments(const std::vector<std::string>& args);

} // namespace hydrocap::cli
