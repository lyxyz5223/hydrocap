#include "gui/wpsrecprocessorchain.h"

#include <utility>

namespace wpsrec::gui {

class WpsRecVideoProcessorChain::StageSink final : public port::IWpsRecVideoFrameSink {
public:
    StageSink(WpsRecVideoProcessorChain& chain, std::size_t next,
              port::IWpsRecVideoFrameSink& finalSink)
        : m_chain(chain)
        , m_next(next)
        , m_finalSink(finalSink)
    {
    }

    WpsRecStatus onVideoFrame(const media::WpsRecVideoFrame& frame) override
    {
        return m_chain.run(m_next, frame, m_finalSink);
    }

private:
    WpsRecVideoProcessorChain& m_chain;
    std::size_t m_next;
    port::IWpsRecVideoFrameSink& m_finalSink;
};

WpsRecVideoProcessorChain::WpsRecVideoProcessorChain(
    std::vector<std::shared_ptr<port::IWpsRecVideoProcessor>> processors)
    : m_processors(std::move(processors))
{
}

WpsRecStatus WpsRecVideoProcessorChain::process(const media::WpsRecVideoFrame& in,
                                                port::IWpsRecVideoFrameSink& out)
{
    return run(0, in, out);
}

WpsRecStatus WpsRecVideoProcessorChain::run(std::size_t index,
                                            const media::WpsRecVideoFrame& frame,
                                            port::IWpsRecVideoFrameSink& out)
{
    if (index >= m_processors.size()) {
        return out.onVideoFrame(frame);
    }
    StageSink next(*this, index + 1, out);
    return m_processors[index]->process(frame, next);
}

media::WpsRecVideoFormat WpsRecVideoProcessorChain::outputFormat(
    const media::WpsRecVideoFormat& in) const
{
    media::WpsRecVideoFormat format = in;
    for (const auto& processor : m_processors) {
        format = processor->outputFormat(format);
    }
    return format;
}

WpsRecStatus WpsRecFrameTap::process(const media::WpsRecVideoFrame& in,
                                     port::IWpsRecVideoFrameSink& out)
{
    if (in.valid()) {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_frame = in;
    }
    return out.onVideoFrame(in);
}

std::optional<media::WpsRecVideoFrame> WpsRecFrameTap::latest() const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_frame;
}

void WpsRecFrameTap::clear()
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_frame.reset();
}

} // namespace wpsrec::gui
