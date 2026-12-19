#pragma once

/**
 * @file hydrocaplisessionlock.h
 * @brief 两把具名互斥体：一把管"谁在录"，一把管"开了几个窗口"。
 *
 * 它们的语义不同，不能合成一把：
 *   * `Local\hydrocap.session` —— **录制独占**。`--record`、`--start` 拉起的 worker、
 *     `--recover` 以及 GUI 的录制期间都争它。GUI 只在录制期间持有；空闲时也占着的话，
 *     用户只要开着窗口就再也跑不了 `--recover`——而 GUI 自己的提示里恰好建议了那条命令。
 *   * `Local\hydrocap.gui` —— **窗口单实例**。GUI 进程从启动到退出一直持有。
 *
 * 为什么用互斥体而不是锁文件：进程被强杀时内核自动释放，不会留下一个"永远上锁"的文件。
 * 为什么不是 `Global\`：同会话内 GUI 与 CLI 共享就够了，`Global\` 还要额外的建对象特权。
 */

#include <cstdint>

namespace hydrocap::ipc {

/** @brief 录制独占锁的名字。CLI 与 GUI 必须用同一个，名字只在这里定义一次。 */
inline constexpr const wchar_t* kSessionMutexName = L"Local\\hydrocap.session";

/** @brief GUI 窗口单实例锁的名字。 */
inline constexpr const wchar_t* kGuiMutexName = L"Local\\hydrocap.gui";

/**
 * @brief 具名互斥体的 RAII 持有者。
 *
 * 三态是刻意的：`ERROR_ALREADY_EXISTS` 只说明"别人拿着"，而 `CreateMutexW` 返回空
 * 是另一回事（权限、句柄耗尽）。把它们混成一句"已有录制在进行"会骗用户。
 */
class HydrocapSessionLock final {
public:
    /** @brief 取锁结果。 */
    enum class Outcome {
        Acquired, /**< 拿到了，本对象持有直到 release()/析构。 */
        Busy,     /**< 别人正持有；本对象没有拿到。 */
        Failed,   /**< 互斥体建不出来；`lastError()` 是 Win32 错误码。 */
    };

    HydrocapSessionLock() noexcept = default;

    /** @brief 析构即释放。 */
    ~HydrocapSessionLock();

    HydrocapSessionLock(const HydrocapSessionLock&) = delete;
    HydrocapSessionLock& operator=(const HydrocapSessionLock&) = delete;
    HydrocapSessionLock(HydrocapSessionLock&&) = delete;
    HydrocapSessionLock& operator=(HydrocapSessionLock&&) = delete;

    /**
     * @brief 尝试取一把具名锁。
     * @param[in] name 互斥体全名，默认 `Local\hydrocap.session`。
     * @return 三态结果。
     * @note 已经持有时直接返回 Acquired；取锁失败不会改变已持有的状态。
     */
    [[nodiscard]] Outcome acquire(const wchar_t* name = kSessionMutexName) noexcept;

    /** @brief 释放；没持有时什么也不做。 */
    void release() noexcept;

    /** @brief 当前是否持有。 */
    [[nodiscard]] bool held() const noexcept { return m_handle != nullptr; }

    /** @brief 最近一次 acquire() 的 Win32 错误码，仅 Failed 时有意义。 */
    [[nodiscard]] std::uint32_t lastError() const noexcept { return m_lastError; }

private:
    void* m_handle{nullptr};      /**< HANDLE；用 void* 免得这个头拖进 <windows.h>。 */
    std::uint32_t m_lastError{0}; /**< 最近一次失败的错误码。 */
};

} // namespace hydrocap::ipc
