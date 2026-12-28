#include "capture/hydrocapmousehook.h"

#include <windows.h>

#include <chrono>

namespace hydrocap::capture {
namespace {

/**
 * @brief 旧点击保留多久。
 * @note 画不出来的记录留着只会占位置：默认衰减 500 ms，取 5 秒留足余量——用户把
 *       "持续时间"调到几秒时也不至于提前丢掉还在淡出的圈。
 */
constexpr std::int64_t kStaleAfterMs = 5000;

/**
 * @brief 正在接收点击的热点表。
 * @note 钩子回调是 C 函数指针，带不进 this，只能靠这一份进程级状态。进程里只允许一个
 *       钩子（原因见头文件），所以这里不需要"哪个钩子"的区分。
 *       回调跑在专用钩子线程上，attach/detach 在主线程；用原子指针，回调侧只 load 一次。
 */
std::atomic<HydrocapClickHotspot*> g_activeHotspot{nullptr};

/**
 * @brief 当前装着钩子的那个实例。
 * @note 光有 `g_activeHotspot` 不够：两个实例时先 detach 的那个会把全局指针清掉，
 *       另一个的钩子还在系统里、却再也不收到点击。用它判断"这个指针是不是我挂的"。
 *       只在 attach/detach 里读写，外面由 g_ownerMutex 串起来。
 */
std::atomic<const HydrocapMouseHook*> g_owner{nullptr};

/** @brief 串行化 attach/detach 对 g_owner / g_activeHotspot 的检查与设置。 */
std::mutex g_ownerMutex;

/**
 * @brief 钩子回调。
 * @param[in] code   `HC_ACTION` 时 `wParam` / `lParam` 才有意义。
 * @param[in] wParam `WM_LBUTTONDOWN` / `WM_RBUTTONDOWN` / `WM_MBUTTONDOWN` 之一。
 * @param[in] lParam `MSLLHOOKSTRUCT*`。
 * @return 恒为 `CallNextHookEx` 的返回值——**必须转发**，否则别的钩子和系统本身都收不到这条鼠标事件。
 * @note 这里每多花一毫秒，用户那边的鼠标就慢一毫秒；超过系统超时还会被静默摘掉。
 *       所以只取时间、只入队，别的什么都不做。
 */
LRESULT CALLBACK onMouseEvent(int code, WPARAM wParam, LPARAM lParam)
{
    HydrocapClickHotspot* hotspot = g_activeHotspot.load(std::memory_order_acquire);
    if (code == HC_ACTION && hotspot != nullptr) {
        switch (wParam) {
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN: {
            const auto* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
            HydrocapClickMark mark;
            mark.x = static_cast<std::int32_t>(info->pt.x);
            mark.y = static_cast<std::int32_t>(info->pt.y);
            mark.button = wParam == WM_RBUTTONDOWN ? 2 : wParam == WM_MBUTTONDOWN ? 4 : 1;
            mark.timeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
            hotspot->noteClick(mark);
            // 顺手清掉早就画不出来的旧记录：钩子是"有事件才跑"，正好当节拍器用。
            hotspot->prune(mark.timeMs - static_cast<std::int64_t>(kStaleAfterMs));
            break;
        }
        default:
            break;
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

} // namespace

HydrocapMouseHook::~HydrocapMouseHook()
{
    detach();
}

HydrocapStatus HydrocapMouseHook::attach(HydrocapClickHotspot& hotspot)
{
    std::unique_lock lock(m_mutex);

    // 已经装着同一个表：当成成功，不报错。
    //
    // 早先这里返回 FailedPrecondition，于是"倒计时期间再点一次开始"这类重入会把一句
    // "钩子已经装上了"当成失败，弹框、把状态行覆盖掉，而录制其实好好的。托盘那条
    // 入口没有按钮那层 `setEnabled`，这条路被踩过不止一次——与其让每个调用方都记得
    // 先查 `installed()`，不如让 attach() 自己幂等。
    if (m_hook.load(std::memory_order_acquire) != nullptr) {
        return m_hotspot == &hotspot
                   ? HydrocapStatus{}
                   : HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "鼠标钩子已经装上了"};
    }
    // 上一次安装失败后留下的线程（SetWindowsHookEx 拒绝时线程已返回，但还 joinable）。
    if (m_thread.joinable()) {
        m_thread.join();
    }

    {
        const std::lock_guard ownerLock(g_ownerMutex);
        // 进程里只能有一个钩子（`SetWindowsHookEx` 装两次会漏掉第一个的句柄）。
        // 别的实例装着就明确拒绝，而不是悄悄把全局指针抢过来。
        if (g_owner.load(std::memory_order_relaxed) != nullptr) {
            return {HydrocapErrorCode::FailedPrecondition, "进程里已经有另一个鼠标钩子在用"};
        }
        m_hotspot = &hotspot;
        g_activeHotspot.store(&hotspot, std::memory_order_release);
        g_owner.store(this, std::memory_order_release);
    }

    m_ready = false;
    m_status = HydrocapStatus{};
    m_threadId = 0;
    m_thread = std::thread([this] { hookThreadMain(); });
    m_readyCv.wait(lock, [this] { return m_ready; });
    const HydrocapStatus status = m_status;

    if (!status.ok()) {
        // 线程在报告失败之后就会退出，这里 join 掉，避免下一次 attach 撞上 joinable。
        if (m_thread.joinable()) {
            m_thread.join();
        }
        {
            const std::lock_guard ownerLock(g_ownerMutex);
            if (g_owner.load(std::memory_order_relaxed) == this) {
                g_activeHotspot.store(nullptr, std::memory_order_release);
                g_owner.store(nullptr, std::memory_order_release);
            }
        }
        m_hotspot = nullptr;
        return status;
    }
    return {};
}

void HydrocapMouseHook::detach() noexcept
{
    std::thread thread;
    std::uint32_t threadId = 0;
    {
        const std::lock_guard lock(m_mutex);
        if (!m_thread.joinable()) {
            // 从没装过，或已经卸干净：只清自己那份全局状态。
            m_hotspot = nullptr;
            m_hook.store(nullptr, std::memory_order_release);
            const std::lock_guard ownerLock(g_ownerMutex);
            if (g_owner.load(std::memory_order_relaxed) == this) {
                g_activeHotspot.store(nullptr, std::memory_order_release);
                g_owner.store(nullptr, std::memory_order_release);
            }
            return;
        }
        threadId = m_threadId;
        thread = std::move(m_thread);
        m_threadId = 0;
        m_ready = false;
    }

    if (thread.joinable()) {
        // 钩子的卸载必须在安装它的线程上做：线程收到 WM_QUIT 后自己 UnhookWindowsHookEx。
        if (threadId != 0) {
            (void)::PostThreadMessageW(threadId, WM_QUIT, 0, 0);
        }
        thread.join();
    }

    {
        const std::lock_guard ownerLock(g_ownerMutex);
        if (g_owner.load(std::memory_order_relaxed) == this) {
            g_activeHotspot.store(nullptr, std::memory_order_release);
            g_owner.store(nullptr, std::memory_order_release);
        }
    }
    const std::lock_guard lock(m_mutex);
    m_hotspot = nullptr;
    m_hook.store(nullptr, std::memory_order_release);
}

bool HydrocapMouseHook::installed() const noexcept
{
    return m_hook.load(std::memory_order_acquire) != nullptr;
}

void HydrocapMouseHook::hookThreadMain()
{
    // 先把消息队列建出来：PostThreadMessage(WM_QUIT) 只在队列存在之后才可靠。
    MSG message{};
    (void)::PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    const DWORD threadId = ::GetCurrentThreadId();

    // 模块句柄传当前模块：回调就在本进程里，不需要把回调地址注入到别的进程。
    const HHOOK hook =
        ::SetWindowsHookExW(WH_MOUSE_LL, &onMouseEvent, ::GetModuleHandleW(nullptr), 0);
    {
        const std::lock_guard lock(m_mutex);
        m_threadId = static_cast<std::uint32_t>(threadId);
        m_hook.store(hook, std::memory_order_release);
        if (hook == nullptr) {
            // 常见原因是组策略/安全软件禁止全局钩子（错误 1428）。不重试：再调一次同样是拒绝。
            m_status = HydrocapStatus{HydrocapErrorCode::PermissionDenied,
                                    "装不上低级鼠标钩子（可能被安全软件拦截）"};
        } else {
            m_status = HydrocapStatus{};
        }
        m_ready = true;
    }
    m_readyCv.notify_all();

    if (hook == nullptr) {
        return;
    }

    // 低级钩子的回调由系统在**安装线程**上派发；这条循环就是让它一直能被派发。
    while (::GetMessageW(&message, nullptr, 0, 0) > 0) {
        (void)::TranslateMessage(&message);
        (void)::DispatchMessageW(&message);
    }
    (void)::UnhookWindowsHookEx(hook);
    m_hook.store(nullptr, std::memory_order_release);
}

} // namespace hydrocap::capture
