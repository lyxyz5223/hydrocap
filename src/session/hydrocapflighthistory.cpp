#include "session/hydrocapflighthistory.h"
#include "logging/hydrocaplog.h"

#include <algorithm>
#include <iterator>

namespace hydrocap::session {

void HydrocapFlightHistory::finish(std::int64_t nowNs, std::int64_t ptsNs,
                                   std::int64_t elapsedNs, HydrocapErrorCode code) noexcept
{
    m_samples[m_count % capacity] = {nowNs, ptsNs, elapsedNs, m_writeNs, m_packets, code};
    ++m_count;
    m_totalNs += elapsedNs;
    m_totalWriteNs += m_writeNs;
    m_maxNs = std::max(m_maxNs, elapsedNs);
}

void HydrocapFlightHistory::appendTo(std::string& text, std::string_view track,
                                     std::int64_t failureNs) const
{
    if (m_count == 0) return;

    const auto oldest = m_count > capacity ? m_count - capacity : 0;
    const auto inWindow = [failureNs](const HydrocapFrameSample& sample) {
        const auto relative = sample.timeNs - failureNs;
        return relative >= -windowNs && relative <= 0;
    };
    // 先确认窗口内确实有样本再写表头：只有表头的空表会让人分不清
    // "没有历史"与"历史全在窗口外"，两者对排障的含义完全不同。
    bool anySample = false;
    for (auto i = oldest; i < m_count; ++i) {
        if (inWindow(m_samples[i % capacity])) {
            anySample = true;
            break;
        }
    }
    if (!anySample) return;

    auto out = std::back_inserter(text);
    fmt::format_to(out, "\n{}: frame,relative_us,pts_ns,encode_incl_write_us,write_us,packets,status\n", track);
    for (auto i = oldest; i < m_count; ++i) {
        const auto& sample = m_samples[i % capacity];
        if (!inWindow(sample)) continue;
        fmt::format_to(out, "{},{},{},{},{},{},{}\n", i + 1, (sample.timeNs - failureNs) / 1000, sample.ptsNs,
                       sample.totalNs / 1000, sample.writeNs / 1000, sample.packets, toString(sample.code));
    }
}

void HydrocapFlightHistory::reportProfile(std::string_view track) const noexcept
{
    if (m_count == 0) return;
    const auto divisor = static_cast<double>(m_count) * 1.0e6;
    logging::log(logging::Level::Info, "profile.session",
                 "{} frames={} encode_incl_write_avg_ms={:.3f} max_ms={:.3f} write_avg_ms={:.3f}",
                 track, m_count, m_totalNs / divisor, m_maxNs / 1.0e6, m_totalWriteNs / divisor);
}

} // namespace hydrocap::session
