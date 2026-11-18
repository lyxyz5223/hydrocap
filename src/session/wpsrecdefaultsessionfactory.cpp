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

    // S4 只做视频。与其产出一个"能播但没有声音"的文件让用户以为录上了，
    // 不如在创建会话时就说清楚：音频属于 S5。
    if (config.audio.enabled) {
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            "audio track is not implemented yet (S5); set audio.enabled=false"};
    }
    if (!config.video.enabled) {
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            "video track must be enabled: audio-only recording is not implemented"};
    }

    auto session = std::make_unique<WpsRecRecordingSession>(m_sources, m_encoders, m_muxers, config);
    return std::unique_ptr<port::IWpsRecRecordingSession>{std::move(session)};
}

} // namespace wpsrec::session
