#include "gui/hydrocapwindowcandidates.h"

#include <QFileInfo>
#include <QRegion>

#include <windows.h>
#include <dwmapi.h>

#include <iterator>
#include <string>
#include <vector>

namespace hydrocap::gui {
namespace {

/** @brief 是否系统外壳（桌面、任务栏）——录它们没有意义。 */
bool isShellChrome(HWND window)
{
    wchar_t className[256]{};
    if (GetClassNameW(window, className, static_cast<int>(std::size(className))) == 0) {
        return false;
    }
    return wcscmp(className, L"Progman") == 0 || wcscmp(className, L"WorkerW") == 0
        || wcscmp(className, L"Shell_TrayWnd") == 0
        || wcscmp(className, L"Shell_SecondaryTrayWnd") == 0;
}

/** @brief 取进程可执行文件名（不带路径）；拿不到时返回空。 */
QString processNameOf(DWORD processId)
{
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (process == nullptr) {
        return {};
    }
    wchar_t path[MAX_PATH * 2]{};
    DWORD size = static_cast<DWORD>(std::size(path));
    QString name;
    if (QueryFullProcessImageNameW(process, 0, path, &size) != FALSE) {
        name = QFileInfo(QString::fromWCharArray(path, static_cast<int>(size))).baseName();
    }
    CloseHandle(process);
    return name;
}

/**
 * @brief 取窗口的可见边框（尽量不含 DWM 的透明阴影边）。
 * @note `DwmGetWindowAttribute(DWMWA_EXTENDED_FRAME_BOUNDS)` 在部分窗口上会失败，
 *       失败就退回 `GetWindowRect`。
 */
QRect visibleFrameOf(HWND window)
{
    RECT rect{};
    if (DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &rect, sizeof(rect)) == S_OK
        && rect.right > rect.left && rect.bottom > rect.top) {
        return QRect(rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top);
    }
    if (GetWindowRect(window, &rect) != FALSE) {
        return QRect(rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top);
    }
    return {};
}

/** @brief EnumWindows 回调：收集有标题、可见、非工具窗口的顶层窗口。 */
BOOL CALLBACK collectWindow(HWND window, LPARAM context)
{
    auto* candidates = reinterpret_cast<std::vector<HydrocapWindowCandidate>*>(context);
    if (IsWindowVisible(window) == FALSE) {
        return TRUE;
    }
    if (GetWindow(window, GW_OWNER) != nullptr) {
        return TRUE; // 只要顶层窗口，别把各种小弹层列进来
    }
    const LONG_PTR exStyle = GetWindowLongPtrW(window, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TOOLWINDOW) != 0 || isShellChrome(window)) {
        return TRUE;
    }

    const int titleLength = GetWindowTextLengthW(window);
    if (titleLength <= 0) {
        return TRUE; // 没标题的窗口用户没法认
    }

    DWORD processId = 0;
    GetWindowThreadProcessId(window, &processId);
    if (processId == GetCurrentProcessId()) {
        return TRUE; // 自己的窗口（主窗口、播放器、选择框、浮层）不列
    }

    std::wstring title(static_cast<std::size_t>(titleLength) + 1, L'\0');
    const int copied = GetWindowTextW(window, title.data(), titleLength + 1);
    if (copied <= 0) {
        return TRUE;
    }
    title.resize(static_cast<std::size_t>(copied));

    HydrocapWindowCandidate candidate;
    candidate.handle = reinterpret_cast<quintptr>(window);
    candidate.title = QString::fromWCharArray(title.c_str(), copied);
    candidate.process = processNameOf(processId);
    candidate.physicalRect = visibleFrameOf(window);
    candidate.minimized = IsIconic(window) != FALSE;
    candidates->push_back(std::move(candidate));
    return TRUE;
}

} // namespace

bool hasVisibleWindowArea(quintptr handle)
{
    const auto window = reinterpret_cast<HWND>(handle);
    const auto visible = [](HWND candidate) {
        DWORD cloaked = 0;
        return IsWindowVisible(candidate) && !IsIconic(candidate)
            && (FAILED(DwmGetWindowAttribute(candidate, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))
                || cloaked == 0);
    };
    if (!visible(window)) {
        return false;
    }

    QRegion displays;
    EnumDisplayMonitors(nullptr, nullptr,
        [](HMONITOR, HDC, LPRECT rect, LPARAM context) -> BOOL {
            auto& region = *reinterpret_cast<QRegion*>(context);
            region += QRect(rect->left, rect->top, rect->right - rect->left,
                            rect->bottom - rect->top);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&displays));
    QRegion remainder = displays.intersected(visibleFrameOf(window));
    for (HWND above = GetWindow(window, GW_HWNDPREV);
         above != nullptr && !remainder.isEmpty(); above = GetWindow(above, GW_HWNDPREV)) {
        if (!visible(above)
            || (GetWindowLongPtrW(above, GWL_EXSTYLE) & (WS_EX_LAYERED | WS_EX_TRANSPARENT))) {
            continue;
        }
        const auto bounds = visibleFrameOf(above);
        remainder -= bounds;
    }
    return !remainder.isEmpty();
}

std::vector<HydrocapWindowCandidate> enumerateWindowCandidates()
{
    std::vector<HydrocapWindowCandidate> candidates;
    EnumWindows(&collectWindow, reinterpret_cast<LPARAM>(&candidates));
    return candidates;
}

} // namespace hydrocap::gui
