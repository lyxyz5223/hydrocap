#include "ipc/hydrocapliprocess.h"

#include <windows.h>
#include <psapi.h>

namespace hydrocap::ipc {

HydrocapProcessSample sampleProcess(std::uint32_t pid) noexcept
{
    HydrocapProcessSample sample;
    const DWORD target = pid == 0 ? GetCurrentProcessId() : static_cast<DWORD>(pid);
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, target);
    if (process == nullptr) {
        return sample;
    }

    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                             sizeof(counters))
        != FALSE) {
        sample.workingSetBytes = static_cast<std::uint64_t>(counters.WorkingSetSize);
    }

    // FILETIME 的单位本来就是 100 ns，两段相加即累计 CPU 时间，不需要再做换算。
    FILETIME creation{};
    FILETIME exit{};
    FILETIME kernel{};
    FILETIME user{};
    if (GetProcessTimes(process, &creation, &exit, &kernel, &user) != FALSE) {
        const auto toNumber = [](const FILETIME& value) -> std::uint64_t {
            ULARGE_INTEGER number{};
            number.LowPart = value.dwLowDateTime;
            number.HighPart = value.dwHighDateTime;
            return static_cast<std::uint64_t>(number.QuadPart);
        };
        sample.cpuTime100ns = toNumber(kernel) + toNumber(user);
        sample.valid = true;
    }

    CloseHandle(process);
    return sample;
}

int cpuPercentBetween(const HydrocapProcessSample& before, const HydrocapProcessSample& after,
                      std::uint64_t wallElapsed100ns) noexcept
{
    if (!before.valid || !after.valid || wallElapsed100ns == 0) {
        return 0;
    }
    if (after.cpuTime100ns <= before.cpuTime100ns) {
        return 0;
    }
    const std::uint64_t cpuDelta = after.cpuTime100ns - before.cpuTime100ns;
    // 乘 100 再除，避免先整除丢掉小数；两者都是 100 ns 单位，量级在 10^8 以内，
    // 64 位不会溢出。
    const std::uint64_t scaled = cpuDelta * 100U + wallElapsed100ns / 2U;
    const std::uint64_t percent = scaled / wallElapsed100ns;
    return percent > 10'000U ? 10'000 : static_cast<int>(percent);
}

} // namespace hydrocap::ipc
