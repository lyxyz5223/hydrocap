#pragma once

#include "hydrocap/core/hydrocapstatus.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace hydrocap::session {

/** 每路编码器各持一份，仅在本路既有流水线锁内写，停源且关编码器后才读。
 *  不保存媒体数据。编码器调用包含同步的写盘交接，单列其中等待写盘的时间。 */
class HydrocapFlightHistory final {
public:
    static constexpr std::size_t capacity = 1200;
    static constexpr std::int64_t windowNs = 10'000'000'000LL;

    void begin() noexcept { m_writeNs = 0; m_packets = 0; }
    void packet(std::int64_t elapsedNs) noexcept { m_writeNs += elapsedNs; ++m_packets; }
    void finish(std::int64_t nowNs, std::int64_t ptsNs, std::int64_t elapsedNs,
                HydrocapErrorCode code) noexcept;
    void appendTo(std::string& text, std::string_view track, std::int64_t failureNs) const;
    void reportProfile(std::string_view track) const noexcept;

private:
    struct HydrocapFrameSample {
        std::int64_t timeNs, ptsNs, totalNs, writeNs;
        std::uint32_t packets;
        HydrocapErrorCode code;
    };

    // 构造时一次分配；帧回调不扩容、不格式化、不触碰文件。
    std::vector<HydrocapFrameSample> m_samples{capacity};
    std::uint64_t m_count{0};
    std::int64_t m_writeNs{0};
    std::uint32_t m_packets{0};
    std::int64_t m_totalNs{0}, m_totalWriteNs{0}, m_maxNs{0};
};

} // namespace hydrocap::session
