#include "capture/hydrocapsteadyclock.h"

#include <chrono>

namespace hydrocap::capture {
namespace {

/**
 * @brief 基于 steady_clock 的单调时钟。
 */
class HydrocapSteadyClock final : public port::IHydrocapClock {
public:
    HydrocapSteadyClock() noexcept
        : m_origin(std::chrono::steady_clock::now())
    {
    }

    [[nodiscard]] media::HydrocapMediaTime now() const noexcept override
    {
        const auto elapsed = std::chrono::steady_clock::now() - m_origin;
        return std::chrono::duration_cast<media::HydrocapMediaTime>(elapsed);
    }

private:
    std::chrono::steady_clock::time_point m_origin; /**< 零点。 */
};

} // namespace

std::unique_ptr<port::IHydrocapClock> createSteadyClock()
{
    return std::make_unique<HydrocapSteadyClock>();
}

} // namespace hydrocap::capture
