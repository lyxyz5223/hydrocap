#pragma once

/**
 * @file wpsrecresult.h
 * @brief 带值的返回结果：成功携带值，失败携带 WpsRecStatus。
 * @note value() 只能在本对象 Ok() 为真时调用，否则抛 std::bad_variant_access。
 */

#include "wpsrec/core/wpsrecstatus.h"

#include <utility>
#include <variant>

namespace wpsrec {

/**
 * @brief 结果容器：要么持有一个 T，要么持有一个 WpsRecStatus。
 * @tparam T 成功时携带的值类型，允许 move-only（例如 std::unique_ptr）。
 * @note 两个构造函数都不是 explicit，是为了让实现既能 `return WpsRecStatus{...};`
 *       也能 `return 42;` 一样自然地表达失败与成功。
 */
template <typename T>
class WpsRecResult {
public:
    /**
     * @brief 构造"成功"结果。
     * @param[in] value 成功值，被移动进内部存储。
     * @post Ok() == true。
     */
    WpsRecResult(T value) // NOLINT(google-explicit-constructor)：失败分支需要 Status 隐式转换
        : m_storage(std::in_place_index<0>, std::move(value))
    {
    }

    /**
     * @brief 构造"失败"结果。
     * @param[in] status 失败原因。
     * @post Ok() == status.Ok()，通常为 false。
     */
    WpsRecResult(WpsRecStatus status) // NOLINT(google-explicit-constructor)
        : m_storage(std::in_place_index<1>, std::move(status))
    {
    }

    /**
     * @brief 判断是否携带成功值。
     * @return true 表示当前持有 T。
     */
    [[nodiscard]] bool ok() const noexcept { return m_storage.index() == 0; }

    /**
     * @brief 布尔上下文转换，语义等价于 Ok()。
     * @return true 表示携带成功值。
     */
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }

    /**
     * @brief 取成功值（左值引用）。
     * @return 内部值的引用。
     * @pre Ok() == true。
     */
    T& value() & { return std::get<0>(m_storage); }

    /**
     * @brief 取成功值（const 左值引用）。
     * @return 内部值的常引用。
     * @pre Ok() == true。
     */
    const T& value() const& { return std::get<0>(m_storage); }

    /**
     * @brief 取成功值（右值引用），用于把 move-only 载荷搬出来。
     * @return 内部值的右值引用。
     * @pre Ok() == true。
     */
    T&& value() && { return std::get<0>(std::move(m_storage)); }

    /**
     * @brief 取失败原因（const 左值引用）。
     * @return 内部状态的常引用。
     * @pre Ok() == false。
     */
    const WpsRecStatus& status() const& { return std::get<1>(m_storage); }

    /**
     * @brief 取失败原因（右值引用）。
     * @return 内部状态的右值引用。
     * @pre Ok() == false。
     */
    WpsRecStatus&& status() && { return std::get<1>(std::move(m_storage)); }

private:
    std::variant<T, WpsRecStatus> m_storage;
};

/**
 * @brief void 特化：只有成功/失败，没有载荷。
 * @note 用于"动作型"接口，例如 IWpsRecMuxer::writeHeader 之外的多数写操作。
 */
template <>
class WpsRecResult<void> {
public:
    /**
     * @brief 构造"成功"结果。
     * @post Ok() == true。
     */
    WpsRecResult() noexcept = default;

    /**
     * @brief 构造"失败"结果。
     * @param[in] status 失败原因。
     * @post Ok() == status.Ok()。
     */
    WpsRecResult(WpsRecStatus status) // NOLINT(google-explicit-constructor)
        : m_status(std::move(status))
    {
    }

    /**
     * @brief 判断是否成功。
     * @return true 表示 status().Ok() 为真。
     */
    [[nodiscard]] bool ok() const noexcept { return m_status.ok(); }

    /**
     * @brief 布尔上下文转换，语义等价于 Ok()。
     * @return true 表示成功。
     */
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }

    /**
     * @brief 取状态。
     * @return 内部状态的常引用。
     */
    const WpsRecStatus& status() const& { return m_status; }

private:
    WpsRecStatus m_status;
};

} // namespace wpsrec
