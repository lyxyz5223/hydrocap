#include "capture/wpsrecsteadyclock.h"

#include <chrono>

namespace wpsrec::capture {
namespace {

/**
 * @brief 基于 steady_clock 的单调时钟。
 */
class WpsRecSteadyClock final : public port::IWpsRecClock {
public:
    WpsRecSteadyClock() noexcept
        : m_origin(std::chrono::steady_clock::now())
    {
    }

    [[nodiscard]] media::WpsRecMediaTime now() const noexcept override
    {
        const auto elapsed = std::chrono::steady_clock::now() - m_origin;
        return std::chrono::duration_cast<media::WpsRecMediaTime>(elapsed);
    }

private:
    std::chrono::steady_clock::time_point m_origin; /**< 零点。 */
};

} // namespace

std::unique_ptr<port::IWpsRecClock> createSteadyClock()
{
    return std::make_unique<WpsRecSteadyClock>();
}

} // namespace wpsrec::capture
