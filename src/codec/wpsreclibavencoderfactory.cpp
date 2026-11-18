#include "codec/wpsreclibavencoderfactory.h"

#include "codec/wpsreclibavvideoencoder.h"

#include <memory>
#include <string>

namespace wpsrec::codec {

WpsRecResult<std::unique_ptr<port::IWpsRecVideoEncoder>>
WpsRecLibavEncoderFactory::createVideoEncoder(std::string_view codecId)
{
    if (!isSupportedVideoCodec(codecId)) {
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            "unsupported video codec: " + std::string(codecId)};
    }
    return std::unique_ptr<port::IWpsRecVideoEncoder>{
        std::make_unique<WpsRecLibavVideoEncoder>(std::string(codecId))};
}

WpsRecResult<std::unique_ptr<port::IWpsRecAudioEncoder>>
WpsRecLibavEncoderFactory::createAudioEncoder(std::string_view codecId)
{
    return WpsRecStatus{WpsRecErrorCode::NotSupported,
                        "audio encoder is not implemented yet: " + std::string(codecId)};
}

} // namespace wpsrec::codec
