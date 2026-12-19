#include "capture/hydrocapframepacer.h"

namespace hydrocap::capture {

void HydrocapFramePacer::reset(media::HydrocapMediaTime start,
                             media::HydrocapRational frameRate) noexcept
{
    m_start = start;
    m_interval = media::frameInterval(frameRate);
    m_frameIndex = 0;
}

std::int64_t HydrocapFramePacer::advance(media::HydrocapMediaTime now) noexcept
{
    const std::int64_t intervalNs = m_interval.count();
    if (intervalNs <= 0) {
        // 帧率非法：不推进也不报错，让调用方在 start() 之前就把参数挡住
        return 0;
    }

    ++m_frameIndex;

    // 下一次截止时间已经早于 now 时直接快进：最多跳到一个"还没到点"的帧，
    // 避免抓屏卡顿之后出现一段补帧快放。循环次数受实际落后时长限制。
    std::int64_t skipped = 0;
    while (m_start + m_interval * m_frameIndex < now) {
        ++m_frameIndex;
        ++skipped;
    }
    return skipped;
}

} // namespace hydrocap::capture
