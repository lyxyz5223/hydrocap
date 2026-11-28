#include "capture/wpsrecmousehook.h"

#include <windows.h>

#include <chrono>

namespace wpsrec::capture {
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
 */
WpsRecClickHotspot* g_activeHotspot = nullptr;

/**
 * @brief 当前装着钩子的那个实例。
 * @note 光有 `g_activeHotspot` 不够：两个实例时先 detach 的那个会把全局指针清掉，
 *       另一个的钩子还在系统里、却再也不收到点击。用它判断"这个指针是不是我挂的"。
 */
const WpsRecMouseHook* g_owner = nullptr;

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
    if (code == HC_ACTION && g_activeHotspot != nullptr) {
        switch (wParam) {
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN: {
            const auto* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
            WpsRecClickMark mark;
            mark.x = static_cast<std::int32_t>(info->pt.x);
            mark.y = static_cast<std::int32_t>(info->pt.y);
            mark.timeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
            g_activeHotspot->noteClick(mark);
            // 顺手清掉早就画不出来的旧记录：钩子是"有事件才跑"，正好当节拍器用。
            g_activeHotspot->prune(mark.timeMs - static_cast<std::int64_t>(kStaleAfterMs));
            break;
        }
        default:
            break;
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

} // namespace

WpsRecMouseHook::~WpsRecMouseHook()
{
    detach();
}

WpsRecStatus WpsRecMouseHook::attach(WpsRecClickHotspot& hotspot)
{
    // 已经装着同一个表：当成成功，不报错。
    //
    // 早先这里返回 FailedPrecondition，于是"倒计时期间再点一次开始"这类重入会把一句
    // "钩子已经装上了"当成失败，弹框、把状态行覆盖掉，而录制其实好好的。托盘那条
    // 入口没有按钮那层 `setEnabled`，这条路被踩过不止一次——与其让每个调用方都记得
    // 先查 `installed()`，不如让 attach() 自己幂等。
    if (m_hook != nullptr) {
        return m_hotspot == &hotspot
                   ? WpsRecStatus{}
                   : WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "鼠标钩子已经装上了"};
    }

    // 进程里只能有一个钩子（`SetWindowsHookEx` 装两次会漏掉第一个的句柄）。
    // 别的实例装着就明确拒绝，而不是悄悄把全局指针抢过来。
    if (g_owner != nullptr) {
        return {WpsRecErrorCode::FailedPrecondition, "进程里已经有另一个鼠标钩子在用"};
    }

    m_hotspot = &hotspot;
    g_activeHotspot = &hotspot;
    g_owner = this;

    // 模块句柄传当前模块：回调就在本进程里，不需要把回调地址注入到别的进程。
    const HHOOK hook = SetWindowsHookExW(WH_MOUSE_LL, &onMouseEvent, GetModuleHandleW(nullptr), 0);
    if (hook == nullptr) {
        g_activeHotspot = nullptr;
        g_owner = nullptr;
        m_hotspot = nullptr;
        // 常见原因是组策略/安全软件禁止全局钩子（错误 1428）。不重试：再调一次同样是拒绝。
        return {WpsRecErrorCode::PermissionDenied, "装不上低级鼠标钩子（可能被安全软件拦截）"};
    }

    m_hook = hook;
    return {};
}

void WpsRecMouseHook::detach() noexcept
{
    if (m_hook != nullptr) {
        // 卸载必须与安装同线程；跨线程调用会返回成功但钩子还挂着，比直接失败更难查。
        (void)UnhookWindowsHookEx(static_cast<HHOOK>(m_hook));
        m_hook = nullptr;
    }
    // 只清"自己挂的那份"。无条件清的话，另一个实例的钩子还在系统里、却再也收不到点击。
    if (g_owner == this) {
        g_activeHotspot = nullptr;
        g_owner = nullptr;
    }
    m_hotspot = nullptr;
}

bool WpsRecMouseHook::installed() const noexcept
{
    return m_hook != nullptr;
}

} // namespace wpsrec::capture
