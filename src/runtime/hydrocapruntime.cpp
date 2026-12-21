#include "runtime/hydrocapruntime.h"

#include "capture/hydrocapclickhighlight.h"
#include "capture/hydrocapsteadyclock.h"
#include "capture/hydrocapwindowssourcefactory.h"
#include "capture/hydrocapwindowsdeviceenumerator.h"
#include "codec/hydrocaplibavencoderfactory.h"
#include "mux/hydrocaplibavmuxerfactory.h"
#include "runtime/hydrocapffmpegbridge.h"
#include "session/hydrocapdefaultsessionfactory.h"

#include <utility>

namespace hydrocap::runtime {

HydrocapResult<std::unique_ptr<HydrocapRuntime>> createRuntime(
    capture::HydrocapClickHighlightHooks clickHooks)
{
    // 先接管 libav 全局日志，再创建任何编码器、封装器或枚举器。
    installFfmpegLogBridge();
    auto runtime = std::make_unique<HydrocapRuntime>();
    runtime->clock = capture::createSteadyClock();
    if (runtime->clock == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::Internal, "cannot create the monotonic clock"};
    }

    runtime->sources = capture::createWin32SourceFactory(*runtime->clock, std::move(clickHooks));
    if (runtime->sources == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::Internal, "cannot create the capture factory"};
    }

    runtime->encoders = std::make_unique<codec::HydrocapLibavEncoderFactory>();
    runtime->muxers = std::make_unique<mux::HydrocapLibavMuxerFactory>();

    // 枚举器不依赖采集源工厂，也不打开任何设备：GUI 打开窗口时就要列显示器与麦克风。
    runtime->devices = capture::createWin32DeviceEnumerator();
    if (runtime->devices == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::Internal, "cannot create the device enumerator"};
    }

    runtime->sessions = std::make_unique<session::HydrocapDefaultSessionFactory>(
        *runtime->sources, *runtime->encoders, *runtime->muxers);

    // 后期处理与录制互不依赖：它只读已有文件、写新文件，不占任何录制锁。
    runtime->postProcess = std::make_unique<mux::HydrocapLibavPostProcessFactory>();
    return runtime;
}

} // namespace hydrocap::runtime
