#pragma once

/**
 * @file hydrocapmousehook.h
 * @brief 低级鼠标钩子：只做一件事——把"按下"翻译成一条 `HydrocapClickMark`。
 *
 * 为什么用 `WH_MOUSE_LL` 而不是轮询 `GetAsyncKeyState`：轮询要么漏掉两次采样之间的点击，
 * 要么把一次按下记成两次（重复计数会让屏幕上连出两三个圈）。低级钩子由系统逐条事件回调，
 * 不会漏也不会重，代价是回调必须**尽快返回**——超出 `LowLevelHooksTimeout`（默认 300 ms）
 * 系统会静默把它摘掉，之后再也收不到事件，而且没有任何报错。
 *
 * 因此这里的回调只做一件事：取时间、塞进热点表，返回。不建锁以外的同步、不做绘制、
 * 不写日志。表满了丢最旧的那条（见 `HydrocapClickHotspot::kCapacity`）。
 *
 * 线程模型：钩子由本类自己的**专用线程**安装、卸载并跑消息循环，调用方（GUI 主线程）
 * 只负责 attach / detach。这一点是实测逼出来的：`WH_MOUSE_LL` 的回调跑在安装它的
 * 线程上，如果装在 GUI 主线程，主线程一被同步的"准备录制"（开设备/协商编码器，
 * qsv 初始化可达数秒）堵住，系统就等不到回调、鼠标在整个会话里卡住，甚至超过
 * `LowLevelHooksTimeout` 被静默摘掉。专用线程与主线程解耦之后，主线程再忙，
 * 鼠标事件也照常被记录。
 */

#include "capture/hydrocapclickhighlight.h"
#include "hydrocap/core/hydrocapstatus.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace hydrocap::capture {

/**
 * @brief 鼠标点击钩子。
 * @note 一个进程只能有一个：`SetWindowsHookEx` 装两次会用第二个覆盖第一个的返回值，
 *       而第一个的句柄就漏了（钩子还挂在系统里，却再也卸不掉）。这条**由实现强制**：
 *       第二个实例 `attach()` 会返回 `FailedPrecondition`，不会把全局指针抢过去。
 */
class HydrocapMouseHook {
public:
    HydrocapMouseHook() = default;
    ~HydrocapMouseHook();

    HydrocapMouseHook(const HydrocapMouseHook&) = delete;
    HydrocapMouseHook& operator=(const HydrocapMouseHook&) = delete;

    /**
     * @brief 装上钩子。
     * @param[in] hotspot 接收点击的热点表，生命周期必须覆盖运行期间。
     * @return 成功返回 Ok。**同一个表重复安装也返回 Ok**（幂等，见下）；装着却换成另一张表、
     *         或进程里已有别的实例在装，返回 FailedPrecondition；系统拒绝返回 PermissionDenied
     *         （组策略或安全软件禁止全局钩子时会发生）。
     * @post 成功后热点表会开始收到点击；`installed()` 为 true。
     * @note 幂等是有意的：调用方（GUI 的 `startRecording`）可能因托盘重入等原因被连点，
     *       让它每次都先查 `installed()` 是把正确性押在调用方的记性上——这条路上已经栽过。
     * @note 调用线程不需要消息循环：安装、消息循环与卸载都在本类内部的专用线程上完成。
     *       本函数会等安装结果（几十毫秒），失败时线程已回收。
     */
    [[nodiscard]] HydrocapStatus attach(HydrocapClickHotspot& hotspot);

    /**
     * @brief 卸掉钩子，可重复调用。
     * @note 可以从任意线程调用（与 attach 不必同线程），内部会通知专用线程退出并 join。
     *       不要在钩子回调里调用它（那会 join 当前线程）。
     */
    void detach() noexcept;

    /**
     * @brief 是否装着。
     * @return true 表示钩子在系统里。
     */
    [[nodiscard]] bool installed() const noexcept;

private:
    /** @brief 专用线程主体：装钩子 → 跑消息循环 → 卸载。 */
    void hookThreadMain();

    mutable std::mutex m_mutex;              /**< 保护 m_thread/m_threadId/m_ready/m_status/m_hotspot。 */
    std::condition_variable m_readyCv;       /**< 专用线程报告"安装完成（或失败）"。 */
    std::thread m_thread;                    /**< 专用钩子线程。 */
    std::uint32_t m_threadId{0};             /**< 专用线程 id，用于 PostThreadMessage(WM_QUIT)。 */
    bool m_ready{false};                     /**< 本次 attach 的安装结果是否已就绪。 */
    HydrocapStatus m_status{};                 /**< 安装结果。 */
    std::atomic<void*> m_hook{nullptr};      /**< HHOOK；只在专用线程里安装/卸载，调用方只读。 */
    HydrocapClickHotspot* m_hotspot{nullptr};  /**< 热点表，不拥有。 */
};

} // namespace hydrocap::capture
