#include "ipc/hydrocaplisessionlock.h"

#include <windows.h>

namespace hydrocap::ipc {

HydrocapSessionLock::~HydrocapSessionLock()
{
    release();
}

HydrocapSessionLock::Outcome HydrocapSessionLock::acquire(const wchar_t* name) noexcept
{
    if (m_handle != nullptr) {
        return Outcome::Acquired;
    }

    // 先把上次的错误码清掉：GetLastError() 只在 CreateMutexW 之后立刻读才有意义，
    // 但把它留在成员里方便调用方在失败时拼提示。
    SetLastError(ERROR_SUCCESS);
    const HANDLE mutex = CreateMutexW(nullptr, FALSE, name);
    if (mutex == nullptr) {
        m_lastError = static_cast<std::uint32_t>(GetLastError());
        return Outcome::Failed;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        // 冲突时句柄是有效的，必须自己关——这正是原先把两种失败混为一谈时漏掉的那一半。
        CloseHandle(mutex);
        m_lastError = ERROR_ALREADY_EXISTS;
        return Outcome::Busy;
    }

    m_handle = mutex;
    m_lastError = 0;
    return Outcome::Acquired;
}

void HydrocapSessionLock::release() noexcept
{
    if (m_handle == nullptr) {
        return;
    }
    CloseHandle(static_cast<HANDLE>(m_handle));
    m_handle = nullptr;
}

} // namespace hydrocap::ipc
