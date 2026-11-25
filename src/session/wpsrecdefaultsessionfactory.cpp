#include "session/wpsrecdefaultsessionfactory.h"

#include "session/wpsrecrecordingsession.h"

#include <string>
#include <utility>

namespace wpsrec::session {

WpsRecDefaultSessionFactory::WpsRecDefaultSessionFactory(port::IWpsRecSourceFactory& sources,
                                                         port::IWpsRecEncoderFactory& encoders,
                                                         port::IWpsRecMuxerFactory& muxers)
    : m_sources(sources)
    , m_encoders(encoders)
    , m_muxers(muxers)
{
}

WpsRecResult<std::unique_ptr<port::IWpsRecRecordingSession>> WpsRecDefaultSessionFactory::create(
    const config::WpsRecRecordingConfig& config)
{
    std::string reason;
    if (!config::validate(config, &reason)) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument, std::move(reason)};
    }

    // 装配顺序、设备与编码器的可用性都不在这里判：create() 不碰任何设备，
    // 那些错误必须由 start() 交回调用方（见 IWpsRecSessionFactory::create 的约定）。
    // 这里只拦结构性错误，validate() 已经做完这一层。
    auto session = std::make_unique<WpsRecRecordingSession>(m_sources, m_encoders, m_muxers, config);
    return std::unique_ptr<port::IWpsRecRecordingSession>{std::move(session)};
}

} // namespace wpsrec::session
