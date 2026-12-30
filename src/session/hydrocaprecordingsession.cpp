#include "session/hydrocaprecordingsession.h"
#include "logging/hydrocaplog.h"

#include "session/hydrocapoutputpath.h"
#include "session/hydrocappacketwriter.h"
#include "hydrocap/media/hydrocapaudioframe.h"
#include "hydrocap/media/hydrocapencodedpacket.h"
#include "hydrocap/media/hydrocapvideoframe.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

namespace hydrocap::session {

std::int64_t computeLatencyP95Ns(const std::int64_t* samples, std::size_t count) noexcept
{
    if (samples == nullptr || count == 0) {
        return 0;
    }
    constexpr std::size_t kMaxLocal = 128;
    const std::size_t n = std::min(count, kMaxLocal);
    std::array<std::int64_t, kMaxLocal> copy{};
    std::copy_n(samples, n, copy.begin());
    const std::size_t index = (n * 95 + 99) / 100 - 1;
    std::nth_element(copy.begin(), copy.begin() + static_cast<std::ptrdiff_t>(index),
                     copy.begin() + static_cast<std::ptrdiff_t>(n));
    return copy[index];
}

namespace {

/** @brief 视频链路分段计时，仅 `HYDROCAP_PROFILE` 存在时启用。 */
bool videoProfileEnabled() noexcept
{
    static const bool enabled = std::getenv("HYDROCAP_PROFILE") != nullptr;
    return enabled;
}

/**
 * @brief 给失败状态补一句"在哪一步失败的"。
 * @param[in] status  失败状态。
 * @param[in] context 上下文说明。
 * @return 追加了上下文的状态。
 * @note 错误码不参与拼装：这里只让日志能看出停在哪一步，分支判断仍旧只看 code()。
 */
HydrocapStatus withContext(HydrocapStatus status, std::string_view context)
{
    status.withContext(context);
    return status;
}

/**
 * @brief 取文件字节数。
 * @param[in] path 文件路径。
 * @return 字节数；取不到（不存在 / 无权限）时返回 0。
 */
std::uint64_t fileSize(const std::filesystem::path& path)
{
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    return error ? 0U : static_cast<std::uint64_t>(size);
}

/**
 * @brief 单调时钟的当前读数，单位纳秒。
 * @return 任意起点的纳秒数。
 * @note 只用来比较"音频比视频早起了多久"，不参与任何绝对时间换算，所以起点无所谓。
 *       会话层只许用标准库，因此这里用 steady_clock 而不是采集层的 g_clock。
 */
std::int64_t steadyNowNs() noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/**
 * @brief 等音频首块的上限。
 * @note 300 ms 是**上限**，不是"通常会等多久"：
 *         - 有声音时共享模式的设备一个周期通常 10 ms，首块几乎立刻就到；
 *         - 回环空闲时设备可能一块都不出（`docs/04` §7 有实测：静默时采集线程仍在跑，
 *           但一块都没交上来），这时会真的等满 300 ms。
 *       所以超时不是防御代码，是这台机器上会走到的正常分支。超时只影响"预热"，
 *       不判失败，也不再据此平移视频（见 startSources）。
 */
constexpr auto kAudioPreheatTimeout = std::chrono::milliseconds{300};


/**
 * @brief 视频起点比音频晚多少才算"需要平移"。
 * @note 小于 1 ms 的差距按 0 处理：两次读时钟之间的抖动不该给每个视频包都加上几微秒，
 *       那只会让时间戳更难对账，对同步毫无意义。
 */
constexpr std::int64_t kMinVideoOffsetNs = 1'000'000;

/**
 * @brief 当前线程正在执行哪个会话的观察者回调；nullptr 表示不在任何回调里。
 * @note 生命周期方法共用一把**非递归**锁，回调里再调同一个会话的它们就是同一线程重复
 *       加锁（MSVC 抛 std::system_error，别的实现可能挂住）。用线程局部标记把这种后果
 *       退回成"返回 FailedPrecondition"：语义只能有一种表达，不能只活在注释里。
 *
 *       记的是**会话对象**而不是一个布尔/计数，因为守卫只该拦"会撞上自己那把锁"的重入：
 *       会话 A 的回调里调会话 B 的 stop() 是安全的（B 的锁此刻空着），
 *       多会话并存（S6 的屏幕 + 摄像头、S7 的多窗口）时按布尔拦会变成莫名的失败。
 */
thread_local const void* g_callbackOwner = nullptr;

/**
 * @brief 回调期间的作用域标记：进入时把 owner 指向本会话，退出时恢复原值。
 * @note 恢复而不是置空：回调里可能合法地触发另一个会话的回调，嵌套时不能把外层的标记抹掉。
 */
class CallbackScope {
public:
    /**
     * @brief 标记"本线程正在执行 owner 的回调"。
     * @param[in] owner 正在回调的会话对象。
     */
    explicit CallbackScope(const void* owner) noexcept
        : m_previous(g_callbackOwner)
    {
        g_callbackOwner = owner;
    }

    ~CallbackScope() { g_callbackOwner = m_previous; }

    CallbackScope(const CallbackScope&) = delete;
    CallbackScope& operator=(const CallbackScope&) = delete;

private:
    const void* m_previous; /**< 上一层回调的 owner，析构时还回去。 */
};

/**
 * @brief 调一次观察者回调，把异常挡在会话内部。
 * @param[in,out] threw 回调抛过异常时置 true（仅作诊断，不改变会话结果）。
 * @param[in]     call  回调本体。
 * @note 观察者是宿主代码（GUI、日志库、用户自己的字符串拼接），它抛异常不是会话的错。
 *       不挡的后果分两种，都不该由录制来承担：
 *         - 采集线程上（acceptFrame → recordError → onError）：异常穿出 std::thread
 *           的入口函数直接 std::terminate，录制中途整个进程没了，文件也没了；
 *         - 调用线程上（start/stop 里的通知）：异常从 start()/stop() 穿给调用方，
 *           而此刻状态机已经推进到一半（比如 m_hasError 已置、状态还停在 Preparing），
 *           之后 stop() 只会回一句 "requires an active session"，首个错误就再也拿不到了。
 *       这里只记诊断、**不调 recordError**：把一个观察者的 bug 转成会话失败，
 *       等于还是让它毁掉整场录制，和"异常不该导致会话失败"自相矛盾。
 */
template <typename Callback>
void runCallback(std::atomic<bool>& threw, Callback&& call) noexcept
{
    try {
        call();
    } catch (...) {
        threw.store(true, std::memory_order_relaxed);
    }
}

/**
 * @brief 生命周期方法在回调里被重入时的统一拒绝。
 * @return FailedPrecondition，附一句能直接看出原因的说明。
 */
HydrocapStatus callbackReentryStatus()
{
    return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "called from a session callback"};
}

} // namespace

/**
 * @brief 视频采集线程进来的唯一入口。
 */
class HydrocapRecordingSession::FrameSink final : public port::IHydrocapVideoFrameSink {
public:
    /**
     * @brief 绑定会话。
     * @param[in] session 所属会话，生命周期必须长于本对象。
     */
    explicit FrameSink(HydrocapRecordingSession& session) noexcept
        : m_session(session)
    {
    }

    /**
     * @brief 把帧交给会话编码。
     * @param[in] frame 采集线程给的帧。
     * @return 会话的状态。
     */
    HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
    {
        return m_session.acceptFrame(frame);
    }

private:
    HydrocapRecordingSession& m_session; /**< 所属会话。 */
};

/**
 * @brief 缩放处理器的下游：把缩好的帧送回会话的编码入口。
 * @note 处理器只认 `IHydrocapVideoFrameSink`，会话不该为此实现一个新模态；这个薄壳就是
 *       那根线。它**不判闸门**——闸门已经在进处理器之前判过（见 `FrameSink` →
 *       `acceptFrame`），再判一次会让同一帧被记两次丢帧。
 */
class HydrocapRecordingSession::ScaledFrameSink final : public port::IHydrocapVideoFrameSink {
public:
    /**
     * @brief 绑定会话。
     * @param[in] session 所属会话，生命周期必须长于本对象。
     */
    explicit ScaledFrameSink(HydrocapRecordingSession& session) noexcept
        : m_session(session)
    {
    }

    HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
    {
        return m_session.encodeVideoFrame(frame);
    }

private:
    HydrocapRecordingSession& m_session; /**< 所属会话。 */
};

/**
 * @brief 缩放与附加处理器之间的转接。
 * @note 只有"目标尺寸与源不同，且配置带了 overlay"时才创建。它把缩放结果交给
 *       overlay，overlay 再把叠好内容的帧交给 `ScaledFrameSink` 送进编码器。
 *       中间这层不能省：`IHydrocapVideoProcessor::process()` 的输出口是调用方给的，
 *       一个处理器只能有一条下游，链式处理必须显式串起来。
 */
class HydrocapRecordingSession::OverlayFrameSink final : public port::IHydrocapVideoFrameSink {
public:
    /**
     * @brief 绑定会话、附加处理器与最终出口。
     * @param[in] session 所属会话。
     * @param[in] overlay 附加处理器，本对象不拥有它（由会话的 shared_ptr 持有）。
     * @param[in] finalSink 叠完之后的出口，生命周期必须长于本对象。
     */
    OverlayFrameSink(HydrocapRecordingSession& session,
                     port::IHydrocapVideoProcessor& overlay,
                     port::IHydrocapVideoFrameSink& finalSink) noexcept
        : m_session(session)
        , m_overlay(overlay)
        , m_finalSink(finalSink)
    {
    }

    HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
    {
        return m_overlay.process(frame, m_finalSink);
    }

private:
    HydrocapRecordingSession& m_session;      /**< 所属会话。 */
    port::IHydrocapVideoProcessor& m_overlay; /**< 附加处理器。 */
    port::IHydrocapVideoFrameSink& m_finalSink; /**< 叠完之后的出口。 */
};
class HydrocapRecordingSession::AudioFrameSink final : public port::IHydrocapAudioFrameSink {
public:
    /**
     * @brief 绑定会话。
     * @param[in] session 所属会话，生命周期必须长于本对象。
     * @param[in] input   这是第几路音频（混音时 0/1；单路时不用）。
     * @note 路号只用于混音：`IHydrocapAudioProcessor::process()` 的签名里没有路号，
     *       而两路共用同一个混音器对象，靠调用前声明自己是第几路来区分增益与时间轴。
     */
    explicit AudioFrameSink(HydrocapRecordingSession& session, std::size_t input = 0) noexcept
        : m_session(session)
        , m_index(input)
    {
    }

    /**
     * @brief 把一段音频交给会话编码。
     * @param[in] frame 音频采集线程给的帧。
     * @return 会话的状态。
     */
    HydrocapStatus onAudioFrame(const media::HydrocapAudioFrame& frame) override
    {
        return m_session.acceptAudioFrame(frame, m_index);
    }

private:
    HydrocapRecordingSession& m_session; /**< 所属会话。 */
    std::size_t m_index{0};            /**< 第几路音频。 */
};

/**
 * @brief 混音器的下游：把混好的帧送回会话的音频编码入口。
 * @note 与 `ScaledFrameSink` 同构。混音器输出已经是最终格式（48k/立体声），
 *       这里不再判闸门——闸门在进混音器之前判过。
 */
class HydrocapRecordingSession::MixedAudioSink final : public port::IHydrocapAudioFrameSink {
public:
    /**
     * @brief 绑定会话。
     * @param[in] session 所属会话，生命周期必须长于本对象。
     */
    explicit MixedAudioSink(HydrocapRecordingSession& session) noexcept
        : m_session(session)
    {
    }

    HydrocapStatus onAudioFrame(const media::HydrocapAudioFrame& frame) override
    {
        return m_session.encodeAudioFrame(frame);
    }

private:
    HydrocapRecordingSession& m_session; /**< 所属会话。 */
};

/**
 * @brief 编码器出来的唯一入口：两个编码器共用它。
 */
class HydrocapRecordingSession::PacketSink final : public port::IHydrocapPacketSink {
public:
    /**
     * @brief 绑定会话。
     * @param[in] session 所属会话，生命周期必须长于本对象。
     */
    explicit PacketSink(HydrocapRecordingSession& session) noexcept
        : m_session(session)
    {
    }

    /**
     * @brief 把包交给写盘线程。
     * @param[in] packet 编码器交出的包。
     * @return 写盘线程转达的封装器状态。
     */
    HydrocapStatus onPacket(const media::HydrocapEncodedPacket& packet) override
    {
        return m_session.routePacket(packet);
    }

private:
    HydrocapRecordingSession& m_session; /**< 所属会话。 */
};

HydrocapRecordingSession::HydrocapRecordingSession(port::IHydrocapSourceFactory& sources,
                                               port::IHydrocapEncoderFactory& encoders,
                                               port::IHydrocapMuxerFactory& muxers,
                                               config::HydrocapRecordingConfig config)
    : m_sources(sources)
    , m_encoders(encoders)
    , m_muxers(muxers)
    , m_config(std::move(config))
{
    // 配置里的帧率只是"期望值"，真实帧率要等采集源报回来（见 openPipeline）。
    // 这里先存一份，是为了在源协商出不同帧率之前也有个合理的续接间隔。
    if (m_config.video.format.frameRate.valid()) {
        m_intervalNs.store(media::frameInterval(m_config.video.format.frameRate).count(),
                           std::memory_order_relaxed);
    }
}

HydrocapRecordingSession::~HydrocapRecordingSession()
{
    bool completed = false;
    {
        std::lock_guard lock(m_stateMutex);
        completed = m_state == port::HydrocapSessionState::Completed;
    }
    if (!completed) {
        teardown();
    }
}

void HydrocapRecordingSession::attach(port::IHydrocapSessionObserver* observer)
{
    std::lock_guard lock(m_stateMutex);
    m_observer = observer;
}

HydrocapStatus HydrocapRecordingSession::prepare()
{
    if (g_callbackOwner == static_cast<const void*>(this)) {
        return callbackReentryStatus();
    }
    std::lock_guard lifecycle(m_lifecycleMutex);
    {
        std::lock_guard lock(m_stateMutex);
        if (m_state == port::HydrocapSessionState::Preparing && m_pipelinePrepared) {
            return HydrocapStatus{HydrocapErrorCode::AlreadyExists, "session already prepared"};
        }
        if (m_state != port::HydrocapSessionState::Idle) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                "session is not idle; create a new one"};
        }
        // 状态写入与 Failed 守卫在同一把 m_stateMutex 下完成；锁序固定为
        // m_stateMutex → m_errorMutex（recordError 从不持 m_errorMutex 再取状态锁）。
        if (hasError()) return firstError();
        m_state = port::HydrocapSessionState::Preparing;
    }
    notifyState(port::HydrocapSessionState::Preparing);

    const HydrocapStatus assembled = openPipeline();
    if (!assembled.ok()) {
        recordError(assembled, "prepare");
        teardown();
        return assembled;
    }
    return HydrocapStatus{};
}

HydrocapStatus HydrocapRecordingSession::start()
{
    // 检查必须放在加锁之前：加锁之后再检查就已经死在那把锁上了。
    if (g_callbackOwner == static_cast<const void*>(this)) {
        return callbackReentryStatus();
    }
    // 四个生命周期方法共用一把锁，锁的是整个函数体：状态与随后的动作必须是一个整体，
    // 否则"读完状态、还没做完动作"的窗口里另一个线程可以把会话收尾掉。
    std::lock_guard lifecycle(m_lifecycleMutex);

    bool alreadyPrepared = false;
    {
        std::lock_guard lock(m_stateMutex);
        if (m_state == port::HydrocapSessionState::Preparing && m_pipelinePrepared) {
            alreadyPrepared = true;
        } else {
            switch (m_state) {
            case port::HydrocapSessionState::Preparing:
            case port::HydrocapSessionState::Recording:
            case port::HydrocapSessionState::Paused:
                return HydrocapStatus{HydrocapErrorCode::AlreadyExists, "session already started"};
            case port::HydrocapSessionState::Idle:
                if (hasError()) return firstError();
                m_state = port::HydrocapSessionState::Preparing;
                break;
            default:
                return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                    "session already finished; create a new one"};
            }
        }
    }

    if (!alreadyPrepared) {
        notifyState(port::HydrocapSessionState::Preparing);
        const HydrocapStatus assembled = openPipeline();
        if (!assembled.ok()) {
            recordError(assembled, "openPipeline");
            teardown();
            return assembled;
        }
    }

    // openPipeline() 只负责装配；真正让采集线程开始推帧的是下面这一步。prepare()
    // 已经把耗时的设备/编码器打开做完了，所以倒计时结束时这里通常只需几十毫秒。
    m_acceptingFrames.store(true, std::memory_order_release);
    const HydrocapStatus startedSources = startSources();
    if (!startedSources.ok()) {
        m_acceptingFrames.store(false, std::memory_order_release);
        recordError(startedSources, "startSources");
        teardown();
        return firstError();
    }
    m_pipelinePrepared = false;

    // 采集源在 start() 期间就可能把首块交上来（音频预热等的那一块），而那一块可能在
    // 编码器/写盘那一侧被拒（格式不符、磁盘写不进去）。这时 recordError 已经把会话切到
    // Failed，可上面的每一步看到的都是 Ok。若照旧 transition(Recording)，失败会被状态机
    // "复活"成 Recording：start() 报成功、观察者收到 Failed→Recording，首个错误要等到
    // stop() 才露面。这里直接把原因交回去，并放弃已经开好的半成品。
    if (hasError()) {
        HydrocapStatus error = firstError();
        if (error.ok()) {
            error = HydrocapStatus{HydrocapErrorCode::Internal,
                                 "session failed during start without a recorded error"};
        }
        teardown();
        return error;
    }

    transition(port::HydrocapSessionState::Recording);
    return HydrocapStatus{};
}

HydrocapStatus HydrocapRecordingSession::openPipeline()
{
    // 每次 start 都从"一条流都没登记"开始：上一次失败重来时残留的索引，
    // 会让包写进这一次容器里并不存在的轨。下面这些账同属"本次会话"，
    // 一并清零——状态机挡住了重入，此刻它们本就该是初值，清零只是别让将来
    // 放开重启（S6 的恢复式收尾）时读到上一个会话的统计。
    m_streamSlots = {};
    for (auto& rebase : m_rebase) {
        rebase.needsRebase.store(false, std::memory_order_relaxed);
        rebase.offsetNs.store(0, std::memory_order_relaxed);
        rebase.lastInputPtsNs.store(0, std::memory_order_relaxed);
        rebase.lastInputDurationNs.store(0, std::memory_order_relaxed);
        rebase.inputCount.store(0, std::memory_order_relaxed);
        rebase.cadenceReached.store(false, std::memory_order_relaxed);
        rebase.filledFrames.store(0, std::memory_order_relaxed);
    }
    for (auto& extent : m_streamExtents) {
        extent.seen.store(false, std::memory_order_relaxed);
        extent.lastPtsNs.store(0, std::memory_order_relaxed);
        extent.lastDurationNs.store(0, std::memory_order_relaxed);
    }
    m_videoPacketCount.store(0, std::memory_order_relaxed);
    m_payloadBytes.store(0, std::memory_order_relaxed);
    m_droppedFrames.store(0, std::memory_order_relaxed);
    m_hasResumeAnchor.store(false, std::memory_order_relaxed);
    m_resumeAnchorNs.store(0, std::memory_order_relaxed);
    m_audioOriginNs.store(0, std::memory_order_relaxed);
    m_audioPreheatDeadlineNs.store(0, std::memory_order_relaxed);
    m_audioFirstFrameArrivalNs.store(0, std::memory_order_relaxed);
    m_audioBlockNs.store(0, std::memory_order_relaxed);
    {
        std::lock_guard lock(m_preheatMutex);
        m_audioFirstFrameArrived = false;
    }
    // 附加路按"本次装配"重建：上一次失败的 prepare() 可能已经创建了若干条，
    // 留在向量里既会与新路号错位，也可能留下未启动/未停止的采集源。
    m_extraAudioSources.clear();
    m_extraAudioFrameSinks.clear();

    std::string reason;
    if (!config::validate(m_config, &reason)) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, reason};
    }

    std::error_code error;
    std::filesystem::create_directories(m_config.output.directory, error);
    if (error) {
        return HydrocapStatus{HydrocapErrorCode::IoError,
                            "cannot create output directory: " + error.message()};
    }

    // 路径解析失败必须在这里停住：继续往下走就意味着拿一个"可能已经存在"的路径去
    // open()，而那会直接盖掉用户上一段录制。宁可不录。
    auto resolved = resolveOutputPath(m_config.output, std::chrono::system_clock::now());
    if (!resolved.ok()) {
        return withContext(resolved.status(), "while resolving the output path");
    }
    {
        // 与 outputPath() 共用 m_stateMutex：那是给"录制期间宿主读路径"用的查询，
        // 只由生命周期锁串行化的话，读侧和写侧没有 happens-before。
        // 锁序仍是 lifecycle → state（全文件一致），不会与别的路径交叉。
        std::lock_guard lock(m_stateMutex);
        m_outputPath = std::move(resolved).value();
    }

    // 录制期间写 `<目标名>.part`，容器固定 matroska：MKV 是流式容器，任意时刻断电都能播到
    // 最后一个簇；mp4 的 moov 默认在文件末尾，进程被强杀时整段报废（D2）。
    // 名字带完整目标名（a.mp4.part），崩溃后能从文件名反推该收尾成什么容器。
    m_workPath = m_outputPath;
    m_workPath += ".part";

    port::HydrocapMuxerConfig muxerConfig;
    muxerConfig.path = m_workPath;
    muxerConfig.container = "mkv";
    // matroska 没有 moov，这两个排布选项对它没有意义；交给会话决定纯属多余。
    muxerConfig.fastStart = false;
    muxerConfig.fragmented = false;
    // 收尾失败时不能把 `.part` 当垃圾删掉：MKV 缺索引也能播，里面是已经录到的东西。
    muxerConfig.keepOnAbort = true;

    auto muxer = m_muxers.createMuxer(muxerConfig);
    if (!muxer.ok()) {
        return withContext(muxer.status(), "while creating the muxer");
    }
    m_muxer = std::move(muxer).value();

    HydrocapStatus status = m_muxer->open(muxerConfig);
    if (!status.ok()) {
        return withContext(status, "while opening the output file");
    }

    // ① 视频轨（可选）。编码器必须按采集源**实际**协商出的格式打开，而不是配置里的
    //    期望格式：两者不一致时（区域裁剪、DPI 缩放、设备默认值）按配置开会得到花屏。
    if (m_config.video.enabled) {
        auto source = m_sources.createVideoSource(m_config.video);
        if (!source.ok()) {
            return withContext(source.status(), "while creating the video source");
        }
        m_source = std::move(source).value();

        // 视频源与音频源走同一条准备路径。当前实现（GDI）构造时就定下了格式，默认的
        // prepare() 直接返回 Ok；但**调用方不该依赖这一点**——换 DXGI/WGC 之后，屏幕尺寸
        // 与像素格式同样要打开设备才知道，那时这一行就是唯一还成立的地方。
        const HydrocapStatus prepared = m_source->prepare();
        if (!prepared.ok()) {
            return withContext(prepared, "while preparing the video source");
        }

        const media::HydrocapVideoFormat format = m_source->format();
        if (!format.valid()) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                                "video source reported an invalid frame format"};
        }
        m_intervalNs.store(media::frameInterval(format.frameRate).count(),
                           std::memory_order_relaxed);

        // 缩放：采集层按原始像素抓屏，配置里给了目标尺寸就由处理器改尺寸，编码器按
        // **缩放之后**的尺寸打开。尺寸恰好相同就不插处理器——多一次全画面 memcpy
        // 在 1080p 上就是每帧 8 MB，纯属浪费。
        //
        // 判据用"配置 vs 源报回的真实格式"而不是"配置里填没填"：区域录制的用户填的是
        // 区域尺寸，采集层已经按它裁过，这时再插一次等比缩放就是错的。
        media::HydrocapVideoFormat encoderFormat = format;
        if (!config::scaleToNativeSize(m_config)) {
            // 目标像素格式固定 Yuv420p：编码器一律以 4:2:0 打开（见 codec 的
            // applySettings），让缩放器直接输出它，就省掉了"缩成 BGRA 再由编码器
            // 转 YUV"的第二次转换。实测 1920x1080 → 1280x720 单线程差距很大：
            // BGRA 目标 sws_scale 21.5 ms，YUV420P 目标约 5 ms——前者让 60 fps
            // （16.7 ms 预算）直接顶到 34 fps。
            const media::HydrocapVideoFormat target{
                m_config.video.format.width, m_config.video.format.height,
                media::HydrocapPixelFormat::Yuv420p, format.frameRate};
            if (target.width != format.width || target.height != format.height) {
                auto processor = m_encoders.createVideoProcessor(target);
                if (!processor.ok()) {
                    return withContext(processor.status(), "while creating the video scaler");
                }
                m_videoProcessor = std::move(processor).value();
                m_scaledSink = std::make_unique<ScaledFrameSink>(*this);
                encoderFormat = m_videoProcessor->outputFormat(format);
            }
        }

        // 附加处理器（摄像头画中画等）由调用方在配置里带进来。它不改输出格式，只改
        // 像素内容，所以编码器仍按上面的 encoderFormat 打开。
        //
        // 链式顺序固定为"先缩放、后叠加"：overlay 里的画中画尺寸是按**最终帧**的宽高
        // 与摄像头画面的宽高比实时算的，若先叠后缩，框会跟着源分辨率一起被缩，窗口一变
        // 大小就显得被拉伸。先缩到目标尺寸，叠加时再按目标尺寸摆框，比例永远正确。
        m_overlay = m_config.videoOverlay;
        if (m_overlay != nullptr) {
            // 没有缩放时 overlay 的下游就是编码入口，补一个 `ScaledFrameSink` 即可；
            // 有缩放时再串一层 `OverlayFrameSink`，缩放结果先过 overlay 再进编码入口。
            if (m_scaledSink == nullptr) {
                m_scaledSink = std::make_unique<ScaledFrameSink>(*this);
            }
            if (m_videoProcessor != nullptr) {
                m_overlaySink =
                    std::make_unique<OverlayFrameSink>(*this, *m_overlay, *m_scaledSink);
            }
        }

        // 编码标识由配置给出（容器校验已保证它被容器接受），空串表示让工厂自选。
        auto encoder = m_encoders.createVideoEncoder(std::string_view{m_config.video.codecId});
        if (!encoder.ok()) {
            return withContext(encoder.status(), "while creating the video encoder");
        }
        m_encoder = std::move(encoder).value();

        status = m_encoder->open(encoderFormat, m_config.video.encoder);
        if (!status.ok()) {
            return withContext(status, "while opening the video encoder");
        }

        auto stream = m_muxer->addStream(m_encoder->parameters());
        if (!stream.ok()) {
            return withContext(stream.status(), "while adding the video stream");
        }
        m_streamSlots[static_cast<std::size_t>(media::HydrocapMediaKind::Video)].index =
            stream.value();
    }

    // ② 音频轨（可选）。与视频同一条规矩：按源的真实格式开编码器，重采样在编码器内部。
    if (m_config.audio.enabled) {
        auto source = m_sources.createAudioSource(m_config.audio);
        if (!source.ok()) {
            return withContext(source.status(), "while creating the audio source");
        }
        m_audioSource = std::move(source).value();
        m_audioSource->setWarningCallback(
            [this](const HydrocapStatus& warning) { notifyWarning(warning); });

        // 音频源的真实格式（设备混音格式）只有打开设备之后才知道，而编码器与流描述必须在
        // 采集线程开始推帧之前按这个格式定好。prepare() 只协商格式、不启动采集；失败时
        // 必须立刻返回，否则会拿 format() 的默认值（48 kHz / 立体声 / s16）去开编码器，
        // 与设备真实格式不符时第一块音频就会被编码器拒掉。
        const HydrocapStatus prepared = m_audioSource->prepare();
        if (!prepared.ok()) {
            return withContext(prepared, "while preparing the audio source");
        }

        media::HydrocapAudioFormat format = m_audioSource->format();
        if (!format.valid()) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                                "audio source reported an invalid format"};
        }

        // ②' 混音的附加路 + 混音器（FR-B3-3）。
        //
        // 编码器按**混音器的输出格式**打开，而不是主路的设备格式：混音之后只有一条轨，
        // 它的格式由混音器说了算（固定 48 kHz / 立体声），各路设备格式只影响混音器内部
        // 的重采样。对齐算术全在混音器里，这里只负责"把各路接上去"。
        //
        // 输入顺序固定为：主路（audio）→ audioMixWith（若有）→ 各条已启用的
        // extraAudioTracks。这个顺序同时决定混音增益、AudioFrameSink 的路号与启动时刻
        // 的下标，三处必须完全一致，否则会出现"这一路用了另一路的增益/时间轴"。
        if (m_config.isMixedAudio()) {
            std::vector<port::HydrocapMixerInput> inputs;
            inputs.reserve(1 + (m_config.audioMixWith.has_value() ? 1U : 0U)
                           + m_config.extraAudioTracks.size());
            // 路号与 gain 的顺序必须与下面 AudioFrameSink 的路号一致：混音器靠
            // setCurrentInput() 选增益，顺序错了就是"麦克风用了系统声的增益"。
            inputs.push_back(port::HydrocapMixerInput{m_config.audio.volume, "primary"});

            if (m_config.audioMixWith.has_value()) {
                auto second = m_sources.createAudioSource(*m_config.audioMixWith);
                if (!second.ok()) {
                    return withContext(second.status(), "while creating the second audio source");
                }
                m_extraAudioSources.push_back(std::move(second).value());
                m_extraAudioSources.back()->setWarningCallback(
                    [this](const HydrocapStatus& warning) { notifyWarning(warning); });

                const HydrocapStatus preparedSecond = m_extraAudioSources.back()->prepare();
                if (!preparedSecond.ok()) {
                    return withContext(preparedSecond, "while preparing the second audio source");
                }
                if (!m_extraAudioSources.back()->format().valid()) {
                    return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                                        "the second audio source reported an invalid format"};
                }
                inputs.push_back(
                    port::HydrocapMixerInput{m_config.audioMixWith->volume, "secondary"});
            }

            // 附加路：只把 enabled == true 的条目当成真实输入；否则它们既不该被创建，
            // 也不该占据混音路号。验证已经拒绝"audio 未启用却带 extras"的配置，这里
            // 仍以当前启用状态为唯一判据，避免静默混入一条没被启用的设备。
            for (const auto& extra : m_config.extraAudioTracks) {
                if (!extra.enabled) {
                    continue;
                }
                const std::size_t routeIndex = inputs.size();
                auto extraSource = m_sources.createAudioSource(extra);
                if (!extraSource.ok()) {
                    return withContext(extraSource.status(),
                                       "while creating an extra audio source");
                }
                m_extraAudioSources.push_back(std::move(extraSource).value());
                m_extraAudioSources.back()->setWarningCallback(
                    [this](const HydrocapStatus& warning) { notifyWarning(warning); });

                const HydrocapStatus preparedExtra = m_extraAudioSources.back()->prepare();
                if (!preparedExtra.ok()) {
                    return withContext(preparedExtra,
                                       "while preparing an extra audio source");
                }
                if (!m_extraAudioSources.back()->format().valid()) {
                    return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                                        "an extra audio source reported an invalid format"};
                }
                inputs.push_back(port::HydrocapMixerInput{
                    extra.volume, "extra-" + std::to_string(routeIndex + 1)});
            }

            auto mixer = m_encoders.createAudioMixer(std::move(inputs));
            if (!mixer.ok()) {
                return withContext(mixer.status(), "while creating the audio mixer");
            }
            m_audioProcessor = std::move(mixer).value();
            m_mixedSink = std::make_unique<MixedAudioSink>(*this);
            format = m_audioProcessor->outputFormat(format);
        }

        // 每一路（主路 + 附加路）一个"整场是否交过帧"的标记。单路路径虽然用不到
        // 它，也照常分配 1 个，保持下标与混音输入顺序一致。
        m_audioEverDelivered = std::vector<std::atomic<bool>>(1 + m_extraAudioSources.size());
        for (auto& delivered : m_audioEverDelivered) {
            delivered.store(false, std::memory_order_relaxed);
        }

        auto encoder = m_encoders.createAudioEncoder(std::string_view{m_config.audio.codecId});
        if (!encoder.ok()) {
            return withContext(encoder.status(), "while creating the audio encoder");
        }
        m_audioEncoder = std::move(encoder).value();

        status = m_audioEncoder->open(format, m_config.audio.encoder);
        if (!status.ok()) {
            return withContext(status, "while opening the audio encoder");
        }

        auto stream = m_muxer->addStream(m_audioEncoder->parameters());
        if (!stream.ok()) {
            return withContext(stream.status(), "while adding the audio stream");
        }
        m_streamSlots[static_cast<std::size_t>(media::HydrocapMediaKind::Audio)].index =
            stream.value();
    }

    status = m_muxer->writeHeader();
    if (!status.ok()) {
        return withContext(status, "while writing the container header");
    }

    // ③ 写盘线程。头写完之后才起：它只负责 writePacket/finalize/abort，不参与建流。
    m_writer = std::make_unique<HydrocapPacketWriter>(*m_muxer);
    status = m_writer->start();
    if (!status.ok()) {
        return withContext(status, "while starting the packet writer");
    }

    m_packetSink = std::make_unique<PacketSink>(*this);
    m_frameSink = std::make_unique<FrameSink>(*this);
    m_audioFrameSink = std::make_unique<AudioFrameSink>(*this, 0);
    m_extraAudioFrameSinks.reserve(m_extraAudioSources.size());
    for (std::size_t i = 0; i < m_extraAudioSources.size(); ++i) {
        // 附加路的路号 = 1 + 在 m_extraAudioSources 中的下标：混音器靠它选增益与
        // 时间轴，必须与上面 inputs 的 push 顺序一致（audioMixWith 在下标 0）。
        m_extraAudioFrameSinks.push_back(std::make_unique<AudioFrameSink>(*this, i + 1));
    }

    // 采集源由 start() 单独启动：prepare() 只把设备和编码器打开，等到倒计时结束
    // 才真正让采集线程推帧，这样倒计时结束后不会再等一次编码器初始化。
    m_pipelinePrepared = true;
    return HydrocapStatus{};
}

HydrocapStatus HydrocapRecordingSession::startSources()
{
    // 音画起点诊断，仅 HYDROCAP_PROFILE 存在时打印。
    const bool startSourcesTracing = videoProfileEnabled();
    for (auto& delivered : m_audioEverDelivered) {
        delivered.store(false, std::memory_order_relaxed);
    }
    std::int64_t audioOriginNs = 0;
    std::int64_t audioFirstFrameNs = 0;
    bool audioProducedFirstFrame = false;
    if (m_audioSource != nullptr) {
        // 音频先起：它是主时钟，文件里的 0 秒就是它的第一块。
        const HydrocapStatus started = m_audioSource->start(*m_audioFrameSink);
        if (!started.ok()) {
            return withContext(started, "while starting the audio source");
        }
        audioOriginNs = steadyNowNs();
        m_audioOriginNs.store(audioOriginNs, std::memory_order_relaxed);
        // 截止时刻要在等待**之前**写：首块是不是"超时之后才到"，只能拿它的到达时刻
        // 与这个时刻比。等返回之后再置标志位，会和采集线程赛跑（见头文件里的说明）。
        m_audioPreheatDeadlineNs.store(
            audioOriginNs + std::chrono::duration_cast<std::chrono::nanoseconds>(
                                kAudioPreheatTimeout)
                                .count(),
            std::memory_order_relaxed);
        audioProducedFirstFrame = waitForFirstAudioFrame();
        if (audioProducedFirstFrame) {
            audioFirstFrameNs = m_audioFirstFrameArrivalNs.load(std::memory_order_acquire);
            if (audioFirstFrameNs <= 0) {
                // 理论上不会发生（信号在首块处理之后才放）；兜底用"现在"，不让偏移变成
                // 一个以 0 为起点的天文数字。
                audioFirstFrameNs = steadyNowNs();
            }
        }
        if (startSourcesTracing) {
            if (audioProducedFirstFrame) {
                logging::log(logging::Level::Info, "profile.sync",
                             "音频 start 返回 {:.3f} ms 后首块到达（视频零点按它算）",
                             (audioFirstFrameNs - audioOriginNs) / 1.0e6);
            } else {
                logging::log(logging::Level::Info, "profile.sync",
                             "预热 {:.0f} ms 内没有音频块：视频当主时钟，音频晚到的首块"
                             "会按自己的到达时刻平移",
                             static_cast<double>(kAudioPreheatTimeout.count()));
            }
        }
    }

    if (m_audioSource != nullptr) {
        // 附加路的启动时刻必须按与混音输入相同的路号顺序收集：主路（下标 0）→
        // audioMixWith → 各条已启用的 extraAudioTracks。audioMixWith 不为空时它在
        // m_extraAudioSources 里是下标 0，路号 1。
        std::vector<std::int64_t> audioStartTimesNs;
        audioStartTimesNs.reserve(1 + m_extraAudioSources.size());
        audioStartTimesNs.push_back(audioOriginNs);

        for (std::size_t i = 0; i < m_extraAudioSources.size(); ++i) {
            const HydrocapStatus started =
                m_extraAudioSources[i]->start(*m_extraAudioFrameSinks[i]);
            if (!started.ok()) {
                (void)m_audioSource->stop();
                for (std::size_t j = 0; j < i; ++j) {
                    (void)m_extraAudioSources[j]->stop();
                }
                return withContext(started, i == 0 ? "while starting the second audio source"
                                                   : "while starting an extra audio source");
            }
            audioStartTimesNs.push_back(steadyNowNs());
        }

        // 各路的**对齐算术**仍然只在混音器里，这里只负责把"各自几点开始出数据"告诉它。
        //
        // 为什么必须补这一份：采集源帧上的 pts 是"本路第一块起算的采样数"，各路首块
        // pts 都是 0，光靠 pts 相减恒为 0。而后续路实际比主路晚启动（设备预缓冲 +
        // 首帧编码，几十毫秒），这段差会原样变成路与路之间的恒定错位。
        // 用同一把单调时钟记录各路启动时刻，混音器据此定各自的初始 cursor。
        if (m_audioProcessor != nullptr && audioStartTimesNs.size() > 1) {
            m_audioProcessor->setInputStartTimes(audioStartTimesNs);
        }
    }

    if (m_source != nullptr) {
        // 视频的起点要比音频晚多少，必须在**开采集之前**写进偏移：采集线程的第一帧
        // 可能在 start() 返回前就到达，那时再改偏移就晚了——首帧会落在 0，后面的帧
        // 却整体后移，等于在开头插了一个洞。
        //
        // 只有音频真的交出过首块时才平移。等满超时还没出块，说明这段时间里设备一个字都没交
        // （静默、或设备根本没起来）：那个"起点"背后没有任何音频数据，按它平移会把文件开头
        // 白空 0.3 秒。此时视频就是主时钟，偏移保持 0。
        //
        // 之后音频才来时，**音频自己**按首块的到达时刻平移（见 acceptAudioFrame）：它的 pts
        // 从 0 起只是"本路第一块"的约定，并不代表它发生在录制零点。不补这一下，几秒后才出现的
        // 声音会被写到文件开头——听感上正是"声音比画面早几秒"。旧注释说"它自己的 pts 从 0 起，
        // 会落在视频之后"，把"写入顺序"当成了"时间轴位置"，是错的。
        if (m_audioSource != nullptr && audioProducedFirstFrame) {
            const std::int64_t videoOriginNs = steadyNowNs();
            // 视频源的 pts 已经包含了它自己在 start() 里的预热（接口要求实现把这段算进帧的
            // pts，见 IHydrocapVideoSource::startupDelayNs）。这里**不再加**它：那是双重补偿，
            // 画面会比声音晚一个预热时长。
            //
            // 音频的时间轴起点取**首块到达**的时刻，不是 start() 返回的时刻：
            // WASAPI 起采集之后要等设备交第一个数据包，这段预缓冲里的内容被记进文件却不算进
            // 时间轴，视频就会整体比声音超前。
            //
            // 再加一块的余量：首块从被采集线程读到、到交给会话，中间隔着一整块
            // （实测 10~30 ms）。这一块的内容属于"叫醒之前的最后那段"，所以时间轴要往前挪
            // 一整块。但能挪的只有录制开始之后的那部分：首块到达得比它自己的一整块还早时
            // （设备一次给一大块，或替身在 start() 里同步交付），块的内容起点会早于录制
            // 零点，多出来的部分不参与偏移计算，夹到 0。
            const std::int64_t audioAxisNs = audioFirstFrameNs > 0 ? audioFirstFrameNs : audioOriginNs;
            const std::int64_t blockNs = m_audioBlockNs.load(std::memory_order_relaxed);
            const std::int64_t wakeSlackNs = blockNs > 0 ? blockNs : 0;
            const std::int64_t slackFloorNs =
                std::min(wakeSlackNs, std::max<std::int64_t>(0, audioAxisNs - audioOriginNs));
            std::int64_t offsetNs =
                std::max<std::int64_t>(0, videoOriginNs - audioAxisNs + slackFloorNs);
            if (offsetNs < kMinVideoOffsetNs) {
                offsetNs = 0;
            }
            if (startSourcesTracing) {
                logging::log(logging::Level::Info, "profile.sync",
                             "视频零点比音频首块晚 {:.3f} ms（减去首块 {:.3f} ms、预缓冲 {:.3f} ms）"
                             "→ 偏移 {:.3f} ms",
                             (videoOriginNs - audioFirstFrameNs) / 1.0e6, wakeSlackNs / 1.0e6,
                             (audioFirstFrameNs - audioOriginNs) / 1.0e6, offsetNs / 1.0e6);
            }
            m_rebase[static_cast<std::size_t>(media::HydrocapMediaKind::Video)].offsetNs.store(
                offsetNs, std::memory_order_relaxed);
        }
        const HydrocapStatus started = m_source->start(*m_frameSink);
        if (!started.ok()) {
            if (m_audioSource != nullptr) {
                (void)m_audioSource->stop(); // 别留下一条还在跑的音频采集线程
            }
            for (auto& extra : m_extraAudioSources) {
                (void)extra->stop();
            }
            return withContext(started, "while starting the video source");
        }
    }
    return HydrocapStatus{};
}

void HydrocapRecordingSession::noteAudioDelivered(std::size_t input) noexcept
{
    if (input < m_audioEverDelivered.size()) {
        m_audioEverDelivered[input].store(true, std::memory_order_relaxed);
    }
}

void HydrocapRecordingSession::notifyFirstAudioFrame() noexcept
{
    // 这里只负责"首块处理完"的信号（编码 + 同步写盘之后，或者混音器接收之后）。
    // **到达时刻**不在这里记：它已经由 acceptAudioFrame 在编码之前写好了。
    // 两者分开是必要的——视频偏移要的是到达时刻，把编码/写盘的耗时算进去会让视频提前。
    {
        std::lock_guard lock(m_preheatMutex);
        if (m_audioFirstFrameArrived) {
            return; // 已经报过，不必每块都抢这把锁再叫醒一次
        }
        m_audioFirstFrameArrived = true;
    }
    m_preheatCv.notify_all();
}

bool HydrocapRecordingSession::waitForFirstAudioFrame()
{
    std::unique_lock lock(m_preheatMutex);
    // wait_for 返回谓词结果：true 表示首块在超时前到了，false 表示等满了。
    // 这个返回值决定要不要按"音频已经走过的那段"平移视频（见 startSources）。
    return m_preheatCv.wait_for(lock, kAudioPreheatTimeout,
                                [this] { return m_audioFirstFrameArrived; });
}

/**
 * @brief 停一路采集源，首次失败记进 first。
 * @param[in]  source 采集源（unique_ptr）；空表示这一路没启用。
 * @param[in]  label  日志里怎么称呼这一路（"video" / "audio" / "second audio"）。
 * @param[out] first  第一条失败；已经是失败态就不覆盖。
 * @note 每路要看**两个**来源：stop() 的返回值，以及 join 之后才敢读的 lastError()。
 *       stop() 按接口约定恒为 Ok（幂等），采集线程内部的失败（设备中途被拔、GetBuffer
 *       报错、抓屏失败）既没有一个"帧"可以搭载，也不会被 stop() 报出来——只记在
 *       lastError() 上。漏了这一步，产物会带着截断的轨道正常收尾，还被认为是成功。
 *       先读 stop() 再读 lastError()：lastError() 的契约要求线程已经停下才读。
 * @note 做成模板：视频源与音频源是两个不相关的接口（`IHydrocapVideoSource` /
 *       `IHydrocapAudioSource`），没有共同基类，用模板避免为它们各写一遍同样的代码。
 */
template <typename SourcePtr>
void stopSourceIfPresent(const SourcePtr& source, const char* label, HydrocapStatus& first)
{
    if (source == nullptr) {
        return;
    }
    // 注意：这里**不能**因为 first 已经失败就早退。
    // "已经是失败态就不覆盖"说的是**返回值**，不是"整段 stop() 也跳过"。
    // 必须每一路都停——否则视频停失败会让两路音频的 stop() 一次都不调用，
    // 采集线程继续跑，闸门关掉后它们的帧被拒，而 lastError() 再没人读，
    // 收尾线程一直活到会话析构。早先写成 `if (source == nullptr || !first.ok())`
    // 就是犯了这个错（抽函数时把"不覆盖"理解成了"不执行"）。
    const HydrocapStatus stopped = source->stop();
    if (!stopped.ok()) {
        if (first.ok()) {
            first = withContext(stopped, std::string("while stopping the ") + label + " source");
        }
        return;
    }
    const HydrocapStatus captured = source->lastError();
    if (!captured.ok() && first.ok()) {
        first = withContext(captured,
                            std::string("reported by the ") + label + " capture thread");
    }
}
/**
 * @brief 停三路采集源（视频 + 两路音频），首次失败时附上"停的是哪一路"。
 * @param[in] finalizing true 表示这是最后一次停源（stop / teardown）。
 * @return 成功返回 Ok；任一路失败时返回**第一条**失败。
 * @note 逐路停的细节（stop() 与 lastError() 两个来源）见 stopSourceIfPresent。
 */
HydrocapStatus HydrocapRecordingSession::stopSources(bool finalizing)
{
    HydrocapStatus first;
    stopSourceIfPresent(m_source, "video", first);
    stopSourceIfPresent(m_audioSource, "audio", first);
    for (std::size_t i = 0; i < m_extraAudioSources.size(); ++i) {
        const std::string label =
            i == 0 ? "second audio" : ("extra audio " + std::to_string(i + 1));
        stopSourceIfPresent(m_extraAudioSources[i], label.c_str(), first);
    }

    // 配了混音，但**某一路一帧都没交**，必须报出来。
    //
    // 场景：两路设备都 start() 成功，但其中一路始终不交帧（驱动给了设备却不出数据、
    // 或回环端点静默到连空包都不给）。此时混音器要求"两路都定位"才输出，于是整条
    // 音轨 0 个样本；start() 和 stop() 都会返回成功，用户只看到"视频没声音"，
    // 完全没有线索。m_source->lastError() 也查不出来——采集源自己认为一切正常。
    //
    // **判据是"采集源自己报的累计帧数为 0"**，不用墙钟时长、也不看混音输出：
    //   * 看"混音输出为零"会把正常的短录制判成失败（混音器本来就凑不齐一块）；
    //   * 看时长会被 `start()` 自身的耗时污染（真实设备的 `start()` 在打开设备后
    //     立刻返回，首包要等一个缓冲周期，而预热等待会把这段算进"录制时长"）；
    //   * 只有问采集源"你交过几帧"才与时长、与替身时序全都无关。
    //
    // 放在这里（源都停了、线程已退出）而不是在 process() 里：录制中段某一瞬间没数据
    // 是正常的；而且 `emittedFrames()` 的契约要求 stop() 之后才读。
    if (finalizing && first.ok() && m_audioProcessor != nullptr && m_audioSource != nullptr
        && !m_extraAudioSources.empty()) {
        // 判据用**跨段累计**的"有没有交过帧"，不是采集源本轮的 `emittedFrames() == 0`。
        //
        // 为什么不能只看本轮：那个计数每次 `start()` 归零，而暂停恢复也会重新 start。
        // 真实 WASAPI 的 `start()` 只打开设备就返回、首包要等一个缓冲周期——
        // 于是"录了一段有声的 → 暂停 → 恢复 → 首包还没到就停止"会让本轮计数为 0，
        // 一份明明有声音的录像被判失败。本轮为零只能说明"这一段还没轮到"，
        // 分不开"设备坏了"和"刚起来"。跨段累计才能区分：只要在任何一段交过帧，
        // 设备就是好的。
        const std::size_t routeCount = 1 + m_extraAudioSources.size();
        std::size_t silentInput = routeCount;
        for (std::size_t i = 0; i < routeCount; ++i) {
            const bool delivered = i < m_audioEverDelivered.size()
                && m_audioEverDelivered[i].load(std::memory_order_relaxed);
            if (!delivered) {
                silentInput = i;
                break;
            }
        }
        if (silentInput < routeCount) {
            // 至少有一路从头到尾一帧没交（跨所有段）。本来想用采集源自己的
            // `emittedFrames()` 点名，但它只反映本轮；这里改用会话自己的跨段标记。
            first = HydrocapStatus{HydrocapErrorCode::EncodeFailed,
                                 "audio input " + std::to_string(silentInput)
                                     + " delivered no frames during the whole recording; "
                                       "the mixed audio track is empty"};
        }
    }
    return first;
}

HydrocapStatus HydrocapRecordingSession::pause()
{
    if (g_callbackOwner == static_cast<const void*>(this)) {
        return callbackReentryStatus();
    }
    std::lock_guard lifecycle(m_lifecycleMutex);
    {
        std::lock_guard lock(m_stateMutex);
        if (m_state != port::HydrocapSessionState::Recording) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                "pause() requires the recording state"};
        }
        // 先只确认状态与"尚无错误"（锁序 m_stateMutex → m_errorMutex）。
        // 不在这里写 Paused：recordError 可能已经记下首个错误、还没走到 transition(Failed)，
        // 此时写 Paused 会绕过 Failed 守卫，并让调用方拿到 Ok。
        if (hasError()) return firstError();
    }

    // 暂停**不 flush 编码器**：编码器 flush 会结束这次编码会话（延迟编码器收到 EOS
    // 后回不去），那样 resume 就只能新建编码器 + 新建分段。暂停要做的只是"别再来帧"。
    //
    // 但**混音器要 flush**：resume() 会调 `resetForResume()`，那里 `pending.clear()`；
    // 不清的话混音器里不足一块（约 10 ms）的音频会被直接丢掉、不在产物里。
    // 混音器 flush 只是把尾巴交给编码器，不结束编码会话，与上面那句并不冲突。
    //
    // 顺序：先停源（下面）再 flush——源还在跑时 flush 出去的是"当时攒的"，
    // 之后到的帧又变成新的尾巴，白交一次。
    //
    // 与 stop() 同一个顺序上的理由：闸门必须在采集源真正停下来之后才关，
    // 否则正在路上的那一帧会被拒绝，采集源按接口约定把它上报成失败，
    // 一次正常的暂停就变成录制失败。
    //
    // finalizing=false：暂停之后还会 resume、两路会重新启动继续交帧，
    // "暂停那一刻某一路还没交过帧"不代表它没在供数，不该在这里判死。
    const HydrocapStatus stopped = stopSources(/*finalizing=*/false);
    m_acceptingFrames.store(false, std::memory_order_release);

    // 上下文要加在返回给调用方的那个状态上，不只是加在日志里：
    // 否则 recordError 记的是"哪一步"，调用方拿到的却是一句光秃秃的原因。
    // 所以 recordError 与 return 必须是同一个带上下文的值——分两次拼装就会出现
    // "观察者收到的说明比调用方多一句"的错位。
    if (!stopped.ok()) {
        const HydrocapStatus failing = withContext(stopped, "while pausing the capture sources");
        recordError(failing, "pause");
        return firstError();
    }
    // 停止采集源期间采集/写盘线程可能已经 recordError：此时状态尚未（或已经）转 Failed，
    // 绝不能置 Paused、更不能返回成功。
    if (hasError()) return firstError();

    // 混音器尾巴：**锁外**调，理由与 stop() 那里相同（flush 会回调进
    // encodeAudioFrame，那里取同一把非递归流水线锁）。
    // 采集源已经停干净了，不会再有帧进来，所以现在交出去的才是完整的一段。
    bool audioTailWanted = false;
    if (m_audioProcessor != nullptr && m_mixedSink != nullptr && m_packetSink != nullptr) {
        std::lock_guard lock(pipelineMutexFor(media::HydrocapMediaKind::Audio));
        audioTailWanted = m_audioEncoder != nullptr && m_audioEncoder->isOpen()
            && !m_audioEncoder->isDrained();
    }
    if (audioTailWanted) {
        const HydrocapStatus tail = m_audioProcessor->flush(*m_mixedSink);
        if (!tail.ok()) {
            // 与 stop() 那边口径一致：尾巴交不出去不该让这次暂停判失败——
            // 损失的只是最多一个块周期，而 recordError 会切到 Failed、产物只剩 .part。
            // 会话层这里没有日志出口，所以只能丢弃这个返回值。
            (void)tail;
        }
    }
    // flush 会同步回调进 encodeAudioFrame，失败时可能在这里 recordError。
    if (hasError()) return firstError();

    // 恢复时采集源的 pts 会从 0 重新开始（pacer 重新对齐、WASAPI 重新计数），
    // 会话负责把两路都接到同一个位置上——共用 anchor 才不会在恢复后音画错开。
    std::int64_t anchorNs = 0;
    for (const auto kind : {media::HydrocapMediaKind::Video, media::HydrocapMediaKind::Audio}) {
        const auto& rebase = m_rebase[static_cast<std::size_t>(kind)];
        if (rebase.inputCount.load(std::memory_order_relaxed) == 0) {
            continue; // 这条流一个字都没录过，没有"接在谁后面"这回事
        }
        const std::int64_t durationNs = fallbackDurationNs(kind);
        anchorNs = std::max(anchorNs, rebase.lastInputPtsNs.load(std::memory_order_relaxed)
                                          + durationNs);
    }
    m_resumeAnchorNs.store(anchorNs, std::memory_order_relaxed);
    m_hasResumeAnchor.store(true, std::memory_order_release);
    for (const auto kind : {media::HydrocapMediaKind::Video, media::HydrocapMediaKind::Audio}) {
        if (isKindEnabled(kind)) {
            m_rebase[static_cast<std::size_t>(kind)].needsRebase.store(
                true, std::memory_order_release);
        }
    }

    // 只有到这里仍无错误，才在 m_stateMutex 下提交 Paused。
    // 若期间已被 recordError 抢先一步，则不再写状态、不再发 Paused 通知。
    {
        std::lock_guard lock(m_stateMutex);
        if (m_state == port::HydrocapSessionState::Failed || hasError()) {
            const HydrocapStatus error = firstError();
            if (!error.ok()) return error;
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                "cannot pause a failed session"};
        }
        if (m_state != port::HydrocapSessionState::Recording) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                "pause() requires the recording state"};
        }
        m_state = port::HydrocapSessionState::Paused;
    }
    notifyState(port::HydrocapSessionState::Paused);

    // 通知回调里（或回调返回前）仍可能同步触发 recordError；返回前再看一眼，
    // 防止调用方拿到成功而 state() 已是 Failed。
    if (hasError()) return firstError();
    if (state() == port::HydrocapSessionState::Failed) {
        const HydrocapStatus error = firstError();
        if (!error.ok()) return error;
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                            "cannot pause a failed session"};
    }
    return HydrocapStatus{};
}

HydrocapStatus HydrocapRecordingSession::resume()
{
    if (g_callbackOwner == static_cast<const void*>(this)) {
        return callbackReentryStatus();
    }
    std::lock_guard lifecycle(m_lifecycleMutex);
    {
        std::lock_guard lock(m_stateMutex);
        if (m_state != port::HydrocapSessionState::Paused) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                "resume() requires the paused state"};
        }
        // 与 pause() 同一条守卫：错误已被记录但状态还没切到 Failed 的窗口里，
        // 不能再把 Paused 改回 Recording 并发出一个"恢复成功"的通知。
        if (hasError()) return firstError();
        m_state = port::HydrocapSessionState::Recording;
    }
    if (hasError()) return firstError();
    notifyState(port::HydrocapSessionState::Recording);
    if (hasError()) return firstError();

    if (m_source == nullptr && m_audioSource == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::Internal, "no capture source to resume"};
    }
    if (m_frameSink == nullptr || m_audioFrameSink == nullptr || m_packetSink == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::Internal, "pipeline sinks are not ready"};
    }

    // 这里**不**清 m_audioEverDelivered：它是跨段累计的"这一路交过帧没有"，
    // 正是用来区分"设备整场没供数"（该报错）与"恢复后这一段还没轮到"（不该报错）。
    // 清零只在 startSources() 里做（那是全新一次录制）。

    m_acceptingFrames.store(true, std::memory_order_release);

    // 与 startSources 同一顺序：音频先起、视频后起。这里的顺序不影响偏移（偏移由
    // resume 时的 anchor 决定），但保持在一条"音频是主时钟"的路径上，读起来才不打架。
    std::int64_t audioOriginNs = 0;
    if (m_audioSource != nullptr) {
        // 混音器必须先清空时间轴状态再收新数据。
        //
        // 采集源每次 start() 都从 pts 0 重新计数，而混音器已经推进到暂停点了。
        // 不重置的话 ready = min(两路 available) 里那一路永远冻在暂停点，
        // ready <= emitted 恒成立 → **恢复之后一个样本都不再输出**，而且不报错：
        // 这份录像的声音到暂停点就断了，视频却继续往下录。
        if (m_audioProcessor != nullptr) {
            m_audioProcessor->resetForResume();
        }
        const HydrocapStatus started =
            withContext(m_audioSource->start(*m_audioFrameSink), "while resuming the audio source");
        if (!started.ok()) {
            m_acceptingFrames.store(false, std::memory_order_release);
            recordError(started, "resume.audio");
            return firstError();
        }
        audioOriginNs = steadyNowNs();
    }
    // 附加路也要重启。pause() 会把它们一起停掉（stopSources），少了这一步它们就
    // 不再交帧，混音从那一点起彻底断掉。
    if (m_audioSource != nullptr) {
        std::vector<std::int64_t> audioStartTimesNs;
        audioStartTimesNs.reserve(1 + m_extraAudioSources.size());
        audioStartTimesNs.push_back(audioOriginNs);

        for (std::size_t i = 0; i < m_extraAudioSources.size(); ++i) {
            const HydrocapStatus started = withContext(
                m_extraAudioSources[i]->start(*m_extraAudioFrameSinks[i]),
                i == 0 ? "while resuming the second audio source"
                       : "while resuming an extra audio source");
            if (!started.ok()) {
                m_acceptingFrames.store(false, std::memory_order_release);
                (void)m_audioSource->stop();
                for (std::size_t j = 0; j < i; ++j) {
                    (void)m_extraAudioSources[j]->stop();
                }
                recordError(started, "resume.extraAudio");
                return firstError();
            }
            audioStartTimesNs.push_back(steadyNowNs());
        }

        // 各路都起了，把**新的**启动时刻报给混音器。resetForResume() 已经把
        // "已声明"置回未声明，混音器正等着这一份；不补的话它会一直攒数据不输出。
        if (m_audioProcessor != nullptr && audioStartTimesNs.size() > 1) {
            m_audioProcessor->setInputStartTimes(audioStartTimesNs);
        }
    }
    if (m_source != nullptr) {
        const HydrocapStatus started =
            withContext(m_source->start(*m_frameSink), "while resuming the video source");
        if (!started.ok()) {
            m_acceptingFrames.store(false, std::memory_order_release);
            if (m_audioSource != nullptr) {
                (void)m_audioSource->stop();
            }
            for (auto& extra : m_extraAudioSources) {
                (void)extra->stop();
            }
            recordError(started, "resume.video");
            return firstError();
        }
    }

    // 与 start() 同样的时序：恢复后首块也可能在采集源 start() 期间就被下游拒掉，
    // 而那一路的 start() 仍返回 Ok。此刻会话已经是 Failed（recordError 切的），
    // 再报成功只会让调用方以为"已经恢复录制"。原因交给它，资源留给 stop() 收。
    if (hasError()) {
        return firstError();
    }
    return HydrocapStatus{};
}

HydrocapResult<port::HydrocapSessionResult> HydrocapRecordingSession::stop()
{
    if (g_callbackOwner == static_cast<const void*>(this)) {
        return callbackReentryStatus();
    }
    std::lock_guard lifecycle(m_lifecycleMutex);
    bool alreadyFailed = false;
    {
        std::lock_guard lock(m_stateMutex);
        switch (m_state) {
        case port::HydrocapSessionState::Recording:
        case port::HydrocapSessionState::Paused:
            // 错误已被记录但 recordError 尚未走到 transition(Failed)：不写 Finalizing，
            // 直接走清理路径，返回首个错误（锁序 m_stateMutex → m_errorMutex）。
            if (hasError()) {
                alreadyFailed = true;
                break;
            }
            m_state = port::HydrocapSessionState::Finalizing;
            break;
        case port::HydrocapSessionState::Failed:
            // 录制期间已经出过错。这里不"复活"会话，只做清理并把首个错误交回去，
            // 否则调用方拿到的是一句"状态不对"，真正的原因被吞掉。
            alreadyFailed = true;
            break;
        default:
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                "stop() requires an active session"};
        }
    }

    if (alreadyFailed) {
        teardown();
        // 失败态下 stop() 的职责只有一个：清理 + 交回原因。
        // 万一"状态是 Failed 但没有错误"（理论上不可能），给一个 Internal，
        // 而不是构造出"失败但状态是 Ok"的畸形结果。
        HydrocapStatus error = firstError();
        if (error.ok()) {
            error = HydrocapStatus{HydrocapErrorCode::Internal, "session failed without a recorded error"};
        }
        return error;
    }

    notifyState(port::HydrocapSessionState::Finalizing);

    // ① 停采集。两条采集线程都退出之后，不会再有帧进来——
    //    这正是"flush 之后不再喂帧"的第一道保险。
    //
    //    顺序是"先停源、再关闸门"，不能反过来。真源的采集线程可能在 stop() 生效之前
    //    正好把手上那一帧交过来：此刻闸门若已经关，acceptFrame() 返回 FailedPrecondition，
    //    而 sink 接口约定要求采集源"原样上报"这个拒绝并停下（ihydrocapframesink.h），
    //    于是会话自己关闸门的动作被记成一次采集线程失败，stopSources() 读 lastError()
    //    把它交回来，这里 recordError() 之后 hasError() 成立 → finishWithError()，
    //    一次正常收尾变成失败，产物只剩 `.part`。实测 `hydrocap_cli --record` 5 次中 1 次。
    //    先停源的话，那一帧到达时闸门还开着，它被正常编码——那本来就是"停下之前录到的画面"。
    //    闸门在 join 之后才关，这时采集线程已经退出，它的职责只剩"挡住仍持有 sink 的迟到调用"。
    if (const HydrocapStatus stopped = stopSources(); !stopped.ok()) {
        recordError(stopped, "stopSources");
    }
    if (m_audioSource != nullptr) {
        m_audioSource->setWarningCallback({});
    }
    for (auto& extra : m_extraAudioSources) {
        if (extra != nullptr) {
            extra->setWarningCallback({});
        }
    }
    m_acceptingFrames.store(false, std::memory_order_release);

    // 采集线程可能刚刚因为写盘失败退出：先看一眼，失败就不再 flush/finalize。
    if (hasError()) {
        return finishWithError();
    }

    // ①.5 让混音器把 pending 里不足一块的尾巴交出去，**必须在编码器 flush 之前**。
    //
    // 混音器要等两路都到齐才拼一块，所以收尾时 pending 里总会剩下不足一块的数据。
    // 不交出去就是丢掉：混音模式下音频会比视频短最多一个块周期（约 10 ms），
    // 重采样时还要多一点 swr 内部延迟。
    //
    // 此刻采集源已全部停止（上面 stopSources 已 join），不会再有新帧进来，
    // 所以混音器把剩下的一律当"这一段已经结束"处理、缺席的那一路按静音补齐。
    //
    // **锁内只检查状态，锁外调 flush——不能持着音频流水线锁调它。**
    // 混音器的 flush 会把尾巴交给下游：`out.onAudioFrame()` → `MixedAudioSink`
    // → `encodeAudioFrame`，而那里第一件事就是取同一把流水线锁。锁表是
    // `std::array<std::mutex, ...>`，非递归，同一线程二次加锁直接挂死。
    // （早先这里持锁调 flush，注释还写着"输出回调会进 encodeAudioFrame，那里也取
    // 同一把锁"——那句正好把因果说反了，它正是不能持锁的原因。）
    //
    // 允许锁外的依据与 acceptAudioFrame 相同：采集源都 join 过了，
    // 没有别的线程能在这两段之间改动编码器状态。
    bool audioTailWanted = false;
    if (m_audioProcessor != nullptr && m_mixedSink != nullptr && m_packetSink != nullptr) {
        std::lock_guard lock(pipelineMutexFor(media::HydrocapMediaKind::Audio));
        audioTailWanted = m_audioEncoder != nullptr && m_audioEncoder->isOpen()
            && !m_audioEncoder->isDrained();
    }
    // 顺带消掉一处反向的加锁顺序：采集线程是"混音器内部锁 → 流水线锁"，
    // 这里若是"流水线锁 → 混音器内部锁"就是 ABBA，眼下只靠"源已停"没撞上。
    // 改成锁外调 flush 之后，这条路径只剩混音器内部锁，顺序不再与采集线程相反。
    if (audioTailWanted) {
        const HydrocapStatus tail = m_audioProcessor->flush(*m_mixedSink);
        if (!tail.ok()) {
            // 尾巴交不出去不该让整段录制判失败——损失的只是最多一个块周期。
            // 会话层这里没有日志出口（不持有 logger），所以只能丢弃这个返回值。
            // **不要**换成 recordError：那会把会话切到 Failed、产物只剩 .part，
            // 拿 10 ms 的尾巴去换整份录像，代价完全不成比例。
            (void)tail;
        }
    }

    // ② flush 并关闭两个编码器。两路各自持自己的流水线锁：这样即使某一路的采集线程
    //    还没完全退出（替身源没有线程可 join），也不会与 flush 并发操作同一台编码器。
    HydrocapStatus flushed;
    const auto flushAndClose = [this, &flushed](media::HydrocapMediaKind kind,
                                                port::IHydrocapEncoder* encoder) {
        std::lock_guard lock(pipelineMutexFor(kind));
        if (encoder == nullptr) {
            return;
        }
        if (encoder->isOpen() && !encoder->isDrained()) {
            // 编码器还开着却没有出口，说明装配顺序被破坏了（正常路径里 packetSink 与
            // encoder 一起建）。宁可报错，也不要跳过 flush 把延迟帧静默丢掉。
            if (m_packetSink == nullptr) {
                flushed = HydrocapStatus{HydrocapErrorCode::Internal,
                                       "encoder is open but the packet sink is missing"};
            } else {
                const HydrocapStatus status = encoder->flush(*m_packetSink);
                if (!status.ok() && flushed.ok()) {
                    flushed = status;
                }
            }
        }
        encoder->close();
    };
    flushAndClose(media::HydrocapMediaKind::Video, m_encoder.get());
    flushAndClose(media::HydrocapMediaKind::Audio, m_audioEncoder.get());

    if (!flushed.ok()) {
        recordError(withContext(flushed, "while flushing the encoders"), "flush");
        return finishWithError();
    }
    if (hasError()) {
        return finishWithError();
    }

    // ③ 写 trailer。finalize 必须在写盘线程上跑——封装器只被那一条线程碰过。
    //    成功之后文件就是成品，不再回头修改。
    if (m_writer != nullptr) {
        const HydrocapStatus finalized = m_writer->finalize();
        if (!finalized.ok()) {
            recordError(withContext(finalized, "while writing the container trailer"), "finalize");
            return finishWithError();
        }
    }

    // ④ 收尾：`.part` → 成品。必须在 finalize 之后——那时 `.part` 才有完整的尾部，
    //    提前换封装会搬出一个缺末尾数据的文件。
    const HydrocapStatus published = publishOutput();
    if (!published.ok()) {
        recordError(published, "publish");
        return finishWithError();
    }

    const port::HydrocapSessionResult result = buildResult();
    finishDiagnostics();

    // 这里一个成员都不销毁。几个对象此刻都是惰性状态（源已停、编码器已 close、
    // 写盘线程已退出、封装器已 finalize），留着它们的唯一作用是让"录制结束后还能查
    // 产物/查统计"成立；真正的释放交给析构。曾经在这里 reset 过，结果测试拿到的是
    // 野指针读出的随机值——那不是测试的问题，是"对象在调用方还想看它的时候就消失"本身不合理。

    if (hasError()) {
        return finishWithError();
    }
    transition(port::HydrocapSessionState::Completed);
    if (state() != port::HydrocapSessionState::Completed) {
        // transition() 拒绝离开 Failed：此时错误已被记录，不能把成功结果交出去。
        return finishWithError();
    }

    port::IHydrocapSessionObserver* observer = nullptr;
    {
        std::lock_guard lock(m_stateMutex);
        observer = m_observer;
    }
    if (observer != nullptr) {
        const CallbackScope scope{this};
        // 此刻文件已经是成品、状态已经是 Completed；观察者抛异常不该把 result
        // 从调用方手里夺走——那会把"录制成功"变成一次异常。
        runCallback(m_observerThrew, [&] { observer->onCompleted(result); });
    }
    return result;
}

HydrocapStatus HydrocapRecordingSession::publishOutput()
{
    const std::string& container = m_config.output.container;

    // 目标就是 MKV：`.part` 已经是成品容器，finalize 也写完了 cues，改个名字就完事。
    // 注意这不是"跳过收尾"，跳过的是**换封装**——改名仍然必须做，否则成品路径上什么都没有。
    if (container == "mkv" || container == "matroska") {
        std::error_code error;
        // rename 在 POSIX 上是静默覆盖的，与"绝不覆盖成品"这条契约相反。正常路径走不到
        // 这里（resolveOutputPath 已经避开了同名），但窗口是真实的：本会话 start 之后、
        // stop 之前，另一个会话可能把同一个成品名写完了（模板精确到秒）。显式查一次，
        // 报 AlreadyExists 而不是靠平台差异决定成败。
        if (std::filesystem::exists(m_outputPath, error)) {
            if (error) {
                return HydrocapStatus{HydrocapErrorCode::IoError,
                                    "cannot check whether the output file already exists: "
                                        + error.message()};
            }
            return HydrocapStatus{HydrocapErrorCode::AlreadyExists,
                                "output file already exists: " + m_outputPath.string()};
        }
        std::filesystem::rename(m_workPath, m_outputPath, error);
        if (error) {
            return HydrocapStatus{HydrocapErrorCode::IoError,
                                "cannot rename " + m_workPath.string() + " to "
                                    + m_outputPath.string() + ": " + error.message()};
        }
        return HydrocapStatus{};
    }

    auto remuxer = m_muxers.createRemuxer();
    if (!remuxer.ok()) {
        return withContext(remuxer.status(), "while creating the remuxer");
    }

    port::HydrocapRemuxConfig remuxConfig;
    remuxConfig.source = m_workPath;
    remuxConfig.target = m_outputPath;
    remuxConfig.container = container;
    remuxConfig.fastStart = m_config.output.fastStart;

    const HydrocapStatus remuxed = remuxer.value()->remux(remuxConfig);
    if (!remuxed.ok()) {
        // 这里**不**删目标文件。重封装器的契约是"只删自己创建的目标"：它拿到
        // AlreadyExists 时连打开都没做（目标里是别人的成品），无差别 remove 会把
        // 上一段录制删掉——同秒启动两个会话时，A 先收尾、B 拿到 AlreadyExists，
        // 这一行就变成不可逆的数据丢失。
        // 目标路径上的半截文件由重封装器自己清理（它在 avio_open 之后失败时删的是
        // 自己刚建的那个），会话层没有"是不是我建的"这个信息，因此不许碰它。
        return withContext(remuxed, "while remuxing the segment into " + container);
    }

    if (!m_config.output.keepSegments) {
        // 先成功再删，顺序不能反。删不掉不算失败：成品已经在了，`.part` 多留一份只是
        // 占空间；反过来"成品没写好却先删了源"才是真正丢数据的那种错。
        std::error_code error;
        std::filesystem::remove(m_workPath, error);
    }
    return HydrocapStatus{};
}

port::HydrocapSessionState HydrocapRecordingSession::state() const noexcept
{
    std::lock_guard lock(m_stateMutex);
    return m_state;
}

std::filesystem::path HydrocapRecordingSession::outputPath() const
{
    // 写点在 openPipeline()（持 m_lifecycleMutex 时再取 m_stateMutex），这里也必须取
    // 同一把锁：`std::filesystem::path` 不是原子类型，无同步的读写是数据竞争，不是
    // "最坏读到空"。调用方（CLI worker、GUI 状态栏）都在别的线程上。
    std::lock_guard lock(m_stateMutex);
    return m_outputPath;
}

port::HydrocapSessionStats HydrocapRecordingSession::stats() const noexcept
{
    port::HydrocapSessionStats stats;
    const auto packets = m_videoPacketCount.load(std::memory_order_relaxed);
    const auto bytes = m_payloadBytes.load(std::memory_order_relaxed);
    const auto interval = m_intervalNs.load(std::memory_order_relaxed);

    // elapsed 是"已经录到哪儿"的终点的，不是最后一帧的起点：3 帧 @30fps 的 pts 是
    // 0/33/67 ms，画面实际覆盖到 100 ms。终点取各流最大值，所以也是单调的——
    // "最后一个写进去的包"不具备这个性质：音视频交错时后到的包可能更早，读数会倒退。
    const std::int64_t elapsedNs = timelineEndNs();
    const auto videoNs = m_streamExtents[static_cast<std::size_t>(media::HydrocapMediaKind::Video)]
                             .lastPtsNs.load(std::memory_order_relaxed);

    stats.elapsed = media::HydrocapMediaTime{elapsedNs};
    stats.bytesWritten = bytes;
    stats.frameCount = packets;
    stats.droppedFrames = m_droppedFrames.load(std::memory_order_relaxed);

    // 分母用时间轴而不是墙钟：暂停区间本来就不该算进录制时长，
    // 用墙钟会让 fps 在暂停后突然掉一半。
    //
    // 两个派生量用不同的分母，因为分子不同：
    //   fps 的分子只数视频包，分母就必须是**视频自己的**时间，并且要把最后一帧自己占的
    //       那一格算进去——3 帧 @30fps 除以 67 ms 会得到 45 fps，实际是 30。
    //   bitrateKbps 的分子是整份文件的字节数（含音频），分母就该是整份素材的时长。
    const double videoSeconds = static_cast<double>(videoNs + interval) / 1'000'000'000.0;
    if (videoSeconds > 0.0) {
        stats.fps = static_cast<double>(packets) / videoSeconds;
    }
    const double seconds = static_cast<double>(elapsedNs) / 1'000'000'000.0;
    if (seconds > 0.0) {
        stats.bitrateKbps = static_cast<double>(bytes) * 8.0 / 1000.0 / seconds;
    }
    return stats;
}

HydrocapStatus HydrocapRecordingSession::acceptFrame(const media::HydrocapVideoFrame& frame)
{
    // 两个判据：
    //   m_acceptingFrames     —— 挡住采集源已经停下之后仍持有 sink 的迟到调用
    //                            （stop()/pause() 都是先停源、再关闸门，见那里的注释）；
    //   isOpen() && !isDrained() —— 接口层的"还能不能继续 encode"。
    // 第二个判据在当前收尾顺序下是冗余的（flush 紧接着 close，两者同一把锁，中间没有
    // 可观测窗口），但它不是废代码：判据来自接口，而不是"我记得刚才 close 过了"。
    // 一旦 S6 把 flush 与 close 拆开（分段收尾要留着编码器读参数集），它就成了唯一防线。
    if (!m_acceptingFrames.load(std::memory_order_acquire)) {
        m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                            "session is not accepting frames"};
    }

    // 有处理器就先过它，处理器的下游最终回到 encodeVideoFrame。
    // **不能在持有流水线锁时调处理器**：处理器的回调最后落进 encodeVideoFrame，
    // 那里要取同一把非递归锁，持锁再进就是死锁。所以这里只做"锁内检查 + 锁外处理"。
    //
    // 处理链最多两段：缩放（m_videoProcessor）→ 叠加（m_overlay）。
    //   * 两段都有：缩放输出进 m_overlaySink，它调 overlay，overlay 再进编码入口；
    //   * 只有缩放：缩放直接进 m_scaledSink；
    //   * 只有叠加：原始帧进 overlay，overlay 再进 m_scaledSink；
    //   * 都没有：直接 encodeVideoFrame。
    // 把"用哪个处理器、输出到哪个 sink"先算成两个指针，下面只有一份判闸门与计时逻辑，
    // 避免三条几乎相同的分支各自漂移。
    port::IHydrocapVideoProcessor* processor = nullptr;
    port::IHydrocapVideoFrameSink* downstream = nullptr;
    if (m_videoProcessor != nullptr && m_overlaySink != nullptr) {
        processor = m_videoProcessor.get();
        downstream = m_overlaySink.get();
    } else if (m_videoProcessor != nullptr && m_scaledSink != nullptr) {
        processor = m_videoProcessor.get();
        downstream = m_scaledSink.get();
    } else if (m_overlay != nullptr && m_scaledSink != nullptr) {
        processor = m_overlay.get();
        downstream = m_scaledSink.get();
    }

    if (processor != nullptr && downstream != nullptr) {
        {
            const auto lock = lockVideoPipeline(m_videoPrecheckLockProfile);
            if (m_encoder == nullptr || !m_encoder->isOpen() || m_encoder->isDrained()) {
                m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
                return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                    "encoder session already closed"};
            }
            if (m_packetSink == nullptr) {
                return HydrocapStatus{HydrocapErrorCode::Internal, "packet sink is not ready"};
            }
        }
        // 直接喂**原始帧**：rebase 只允许有一处，就是在 encodeVideoFrame 里。
        //
        // 曾经写成先 rebaseIfNeeded(frame) 再交给处理器，处理器回调又进 encodeVideoFrame
        // 里的 rebaseIfNeeded —— 而它不是幂等的（offsetNs 非 0 时每调一次加一次），
        // 暂停恢复之后每帧 pts 都被加了两次偏移；不带处理器的路径只加一次，两条路结果不同。
        // 缩放本身不改 pts，提前 rebase 没有任何必要。
        const bool profiling = videoProfileEnabled();
        const auto processStart = profiling ? steadyNowNs() : 0;
        const HydrocapStatus processed = processor->process(frame, *downstream);
        if (profiling) {
            m_processNs.fetch_add(steadyNowNs() - processStart, std::memory_order_relaxed);
            m_processCount.fetch_add(1, std::memory_order_relaxed);
        }
        if (!processed.ok()) {
            recordError(processed, "process.video");
        }
        return processed;
    }

    return encodeVideoFrame(frame);
}

HydrocapStatus HydrocapRecordingSession::encodeVideoFrame(const media::HydrocapVideoFrame& frame)
{
    HydrocapStatus status;
    {
        const auto lock = lockVideoPipeline(m_videoEncodeLockProfile);
        if (m_encoder == nullptr || !m_encoder->isOpen() || m_encoder->isDrained()) {
            m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                "encoder session already closed"};
        }
        if (m_packetSink == nullptr) {
            return HydrocapStatus{HydrocapErrorCode::Internal, "packet sink is not ready"};
        }

        const media::HydrocapVideoFrame adjusted = rebaseIfNeeded(frame);
        // 接续基准记的是"编码器已经拿到的最后一帧"，所以用 rebase 之后的 pts。
        // 用输出包的 pts 只有当编码器逐帧出包时才等价（h264_mf 基线档成立）；
        // 换成带重排或 lookahead 的编码器，包会晚于帧，基准就跟不上了。
        m_videoHistory.begin();
        const auto encodeStart = steadyNowNs();
        status = padVideoCadence(adjusted);
        if (status.ok()) {
            noteInputFrame(media::HydrocapMediaKind::Video, adjusted.pts().count(),
                           adjusted.duration().count());
            status = m_encoder->encode(adjusted, *m_packetSink);
        }
        const auto end = steadyNowNs();
        const auto encodeDurationNs = end - encodeStart;
        if (m_failureNs.load(std::memory_order_relaxed) == 0) {
            m_videoHistory.finish(end, adjusted.pts().count(), encodeDurationNs, status.code());
        }
        recordEncodePerf(end, encodeDurationNs);
    }

    if (!status.ok()) {
        recordError(status, "encode.video");
    }
    return status;
}

void HydrocapRecordingSession::recordEncodePerf(std::int64_t endNs,
                                                std::int64_t durationNs) noexcept
{
    if (durationNs < 0) {
        durationNs = 0;
    }
    if (m_videoPerf.frames == 0) {
        m_videoPerf.windowStartNs = endNs;
        m_videoPerf.minNs = durationNs;
        m_videoPerf.maxNs = durationNs;
    } else {
        m_videoPerf.minNs = std::min(m_videoPerf.minNs, durationNs);
        m_videoPerf.maxNs = std::max(m_videoPerf.maxNs, durationNs);
    }
    ++m_videoPerf.frames;
    m_videoPerf.sumNs += durationNs;
    if (m_videoPerf.sampleCount < VideoPerfWindow::s_maxSamples) {
        m_videoPerf.samplesNs[m_videoPerf.sampleCount++] = durationNs;
    }
    const std::int64_t intervalNs = m_intervalNs.load(std::memory_order_relaxed);
    if (intervalNs > 0 && durationNs * 2 > intervalNs * 3) {
        ++m_videoPerf.slowFrames;
    }
    if (endNs - m_videoPerf.windowStartNs >= 1'000'000'000LL) {
        const double avgMs = m_videoPerf.frames > 0
            ? (static_cast<double>(m_videoPerf.sumNs) / static_cast<double>(m_videoPerf.frames)) / 1.0e6
            : 0.0;
        const double minMs = static_cast<double>(m_videoPerf.minNs) / 1.0e6;
        const double maxMs = static_cast<double>(m_videoPerf.maxNs) / 1.0e6;
        const double p95Ms = static_cast<double>(
            computeLatencyP95Ns(m_videoPerf.samplesNs.data(), m_videoPerf.sampleCount)) / 1.0e6;
        const std::size_t peakQueue = m_writer != nullptr ? m_writer->takeMaxQueueDepth() : 0;
        const auto level = m_videoPerf.slowFrames > 0 ? logging::Level::Warn : logging::Level::Debug;
        logging::log(level, "session.perf",
                     "video 1s perf: frames={} slow={} avg={:.2f}ms min={:.2f}ms p95={:.2f}ms "
                     "max={:.2f}ms peakQueue={}",
                     m_videoPerf.frames, m_videoPerf.slowFrames, avgMs, minMs, p95Ms, maxMs,
                     peakQueue);
        m_videoPerf.sampleCount = 0;
        m_videoPerf.frames = 0;
        m_videoPerf.slowFrames = 0;
        m_videoPerf.sumNs = 0;
        m_videoPerf.minNs = 0;
        m_videoPerf.maxNs = 0;
        m_videoPerf.windowStartNs = endNs;
    }
}

std::unique_lock<std::mutex> HydrocapRecordingSession::lockVideoPipeline(VideoLockProfile& profile)
{
    auto& mutex = pipelineMutexFor(media::HydrocapMediaKind::Video);
    if (!videoProfileEnabled()) {
        return std::unique_lock{mutex};
    }
    const auto start = steadyNowNs();
    std::unique_lock lock{mutex};
    const auto wait = steadyNowNs() - start;
    ++profile.count;
    profile.totalNs += wait;
    profile.maxNs = std::max(profile.maxNs, wait);
    return lock;
}

HydrocapStatus HydrocapRecordingSession::padVideoCadence(const media::HydrocapVideoFrame& frame)
{
    auto& rebase = m_rebase[static_cast<std::size_t>(media::HydrocapMediaKind::Video)];
    if (m_encoder == nullptr || !m_encoder->isOpen()) {
        return {};
    }
    const std::int64_t intervalNs = m_intervalNs.load(std::memory_order_relaxed);
    if (intervalNs <= 0 || !frame.valid()) {
        return {};
    }

    // 这一帧的时间戳没写错，只是它的**上一帧**被调度挤掉了：
    // 采集源头一个包是按 pts 顺序来的，这里取"上一个已编码 pts"推它该在的位置。
    const std::int64_t ptsNs = frame.pts().count();
    const std::int64_t lastNs = rebase.lastInputPtsNs.load(std::memory_order_relaxed);
    const bool hasPrevious = rebase.inputCount.load(std::memory_order_relaxed) > 0;
    if (!hasPrevious) {
        return {};
    }
    const std::int64_t missing = ptsNs - lastNs - intervalNs;
    if (missing <= 0) {
        return {};
    }

    // 第一次见到"整一格没掉"就认为节拍已稳住；之后的单格空洞才补。
    if (missing <= intervalNs * 3 / 2) {
        rebase.cadenceReached.store(true, std::memory_order_relaxed);
    }
    if (!rebase.cadenceReached.load(std::memory_order_relaxed)) {
        return {};
    }
    if (missing > intervalNs * 3 / 2) {
        // 连丢两格以上：那是真的跟不上（或下游卡了一下），补一帧也填不平，如实留空。
        return {};
    }

    // 补的那一帧用**当前这一帧**的像素和 pts 往前挪一格：内容本来就是连续的，
    // 拿它当上一帧的替身最接近真实画面，也不必回头去保管旧缓冲。
    std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    const auto views = frame.planes();
    const std::size_t count = std::min(views.size(), planes.size());
    std::copy_n(views.begin(), count, planes.begin());
    const media::HydrocapVideoFrame filler(frame.format(),
                                         media::HydrocapMediaTime{ptsNs - intervalNs},
                                         frame.buffer(), planes, count,
                                         media::HydrocapMediaTime{intervalNs});
    const HydrocapStatus filled = m_encoder->encode(filler, *m_packetSink);
    if (!filled.ok()) {
        return filled;
    }
    // 补进去的那一帧也要记成"已交给编码器"，否则下一帧会拿旧基准再补一次，
    // 越补越多、时间戳重复。
    noteInputFrame(media::HydrocapMediaKind::Video, filler.pts().count(),
                   filler.duration().count());
    rebase.filledFrames.fetch_add(1, std::memory_order_relaxed);
    return {};
}

HydrocapStatus HydrocapRecordingSession::acceptAudioFrame(const media::HydrocapAudioFrame& frame,
                                                     std::size_t input)
{
    if (!m_acceptingFrames.load(std::memory_order_acquire)) {
        m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                            "session is not accepting frames"};
    }

    // 首块的**到达**时刻，以及"预热超时后才到的首块"的平移，都必须发生在编码之前：
    //   * 视频偏移要的是到达时刻，不是"编码 + 写盘之后"的时刻——后者会把这段耗时算进
    //     音频起点，视频跟着提前同样的量；
    //   * 预热超时之后音频才来，视频已经当主时钟起跑，这一路必须按自己的到达时刻接回
    //     时间轴，否则 pts 0 会把几秒后的声音放到文件开头。
    // 两块都只看第一块，后续块不再改。
    const std::int64_t arrivedNs = steadyNowNs();
    const std::int64_t thisBlockNs = frame.duration().count() > 0
        ? frame.duration().count()
        : frame.durationFromSamples().count();
    if (thisBlockNs > 0) {
        // 视频偏移要用"首块时长"当余量。混音路径在 setInputStartTimes() 之前不会走到
        // encodeAudioFrame，所以这个数只能在**输入块**这里记，不能只在 encode 那侧记。
        m_audioBlockNs.store(thisBlockNs, std::memory_order_relaxed);
    }
    std::int64_t firstArrival = 0;
    if (m_audioFirstFrameArrivalNs.compare_exchange_strong(firstArrival, arrivedNs,
                                                           std::memory_order_acq_rel)) {
        const std::int64_t deadline = m_audioPreheatDeadlineNs.load(std::memory_order_acquire);
        if (deadline > 0 && arrivedNs > deadline) {
            // 这一块结束于到达时刻，所以它覆盖的是 [arrived - 一块, arrived]；再减去
            // 音频时间轴零点（start() 返回时刻），就是这一路要叠加的偏移。
            // 负值夹到 0：设备一次给一大块时，它的起点可能早于录制零点。
            const std::int64_t offsetNs = std::max<std::int64_t>(
                0, arrivedNs - thisBlockNs - m_audioOriginNs.load(std::memory_order_relaxed));
            m_rebase[static_cast<std::size_t>(media::HydrocapMediaKind::Audio)].offsetNs.store(
                offsetNs, std::memory_order_release);
            if (videoProfileEnabled()) {
                logging::log(logging::Level::Info, "profile.sync",
                             "预热超时后首块才到：按到达时刻把音频整体后移 {:.3f} ms",
                             offsetNs / 1.0e6);
            }
        }
    }

    // 混音：两路都先过混音器，由它对齐、相加、限幅；混好的帧经 `m_mixedSink` 回到
    // `encodeAudioFrame` 去编码。对齐算术全在混音器内部，会话层这里只转发路号。
    //
    // 锁在 encodeAudioFrame 里取：混音器的输出回调最后落进那里，持锁进来就是
    // 同一把非递归锁的重入。所以这里只做"锁内检查 + 锁外喂混音器"。
    if (m_audioProcessor != nullptr && m_mixedSink != nullptr) {
        {
            std::lock_guard lock(pipelineMutexFor(media::HydrocapMediaKind::Audio));
            if (m_audioEncoder == nullptr || !m_audioEncoder->isOpen()
                || m_audioEncoder->isDrained()) {
                m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
                return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                    "audio encoder session already closed"};
            }
            if (m_packetSink == nullptr) {
                return HydrocapStatus{HydrocapErrorCode::Internal, "packet sink is not ready"};
            }
        }

        // 记下"这一路交过帧"——跨暂停恢复累计，判据用它。
        if (frame.valid() && frame.frameCount() > 0) {
            noteAudioDelivered(input);
        }

        m_audioProcessor->setCurrentInput(input);
        const HydrocapStatus processed = m_audioProcessor->process(frame, *m_mixedSink);
        if (!processed.ok()) {
            recordError(processed, "process.audio");
        }

        // 预热信号：混音路径**必须在这里**置位，不能只靠 encodeAudioFrame。
        //
        // 混音器在 setInputStartTimes() 到达之前只攒数据、不输出（见
        // hydrocaplibavaudiomixer.cpp 里 startTimesKnown 的说明），所以它不会回调
        // m_mixedSink，也就永远走不到 encodeAudioFrame。而 startSources() 的次序是
        //   ① waitForFirstAudioFrame()  ← 在这里等
        //   ② setInputStartTimes()      ← 之后才调
        // 于是等待必然满 300 ms 超时、返回 false，带来两个后果：
        //   a) 每次混音录制 start() 白等 0.3 s，用户点"开始"后没有反应；
        //   b) 返回值 false 让视频偏移补偿整段被跳过 → 视频首帧落在 0，而音频内容
        //      已经录了 300 ms → 每份混音录像的音画恒定错开约 300 ms。
        //
        // 信号语义在这里是"这一块已被混音器接收"，而不是"已经落盘"——混音模式下
        // "已落盘"根本不可能在 setInputStartTimes() 之前发生。呼叫方的用途是
        // "音频有没有真的出过数据"，这个语义对它足够，也更诚实。
        notifyFirstAudioFrame();
        return processed;
    }

    return encodeAudioFrame(frame);
}

HydrocapStatus HydrocapRecordingSession::encodeAudioFrame(const media::HydrocapAudioFrame& frame)
{
    // 先编码、后放预热信号：等待方醒来时这一块已经处理完，而 write() 是同步交接
    // （写完才返回），所以 start() 返回就代表"这一段产生的输出已经写完"——"start 之后
    // 立刻读包表"不需要再靠调用方的约定去守。注意不是"一定有包"：AAC 要攒满 1024 采样
    // 才出帧，设备一块通常 480，常见情况下首块 encode 只填 FIFO（docs/06 §7.3）。
    // 早退分支同样放信号，否则 start() 要白等满 300 ms 才知道没有结果。
    const HydrocapStatus status = [this, &frame]() -> HydrocapStatus {
        std::lock_guard lock(pipelineMutexFor(media::HydrocapMediaKind::Audio));
        if (m_audioEncoder == nullptr || !m_audioEncoder->isOpen() || m_audioEncoder->isDrained()) {
            m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                "audio encoder session already closed"};
        }
        if (m_packetSink == nullptr) {
            return HydrocapStatus{HydrocapErrorCode::Internal, "packet sink is not ready"};
        }

        const media::HydrocapAudioFrame adjusted = rebaseIfNeeded(frame);
        // 音频帧通常不带 duration（采集端没有硬件时间戳），用采样数换算这一段占了多久。
        // 不补的话，暂停时算 anchor 用到的那"一格"就是 0，恢复点比实际短一块——
        // 纯音频会话里 anchor 直接等于最后一块的起点，恢复后音画（这里只有音频自己）
        // 会往回缩几十毫秒。
        const std::int64_t blockNs = adjusted.duration().count() > 0
            ? adjusted.duration().count()
            : adjusted.durationFromSamples().count();
        if (blockNs > 0) {
            m_audioBlockNs.store(blockNs, std::memory_order_relaxed);
        }
        noteInputFrame(media::HydrocapMediaKind::Audio, adjusted.pts().count(), blockNs);
        m_audioHistory.begin();
        const auto start = steadyNowNs();
        const auto encoded = m_audioEncoder->encode(adjusted, *m_packetSink);
        if (m_failureNs.load(std::memory_order_relaxed) == 0) {
            const auto end = steadyNowNs();
            m_audioHistory.finish(end, adjusted.pts().count(), end - start, encoded.code());
        }
        return encoded;
    }();

    notifyFirstAudioFrame();

    if (!status.ok()) {
        recordError(status, "encode.audio");
    }
    return status;
}

std::mutex& HydrocapRecordingSession::pipelineMutexFor(media::HydrocapMediaKind kind) noexcept
{
    const auto index = static_cast<std::size_t>(kind);
    // 枚举越界（负值转 size_t 会变成天文数字）时退回视频那把：这里不该抛异常，
    // 也无法凭空造一把锁出来，而调用方一定已经判过模态。
    return m_pipelineMutexes[index < m_pipelineMutexes.size() ? index : 0U];
}

HydrocapStatus HydrocapRecordingSession::routePacket(const media::HydrocapEncodedPacket& packet)
{
    // 本函数只在 encode()/flush() 内部被调用，那两条路径已经持有**这一路**的流水线锁；
    // 封装器那一侧由 m_writer 独占，所以这里不需要再加锁。
    if (m_writer == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "packet writer is not running"};
    }

    // 编码器填的是它**自己的局部编号**，与封装器分配的全局索引无关：单轨时两者恰好
    // 相同，纯属巧合；两路一起来时音频也是从 0 开始。索引既然由封装器分配，就该由会话
    // 按 kind 查表改写，而不是要求每台编码器都知道全局编号。
    const int streamIndex = streamIndexFor(packet.kind());
    if (streamIndex < 0) {
        // 这是装配错误，不是调用方的错：包从会话自己开的编码器里出来，却没有对应的轨。
        // 宁可整场失败，也不能把包塞进别的轨——封装器只校验索引在不在范围内，
        // "这个包进错了轨"它发现不了，等用户拿到一个放不出声音的 mp4 就太晚了。
        return HydrocapStatus{HydrocapErrorCode::Internal,
                            "no muxer stream is registered for media kind " +
                                std::string(media::toString(packet.kind()))};
    }

    std::optional<media::HydrocapEncodedPacket> rewritten;
    if (packet.streamIndex() != streamIndex) {
        rewritten.emplace(packet.kind(), streamIndex, packet.buffer(), packet.size(),
                          packet.pts(), packet.dts(), packet.duration(), packet.keyframe());
    }
    const media::HydrocapEncodedPacket& outgoing = rewritten ? *rewritten : packet;

    // 写盘是同步交接：返回 Ok 就代表这个包已经交给封装器了，所以下面几行计数
    // 与"真的写进去了"是同一时刻成立的。
    const auto start = steadyNowNs();
    const HydrocapStatus status = m_writer->write(outgoing);
    auto& history = outgoing.kind() == media::HydrocapMediaKind::Video ? m_videoHistory : m_audioHistory;
    history.packet(steadyNowNs() - start);
    if (!status.ok()) {
        return status; // 由 encode()/flush() 的调用方记录，避免在锁内回调观察者
    }

    // 只数视频包：frameCount（"视频帧数"）和 fps（"实际采集帧率"）都按视频定义，
    // 音频包若也加进来，两个值会同时偏大（48 kHz / 1024 采样 ≈ 47 包/秒）。
    if (outgoing.kind() == media::HydrocapMediaKind::Video) {
        m_videoPacketCount.fetch_add(1, std::memory_order_relaxed);
    }
    m_payloadBytes.fetch_add(static_cast<std::uint64_t>(outgoing.size()), std::memory_order_relaxed);
    noteStreamExtent(outgoing);
    return HydrocapStatus{};
}

int HydrocapRecordingSession::streamIndexFor(media::HydrocapMediaKind kind) const noexcept
{
    const auto slot = static_cast<std::size_t>(kind);
    if (slot >= m_streamSlots.size()) {
        // 枚举底层是 int，负值转成 size_t 会变成天文数字，这个判据一并挡住。
        return -1;
    }
    return m_streamSlots[slot].index;
}

void HydrocapRecordingSession::noteStreamExtent(const media::HydrocapEncodedPacket& packet) noexcept
{
    const std::size_t index = static_cast<std::size_t>(packet.kind());
    if (index >= m_streamExtents.size()) {
        // 编码器交上来一个不存在的 kind：账记不了，但也不该越界。封装器那边会拒它。
        return;
    }

    auto& extent = m_streamExtents[index];
    const std::int64_t pts = packet.pts().count();
    // 这条流有没有记过包。首包必须记时长，即使它的 pts 恰好是 0（等于 lastPtsNs 的初值）：
    // 只看"pts 是否严格变大"会把首包当成"没超过旧值"而漏掉它的时长。
    const bool firstPacket = !extent.seen.load(std::memory_order_relaxed);

    // 取最大值而不是覆盖。这条路径由 m_pipelineMutexes[kind] 与写盘线程串成单写者，
    // load+store 本可以；但 stats() 在别的线程随时读，用 CAS 把它写成与线程数无关的形式。
    std::int64_t seen = extent.lastPtsNs.load(std::memory_order_relaxed);
    while (pts > seen &&
           !extent.lastPtsNs.compare_exchange_weak(seen, pts, std::memory_order_relaxed)) {
    }

    // 时长只跟着"最大 pts 那个包"走：它是这条流的尾巴，别处的时长没有意义。
    // 判据看 CAS 之后的 seen，三种情形：
    //   * 成功：seen 仍是**比较前**的旧值，必然小于 pts → pts > seen 成立，这个包就是尾包；
    //   * 失败于更大值：seen 被换成更大的 pts → pts > seen 不成立，时长不该覆盖；
    //   * 循环没进（pts 不大于 seen）：只有 pts == seen 会走到这里，即**同 pts 的另一个包**。
    //     用 pts >= seen 会让它盖掉先到那个包的时长；同 pts 时"哪个才是尾包"本来就没定义，
    //     按写入顺序改写只会让尾包时长随到达顺序漂移。所以只认严格更大，或这条流的首个包
    //     （首包 pts 可能正好是 0，等于 lastPtsNs 的初值，严格更大判不出来）。
    if (firstPacket || pts > seen) {
        extent.lastDurationNs.store(packet.duration().count(), std::memory_order_relaxed);
    }
    // 放最后、且用 release：别的线程（stats()/buildResult()）先 acquire 这个标志，
    // 再读 lastPtsNs / lastDurationNs，才不会看到"seen 已为 true 而两个值还是初值"。
    extent.seen.store(true, std::memory_order_release);
}

media::HydrocapVideoFrame HydrocapRecordingSession::rebaseIfNeeded(const media::HydrocapVideoFrame& frame)
{
    const std::int64_t offset =
        resolveOffsetNs(media::HydrocapMediaKind::Video, frame.pts().count());
    if (offset == 0) {
        return frame;
    }

    std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    const auto views = frame.planes();
    // 构造函数不校验 planeCount（只有 valid() 校验），所以这里不能直接 std::copy：
    // 一个违规构造的帧（planeCount > g_maxVideoPlanes）会把 planes 写越界。
    // 截断之后 planeCount 与内容仍然自洽；下游 encode() 会按格式再拒一次。
    const std::size_t count = std::min(views.size(), planes.size());
    std::copy_n(views.begin(), count, planes.begin());
    return media::HydrocapVideoFrame(frame.format(),
                                   frame.pts() + media::HydrocapMediaTime{offset},
                                   frame.buffer(),
                                   planes,
                                   count,
                                   frame.duration());
}

media::HydrocapAudioFrame HydrocapRecordingSession::rebaseIfNeeded(const media::HydrocapAudioFrame& frame)
{
    const std::int64_t offset =
        resolveOffsetNs(media::HydrocapMediaKind::Audio, frame.pts().count());
    if (offset == 0) {
        return frame;
    }
    return media::HydrocapAudioFrame(frame.format(),
                                   frame.pts() + media::HydrocapMediaTime{offset},
                                   frame.buffer(),
                                   frame.frameCount(),
                                   frame.duration());
}

std::int64_t HydrocapRecordingSession::resolveOffsetNs(media::HydrocapMediaKind kind, std::int64_t pts)
{
    auto& rebase = m_rebase[static_cast<std::size_t>(kind)];
    if (rebase.needsRebase.exchange(false, std::memory_order_acq_rel)) {
        // 暂停期间采集源重新对齐了零点，恢复后的第一帧 pts 会回到 0 附近。
        // 目标位置是两路共用的 anchor（暂停时算出的时间轴终点），用这一帧的真实 pts
        // 反算偏移：把真实 pts 写死成 0 会把源的启动延迟变成一段空洞。
        const std::int64_t anchor = m_hasResumeAnchor.load(std::memory_order_acquire)
            ? m_resumeAnchorNs.load(std::memory_order_relaxed)
            : 0;
        rebase.offsetNs.store(anchor - pts, std::memory_order_release);
    }
    return rebase.offsetNs.load(std::memory_order_acquire);
}

void HydrocapRecordingSession::noteInputFrame(media::HydrocapMediaKind kind,
                                            std::int64_t pts,
                                            std::int64_t duration) noexcept
{
    auto& rebase = m_rebase[static_cast<std::size_t>(kind)];
    rebase.lastInputPtsNs.store(pts, std::memory_order_relaxed);
    rebase.lastInputDurationNs.store(duration, std::memory_order_relaxed);
    rebase.inputCount.fetch_add(1, std::memory_order_relaxed);
}

std::int64_t HydrocapRecordingSession::fallbackDurationNs(media::HydrocapMediaKind kind) const noexcept
{
    const auto& rebase = m_rebase[static_cast<std::size_t>(kind)];
    const std::int64_t duration = rebase.lastInputDurationNs.load(std::memory_order_relaxed);
    if (duration > 0) {
        return duration;
    }
    // 帧本身没带时长时按这一路的一格补：视频用帧间隔。
    // 音频这里返回 0 不是遗漏——acceptAudioFrame 已经用 durationFromSamples() 把每块的
    // 时长算给了 noteInputFrame；走到这里说明"一块都还没交过"，而 anchor 那边由
    // inputCount == 0 直接跳过，不需要凭空造一格出来。
    if (kind == media::HydrocapMediaKind::Video) {
        return m_intervalNs.load(std::memory_order_relaxed);
    }
    return 0;
}

bool HydrocapRecordingSession::isKindEnabled(media::HydrocapMediaKind kind) const noexcept
{
    return kind == media::HydrocapMediaKind::Video ? videoEnabled() : audioEnabled();
}

void HydrocapRecordingSession::recordError(const HydrocapStatus& status, const char* operation)
{
    if (status.ok()) {
        return;
    }

    const auto failureState = state();
    bool first = false;
    {
        std::lock_guard lock(m_errorMutex);
        if (m_failures.count == 0) {
            m_failureNs.store(steadyNowNs(), std::memory_order_relaxed);
            m_failureUnixMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            m_failedOperation = operation;
            m_failures.first = status;
            m_failures.stateAtFailure = failureState;
            m_failures.videoPacketsAtFailure = static_cast<std::uint64_t>(
                m_videoPacketCount.load(std::memory_order_relaxed));
            m_failures.droppedFramesAtFailure = m_droppedFrames.load(std::memory_order_relaxed);
            first = true;
        }
        m_failures.last = status;
        ++m_failures.count;
        const auto code = static_cast<std::size_t>(status.code());
        if (code < m_failures.byCode.size()) {
            ++m_failures.byCode[code];
        } else {
            // 枚举尾部新增错误码超出容量时也不能悄悄消失：单独累计并写进快照的 counts: 行。
            ++m_failures.uncategorizedCodeReports;
        }
    }
    logging::log(logging::Level::Error, "session", "{} {} {}: {}",
                 first ? "first" : "secondary", operation, toString(status.code()), status.message());
    if (!first) {
        return; // 只上报首个错误，后续的都只是它的余波
    }

    m_acceptingFrames.store(false, std::memory_order_release);

    port::IHydrocapSessionObserver* observer = nullptr;
    {
        std::lock_guard lock(m_stateMutex);
        observer = m_observer;
    }
    if (observer != nullptr) {
        // 回调期间置位：回调里再调**本会话**的 start/pause/resume/stop 会被拒
        // （而不是撞死在那把锁上）。别的会话不受影响，见 g_callbackOwner 的说明。
        const CallbackScope scope{this};
        // 回调抛异常也必须往下走：下一句 transition(Failed) 是"会话已失败"的唯一出口。
        // 它不执行，状态就停在 Preparing/Recording 而 m_hasError 已经置位，
        // 之后 stop() 只会回一句 "requires an active session"——首个错误就此沉没。
        runCallback(m_observerThrew,
                    [&] { observer->onError(status); }); // 约定：先报错误，状态随后切到 Failed
    }

    transition(port::HydrocapSessionState::Failed);
}

void HydrocapRecordingSession::transition(port::HydrocapSessionState next)
{
    {
        std::lock_guard lock(m_stateMutex);
        if (m_state == next || m_state == port::HydrocapSessionState::Failed) {
            return;
        }
        // 首个错误已记录、只差 Failed 状态写入时，任何"向前"的状态迁移都必须被吸收，
        // 否则会出现 Failed → Recording / Finalizing / Completed 的复活。
        if (next != port::HydrocapSessionState::Failed && hasError()) {
            return;
        }
        m_state = next;
    }
    notifyState(next);
}

void HydrocapRecordingSession::notifyState(port::HydrocapSessionState state)
{
    port::IHydrocapSessionObserver* observer = nullptr;
    {
        std::lock_guard lock(m_stateMutex);
        // 通知是异步补发的一步：期间状态可能已被 recordError 推到 Failed。
        // 状态已经变了就不再补发旧状态的 onStateChanged（尤其不能在 onError 之后发 Paused）。
        // recordError() 先登记错误、回调 onError，之后才把状态切到 Failed；这段窗口里
        // m_state 仍可能是 Paused，所以非 Failed 通知还必须同时确认错误槽为空。
        if (m_state != state) return;
        if (state != port::HydrocapSessionState::Failed && hasError()) return;
        observer = m_observer;
    }
    if (observer != nullptr) {
        const CallbackScope scope{this};
        // 状态已经写进 m_state 了，通知只是"告知"；通知失败不能反过来撤销状态，
        // 更不能让异常从 start()/pause()/resume()/stop() 穿给调用方。
        runCallback(m_observerThrew, [&] { observer->onStateChanged(state); });
    }
}

void HydrocapRecordingSession::notifyWarning(const HydrocapStatus& warning)
{
    if (warning.ok()) {
        return;
    }
    logging::log(logging::Level::Warn, "session", "warning {}: {}",
                 toString(warning.code()), warning.message());
    port::IHydrocapSessionObserver* observer = nullptr;
    {
        std::lock_guard lock(m_stateMutex);
        if (m_state == port::HydrocapSessionState::Failed
            || m_state == port::HydrocapSessionState::Completed || hasError()) {
            return;
        }
        observer = m_observer;
    }
    if (observer != nullptr) {
        const CallbackScope scope{this};
        runCallback(m_observerThrew, [&] { observer->onWarning(warning); });
    }
}

HydrocapStatus HydrocapRecordingSession::firstError() const
{
    std::lock_guard lock(m_errorMutex);
    return m_failures.first;
}

bool HydrocapRecordingSession::hasError() const
{
    std::lock_guard lock(m_errorMutex);
    return m_failures.count != 0;
}

port::HydrocapSessionFailureSummary HydrocapRecordingSession::failureSummary() const
{
    std::lock_guard lock(m_errorMutex);
    return m_failures;
}

void HydrocapRecordingSession::finishDiagnostics() noexcept
{
    // “已检查”与“已提交”分开：成功 stop() 会先检查一次（此时无错），若之后又 recordError，
    // 析构/teardown 的兜底调用仍必须能提交快照；只有确认有错并尝试提交后才置“已提交”。
    if (!m_diagnosticsChecked) {
        m_diagnosticsChecked = true;
        if (videoProfileEnabled()) {
            m_videoHistory.reportProfile("video");
            m_audioHistory.reportProfile("audio");
            const auto count = m_processCount.load();
            const auto& video = m_rebase[static_cast<std::size_t>(media::HydrocapMediaKind::Video)];
            logging::log(logging::Level::Info, "profile.session",
                         "video process_incl_encode_count={} avg_ms={:.3f} filled={}", count,
                         count ? m_processNs.load() / 1.0e6 / static_cast<double>(count) : 0.0,
                         video.filledFrames.load());
            const auto reportLock = [](std::string_view name, const VideoLockProfile& profile) {
                if (profile.count != 0) {
                    logging::log(logging::Level::Info, "profile.session",
                                 "video lock={} count={} wait_avg_ms={:.3f} wait_max_ms={:.3f}",
                                 name, profile.count, profile.totalNs / 1.0e6 / static_cast<double>(profile.count),
                                 profile.maxNs / 1.0e6);
                }
            };
            reportLock("before-process", m_videoPrecheckLockProfile);
            reportLock("encode-entry", m_videoEncodeLockProfile);
        }
    }
    if (m_diagnosticsSubmitted || !hasError()) return;
    // 在 stop / teardown 上格式化，避开采集线程与流水线锁；应急队列不依赖普通日志等级。
    try {
        // 失败时间、步骤名与 summary 必须在同一把锁下取同一份快照，否则读方要么
        // 看到别的线程写入中的非原子字段，要么拿到与其他字段不同时刻的值。
        port::HydrocapSessionFailureSummary failure;
        const char* failedOperation = "";
        std::int64_t failureUnixMs = 0;
        std::int64_t failureNs = 0;
        {
            std::lock_guard lock(m_errorMutex);
            failure = m_failures;
            failedOperation = m_failedOperation;
            failureUnixMs = m_failureUnixMs;
            failureNs = m_failureNs.load(std::memory_order_relaxed);
        }
        std::string text = fmt::format(
            "session failure unix_ms={} operation={} state={} video_packets={} dropped={} reports={}\n"
            "first={}: {:.4096}\nlast={}: {:.4096}\ncounts:",
            failureUnixMs, failedOperation, port::toString(failure.stateAtFailure),
            failure.videoPacketsAtFailure, failure.droppedFramesAtFailure, failure.count,
            toString(failure.first.code()), failure.first.message(), toString(failure.last.code()),
            failure.last.message());
        for (std::size_t i = 0; i < failure.byCode.size(); ++i) {
            if (failure.byCode[i] != 0) {
                text += fmt::format(" {}={}", toString(static_cast<HydrocapErrorCode>(i)), failure.byCode[i]);
            }
        }
        if (failure.uncategorizedCodeReports != 0) {
            text += fmt::format(" uncategorized={}", failure.uncategorizedCodeReports);
        }
        m_videoHistory.appendTo(text, "video", failureNs);
        m_audioHistory.appendTo(text, "audio", failureNs);
        logging::submitSnapshot(std::move(text));
    } catch (...) {
        logging::write(logging::Level::Error, "session", "cannot format failure snapshot");
    }
    // 已确认有错误并走完提交尝试（成功或异常都算尝试过）；之后重复 stop/teardown 不再提交。
    m_diagnosticsSubmitted = true;
}

port::HydrocapSessionResult HydrocapRecordingSession::buildResult() const
{
    port::HydrocapSessionResult result;
    result.outputPath = m_outputPath;
    result.frameCount =
        static_cast<std::uint64_t>(m_videoPacketCount.load(std::memory_order_relaxed));
    result.bytes = fileSize(m_outputPath);
    result.recovered = false;

    // 与 stats().elapsed 用同一个函数：两个读数说的是同一段内容，就不该差一格。
    // 容器里的时长由 libavformat 按写入的包自行算出（封装器只填 avPacket 的 pts/duration），
    // 我们这只是回报值，两边一致才不会出现"JSON 说 10.00 s、播放器显示 10.03 s"。
    result.duration = media::HydrocapMediaTime{timelineEndNs()};
    return result;
}

std::int64_t HydrocapRecordingSession::timelineEndNs() const noexcept
{
    std::int64_t endNs = 0;
    for (std::size_t index = 0; index < m_streamExtents.size(); ++index) {
        const auto& extent = m_streamExtents[index];
        // acquire 与 noteStreamExtent 里 seen 的 release 配对：读到 true 就意味着
        // lastPtsNs / lastDurationNs 已经是至少一个包写完之后的值，不会是初值。
        if (!extent.seen.load(std::memory_order_acquire)) {
            continue; // 这条流没有包：不能拿"区间补足"给它凭空造出时长。
        }
        const auto lastPts = extent.lastPtsNs.load(std::memory_order_relaxed);
        const auto lastDuration = extent.lastDurationNs.load(std::memory_order_relaxed);
        // 尾包没有时长时（部分编码器不填）用这一路的一格补：否则产物时长会比画面短一格。
        const auto tail = lastDuration > 0
            ? lastDuration
            : fallbackDurationNs(static_cast<media::HydrocapMediaKind>(index));
        endNs = std::max(endNs, lastPts + tail);
    }
    return endNs;
}

HydrocapResult<port::HydrocapSessionResult> HydrocapRecordingSession::finishWithError()
{
    HydrocapStatus error = firstError();
    teardown();
    if (error.ok()) {
        error = HydrocapStatus{HydrocapErrorCode::Internal, "session failed without a recorded error"};
    }
    return error;
}

void HydrocapRecordingSession::teardown() noexcept
{
    m_pipelinePrepared = false;
    // 与 stop() 同序：先停源再关闸门。这里返回值本来就丢弃（会话已经在失败路径上），
    // 但顺序不跟着改的话，采集线程在收尾窗口里交来的那一帧会被拒绝并记进源的
    // lastError()，给"失败原因"多留一条误导性的记录。
    (void)stopSources();
    if (m_audioSource != nullptr) {
        m_audioSource->setWarningCallback({});
    }
    for (auto& extra : m_extraAudioSources) {
        if (extra != nullptr) {
            extra->setWarningCallback({});
        }
    }
    m_acceptingFrames.store(false, std::memory_order_release);

    // 两个编码器各自在自己的锁里关闭：与 stop() 里的 flush 同一条规矩。
    for (const auto kind : {media::HydrocapMediaKind::Video, media::HydrocapMediaKind::Audio}) {
        std::lock_guard lock(pipelineMutexFor(kind));
        port::IHydrocapEncoder* encoder = kind == media::HydrocapMediaKind::Video
            ? static_cast<port::IHydrocapEncoder*>(m_encoder.get())
            : static_cast<port::IHydrocapEncoder*>(m_audioEncoder.get());
        if (encoder != nullptr && encoder->isOpen()) {
            encoder->close();
        }
    }

    // 同上：sink 对象留到析构，避免"已停的源"与"已销毁的 sink"之间出现窗口期。
    if (m_writer != nullptr && m_writer->running()) {
        // 半成品通常既不能播也不能续写，删掉免得让人误以为录成功了。`.part` 是例外：
        // 工作封装器带 keepOnAbort，MKV 缺尾部索引也能播到最后一个簇，所以那里已经录到
        // 的东西会被留下（D2），删掉才等于把一次失败的收尾变成数据丢失。
        m_writer->abort();
    } else if (m_muxer != nullptr) {
        // 写盘线程已经退出的两条路：start 阶段就失败（线程还没起），或 finalize 失败。
        // 前者没有人写过头，后者线程已退出——此刻没有别的线程碰封装器，主调线程直接
        // 放弃是对的，否则 finalize 失败留下的半成品会一直躺在磁盘上。
        m_muxer->abort();
    }

    finishDiagnostics();
    // 对象本身也留到析构：调用方在 stop() 失败后往往还要查"到底哪一步坏了"，
    // 这时把封装器/编码器提前释放，能查到的只有野指针。
}

} // namespace hydrocap::session
