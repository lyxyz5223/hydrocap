#include "mux/wpsreclibavmuxerfactory.h"

#include "mux/wpsreclibavmuxer.h"
#include "mux/wpsreclibavremuxer.h"

namespace wpsrec::mux {

WpsRecResult<std::unique_ptr<port::IWpsRecMuxer>> WpsRecLibavMuxerFactory::createMuxer(
    const port::WpsRecMuxerConfig& config)
{
    if (!isSupportedContainer(config.container)) {
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            "unsupported container: " + config.container};
    }
    if (config.path.empty()) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "output path is empty"};
    }

    return std::unique_ptr<port::IWpsRecMuxer>{std::make_unique<WpsRecLibavMuxer>()};
}

WpsRecResult<std::unique_ptr<port::IWpsRecRemuxer>> WpsRecLibavMuxerFactory::createRemuxer()
{
    // 不校验参数：容器与路径都在 remux() 的请求里，那时才知道。
    // 工厂这一层只负责"造得出来"。
    return std::unique_ptr<port::IWpsRecRemuxer>{std::make_unique<WpsRecLibavRemuxer>()};
}

} // namespace wpsrec::mux
