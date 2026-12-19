#include "session/hydrocapdefaultsessionfactory.h"

#include "session/hydrocaprecordingsession.h"

#include <string>
#include <utility>

namespace hydrocap::session {

HydrocapDefaultSessionFactory::HydrocapDefaultSessionFactory(port::IHydrocapSourceFactory& sources,
                                                         port::IHydrocapEncoderFactory& encoders,
                                                         port::IHydrocapMuxerFactory& muxers)
    : m_sources(sources)
    , m_encoders(encoders)
    , m_muxers(muxers)
{
}

HydrocapResult<std::unique_ptr<port::IHydrocapRecordingSession>> HydrocapDefaultSessionFactory::create(
    const config::HydrocapRecordingConfig& config)
{
    std::string reason;
    if (!config::validate(config, &reason)) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, std::move(reason)};
    }

    // 装配顺序、设备与编码器的可用性都不在这里判：create() 不碰任何设备，
    // 那些错误必须由 start() 交回调用方（见 IHydrocapSessionFactory::create 的约定）。
    // 这里只拦结构性错误，validate() 已经做完这一层。
    auto session = std::make_unique<HydrocapRecordingSession>(m_sources, m_encoders, m_muxers, config);
    return std::unique_ptr<port::IHydrocapRecordingSession>{std::move(session)};
}

} // namespace hydrocap::session
