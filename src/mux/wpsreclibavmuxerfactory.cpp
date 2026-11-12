#include "mux/wpsreclibavmuxerfactory.h"

#include "mux/wpsreclibavmuxer.h"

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

} // namespace wpsrec::mux
