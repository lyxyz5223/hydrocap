#include "gui/hydrocapprocessorchain.h"
#include "hydrocap/media/hydrocapvideoframe.h"
#include "logging/hydrocaplog.h"

#include <QtGlobal>

#include <algorithm>
#include <string>
#include <utility>

namespace hydrocap::gui {
namespace {
using ProfileClock = std::chrono::steady_clock;
thread_local const media::HydrocapFrameBuffer* g_mutableChainBuffer = nullptr;
thread_local long g_mutableChainExpectedOwners = 0;
}

HydrocapMutableFrameScope::HydrocapMutableFrameScope(
    const media::HydrocapFrameBuffer* buffer, long expectedOwners) noexcept
    : m_previous(g_mutableChainBuffer)
    , m_previousExpectedOwners(g_mutableChainExpectedOwners)
{
    g_mutableChainBuffer = buffer;
    g_mutableChainExpectedOwners = buffer != nullptr ? expectedOwners : 0;
}

HydrocapMutableFrameScope::~HydrocapMutableFrameScope()
{
    g_mutableChainBuffer = m_previous;
    g_mutableChainExpectedOwners = m_previousExpectedOwners;
}

bool canMutateFrameInPlace(const media::HydrocapVideoFrame& frame) noexcept
{
    const auto& buffer = frame.buffer();
    return buffer != nullptr && g_mutableChainExpectedOwners > 0
        && buffer.get() == g_mutableChainBuffer
        && buffer.use_count() == g_mutableChainExpectedOwners;
}

class HydrocapVideoProcessorChain::StageSink final : public port::IHydrocapVideoFrameSink {
public:
    StageSink(HydrocapVideoProcessorChain& chain, std::size_t next,
              port::IHydrocapVideoFrameSink& finalSink, ProfileClock::duration* downstreamTime)
        : m_chain(chain)
        , m_next(next)
        , m_finalSink(finalSink)
        , m_downstreamTime(downstreamTime)
    {
    }

    HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
    {
        if (m_downstreamTime == nullptr) {
            return m_chain.run(m_next, frame, m_finalSink);
        }
        const auto start = ProfileClock::now();
        auto status = m_chain.run(m_next, frame, m_finalSink);
        *m_downstreamTime += ProfileClock::now() - start;
        return status;
    }

private:
    HydrocapVideoProcessorChain& m_chain;
    std::size_t m_next;
    port::IHydrocapVideoFrameSink& m_finalSink;
    ProfileClock::duration* m_downstreamTime;
};

HydrocapVideoProcessorChain::HydrocapVideoProcessorChain(
    std::vector<std::shared_ptr<port::IHydrocapVideoProcessor>> processors,
    std::function<std::vector<bool>(int, int)> plan)
    : m_processors(std::move(processors))
    , m_plan(std::move(plan))
    , m_stageProfiles(qEnvironmentVariableIsSet("HYDROCAP_PROFILE") ? m_processors.size() : 0)
{
    if (!m_stageProfiles.empty()) {
        std::string order;
        for (const auto& processor : m_processors) {
            if (!order.empty()) {
                order.append(" -> ");
            }
            order.append(processor->name());
        }
        logging::log(logging::Level::Info, "profile.recording-chain", "stages={}", order);
    }
}

HydrocapStatus HydrocapVideoProcessorChain::process(const media::HydrocapVideoFrame& in,
                                                port::IHydrocapVideoFrameSink& out)
{
    if (m_plan && (m_visibleStages.empty() || m_planWidth != in.format().width || m_planHeight != in.format().height)) {
        m_planWidth = in.format().width;
        m_planHeight = in.format().height;
        m_visibleStages = m_plan(m_planWidth, m_planHeight);
    }
    return run(0, in, out);
}

HydrocapStatus HydrocapVideoProcessorChain::run(std::size_t index,
                                            const media::HydrocapVideoFrame& frame,
                                            port::IHydrocapVideoFrameSink& out)
{
    while (index < m_visibleStages.size() && !m_visibleStages[index]) ++index;
    if (index >= m_processors.size()) {
        return out.onVideoFrame(frame);
    }
    if (m_stageProfiles.empty()) {
        StageSink next(*this, index + 1, out, nullptr);
        return m_processors[index]->process(frame, next);
    }
    ProfileClock::duration downstreamTime{};
    StageSink next(*this, index + 1, out, &downstreamTime);
    const auto start = ProfileClock::now();
    auto status = m_processors[index]->process(frame, next);
    const auto selfTime = ProfileClock::now() - start - downstreamTime;
    auto& profile = m_stageProfiles[index];
    ++profile.calls;
    profile.total += selfTime;
    profile.maximum = std::max(profile.maximum, selfTime);
    return status;
}

void HydrocapVideoProcessorChain::reportProfile() noexcept
{
    using Milliseconds = std::chrono::duration<double, std::milli>;
    for (std::size_t index = 0; index < m_stageProfiles.size(); ++index) {
        auto& profile = m_stageProfiles[index];
        if (profile.calls == 0) {
            continue;
        }
        logging::log(logging::Level::Info, "profile.recording-chain",
                     "stage={} name={} calls={} self_avg_ms={:.3f} self_max_ms={:.3f}",
                     index, m_processors[index]->name(), profile.calls,
                     Milliseconds(profile.total).count() / static_cast<double>(profile.calls),
                     Milliseconds(profile.maximum).count());
        profile = {};
    }
}

media::HydrocapVideoFormat HydrocapVideoProcessorChain::outputFormat(
    const media::HydrocapVideoFormat& in) const
{
    media::HydrocapVideoFormat format = in;
    for (const auto& processor : m_processors) {
        format = processor->outputFormat(format);
    }
    return format;
}

HydrocapStatus HydrocapFrameTap::process(const media::HydrocapVideoFrame& in,
                                     port::IHydrocapVideoFrameSink& out)
{
    if (in.valid()) {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_frame = in;
    }
    return out.onVideoFrame(in);
}

std::optional<media::HydrocapVideoFrame> HydrocapFrameTap::latest() const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_frame;
}

void HydrocapFrameTap::clear()
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_frame.reset();
}

} // namespace hydrocap::gui
