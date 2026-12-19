#pragma once

/**
 * @file hydrocaplijson.h
 * @brief 只为 CLI 自己那几个小文件服务的 JSON 工具：写字符串、按 key 取字符串/整数。
 *
 * 为什么不引第三方 JSON 库：`--status` 的输出与 `session.json` 的内容都是我们自己的固定
 * 形状，引一个库要处理它的构建、异常策略与字符编码，收益是零。反过来，手写**必须**把
 * 转义做对——Windows 路径里的反斜杠不转义会产出非法 JSON，脚本 `json.loads` 直接抛异常。
 *
 * 读取这一侧刻意做成"按 key 找值"而不是通用解析器：
 *   * 写侧只写扁平对象，读侧就不该假装能读任意 JSON；
 *   * 缺字段、类型不对一律返回 false，由调用方按"文件损坏"处理（需求 §7.2 的容错要求）。
 */

#include <cstdint>
#include <string>
#include <string_view>

namespace hydrocap::ipc {

/**
 * @brief 把文本转成 JSON 字符串字面量（含两侧引号）。
 * @param[in] text UTF-8 文本。
 * @return 带引号的转义结果。
 */
[[nodiscard]] std::string jsonQuote(std::string_view text);

/**
 * @brief 按 key 取字符串值。
 * @param[in]  document 待解析文本。
 * @param[in]  key      键名（不含引号）。
 * @param[out] value    取到的值（已反转义，UTF-8）。
 * @return true 表示找到了且是合法的 JSON 字符串。
 */
[[nodiscard]] bool jsonFindString(std::string_view document, std::string_view key,
                                 std::string& value);

/**
 * @brief 按 key 取整数值。
 * @param[in]  document 待解析文本。
 * @param[in]  key      键名（不含引号）。
 * @param[out] value    取到的值。
 * @return true 表示找到了且是合法的整数（不解析小数与指数）。
 */
[[nodiscard]] bool jsonFindInteger(std::string_view document, std::string_view key,
                                   std::int64_t& value);

/**
 * @brief 按 key 取布尔值。
 * @param[in]  document 待解析文本。
 * @param[in]  key      键名（不含引号）。
 * @param[out] value    取到的值。
 * @return true 表示找到了且是 true / false 之一。
 */
[[nodiscard]] bool jsonFindBool(std::string_view document, std::string_view key, bool& value);

} // namespace hydrocap::ipc
