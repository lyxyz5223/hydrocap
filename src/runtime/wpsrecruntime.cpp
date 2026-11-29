#include "runtime/wpsrecruntime.h"

#include "capture/wpsrecclickhighlight.h"
#include "capture/wpsrecsteadyclock.h"
#include "capture/wpsrecwindowssourcefactory.h"
#include "capture/wpsrecwindowsdeviceenumerator.h"
#include "codec/wpsreclibavencoderfactory.h"
#include "mux/wpsreclibavmuxerfactory.h"
#include "session/wpsrecdefaultsessionfactory.h"

#include <utility>

namespace wpsrec::runtime {

WpsRecResult<std::unique_ptr<WpsRecRuntime>> createRuntime(
    capture::WpsRecClickHighlightHooks clickHooks)
{
    auto runtime = std::make_unique<WpsRecRuntime>();
    runtime->clock = capture::createSteadyClock();
    if (runtime->clock == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::Internal, "cannot create the monotonic clock"};
    }

    runtime->sources = capture::createWin32SourceFactory(*runtime->clock, std::move(clickHooks));
    if (runtime->sources == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::Internal, "cannot create the capture factory"};
    }

    runtime->encoders = std::make_unique<codec::WpsRecLibavEncoderFactory>();
    runtime->muxers = std::make_unique<mux::WpsRecLibavMuxerFactory>();

    // 枚举器不依赖采集源工厂，也不打开任何设备：GUI 打开窗口时就要列显示器与麦克风。
    runtime->devices = capture::createWin32DeviceEnumerator();
    if (runtime->devices == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::Internal, "cannot create the device enumerator"};
    }

    runtime->sessions = std::make_unique<session::WpsRecDefaultSessionFactory>(
        *runtime->sources, *runtime->encoders, *runtime->muxers);

    // 后期处理与录制互不依赖：它只读已有文件、写新文件，不占任何录制锁。
    runtime->postProcess = std::make_unique<mux::WpsRecLibavPostProcessFactory>();
    return runtime;
}

} // namespace wpsrec::runtime
