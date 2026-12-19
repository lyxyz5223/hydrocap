#pragma once

/**
 * @file hydrocaplirecovery.h
 * @brief 给残留的 `.part` 收尾：D2 里"崩溃后已写内容可播"的另一半。
 *
 * `.part` 本身已经能播（S6 的 AC-22 证明过），但用户要的是正常文件。没有这一步，
 * 强杀之后磁盘上会永远留着一个 `.mp4.part`——能播，却不在用户会去看的那个名字上。
 *
 * 两个入口：
 *   - `--record` / `--start` 启动时**自动**调用，策略固定 `Keep`，只处理没有歧义的部分
 *     （`.part` 没有同名成品）。遇到冲突只报告，不动任何文件。
 *   - `--recover` 由用户显式调用，策略由命令行给出，冲突才有确定的处理方式。
 *
 * 收敛规则（所有策略一致）：
 *   收尾成功 → 删源；删源失败（被别的进程占着）→ 源原样保留并告警，数据都在；
 *   收尾失败 → 源原样保留，计入失败。
 *   没有"改名兜底"：Windows 上删除与改名共用同一套共享检查，占着时两者都失败，
 *   `<名>.part.done` 这条路径构造不出来，已经删掉。
 */

#include "ipc/hydrocaprecoverypolicy.h"
#include "hydrocap/port/ihydrocapfactories.h"

#include <filesystem>
#include <iosfwd>

namespace hydrocap::ipc {

/**
 * @brief 一次扫描的结果。
 */
struct HydrocapRecoveryReport {
    int recovered{0}; /**< 成功收尾的个数。 */
    int failed{0};    /**< 收尾失败、原样保留的个数。 */

    /** @brief 成品已存在、按 `Keep` 保留两边的个数；别的策略成功处理掉就不计。 */
    int conflicts{0};

    /**
     * @brief 收尾成功但源 `.part` 删不掉的个数。
     * @note 这些源原样留在原名上，数据都在，但下次启动若成品已存在会再报一次冲突。
     */
    int leftovers{0};

    int discarded{0}; /**< `Discard` 策略下删掉的 `.part` 个数。 */
    int backups{0};   /**< `Overwrite` 策略下保留下来的成品备份个数（回滚成功的不计）。 */
};

/**
 * @brief 扫描目录里的 `<name>.mp4.part` / `<name>.mkv.part` 并按策略收尾。
 * @param[in] directory 输出目录（不递归）。
 * @param[in] muxers    封装器工厂，用来造重封装器。
 * @param[in] policy    成品已存在时怎么办。
 * @param[in,out] log   收尾过程写这里（CLI 传 stderr），可为空。
 * @return 统计结果。
 * @note 只认这两种后缀：别的 `.part` 不是本程序写的，动它等于替别人改文件。
 * @note `Keep` 下目标已存在时两份都留：程序无法判断它们是不是同一份录制，删哪一份都
 *       可能丢数据，所以交给人决定。
 */
[[nodiscard]] HydrocapRecoveryReport recoverStaleParts(const std::filesystem::path& directory,
                                                     port::IHydrocapMuxerFactory& muxers,
                                                     HydrocapRecoveryPolicy policy,
                                                     std::ostream* log);

} // namespace hydrocap::ipc
