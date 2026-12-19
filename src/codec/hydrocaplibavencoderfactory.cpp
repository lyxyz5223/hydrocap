#include "codec/hydrocaplibavencoderfactory.h"

#include "codec/hydrocaplibavaudioencoder.h"
#include "codec/hydrocaplibavaudiomixer.h"
#include "codec/hydrocaplibavscaler.h"
#include "codec/hydrocaplibavvideoencoder.h"

#include <memory>
#include <string>

namespace hydrocap::codec {

HydrocapResult<std::unique_ptr<port::IHydrocapVideoEncoder>>
HydrocapLibavEncoderFactory::createVideoEncoder(std::string_view codecId)
{
    if (!isSupportedVideoCodec(codecId)) {
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            "unsupported video codec: " + std::string(codecId)};
    }
    return std::unique_ptr<port::IHydrocapVideoEncoder>{
        std::make_unique<HydrocapLibavVideoEncoder>(std::string(codecId))};
}

HydrocapResult<std::unique_ptr<port::IHydrocapAudioEncoder>>
HydrocapLibavEncoderFactory::createAudioEncoder(std::string_view codecId)
{
    if (!isSupportedAudioCodec(codecId)) {
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            "unsupported audio codec: " + std::string(codecId)};
    }
    return std::unique_ptr<port::IHydrocapAudioEncoder>{
        std::make_unique<HydrocapLibavAudioEncoder>(std::string(codecId))};
}

HydrocapResult<std::unique_ptr<port::IHydrocapVideoProcessor>>
HydrocapLibavEncoderFactory::createVideoProcessor(const media::HydrocapVideoFormat& target)
{
    // 只校验"缩过去编得进编不编得进"这一层：宽高为正且偶数。目标像素格式由调用方
    // 通过 `target.pixelFormat` 指定，交给缩放器照做；不指定就等于跟随输入格式。
    if (target.width <= 0 || target.height <= 0) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                            "the scaler needs a positive target size"};
    }
    if (target.width % 2 != 0 || target.height % 2 != 0) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                            "the scaler needs even target dimensions (4:2:0 encoding)"};
    }
    return std::unique_ptr<port::IHydrocapVideoProcessor>{
        std::make_unique<HydrocapLibavScaler>(target.width, target.height, target.pixelFormat)};
}

HydrocapResult<std::unique_ptr<port::IHydrocapAudioProcessor>>
HydrocapLibavEncoderFactory::createAudioMixer(std::vector<port::HydrocapMixerInput> inputs)
{
    if (inputs.empty()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                            "the mixer needs at least one input"};
    }
    return std::unique_ptr<port::IHydrocapAudioProcessor>{
        std::make_unique<HydrocapLibavAudioMixer>(std::move(inputs))};
}

} // namespace hydrocap::codec
