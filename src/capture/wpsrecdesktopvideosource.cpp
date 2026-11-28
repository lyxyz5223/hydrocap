#include "capture/wpsrecdesktopvideosource.h"

#include <array>
#include <chrono>
#include <utility>

namespace wpsrec::capture {
namespace {

/**
 * @brief 真实睡眠的切片上限：stop() 最多等这么久就能让采集线程看到停止信号。
 */
constexpr media::WpsRecMediaTime g_waitSlice{std::chrono::milliseconds(5)};

} // namespace

WpsRecDesktopVideoSource::WpsRecDesktopVideoSource(std::unique_ptr<WpsRecScreenGrabber> grabber,
                                                   port::IWpsRecClock& clock,
                                                   WpsRecDesktopSourceOptions options,
                                                   WpsRecWaitFn wait,
                                                   WpsRecStartFn onStart,
                                                   WpsRecStopFn onStop,
                                                   WpsRecSourceClickWiring wiring)
    : m_grabber(std::move(grabber))
    , m_clock(clock)
    // 顺序要紧：`m_options` 先把入参 move 走，`m_grabRegion` 与 `m_interval` 都在后面，
    // 只能从**已经就位的 m_options** 取。反过来写成从入参取，拿到的是被移走的那份。
    , m_options(std::move(options))
    , m_wait(std::move(wait))
    , m_onStart(std::move(onStart))
    , m_onStop(std::move(onStop))
    , m_interval(media::frameInterval(m_options.frameRate))
    // 交给后端的那份区域：与 m_options.region 逐字段相同，只有热点表指针是额外挂上的。
    // 这份是后端真正用的（prepare/grab 都拿它），漏挂或没拷到，画面就整个不对。
    , m_grabRegion(m_options.region)
{
    // 外部给了表就用外部的：两张表并存时，钩子写一张、渲染读另一张，光圈永远画不出来。
    m_externalHotspot = wiring.hotspot;

    m_format.width = m_options.region.width;
    m_format.height = m_options.region.height;
    m_format.pixelFormat = media::WpsRecPixelFormat::Bgra;
    m_format.frameRate = m_options.frameRate;

    // 只有后端能把圈画进像素时才挂热点表：挂上一个后端不认的表，等于让用户以为
    // "高亮开着"，而画面里什么都没有。
    if (m_grabber != nullptr && m_grabber->drawsClickHighlight()
        && m_grabRegion.clickHighlight.enabled) {
        m_grabRegion.clickHotspot = &clickHotspot();
    }
}

WpsRecDesktopVideoSource::~WpsRecDesktopVideoSource()
{
    // 析构必须把线程收掉：否则线程会碰已销毁的成员
    stop();
}

WpsRecStatus WpsRecDesktopVideoSource::start(port::IWpsRecVideoFrameSink& sink)
{
    if (m_grabber == nullptr) {
        return {WpsRecErrorCode::InvalidArgument, "采集源没有可用的抓屏后端"};
    }
    if (!m_options.region.valid()) {
        return {WpsRecErrorCode::InvalidArgument, "采集区域宽高必须为正"};
    }
    if (!m_options.frameRate.valid()) {
        return {WpsRecErrorCode::InvalidArgument, "帧率不合法"};
    }
    if (m_running.load(std::memory_order_acquire)) {
        return {WpsRecErrorCode::FailedPrecondition, "采集已在运行"};
    }
    // 上一次运行可能已经自行结束（下游拒绝或抓屏出错，见 runLoop 的 break），
    // 那时 m_running 是 false 但 m_thread 仍 joinable。直接往下走会执行
    // m_thread = std::thread(...)，而对 joinable 的 std::thread 赋值是 std::terminate，
    // 整进程直接死掉而不是返回错误。先收掉这条已经跑完的线程。
    if (m_thread.joinable()) {
        m_thread.join();
    }

    // 采集起点钩子：热点的来源（鼠标钩子）必须在真正开抓之前挂上，否则前几百毫秒
    // 的点击会丢。失败就整体不算开始成功——高亮开着却收不到点击，比报错更难查。
    if (m_onStart) {
        const WpsRecStatus hooked = m_onStart(clickHotspot());
        if (failed(hooked)) {
            return hooked;
        }
    }

    const auto status = m_grabber->prepare(m_grabRegion);
    if (failed(status)) {
        // 已经挂上的东西要摘掉：否则这次 start 失败之后，钩子会一直留在系统里。
        if (m_onStop) {
            m_onStop();
        }
        return status;
    }

    {
        const std::lock_guard<std::mutex> lock(m_errorMutex);
        m_lastError = WpsRecStatus{};
    }
    m_emitted.store(0, std::memory_order_relaxed);
    m_skipped.store(0, std::memory_order_relaxed);
    m_stopRequested.store(false, std::memory_order_release);
    m_sink = &sink;
    m_running.store(true, std::memory_order_release);

    m_thread = std::thread([this] { runLoop(); });
    return {};
}

WpsRecStatus WpsRecDesktopVideoSource::stop()
{
    m_stopRequested.store(true, std::memory_order_release);

    if (m_thread.joinable()) {
        m_thread.join();
    }
    m_running.store(false, std::memory_order_release);
    m_sink = nullptr;

    if (m_grabber != nullptr) {
        m_grabber->release();
    }
    // 采集终点钩子放在线程 join 之后：热点表可能在采集线程上被读（快照），
    // 先卸钩子等于让最后几帧还读着已经被卸掉的来源。`stop()` 幂等，所以这里调用也必须幂等。
    if (m_onStop) {
        m_onStop();
    }
    return {};
}

media::WpsRecVideoFormat WpsRecDesktopVideoSource::format() const
{
    return m_format;
}

port::WpsRecVideoSourceCaps WpsRecDesktopVideoSource::capabilities() const noexcept
{
    port::WpsRecVideoSourceCaps caps;
    caps.supportsRegion = true;
    caps.supportsCursorToggle = true;
    caps.maxFps = 60;
    caps.hardwareAccelerated = m_grabber != nullptr && m_grabber->accelerated();
    return caps;
}

std::string_view WpsRecDesktopVideoSource::sourceId() const noexcept
{
    return m_options.sourceId;
}

bool WpsRecDesktopVideoSource::running() const noexcept
{
    return m_running.load(std::memory_order_acquire);
}

std::int64_t WpsRecDesktopVideoSource::emittedFrames() const noexcept
{
    return m_emitted.load(std::memory_order_relaxed);
}

std::int64_t WpsRecDesktopVideoSource::skippedFrames() const noexcept
{
    return m_skipped.load(std::memory_order_relaxed);
}

WpsRecStatus WpsRecDesktopVideoSource::lastError() const
{
    const std::lock_guard<std::mutex> lock(m_errorMutex);
    return m_lastError;
}

void WpsRecDesktopVideoSource::recordError(const WpsRecStatus& status)
{
    const std::lock_guard<std::mutex> lock(m_errorMutex);
    m_lastError = status;
}

void WpsRecDesktopVideoSource::waitFor(media::WpsRecMediaTime delta)
{
    if (m_wait) {
        m_wait(delta);
        return;
    }
    std::this_thread::sleep_for(delta > g_waitSlice ? g_waitSlice : delta);
}

void WpsRecDesktopVideoSource::runLoop()
{
    WpsRecFramePacer pacer;
    // 录制零点取线程真正开始跑的时刻：start() 到线程启动之间的调度延迟不应该算进首帧 pts
    pacer.reset(m_clock.now(), m_options.frameRate);

    while (!m_stopRequested.load(std::memory_order_acquire)) {
        const auto deadline = pacer.nextDeadline();

        // 等到该出帧的时刻。分片睡眠（见 waitFor）保证 stop() 不会被一整帧拖住。
        for (;;) {
            if (m_stopRequested.load(std::memory_order_acquire)) {
                m_running.store(false, std::memory_order_release);
                return;
            }
            const auto now = m_clock.now();
            if (now >= deadline) {
                break;
            }
            waitFor(deadline - now);
        }

        const auto status = emitOneFrame(pacer.pts());
        if (failed(status)) {
            // 下游拒绝或抓屏出错：原样记录并停下，等待调用方 stop() 收线程
            recordError(status);
            break;
        }
        m_skipped.fetch_add(pacer.advance(m_clock.now()), std::memory_order_relaxed);
    }

    m_running.store(false, std::memory_order_release);
}

WpsRecStatus WpsRecDesktopVideoSource::emitOneFrame(media::WpsRecMediaTime pts)
{
    WpsRecGrabResult result;
    const auto status = m_grabber->grab(m_grabRegion, result);
    if (failed(status)) {
        return status;
    }
    if (result.buffer == nullptr) {
        return {WpsRecErrorCode::Internal, "抓屏后端返回了空缓冲"};
    }
    // 走到这里就算"产出"了一帧：即使下游随后拒绝，它也真实产生过，统计上不能吞掉
    m_emitted.fetch_add(1, std::memory_order_relaxed);

    std::array<media::WpsRecPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = media::WpsRecPlaneView{result.buffer->data(), result.stride};

    const media::WpsRecVideoFrame frame(m_format, pts, result.buffer, planes, 1, m_interval);
    if (m_sink == nullptr) {
        return {WpsRecErrorCode::Internal, "采集源在运行但没有下游出口"};
    }
    return m_sink->onVideoFrame(frame);
}

} // namespace wpsrec::capture
