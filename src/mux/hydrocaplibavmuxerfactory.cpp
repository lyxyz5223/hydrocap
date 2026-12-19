#include "mux/hydrocaplibavmuxerfactory.h"

#include "mux/hydrocaplibavmuxer.h"
#include "mux/hydrocaplibavremuxer.h"
#include "mux/hydrocaplibavtranscoder.h"

namespace hydrocap::mux {

HydrocapResult<std::unique_ptr<port::IHydrocapMuxer>> HydrocapLibavMuxerFactory::createMuxer(
    const port::HydrocapMuxerConfig& config)
{
    if (!isSupportedContainer(config.container)) {
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            "unsupported container: " + config.container};
    }
    if (config.path.empty()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "output path is empty"};
    }

    return std::unique_ptr<port::IHydrocapMuxer>{std::make_unique<HydrocapLibavMuxer>()};
}

HydrocapResult<std::unique_ptr<port::IHydrocapRemuxer>> HydrocapLibavMuxerFactory::createRemuxer()
{
    // 不校验参数：容器与路径都在 remux() 的请求里，那时才知道。
    // 工厂这一层只负责"造得出来"。
    return std::unique_ptr<port::IHydrocapRemuxer>{std::make_unique<HydrocapLibavRemuxer>()};
}

HydrocapResult<std::unique_ptr<port::IHydrocapTranscoder>>
HydrocapLibavPostProcessFactory::createTranscoder()
{
    return std::unique_ptr<port::IHydrocapTranscoder>{std::make_unique<HydrocapLibavTranscoder>()};
}

HydrocapResult<std::unique_ptr<port::IHydrocapSegmentJoiner>>
HydrocapLibavPostProcessFactory::createJoiner()
{
    return std::unique_ptr<port::IHydrocapSegmentJoiner>{
        std::make_unique<HydrocapLibavSegmentJoiner>()};
}

} // namespace hydrocap::mux
