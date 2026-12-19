/**
 * @file hydrocapwindowband.cpp
 * @brief window band 的版本探测与调用封装。
 */

#include "gui/hydrocapwindowband.h"

#include <QWidget>

#ifdef _WIN32
#include <windows.h>
#endif

namespace hydrocap::gui {

namespace {

#if defined(HYDROCAP_HAS_WINDOW_BAND) && HYDROCAP_HAS_WINDOW_BAND
constexpr DWORD kZbidImmersiveEdgeAbove = 8;

using SetWindowBandFn = BOOL(WINAPI*)(HWND, HWND, DWORD);

[[nodiscard]] SetWindowBandFn setWindowBandProc()
{
    static const SetWindowBandFn proc = [] {
        const HMODULE user32 = GetModuleHandleW(L"user32.dll");
        return user32 != nullptr
                   ? reinterpret_cast<SetWindowBandFn>(
                         GetProcAddress(user32, "SetWindowBand"))
                   : nullptr;
    }();
    return proc;
}

[[nodiscard]] bool isWindows8OrGreater()
{
    // 不用 GetVersionEx：它受 manifest 影响。RtlGetVersion 返回真实版本。
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) {
        return false;
    }
    const auto rtlGetVersion = reinterpret_cast<RtlGetVersionFn>(
        GetProcAddress(ntdll, "RtlGetVersion"));
    if (rtlGetVersion == nullptr) {
        return false;
    }
    OSVERSIONINFOW info{};
    info.dwOSVersionInfoSize = sizeof(info);
    if (rtlGetVersion(&info) != 0) {
        return false;
    }
    return info.dwMajorVersion > 6
           || (info.dwMajorVersion == 6 && info.dwMinorVersion >= 2);
}
#endif

} // namespace

bool isWindowBandSupported()
{
#if defined(HYDROCAP_HAS_WINDOW_BAND) && HYDROCAP_HAS_WINDOW_BAND
    return isWindows8OrGreater() && setWindowBandProc() != nullptr;
#else
    return false;
#endif
}

bool applyWindowBand(QWidget* widget, bool enabled)
{
#if defined(HYDROCAP_HAS_WINDOW_BAND) && HYDROCAP_HAS_WINDOW_BAND
    if (widget == nullptr || !isWindowBandSupported()) {
        return false;
    }
    const SetWindowBandFn proc = setWindowBandProc();
    const DWORD band = enabled ? kZbidImmersiveEdgeAbove : 0;
    return proc(reinterpret_cast<HWND>(widget->winId()), nullptr, band) != FALSE;
#else
    (void)widget;
    (void)enabled;
    return false;
#endif
}

} // namespace hydrocap::gui
