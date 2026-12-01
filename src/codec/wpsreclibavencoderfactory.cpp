#include "codec/wpsreclibavencoderfactory.h"

#include "codec/wpsreclibavaudioencoder.h"
#include "codec/wpsreclibavaudiomixer.h"
#include "codec/wpsreclibavscaler.h"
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
    if (!isSupportedAudioCodec(codecId)) {
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            "unsupported audio codec: " + std::string(codecId)};
    }
    return std::unique_ptr<port::IWpsRecAudioEncoder>{
        std::make_unique<WpsRecLibavAudioEncoder>(std::string(codecId))};
}

WpsRecResult<std::unique_ptr<port::IWpsRecVideoProcessor>>
WpsRecLibavEncoderFactory::createVideoProcessor(const media::WpsRecVideoFormat& target)
{
    // 只校验"缩过去编得进编不编得进"这一层：宽高为正且偶数。目标像素格式由调用方
    // 通过 `target.pixelFormat` 指定，交给缩放器照做；不指定就等于跟随输入格式。
    if (target.width <= 0 || target.height <= 0) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument,
                            "the scaler needs a positive target size"};
    }
    if (target.width % 2 != 0 || target.height % 2 != 0) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument,
                            "the scaler needs even target dimensions (4:2:0 encoding)"};
    }
    return std::unique_ptr<port::IWpsRecVideoProcessor>{
        std::make_unique<WpsRecLibavScaler>(target.width, target.height, target.pixelFormat)};
}

WpsRecResult<std::unique_ptr<port::IWpsRecAudioProcessor>>
WpsRecLibavEncoderFactory::createAudioMixer(std::vector<port::WpsRecMixerInput> inputs)
{
    if (inputs.size() != WpsRecLibavAudioMixer::g_inputCount) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument,
                            "the mixer needs exactly two inputs"};
    }
    return std::unique_ptr<port::IWpsRecAudioProcessor>{
        std::make_unique<WpsRecLibavAudioMixer>(std::move(inputs))};
}

} // namespace wpsrec::codec
