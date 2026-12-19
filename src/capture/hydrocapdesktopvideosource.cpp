#include "capture/hydrocapdesktopvideosource.h"

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include <windows.h>

// timeBeginPeriod / timeEndPeriod 在 winmm 里。
#include <timeapi.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace hydrocap::capture {
namespace {

/**
 * @brief 真实睡眠的切片上限：stop() 最多等这么久就能让采集线程看到停止信号。
 */
constexpr media::HydrocapMediaTime g_waitSlice{std::chrono::milliseconds(5)};

/**
 * @brief 采集线程生命周期内的系统定时器精度提升。
 *
 * Windows 的默认定时器分辨率是 15.6 ms，`sleep_for(5ms)` 实测睡 15.4 ms
 * （20 次合计 308.9 ms，理论 100 ms）。采集循环把 33 ms 的帧间隔切成 5 ms 片去睡，
 * 于是每帧被拖长——实测请求 15/24/30/60 fps 分别只得到 7.6/10.1/10.1/11.5 fps。
 *
 * `timeBeginPeriod(1)` 把分辨率提到 1 ms。代价是整机功耗略升，所以只在采集线程
 * 活着时持有，stop() 之后立刻还原。begin/end 必须严格配平，故包成 RAII。
 */
class HydrocapTimerResolutionGuard {
public:
    HydrocapTimerResolutionGuard() { m_raised = (timeBeginPeriod(1) == TIMERR_NOERROR); }

    ~HydrocapTimerResolutionGuard()
    {
        if (m_raised) {
            (void)timeEndPeriod(1);
        }
    }

    HydrocapTimerResolutionGuard(const HydrocapTimerResolutionGuard&) = delete;
    HydrocapTimerResolutionGuard& operator=(const HydrocapTimerResolutionGuard&) = delete;

private:
    bool m_raised{false}; /**< 只有真的提上去了才还原。 */
};

/**
 * @brief 高精度可等待定时器，专供采集线程的节拍睡眠。
 *
 * @note 为什么不直接用 `std::this_thread::sleep_for`：MSVC 把它落到 `Sleep()` 上，
 *       而 `Sleep()` 的粒度跟着系统定时器走。实测即使 `timeBeginPeriod(1)` 已经
 *       生效，`sleep_for(4ms)` 仍会睡到下一个 15.6 ms 刻度——**每轮多花 11 ms，
 *       60 fps 直接掉到 36 fps，而抓屏本身只要 12 ms**。这是"CPU 不高、帧率也上
 *       不去"的真正原因（`[profile] 等节拍` 一行就是量它的）。
 *
 *       `CreateWaitableTimerExW(..., CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, ...)`
 *       是 Win10 1803 起提供的高精度定时器，不依赖全局定时器分辨率，实测
 *       请求 4 ms 只会多睡 0.1~0.3 ms。老系统上创建失败就退回普通定时器，
 *       再失败就退回 `sleep_for`——最坏情况与旧行为相同，不会更差。
 */
class HydrocapHighResolutionTimer {
public:
    HydrocapHighResolutionTimer()
    {
        m_timer = CreateWaitableTimerExW(nullptr, nullptr,
                                         CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                         TIMER_ALL_ACCESS);
        if (m_timer == nullptr) {
            // 1803 之前没有这个标志；普通可等待定时器至少不会被 sleep_for 的
            // 15.6 ms 刻度拖住。
            m_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        }
    }

    ~HydrocapHighResolutionTimer()
    {
        if (m_timer != nullptr) {
            (void)CloseHandle(m_timer);
        }
    }

    HydrocapHighResolutionTimer(const HydrocapHighResolutionTimer&) = delete;
    HydrocapHighResolutionTimer& operator=(const HydrocapHighResolutionTimer&) = delete;

    /** @brief 睡眠指定纳秒数；定时器不可用时返回 false，让调用方退回 sleep_for。 */
    [[nodiscard]] bool wait(std::int64_t nanos)
    {
        if (m_timer == nullptr || nanos <= 0) {
            return false;
        }
        // 相对截止时间用负数表示，单位 100 ns。至少 1 个刻度，0 会让
        // SetWaitableTimer 当成"立刻到期"（也能工作，但语义上不清晰）。
        const std::int64_t ticks = nanos / 100 > 0 ? nanos / 100 : 1;
        LARGE_INTEGER due{};
        due.QuadPart = -ticks;
        if (SetWaitableTimer(m_timer, &due, 0, nullptr, nullptr, FALSE) == FALSE) {
            return false;
        }
        return WaitForSingleObject(m_timer, INFINITE) == WAIT_OBJECT_0;
    }

private:
    HANDLE m_timer{nullptr};
};

/**
 * @brief 分阶段计时的开关与累加器。
 *
 * 只在设置环境变量 `HYDROCAP_PROFILE=1` 时启用；默认路径上除一次 bool continue
 * 判断外没有任何额外开销。用来回答"帧率到底丢在哪一段"，不要拿推测代替它。
 */
bool profileEnabled() noexcept
{
    static const bool enabled = std::getenv("HYDROCAP_PROFILE") != nullptr;
    return enabled;
}

std::int64_t elapsedNs(std::chrono::steady_clock::time_point from,
                       std::chrono::steady_clock::time_point to) noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count();
}

struct ProfileCounters {
    std::atomic<std::int64_t> grabNs{0};        /**< grab() 累计耗时。 */
    std::atomic<std::int64_t> grabCount{0};     /**< grab() 次数。 */
    std::atomic<std::int64_t> emitNs{0};        /**< emitOneFrame 累计耗时（含入队等待）。 */
    std::atomic<std::int64_t> encodeNs{0};      /**< 下游 onVideoFrame 累计耗时（缩放+编码）。 */
    std::atomic<std::int64_t> encodeCount{0};   /**< 下游调用次数。 */
    std::atomic<std::int64_t> encodeMaxNs{0};   /**< 下游单次最长耗时（找卡顿用）。 */
    std::atomic<std::int64_t> queueFullWait{0}; /**< 队列满进入等待的次数。 */
    std::atomic<std::int64_t> skipped{0};       /**< pacer 跳过帧数。 */
    std::atomic<std::int64_t> dropped{0};       /**< 队列满丢弃帧数。 */
    std::atomic<std::int64_t> loopNs{0};        /**< 采集循环总时长。 */
    std::atomic<std::int64_t> waitNs{0};        /**< 等节拍累计耗时（循环里"干等"的部分）。 */
    std::atomic<std::int64_t> waitSlices{0};    /**< sleep_for 实际被调用的次数。 */
};

ProfileCounters g_profile;

void printProfile() noexcept
{
    const auto grabCount = g_profile.grabCount.load();
    const auto encodeCount = g_profile.encodeCount.load();
    const auto grabMs = grabCount > 0 ? (g_profile.grabNs.load() / 1.0e6) / grabCount : 0.0;
    const auto emitMs = grabCount > 0 ? (g_profile.emitNs.load() / 1.0e6) / grabCount : 0.0;
    const auto encodeMs =
        encodeCount > 0 ? (g_profile.encodeNs.load() / 1.0e6) / encodeCount : 0.0;
        std::fprintf(stderr,
                     "[profile] 循环 %.2f s | grab %lld 次 平均 %.2f ms | emit 平均 %.2f ms | "
                     "下游 %lld 次 平均 %.2f ms 最长 %.2f ms | 队列满等待 %lld 次 | "
                     "pacer 跳过 %lld | 队列丢弃 %lld\n",
                     g_profile.loopNs.load() / 1.0e9, static_cast<long long>(grabCount), grabMs,
                     emitMs, static_cast<long long>(encodeCount), encodeMs,
                     g_profile.encodeMaxNs.load() / 1.0e6,
                     static_cast<long long>(g_profile.queueFullWait.load()),
                     static_cast<long long>(g_profile.skipped.load()),
                     static_cast<long long>(g_profile.dropped.load()));
    // 等节拍单独报一行：它常常才是"抓都在跑、帧率却上不去"的真正去处。
    std::fprintf(stderr, "[profile] 等节拍 累计 %.2f s | 分片睡眠 %lld 次\n",
                 g_profile.waitNs.load() / 1.0e9,
                 static_cast<long long>(g_profile.waitSlices.load()));
}

/** @brief 采集循环作用域计时：提前 return 也能记下总时长。 */
struct ProfileLoopTimer {
    std::chrono::steady_clock::time_point start;

    ProfileLoopTimer() : start(std::chrono::steady_clock::now()) {}

    ~ProfileLoopTimer()
    {
        g_profile.loopNs.fetch_add(elapsedNs(start, std::chrono::steady_clock::now()));
    }
};

/** @brief 进程退出时打印，避免采集线程提前 return 时漏掉。 */
struct ProfileFlusher {
    ~ProfileFlusher()
    {
        if (profileEnabled()) {
            printProfile();
        }
    }
};

[[maybe_unused]] const ProfileFlusher g_profileFlusher;

} // namespace

HydrocapDesktopVideoSource::HydrocapDesktopVideoSource(std::unique_ptr<HydrocapScreenGrabber> grabber,
                                                   port::IHydrocapClock& clock,
                                                   HydrocapDesktopSourceOptions options,
                                                   HydrocapWaitFn wait,
                                                   HydrocapStartFn onStart,
                                                   HydrocapMakeStopFn onStop,
                                                   HydrocapSourceClickWiring wiring)
    : m_grabber(std::move(grabber))
    , m_clock(clock)
    // 顺序要紧：`m_options` 先把入参 move 走，`m_grabRegion` 与 `m_interval` 都在后面，
    // 只能从**已经就位的 m_options** 取。反过来写成从入参取，拿到的是被移走的那份。
    , m_options(std::move(options))
    , m_wait(std::move(wait))
    , m_onStart(std::move(onStart))
    , m_makeOnStop(std::move(onStop))
    , m_interval(media::frameInterval(m_options.frameRate))
    // 交给后端的那份区域：与 m_options.region 逐字段相同，只有热点表指针是额外挂上的。
    // 这份是后端真正用的（prepare/grab 都拿它），漏挂或没拷到，画面就整个不对。
    , m_grabRegion(m_options.region)
{
    // 外部给了表就用外部的：两张表并存时，钩子写一张、渲染读另一张，光圈永远画不出来。
    m_externalHotspot = wiring.hotspot;

    // 0 表示不按字节限队，只按帧数；用户在设置里填了上限才生效。
    m_queueByteLimit = static_cast<std::size_t>(m_options.maxQueueBytes);

    m_format.width = m_options.region.width;
    m_format.height = m_options.region.height;
    m_format.pixelFormat = media::HydrocapPixelFormat::Bgra;
    m_format.frameRate = m_options.frameRate;

    // 只有后端能把圈画进像素时才挂热点表：挂上一个后端不认的表，等于让用户以为
    // "高亮开着"，而画面里什么都没有。
    if (m_grabber != nullptr && m_grabber->drawsClickHighlight()
        && m_grabRegion.hasClickHighlight()) {
        m_grabRegion.clickHotspot = &clickHotspot();
    }
}

HydrocapDesktopVideoSource::~HydrocapDesktopVideoSource()
{
    // 析构必须把线程收掉：否则线程会碰已销毁的成员
    stop();
}

HydrocapStatus HydrocapDesktopVideoSource::prepare()
{
    if (m_grabber == nullptr) {
        return {HydrocapErrorCode::InvalidArgument, "采集源没有可用的抓屏后端"};
    }
    if (!m_options.region.valid()) {
        return {HydrocapErrorCode::InvalidArgument, "采集区域宽高必须为正"};
    }

    // 先按"能不能直出 NV12"定策，再让后端准备。顺序不能反：后端一旦按某种格式
    // 建了纹理与转换器，中途换格式就得把整套 D3D 资源丢掉重来。
    //
    // 为什么优先要 NV12：BGRA 一帧 3072x1728 是 21 MB，读回并做 CPU 颜色转换要
    // 11~13 ms（实测单线程 sws），此时 60fps 的帧预算只有 16.7 ms；NV12 一帧是
    // 3 MB，且转换在 GPU 里由 `ID3D11VideoProcessor` 完成，CPU 侧只剩一次读回。
    // 光圈开着时不要 NV12：圆圈是按 BGRA 逐像素混出来的（见抓屏后端的说明）。
    const bool wantNv12 = m_grabber->supportsPixelFormat(media::HydrocapPixelFormat::Nv12);
    m_grabRegion.targetPixelFormat =
        wantNv12 ? media::HydrocapPixelFormat::Nv12 : media::HydrocapPixelFormat::Bgra;

    const HydrocapStatus prepared = m_grabber->prepare(m_grabRegion);
    if (!prepared.ok()) {
        return prepared;
    }

    // 后端可能降级（比如本机没有可用的 GPU 转换器）：以它实际交付的为准，而不是
    // 以我们请求的为准。这里若还按 NV12 报给会话层，编码器就会按 NV12 打开，
    // 而每帧来的都是 BGRA——那是最难查的一类花屏。
    if (m_grabRegion.targetPixelFormat == media::HydrocapPixelFormat::Nv12
        && !m_grabber->supportsPixelFormat(media::HydrocapPixelFormat::Nv12)) {
        m_grabRegion.targetPixelFormat = media::HydrocapPixelFormat::Bgra;
    }

    std::int32_t outWidth = 0;
    std::int32_t outHeight = 0;
    m_grabRegion.resolvedOutputSize(outWidth, outHeight);
    m_format.width = outWidth;
    m_format.height = outHeight;
    m_format.pixelFormat = m_grabRegion.targetPixelFormat;
    m_format.frameRate = m_options.frameRate;
    return {};
}

HydrocapStatus HydrocapDesktopVideoSource::start(port::IHydrocapVideoFrameSink& sink)
{
    if (m_grabber == nullptr) {
        return {HydrocapErrorCode::InvalidArgument, "采集源没有可用的抓屏后端"};
    }
    if (!m_options.region.valid()) {
        return {HydrocapErrorCode::InvalidArgument, "采集区域宽高必须为正"};
    }
    if (!m_options.frameRate.valid()) {
        return {HydrocapErrorCode::InvalidArgument, "帧率不合法"};
    }
    if (m_running.load(std::memory_order_acquire)) {
        return {HydrocapErrorCode::FailedPrecondition, "采集已在运行"};
    }
    // 上一次运行可能已经自行结束（下游拒绝或抓屏出错，见 runLoop 的 break），
    // 那时 m_running 是 false 但 m_thread 仍 joinable。直接往下走会执行
    // m_thread = std::thread(...)，而对 joinable 的 std::thread 赋值是 std::terminate，
    // 整进程直接死掉而不是返回错误。先收掉这条已经跑完的线程。
    if (m_thread.joinable()) {
        m_thread.join();
    }
    // 编码线程同理：采集线程自行退出时会在末尾把它叫醒，但 join 要在这里做。
    if (m_encodeThread.joinable()) {
        m_encodeThread.join();
    }

    // 采集起点钩子：热点的来源（鼠标钩子）必须在真正开抓之前挂上，否则前几百毫秒
    // 的点击会丢。失败就整体不算开始成功——高亮开着却收不到点击，比报错更难查。
    //
    // 这一刻就是调用方记"录制零点"的时刻，后面预热花掉多少，首帧 pts 就得往前挪多少。
    const auto startCallTime = std::chrono::steady_clock::now();
    if (m_onStart) {
        const HydrocapStatus hooked = m_onStart(clickHotspot());
        if (failed(hooked)) {
            return hooked;
        }
    }

    const auto status = m_grabber->prepare(m_grabRegion);
    if (failed(status)) {
        // 已经挂上的东西要摘掉：否则这次 start 失败之后，钩子会一直留在系统里。
        // 这里还没走预热，所以本次的预热耗时按 0 生成一个回调——生成器本身为空时
        // 就没有任何东西可卸，直接跳过。
        if (m_makeOnStop) {
            HydrocapStopFn undo = m_makeOnStop(0);
            if (undo) {
                undo(0);
            }
        }
        return status;
    }
    {
        const std::lock_guard<std::mutex> lock(m_errorMutex);
        m_lastError = HydrocapStatus{};
    }
    m_emitted.store(0, std::memory_order_relaxed);
    m_skipped.store(0, std::memory_order_relaxed);
    m_droppedByQueue.store(0, std::memory_order_relaxed);
    m_stopRequested.store(false, std::memory_order_release);

    // 预热一次：DDA 刚建好 duplication 时给的是全零帧，grab() 会一直等到有内容为止
    // （最多 g_firstFrameWaitMs，500 ms）。这段等待若发生在采集线程里，pacer 还停在
    // 零点，第一帧的内容却是半秒之后的桌面，却被标成 pts=0——开头半秒画面比声音超前，
    // 播放起来就是"一开录音画就对不上"。挪到起线程之前做，pacer 的零点才落在
    // "已经能立刻出图"的时刻。
    //
    // 但"挪出来"只解决了一半：pacer 零点在线程里取，仍然比调用方的录制零点晚这段预热。
    // 实测 3072x1920 静止桌面下这段约 90 ms，文件里就是视频第 0 帧比音频第 0 帧晚 90 ms
    // ——听起来正是"先有声音，过一会儿才有画面"。所以把这段量出来存进 m_startupDelayNs，
    // 由 runLoop 把它加进**每一帧的 pts**（首帧内容出现在预热之后，它的时间戳必须把这
    // 段算进去）。不能改 pacer 零点：零点往前挪会让 advance() 把开头几帧当成迟到跳过，
    // 第一帧被冻住一整段预热，第二帧再跳一大格——补偿变成了"开头卡一下"。
    //
    // 失败不改写 start() 的结果：抓屏故障的既有契约是"线程起来后自行停止并记录原因"。
    // 这里只把原因存下、置一个标志，让采集线程一进来就按它收尾，不再重复抓一次。
    // 必须放在上面清 m_lastError **之后**，否则这条原因会被顺手抹掉。
    {
        HydrocapGrabResult warmup;
        const HydrocapStatus grabbed = m_grabber->grab(m_grabRegion, warmup);
        const auto warmupNs =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - startCallTime)
                .count();
        m_startupDelayNs.store(warmupNs, std::memory_order_relaxed);
        m_warmupFailed.store(failed(grabbed), std::memory_order_release);
        if (failed(grabbed)) {
            const std::lock_guard<std::mutex> lock(m_errorMutex);
            m_lastError = grabbed;
        }
    }

    // 本次 start 的终点钩子：把本次预热耗时绑进去再交给 stop()。
    //   绑定时机必须在起线程之前——stop() 可能在任何时刻被调用，而 m_onStop 本身
    //   不能是"生成器"，否则 stop() 里就没有函数可调了。
    //   绑定的是**局部变量**里的本次耗时，不是 m_startupDelayNs 字段：同一个源反复
    //   start/stop（暂停续录）时字段会被下一次覆盖，读字段会把下一次的数用在这一次上。
    if (m_makeOnStop) {
        const std::int64_t thisStartupNs = m_startupDelayNs.load(std::memory_order_relaxed);
        m_onStop = m_makeOnStop(thisStartupNs);
    }

    m_sink = &sink;
    m_running.store(true, std::memory_order_release);

    // 先起编码线程再起采集线程：采集线程的第一帧立刻入队，接收方必须已经在等。
    {
        const std::lock_guard<std::mutex> lock(m_queueMutex);
        m_queue.clear();
        m_queueBytes = 0;
    }
    m_encodeStop.store(false, std::memory_order_release);
    m_encodeThread = std::thread([this] { encodeLoop(); });
    m_thread = std::thread([this] { runLoop(); });
    return {};
}

HydrocapStatus HydrocapDesktopVideoSource::stop()
{
    m_stopRequested.store(true, std::memory_order_release);

    // 顺序有讲究：先停采集线程（不再产新帧），再让编码线程排空队列。
    // 反过来的话编码线程可能在采集线程还在入队时就退出，剩下的帧永远没人处理。
    if (m_thread.joinable()) {
        m_thread.join();
    }

    m_encodeStop.store(true, std::memory_order_release);
    m_queueCv.notify_all();
    if (m_encodeThread.joinable()) {
        m_encodeThread.join();
    }

    m_running.store(false, std::memory_order_release);
    // m_sink 必须在编码线程 join 之后才清：编码线程还在读它。
    m_sink = nullptr;

    if (m_grabber != nullptr) {
        m_grabber->release();
    }
    // 采集终点钩子放在线程 join 之后：热点表可能在采集线程上被读（快照），
    // 先卸钩子等于让最后几帧还读着已经被卸掉的来源。`stop()` 幂等，所以这里调用也必须幂等。
    //
    // 不带参数：本次的预热耗时已经在 start() 里 bind 进这个回调了（见 m_makeOnStop）。
    if (m_onStop) {
        m_onStop(0);
        // 调完就摘掉：会话层复用同一个源时，pause() 停一次、stop() 还可能再停一次，
        // 中间没有新的 start()。留着旧回调等于把同一个"卸钩子"执行两遍（工厂接口
        // 允许外部传 onStop，GUI 只是暂时没传）。下一次 start() 会 bind 新的一份。
        m_onStop = nullptr;
    }
    return {};
}

media::HydrocapVideoFormat HydrocapDesktopVideoSource::format() const
{
    return m_format;
}

port::HydrocapVideoSourceCaps HydrocapDesktopVideoSource::capabilities() const noexcept
{
    port::HydrocapVideoSourceCaps caps;
    caps.supportsRegion = true;
    caps.supportsCursorToggle = true;
    caps.maxFps = 60;
    caps.hardwareAccelerated = m_grabber != nullptr && m_grabber->accelerated();
    return caps;
}

std::string_view HydrocapDesktopVideoSource::sourceId() const noexcept
{
    return m_options.sourceId;
}

bool HydrocapDesktopVideoSource::running() const noexcept
{
    return m_running.load(std::memory_order_acquire);
}

std::int64_t HydrocapDesktopVideoSource::emittedFrames() const noexcept
{
    return m_emitted.load(std::memory_order_relaxed);
}

std::int64_t HydrocapDesktopVideoSource::skippedFrames() const noexcept
{
    // 只报 pacer 跳过的帧：这是"采集没跟上节拍"。
    // 早先我把队列丢弃也加进来，结果是用户看到"跳了 200 帧"却分不清该调帧率还是调队列。
    // 队列丢弃另走 droppedByQueue()。
    return m_skipped.load(std::memory_order_relaxed);
}

std::int64_t HydrocapDesktopVideoSource::droppedByQueue() const noexcept
{
    return m_droppedByQueue.load(std::memory_order_relaxed);
}

std::int64_t HydrocapDesktopVideoSource::startupDelayNs() const noexcept
{
    return m_startupDelayNs.load(std::memory_order_relaxed);
}

HydrocapStatus HydrocapDesktopVideoSource::lastError() const
{
    const std::lock_guard<std::mutex> lock(m_errorMutex);
    return m_lastError;
}

void HydrocapDesktopVideoSource::recordError(const HydrocapStatus& status)
{
    const std::lock_guard<std::mutex> lock(m_errorMutex);
    m_lastError = status;
}

void HydrocapDesktopVideoSource::waitFor(media::HydrocapMediaTime delta)
{
    if (m_wait) {
        m_wait(delta);
        return;
    }
    // 定时器按线程持有：采集线程是唯一调用者，省掉跨线程同步，也不会因为
    // 别的线程同时睡眠而抢同一个句柄。
    thread_local HydrocapHighResolutionTimer timer;
    if (profileEnabled()) {
        g_profile.waitSlices.fetch_add(1);
    }
    const std::int64_t nanos =
        delta > g_waitSlice ? g_waitSlice.count() : delta.count();
    if (!timer.wait(nanos)) {
        std::this_thread::sleep_for(delta > g_waitSlice ? g_waitSlice : delta);
    }
}

void HydrocapDesktopVideoSource::runLoop()
{
    // 整段采集期间都要 1 ms 定时器精度，收尾时随对象析构还原。
    const HydrocapTimerResolutionGuard timerGuard;

    // 启动前那次预热已经失败：按既有契约在本线程里收尾（原因 start() 已经写进
    // m_lastError），不再重复抓一次——否则 grab 调用次数会比旧行为多一次。
    if (m_warmupFailed.exchange(false, std::memory_order_acq_rel)) {
        m_encodeStop.store(true, std::memory_order_release);
        m_queueCv.notify_all();
        if (m_encodeThread.joinable()) {
            m_encodeThread.join();
        }
        m_running.store(false, std::memory_order_release);
        return;
    }

    HydrocapFramePacer pacer;
    // 录制零点取线程真正开始跑的时刻：start() 到线程启动之间的调度延迟不该算进首帧 pts。
    // 预热那段等待是**真实过去的时间**，第一帧的内容就是预热结束后的桌面，所以这段
    // 耗时以常量的形式加在下面每一帧的 pts 上（startupOffset）：零点保持在线程起跑处，
    // 首帧 pts = 预热耗时，与调用方"start() 被调用的那一刻"这条时间轴对齐。
    //
    // 不能把零点往前挪：`advance()` 会把"已经过点"的帧直接跳过，结果是首帧 pts=0、
    // 第二帧 pts≈预热耗时，开头整整冻住一个预热时长，画面还整体比声音超前同样的量。
    pacer.reset(m_clock.now(), m_options.frameRate);
    const media::HydrocapMediaTime startupOffset{
        m_startupDelayNs.load(std::memory_order_relaxed)};

    const bool profiling = profileEnabled();
    const auto profilingLoop = profiling ? std::make_unique<ProfileLoopTimer>()
                                         : std::unique_ptr<ProfileLoopTimer>{};

    while (!m_stopRequested.load(std::memory_order_acquire)) {
        const auto deadline = pacer.nextDeadline();

        // 等到该出帧的时刻。分片睡眠（见 waitFor）保证 stop() 不会被一整帧拖住。
        const auto waitStart = profiling ? std::chrono::steady_clock::now()
                                         : std::chrono::steady_clock::time_point{};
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
        if (profiling) {
            g_profile.waitNs.fetch_add(
                elapsedNs(waitStart, std::chrono::steady_clock::now()));
        }

        const auto emitStart = std::chrono::steady_clock::now();
        const auto status = emitOneFrame(pacer.pts() + startupOffset);
        if (profiling) {
            g_profile.emitNs.fetch_add(elapsedNs(emitStart, std::chrono::steady_clock::now()));
        }
        if (failed(status)) {
            // 下游拒绝或抓屏出错：原样记录并停下，等待调用方 stop() 收线程
            recordError(status);
            break;
        }
        const auto skipped = pacer.advance(m_clock.now());
        m_skipped.fetch_add(skipped, std::memory_order_relaxed);
        if (profiling) {
            g_profile.skipped.fetch_add(skipped);
        }
    }

    // 采集线程要退出了，编码线程也必须跟着收——否则它会永远等在队列上，而调用方
    // 可能根本不调 stop()（例如采集自行失败的路径）。
    m_encodeStop.store(true, std::memory_order_release);
    m_queueCv.notify_all();

    // 等编码线程把队列排空再报"停了"。
    //
    // 为什么必须等：`running()` 的契约是"还在采集吗"，但调用方（以及测试）真正依赖
    // 的是"停了之后不会再有帧交出来"。解耦之后采集线程先于编码线程结束，若这里不 join，
    // running() 刚变 false 时队列里可能还压着几帧没交付，调用方一读统计就对不上。
    // 这里是采集线程 join 编码线程，编码线程只读队列与 m_sink，不存在来回等待，不会死锁。
    if (m_encodeThread.joinable()) {
        m_encodeThread.join();
    }

    if (profiling) {
        g_profile.dropped.store(m_droppedByQueue.load());
    }

    m_running.store(false, std::memory_order_release);
}

void HydrocapDesktopVideoSource::encodeLoop()
{
    for (;;) {
        PendingFrame pending;
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_queueCv.wait(lock, [this] {
                return m_encodeStop.load(std::memory_order_acquire) || !m_queue.empty();
            });
            // 退出条件：已收到停止信号**且队列已排空**。只看停止信号会丢掉最后几帧，
            // 而"排空"是本实现的承诺——stop() 返回时该写的帧都已经交给下游。
            if (m_queue.empty()) {
                return;
            }
            pending = std::move(m_queue.front());
            if (pending.buffer != nullptr) {
                m_queueBytes -= pending.buffer->size();
            }
            m_queue.pop_front();
        }
        // 腾出位置了，叫醒可能正等着入队的采集线程。
        m_queueCv.notify_all();

        // 按**这一帧实际的**像素格式装配平面。NV12 是两平面：Y 整幅 + UV 半高，
        // UV 紧接在 Y 之后（`grab()` 的契约保证紧凑排列）。沿用 m_format 里的格式
        // 而不是每帧重算：会话层已经按 prepare() 报的格式开好编码器了，这里必须一致，
        // 否则编码器会以 "frame format does not match" 拒帧。
        std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
        std::size_t planeCount = 1;
        if (pending.pixelFormat == media::HydrocapPixelFormat::Nv12) {
            const std::size_t lumaBytes = static_cast<std::size_t>(m_format.width)
                                        * static_cast<std::size_t>(m_format.height);
            planes[0] = media::HydrocapPlaneView{pending.buffer->data(), pending.stride};
            planes[1] = media::HydrocapPlaneView{pending.buffer->data() + lumaBytes, pending.stride2};
            planeCount = 2;
        } else {
            planes[0] = media::HydrocapPlaneView{pending.buffer->data(), pending.stride};
        }
        const media::HydrocapVideoFrame frame(m_format, pending.pts, pending.buffer, planes,
                                            planeCount, m_interval);
        const bool profiling = profileEnabled();
        const auto encodeStart = std::chrono::steady_clock::now();
        const HydrocapStatus status = m_sink->onVideoFrame(frame);
        if (profiling) {
            const std::int64_t tookNs =
                elapsedNs(encodeStart, std::chrono::steady_clock::now());
            g_profile.encodeNs.fetch_add(tookNs);
            g_profile.encodeCount.fetch_add(1);
            std::int64_t seen = g_profile.encodeMaxNs.load();
            while (tookNs > seen
                   && !g_profile.encodeMaxNs.compare_exchange_weak(seen, tookNs)) {
            }
        }
        // 交出去就算"产出"了一帧，**不管下游接受与否**：emittedFrames() 回答的是
        // "这一路有没有在供数"，被下游拒收的帧同样是供过的数据。排除它会让
        // "下游第 1 帧就拒绝"的路径报告 0，看起来像采集根本没工作。
        m_emitted.fetch_add(1, std::memory_order_relaxed);
        if (failed(status)) {
            // 下游拒绝（编码器打不开、磁盘写失败等）：记下原因，让采集线程停下，
            // 然后**立刻结束本线程**，不再处理队列里剩下的帧。
            //
            // 不能"排空再退"：下游已经明确拒绝，继续喂只会拿到同样的错误，而且会让
            // emittedFrames() 与 sink 实际收到的帧数对不上（实测多出 2 帧）。
            // 这些已抓但没送出的帧就丢掉——它们本来也不会进文件。
            recordError(status);
            m_stopRequested.store(true, std::memory_order_release);
            return;
        }
    }
}

HydrocapStatus HydrocapDesktopVideoSource::emitOneFrame(media::HydrocapMediaTime pts)
{
    HydrocapGrabResult result;
    const bool profiling = profileEnabled();
    const auto grabStart = std::chrono::steady_clock::now();
    const auto status = m_grabber->grab(m_grabRegion, result);
    if (profiling) {
        g_profile.grabNs.fetch_add(elapsedNs(grabStart, std::chrono::steady_clock::now()));
        g_profile.grabCount.fetch_add(1);
    }
    if (failed(status)) {
        return status;
    }
    if (result.buffer == nullptr) {
        return {HydrocapErrorCode::Internal, "抓屏后端返回了空缓冲"};
    }
    if (m_sink == nullptr) {
        return {HydrocapErrorCode::Internal, "采集源在运行但没有下游出口"};
    }

    // 入队就返回：编码在 encodeLoop 里并行完成，采集线程不必等它。
    {
        std::unique_lock<std::mutex> lock(m_queueMutex);
        // 队列满时先让出固定的 2 ms 给编码线程消化。这个等待**不跟帧时长走**：
        // 等满一帧会把采集线程按住整整一格，pacer 补帧时反而更可能跳帧，而丢一帧
        // 本来就是这条路径要接受的代价。等 2 ms 只是给编码线程一个调度机会。
        // 不能无限等：编码若卡死，采集必须照常推进、照常丢帧；
        // 也不能立刻丢：空转丢弃在假时钟下会把时间轴飞快推走
        // （实测测试里 50 个循环换 1 帧，pts 直接跳到 16 秒）。
        if (m_queue.size() >= m_queueLimit) {
            if (profiling) {
                g_profile.queueFullWait.fetch_add(1);
            }
            m_queueCv.wait_for(lock, std::chrono::milliseconds(2), [this] {
                return m_queue.size() < m_queueLimit
                       || m_encodeStop.load(std::memory_order_acquire);
            });
        }
        // 等过之后仍然满：丢**最旧**的一帧。丢最新的会让画面卡在旧内容上，
        // 丢最旧的相当于"少录一帧"，与 pacer 跳帧的观感一致。
        // 除了帧数，还要按像素总字节限队：4K 一帧 33 MB，只限 12 帧会让队列膨胀到
        // 近 400 MB，标注一慢就顶满。字节上限见 kQueueByteLimit。
        const std::size_t frameBytes = result.buffer != nullptr ? result.buffer->size() : 0;
        while (!m_queue.empty()
               && (m_queue.size() >= m_queueLimit
                   || (m_queueByteLimit > 0 && m_queueBytes + frameBytes > m_queueByteLimit))) {
            if (m_queue.front().buffer != nullptr) {
                m_queueBytes -= m_queue.front().buffer->size();
            }
            m_queue.pop_front();
            m_droppedByQueue.fetch_add(1, std::memory_order_relaxed);
        }
        m_queue.push_back(
            PendingFrame{result.buffer, pts, result.stride, result.stride2, result.pixelFormat});
        m_queueBytes += frameBytes;
    }
    m_queueCv.notify_one();
    return {};
}

} // namespace hydrocap::capture
