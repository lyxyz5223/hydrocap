#pragma once

/**
 * @file wpsrecmousehook.h
 * @brief 低级鼠标钩子：只做一件事——把"按下"翻译成一条 `WpsRecClickMark`。
 *
 * 为什么用 `WH_MOUSE_LL` 而不是轮询 `GetAsyncKeyState`：轮询要么漏掉两次采样之间的点击，
 * 要么把一次按下记成两次（重复计数会让屏幕上连出两三个圈）。低级钩子由系统逐条事件回调，
 * 不会漏也不会重，代价是回调必须**尽快返回**——超出 `LowLevelHooksTimeout`（默认 300 ms）
 * 系统会静默把它摘掉，之后再也收不到事件，而且没有任何报错。
 *
 * 因此这里的回调只做一件事：取时间、塞进热点表，返回。不建锁以外的同步、不做绘制、
 * 不写日志。表满了丢最旧的那条（见 `WpsRecClickHotspot::kCapacity`）。
 *
 * 线程约定：`SetWindowsHookEx` 的钩子回调跑在**安装它的那个线程**上，该线程必须有消息循环
 * （GUI 主线程天然有；后台线程要用就得自己跑 `GetMessage`）。所以本类不自己起线程，
 * 由调用方在合适的位置 attach / detach。
 */

#include "capture/wpsrecclickhighlight.h"
#include "wpsrec/core/wpsrecstatus.h"

namespace wpsrec::capture {

/**
 * @brief 鼠标点击钩子。
 * @note 一个进程只能有一个：`SetWindowsHookEx` 装两次会用第二个覆盖第一个的返回值，
 *       而第一个的句柄就漏了（钩子还挂在系统里，却再也卸不掉）。这条**由实现强制**：
 *       第二个实例 `attach()` 会返回 `FailedPrecondition`，不会把全局指针抢过去。
 */
class WpsRecMouseHook {
public:
    WpsRecMouseHook() = default;
    ~WpsRecMouseHook();

    WpsRecMouseHook(const WpsRecMouseHook&) = delete;
    WpsRecMouseHook& operator=(const WpsRecMouseHook&) = delete;

    /**
     * @brief 装上钩子。
     * @param[in] hotspot 接收点击的热点表，生命周期必须覆盖运行期间。
     * @return 成功返回 Ok。**同一个表重复安装也返回 Ok**（幂等，见下）；装着却换成另一张表、
     *         或进程里已有别的实例在装，返回 FailedPrecondition；系统拒绝返回 PermissionDenied
     *         （组策略或安全软件禁止全局钩子时会发生）。
     * @post 成功后热点表会开始收到点击；`installed()` 为 true。
     * @note 幂等是有意的：调用方（GUI 的 `startRecording`）可能因托盘重入等原因被连点，
     *       让它每次都先查 `installed()` 是把正确性押在调用方的记性上——这条路上已经栽过。
     * @note 必须在有消息循环的线程上调用，且同一条线程负责 `detach()`。
     */
    [[nodiscard]] WpsRecStatus attach(WpsRecClickHotspot& hotspot);

    /**
     * @brief 卸掉钩子，可重复调用。
     * @note 必须在 `attach()` 的同一条线程上调用：`UnhookWindowsHookEx` 对别的线程安装的
     *       钩子不生效（返回成功但钩子还在），这是 Windows 上很隐蔽的一处。
     */
    void detach() noexcept;

    /**
     * @brief 是否装着。
     * @return true 表示钩子在系统里。
     */
    [[nodiscard]] bool installed() const noexcept;

private:
    void* m_hook{nullptr};          /**< HHOOK，避免在本头里出现 windows.h。 */
    WpsRecClickHotspot* m_hotspot{nullptr}; /**< 热点表，不拥有。 */
};

} // namespace wpsrec::capture
