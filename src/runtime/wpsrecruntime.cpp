#include "runtime/wpsrecruntime.h"

#include "capture/wpsrecsteadyclock.h"
#include "capture/wpsrecwindowssourcefactory.h"
#include "codec/wpsreclibavencoderfactory.h"
#include "mux/wpsreclibavmuxerfactory.h"
#include "session/wpsrecdefaultsessionfactory.h"

#include <utility>

namespace wpsrec::runtime {

WpsRecResult<std::unique_ptr<WpsRecRuntime>> createRuntime()
{
    auto runtime = std::make_unique<WpsRecRuntime>();
    runtime->clock = capture::createSteadyClock();
    if (runtime->clock == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::Internal, "cannot create the monotonic clock"};
    }

    runtime->sources = capture::createWin32SourceFactory(*runtime->clock);
    if (runtime->sources == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::Internal, "cannot create the capture factory"};
    }

    runtime->encoders = std::make_unique<codec::WpsRecLibavEncoderFactory>();
    runtime->muxers = std::make_unique<mux::WpsRecLibavMuxerFactory>();
    runtime->sessions = std::make_unique<session::WpsRecDefaultSessionFactory>(
        *runtime->sources, *runtime->encoders, *runtime->muxers);
    return runtime;
}

} // namespace wpsrec::runtime
