#pragma once

/**
 * @file hydrocaplicommands.h
 * @brief 子命令的实现。main 只负责解析与分派。
 *
 * 约定（需求 §5.7.1）：结果写 stdout，日志与错误写 stderr。这条在下面的实现里是硬规矩：
 * stdout 只出现成品路径或那一行 JSON，任何"顺手打个提示"都走 stderr，否则脚本
 * `readline` + `json.loads` 会被前一行日志打断。
 */

#include "cli/hydrocapliparser.h"

namespace hydrocap::cli {

[[nodiscard]] int runDevices(bool json);

/**
 * @brief `--record`：前台录制到时长，然后收尾并打印成品路径。
 * @param[in] request 解析结果（command == Record）。
 * @return 进程退出码：0 成功、130 被 Ctrl+C 中断且已优雅收尾、其它按错误映射。
 */
[[nodiscard]] int runRecord(const HydrocapCliRequest& request);

/**
 * @brief `--start`：起 worker 并等它真的开始录。
 * @param[in] request 解析结果（command == Start）。
 * @return 进程退出码：0 已开始；5 已有录制；3/4 起不来。
 * @note 它等的是"worker 的管道能应答"，不是"进程创建成功"——后者在设备打不开时
 *       同样会成功，而那正是最需要报错的时候。
 */
[[nodiscard]] int runStart(const HydrocapCliRequest& request);

/**
 * @brief `--stop`：让 worker 收尾并等它退出。
 * @return 进程退出码：0 成功；5 当前没有录制；收尾失败按错误映射。
 */
[[nodiscard]] int runStop();

/**
 * @brief `--status`：打印一行状态 JSON。
 * @return 恒为 0（没在录也输出合法的 idle JSON，脚本据此解析）。
 */
[[nodiscard]] int runStatus();

/**
 * @brief `--recover`：按命令行给的策略给残留 `.part` 收尾。
 * @param[in] request 解析结果（command == Recover）。
 * @return 0 全部处理完；4 有收尾失败的项；5 有冲突未处理或已有录制在跑。
 * @note 逐条过程写 stderr，结果是一行 JSON 写 stdout：`recovered / failed / conflicts /
 *       leftovers / discarded / backups` 六个计数。
 */
[[nodiscard]] int runRecover(const HydrocapCliRequest& request);

/**
 * @brief `--trim`：保留 `--begin` ~ `--end` 一段，写成 `--output`。
 * @param[in] request 解析结果（command == Trim）。
 * @return 0 成功；4 读写失败；5 目标已存在；130 被中断。
 * @note 默认走流拷贝（不重编码），只有入点不落在关键帧上时才自动降级重编码——
 *       降级这件事由转码器内部决定，这里不重复判断。
 */
[[nodiscard]] int runTrim(const HydrocapCliRequest& request);

/**
 * @brief `--split`：在若干 `--at` 时间点切成若干段，落到 `--out-dir`。
 * @param[in] request 解析结果（command == Split）。
 * @return 0 全部切完；4 中途失败；5 有目标已存在；130 被中断。
 * @note 每切出一段就往 stdout 打一行路径，顺序即播放顺序。
 */
[[nodiscard]] int runSplit(const HydrocapCliRequest& request);

/**
 * @brief `--join`：把多个 `--input` 按顺序拼成 `--output`。
 * @param[in] request 解析结果（command == Join）。
 * @return 0 成功；4 不支持或写入失败；5 目标已存在；3 分段参数不一致（需先统一）。
 */
[[nodiscard]] int runJoin(const HydrocapCliRequest& request);

} // namespace hydrocap::cli
