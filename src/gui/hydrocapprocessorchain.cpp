#include "gui/hydrocapprocessorchain.h"

#include <utility>

namespace hydrocap::gui {

class HydrocapVideoProcessorChain::StageSink final : public port::IHydrocapVideoFrameSink {
public:
    StageSink(HydrocapVideoProcessorChain& chain, std::size_t next,
              port::IHydrocapVideoFrameSink& finalSink)
        : m_chain(chain)
        , m_next(next)
        , m_finalSink(finalSink)
    {
    }

    HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
    {
        return m_chain.run(m_next, frame, m_finalSink);
    }

private:
    HydrocapVideoProcessorChain& m_chain;
    std::size_t m_next;
    port::IHydrocapVideoFrameSink& m_finalSink;
};

HydrocapVideoProcessorChain::HydrocapVideoProcessorChain(
    std::vector<std::shared_ptr<port::IHydrocapVideoProcessor>> processors)
    : m_processors(std::move(processors))
{
}

HydrocapStatus HydrocapVideoProcessorChain::process(const media::HydrocapVideoFrame& in,
                                                port::IHydrocapVideoFrameSink& out)
{
    return run(0, in, out);
}

HydrocapStatus HydrocapVideoProcessorChain::run(std::size_t index,
                                            const media::HydrocapVideoFrame& frame,
                                            port::IHydrocapVideoFrameSink& out)
{
    if (index >= m_processors.size()) {
        return out.onVideoFrame(frame);
    }
    StageSink next(*this, index + 1, out);
    return m_processors[index]->process(frame, next);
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
