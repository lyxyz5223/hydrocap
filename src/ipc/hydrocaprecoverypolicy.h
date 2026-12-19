#pragma once

/**
 * @file hydrocaprecoverypolicy.h
 * @brief 恢复策略：`.part` 的成品名已被占用时怎么办。
 *
 * 单独一个头是为了不把解析器和封装器工厂绑在一起：解析器只认这个枚举，
 * 恢复实现才需要 `IHydrocapMuxerFactory`。
 *
 * 默认是 `Keep`——启动流程（`--record` / `--start`）用的就是它。冲突时两份文件都留着、
 * 只报出来，因为程序分不清 `.part` 与成品是不是同一份录制，删哪一份都可能是丢数据。
 * 要动手必须由用户显式指定策略。
 */

namespace hydrocap::ipc {

/**
 * @brief 成品已存在时的处理方式。
 */
enum class HydrocapRecoveryPolicy : int {
    Keep,      /**< 保留 `.part` 与成品两份，只报告。 */
    Rename,    /**< 把 `.part` 收尾成带时间戳的新名字，成品不动。 */
    Overwrite, /**< 先把成品改名备份成 `<名>.<时间戳>.bak.<容器>`，再把 `.part` 收尾成原名。 */
    Discard,   /**< 删除 `.part`，成品不动。 */
};

/**
 * @brief 策略转稳定字符串。
 * @param[in] policy 策略。
 * @return 小写短名，日志与错误信息用。
 */
[[nodiscard]] constexpr const char* recoveryPolicyName(HydrocapRecoveryPolicy policy) noexcept
{
    switch (policy) {
    case HydrocapRecoveryPolicy::Keep: return "keep";
    case HydrocapRecoveryPolicy::Rename: return "rename";
    case HydrocapRecoveryPolicy::Overwrite: return "overwrite";
    case HydrocapRecoveryPolicy::Discard: return "discard";
    }
    return "unknown";
}

} // namespace hydrocap::ipc
