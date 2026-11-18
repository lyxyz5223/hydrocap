#include "session/wpsrecrecordingsession.h"

#include "session/wpsrecoutputpath.h"
#include "wpsrec/media/wpsrecencodedpacket.h"
#include "wpsrec/media/wpsrecvideoframe.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

namespace wpsrec::session {
namespace {

/**
 * @brief 给失败状态补一句"在哪一步失败的"。
 * @param[in] status  失败状态。
 * @param[in] context 上下文说明。
 * @return 追加了上下文的状态。
 * @note 错误码不参与拼装：这里只让日志能看出停在哪一步，分支判断仍旧只看 code()。
 */
WpsRecStatus withContext(WpsRecStatus status, std::string_view context)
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
WpsRecStatus callbackReentryStatus()
{
    return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "called from a session callback"};
}

} // namespace

/**
 * @brief 采集线程进来的唯一入口。
 */
class WpsRecRecordingSession::FrameSink final : public port::IWpsRecVideoFrameSink {
public:
    /**
     * @brief 绑定会话。
     * @param[in] session 所属会话，生命周期必须长于本对象。
     */
    explicit FrameSink(WpsRecRecordingSession& session) noexcept
        : m_session(session)
    {
    }

    /**
     * @brief 把帧交给会话编码。
     * @param[in] frame 采集线程给的帧。
     * @return 会话的状态。
     */
    WpsRecStatus onVideoFrame(const media::WpsRecVideoFrame& frame) override
    {
        return m_session.acceptFrame(frame);
    }

private:
    WpsRecRecordingSession& m_session; /**< 所属会话。 */
};

/**
 * @brief 编码器出来的唯一入口。
 */
class WpsRecRecordingSession::PacketSink final : public port::IWpsRecPacketSink {
public:
    /**
     * @brief 绑定会话。
     * @param[in] session 所属会话，生命周期必须长于本对象。
     */
    explicit PacketSink(WpsRecRecordingSession& session) noexcept
        : m_session(session)
    {
    }

    /**
     * @brief 把包写进封装器。
     * @param[in] packet 编码器交出的包。
     * @return 封装器的状态。
     */
    WpsRecStatus onPacket(const media::WpsRecEncodedPacket& packet) override
    {
        return m_session.routePacket(packet);
    }

private:
    WpsRecRecordingSession& m_session; /**< 所属会话。 */
};

WpsRecRecordingSession::WpsRecRecordingSession(port::IWpsRecSourceFactory& sources,
                                               port::IWpsRecEncoderFactory& encoders,
                                               port::IWpsRecMuxerFactory& muxers,
                                               config::WpsRecRecordingConfig config)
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

WpsRecRecordingSession::~WpsRecRecordingSession()
{
    bool completed = false;
    {
        std::lock_guard lock(m_stateMutex);
        completed = m_state == port::WpsRecSessionState::Completed;
    }
    if (!completed) {
        teardown();
    }
}

void WpsRecRecordingSession::attach(port::IWpsRecSessionObserver* observer)
{
    std::lock_guard lock(m_stateMutex);
    m_observer = observer;
}

WpsRecStatus WpsRecRecordingSession::start()
{
    // 检查必须放在加锁之前：加锁之后再检查就已经死在那把锁上了。
    if (g_callbackOwner == static_cast<const void*>(this)) {
        return callbackReentryStatus();
    }
    // 四个生命周期方法共用一把锁，锁的是整个函数体：状态与随后的动作必须是一个整体，
    // 否则"读完状态、还没做完动作"的窗口里另一个线程可以把会话收尾掉。
    std::lock_guard lifecycle(m_lifecycleMutex);
    {
        std::lock_guard lock(m_stateMutex);
        switch (m_state) {
        case port::WpsRecSessionState::Preparing:
        case port::WpsRecSessionState::Recording:
        case port::WpsRecSessionState::Paused:
            return WpsRecStatus{WpsRecErrorCode::AlreadyExists, "session already started"};
        case port::WpsRecSessionState::Idle: m_state = port::WpsRecSessionState::Preparing; break;
        default:
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition,
                                "session already finished; create a new one"};
        }
    }
    notifyState(port::WpsRecSessionState::Preparing);

    const WpsRecStatus assembled = openPipeline();
    if (!assembled.ok()) {
        recordError(assembled);
        teardown();
        return assembled;
    }

    transition(port::WpsRecSessionState::Recording);
    return WpsRecStatus{};
}

WpsRecStatus WpsRecRecordingSession::openPipeline()
{
    // 每次 start 都从"一条流都没登记"开始：上一次失败重来时残留的索引，
    // 会让包写进这一次容器里并不存在的轨。
    m_streamSlots = {};

    std::string reason;
    if (!config::validate(m_config, &reason)) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument, reason};
    }
    if (m_config.audio.enabled) {
        // 明确拒绝而不是"悄悄只录画面"：用户要的是带声音的录像，产出无声文件比报错更糟。
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            "audio track is not implemented yet (S5); set audio.enabled=false"};
    }

    std::error_code error;
    std::filesystem::create_directories(m_config.output.directory, error);
    if (error) {
        return WpsRecStatus{WpsRecErrorCode::IoError,
                            "cannot create output directory: " + error.message()};
    }

    // 路径解析失败必须在这里停住：继续往下走就意味着拿一个"可能已经存在"的路径去
    // open()，而那会直接盖掉用户上一段录制。宁可不录。
    auto resolved = resolveOutputPath(m_config.output, std::chrono::system_clock::now());
    if (!resolved.ok()) {
        return withContext(resolved.status(), "while resolving the output path");
    }
    m_outputPath = std::move(resolved).value();

    port::WpsRecMuxerConfig muxerConfig;
    muxerConfig.path = m_outputPath;
    muxerConfig.container = m_config.output.container;
    muxerConfig.fastStart = m_config.output.fastStart;
    muxerConfig.fragmented = false;

    auto muxer = m_muxers.createMuxer(muxerConfig);
    if (!muxer.ok()) {
        return withContext(muxer.status(), "while creating the muxer");
    }
    m_muxer = std::move(muxer).value();

    WpsRecStatus status = m_muxer->open(muxerConfig);
    if (!status.ok()) {
        return withContext(status, "while opening the output file");
    }

    auto source = m_sources.createVideoSource(m_config.video);
    if (!source.ok()) {
        return withContext(source.status(), "while creating the video source");
    }
    m_source = std::move(source).value();

    // 编码器必须按采集源**实际**协商出的格式打开，而不是配置里的期望格式：
    // 两者不一致时（区域裁剪、DPI 缩放、设备默认值）按配置开会得到花屏或直接失败。
    const media::WpsRecVideoFormat format = m_source->format();
    if (!format.valid()) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument,
                           "video source reported an invalid frame format"};
    }
    m_intervalNs.store(media::frameInterval(format.frameRate).count(), std::memory_order_relaxed);

    auto encoder = m_encoders.createVideoEncoder(std::string_view{});
    if (!encoder.ok()) {
        return withContext(encoder.status(), "while creating the video encoder");
    }
    m_encoder = std::move(encoder).value();

    status = m_encoder->open(format, m_config.video.encoder);
    if (!status.ok()) {
        return withContext(status, "while opening the video encoder");
    }

    auto stream = m_muxer->addStream(m_encoder->parameters());
    if (!stream.ok()) {
        return withContext(stream.status(), "while adding the video stream");
    }
    m_streamSlots[static_cast<std::size_t>(media::WpsRecMediaKind::Video)].index = stream.value();

    status = m_muxer->writeHeader();
    if (!status.ok()) {
        return withContext(status, "while writing the container header");
    }

    m_packetSink = std::make_unique<PacketSink>(*this);
    m_frameSink = std::make_unique<FrameSink>(*this);

    // 先开门再启动源：采集线程的第一帧可能立刻就回来，此时流水线必须已经就绪。
    m_acceptingFrames.store(true, std::memory_order_release);
    status = m_source->start(*m_frameSink);
    if (!status.ok()) {
        m_acceptingFrames.store(false, std::memory_order_release);
        return withContext(status, "while starting the video source");
    }
    return WpsRecStatus{};
}

WpsRecStatus WpsRecRecordingSession::pause()
{
    if (g_callbackOwner == static_cast<const void*>(this)) {
        return callbackReentryStatus();
    }
    std::lock_guard lifecycle(m_lifecycleMutex);
    {
        std::lock_guard lock(m_stateMutex);
        if (m_state != port::WpsRecSessionState::Recording) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition,
                                "pause() requires the recording state"};
        }
        m_state = port::WpsRecSessionState::Paused;
    }
    notifyState(port::WpsRecSessionState::Paused);

    // 暂停**不 flush**：flush 会结束这次编码会话（延迟编码器收到 EOS 后回不去），
    // 那样 resume 就只能新建编码器 + 新建分段。暂停要做的只是"别再来帧"。
    m_acceptingFrames.store(false, std::memory_order_release);
    if (m_source != nullptr) {
        // 上下文要加在返回给调用方的那个状态上，不只是加在日志里：
        // 否则 recordError 记的是"哪一步"，调用方拿到的却是一句光秃秃的原因。
        const WpsRecStatus stopped = withContext(m_source->stop(), "while pausing the video source");
        if (!stopped.ok()) {
            recordError(stopped);
            return stopped;
        }
    }

    // 恢复时采集源的 pts 会从 0 重新开始（pacer 重新对齐），会话负责把时间轴接上。
    m_needsRebase.store(true, std::memory_order_release);
    return WpsRecStatus{};
}

WpsRecStatus WpsRecRecordingSession::resume()
{
    if (g_callbackOwner == static_cast<const void*>(this)) {
        return callbackReentryStatus();
    }
    std::lock_guard lifecycle(m_lifecycleMutex);
    {
        std::lock_guard lock(m_stateMutex);
        if (m_state != port::WpsRecSessionState::Paused) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition,
                                "resume() requires the paused state"};
        }
        m_state = port::WpsRecSessionState::Recording;
    }
    notifyState(port::WpsRecSessionState::Recording);

    if (m_source == nullptr || m_frameSink == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::Internal, "no video source to resume"};
    }

    m_acceptingFrames.store(true, std::memory_order_release);
    const WpsRecStatus started = withContext(m_source->start(*m_frameSink), "while resuming the video source");
    if (!started.ok()) {
        m_acceptingFrames.store(false, std::memory_order_release);
        recordError(started);
        return started;
    }
    return WpsRecStatus{};
}

WpsRecResult<port::WpsRecSessionResult> WpsRecRecordingSession::stop()
{
    if (g_callbackOwner == static_cast<const void*>(this)) {
        return callbackReentryStatus();
    }
    std::lock_guard lifecycle(m_lifecycleMutex);
    bool alreadyFailed = false;
    {
        std::lock_guard lock(m_stateMutex);
        switch (m_state) {
        case port::WpsRecSessionState::Recording:
        case port::WpsRecSessionState::Paused: m_state = port::WpsRecSessionState::Finalizing; break;
        case port::WpsRecSessionState::Failed:
            // 录制期间已经出过错。这里不"复活"会话，只做清理并把首个错误交回去，
            // 否则调用方拿到的是一句"状态不对"，真正的原因被吞掉。
            alreadyFailed = true;
            break;
        default:
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition,
                                "stop() requires an active session"};
        }
    }

    if (alreadyFailed) {
        teardown();
        // 失败态下 stop() 的职责只有一个：清理 + 交回原因。
        // 万一"状态是 Failed 但没有错误"（理论上不可能），给一个 Internal，
        // 而不是构造出"失败但状态是 Ok"的畸形结果。
        WpsRecStatus error = firstError();
        if (error.ok()) {
            error = WpsRecStatus{WpsRecErrorCode::Internal, "session failed without a recorded error"};
        }
        return error;
    }

    notifyState(port::WpsRecSessionState::Finalizing);

    // ① 停采集。这一句返回之后采集线程已经退出，不会再有帧进来——
    //    这正是"flush 之后不再喂帧"的第一道保险。
    m_acceptingFrames.store(false, std::memory_order_release);
    if (m_source != nullptr) {
        const WpsRecStatus stopped = m_source->stop();
        if (!stopped.ok()) {
            recordError(withContext(stopped, "while stopping the video source"));
        }
    }

    // 采集线程可能刚刚因为写盘失败退出：先看一眼，失败就不再 flush/finalize。
    if (hasError()) {
        return finishWithError();
    }

    // ② flush。放在 pipeline 锁内，保证此刻没有在途的 encode；
    //    锁外再记录错误，避免在持锁时回调观察者。
    WpsRecStatus flushed;
    {
        std::lock_guard lock(m_pipelineMutex);
        if (m_encoder != nullptr && m_encoder->isOpen() && !m_encoder->isDrained()) {
            // 编码器还开着却没有出口，说明装配顺序被破坏了（正常路径里 packetSink 与
            // encoder 一起建）。宁可报错，也不要跳过 flush 把延迟帧静默丢掉。
            if (m_packetSink == nullptr) {
                flushed = WpsRecStatus{WpsRecErrorCode::Internal,
                                       "encoder is open but the packet sink is missing"};
            } else {
                flushed = m_encoder->flush(*m_packetSink);
            }
        }
        if (m_encoder != nullptr) {
            m_encoder->close();
        }
    }
    if (!flushed.ok()) {
        recordError(withContext(flushed, "while flushing the encoder"));
        return finishWithError();
    }
    if (hasError()) {
        return finishWithError();
    }

    // ③ 写 trailer。成功之后文件就是成品，不再回头修改。
    if (m_muxer != nullptr) {
        const WpsRecStatus finalized = m_muxer->finalize();
        if (!finalized.ok()) {
            recordError(withContext(finalized, "while writing the container trailer"));
            return finishWithError();
        }
    }

    const port::WpsRecSessionResult result = buildResult();

    // 这里一个成员都不销毁。三个对象此刻都是惰性状态（源已停、编码器已 close、
    // 封装器已 finalize），留着它们的唯一作用是让"录制结束后还能查产物/查统计"成立；
    // 真正的释放交给析构。曾经在这里 reset 过，结果测试拿到的是野指针读出的随机值——
    // 那不是测试的问题，是"对象在调用方还想看它的时候就消失"本身不合理。

    transition(port::WpsRecSessionState::Completed);

    port::IWpsRecSessionObserver* observer = nullptr;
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

port::WpsRecSessionState WpsRecRecordingSession::state() const noexcept
{
    std::lock_guard lock(m_stateMutex);
    return m_state;
}

port::WpsRecSessionStats WpsRecRecordingSession::stats() const noexcept
{
    port::WpsRecSessionStats stats;
    const auto packets = m_videoPacketCount.load(std::memory_order_relaxed);
    const auto bytes = m_payloadBytes.load(std::memory_order_relaxed);
    const auto interval = m_intervalNs.load(std::memory_order_relaxed);

    // elapsed 是"已经录到哪儿"的终点的，不是最后一帧的起点：3 帧 @30fps 的 pts 是
    // 0/33/67 ms，画面实际覆盖到 100 ms。终点取各流最大值，所以也是单调的——
    // "最后一个写进去的包"不具备这个性质：音视频交错时后到的包可能更早，读数会倒退。
    const std::int64_t elapsedNs = timelineEndNs();
    const auto videoNs = m_streamExtents[static_cast<std::size_t>(media::WpsRecMediaKind::Video)]
                             .lastPtsNs.load(std::memory_order_relaxed);

    stats.elapsed = media::WpsRecMediaTime{elapsedNs};
    stats.bytesWritten = bytes;
    stats.droppedFrames = m_droppedFrames.load(std::memory_order_relaxed);

    // 分母用时间轴而不是墙钟：暂停区间本来就不该算进录制时长，
    // 用墙钟会让 fps 在暂停后突然掉一半。
    //
    // 两个派生量用不同的分母，因为分子不同：
    //   fps 的分子只数视频包，分母就必须是**视频自己的**时间，并且要把最后一帧自己占的
    //       那一格算进去——3 帧 @30fps 除以 67 ms 会得到 45 fps，实际是 30。
    //   bitrateKbps 的分子是整份文件的字节数（含音频），分母就该是整份素材的时长。
    const double videoSeconds =
        static_cast<double>(videoNs + interval) / 1'000'000'000.0;
    if (videoSeconds > 0.0) {
        stats.fps = static_cast<double>(packets) / videoSeconds;
    }
    const double seconds = static_cast<double>(elapsedNs) / 1'000'000'000.0;
    if (seconds > 0.0) {
        stats.bitrateKbps = static_cast<double>(bytes) * 8.0 / 1000.0 / seconds;
    }
    return stats;
}

WpsRecStatus WpsRecRecordingSession::acceptFrame(const media::WpsRecVideoFrame& frame)
{
    // 两个判据：
    //   m_acceptingFrames     —— 挡住 stop()/pause() 已经开始之后仍在路上的帧；
    //   isOpen() && !isDrained() —— 接口层的"还能不能继续 encode"。
    // 第二个判据在当前收尾顺序下是冗余的（flush 紧接着 close，两者同一把锁，中间没有
    // 可观测窗口），但它不是废代码：判据来自接口，而不是"我记得刚才 close 过了"。
    // 一旦 S6 把 flush 与 close 拆开（分段收尾要留着编码器读参数集），它就成了唯一防线。
    // 变异验证的结果也说明这点：删掉 isDrained() 判据，全部用例仍绿——所以别把它当测试
    // 覆盖过的分支，它防的是将来的改动。
    if (!m_acceptingFrames.load(std::memory_order_acquire)) {
        m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition,
                            "session is not accepting frames"};
    }

    WpsRecStatus status;
    {
        std::lock_guard lock(m_pipelineMutex);
        if (m_encoder == nullptr || !m_encoder->isOpen() || m_encoder->isDrained()) {
            m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition,
                                "encoder session already closed"};
        }
        if (m_packetSink == nullptr) {
            return WpsRecStatus{WpsRecErrorCode::Internal, "packet sink is not ready"};
        }

        const media::WpsRecVideoFrame adjusted = rebaseIfNeeded(frame);
        // 接续基准记的是"编码器已经拿到的最后一帧"，所以用 rebase 之后的 pts。
        // 用输出包的 pts 只有当编码器逐帧出包时才等价（h264_mf 基线档成立）；
        // 换成带重排或 lookahead 的编码器，包会晚于帧，基准就跟不上了。
        m_lastInputPtsNs.store(adjusted.pts().count(), std::memory_order_relaxed);
        m_inputFrameCount.fetch_add(1, std::memory_order_relaxed);
        status = m_encoder->encode(adjusted, *m_packetSink);
    }

    if (!status.ok()) {
        recordError(status);
    }
    return status;
}

WpsRecStatus WpsRecRecordingSession::routePacket(const media::WpsRecEncodedPacket& packet)
{
    // 本函数只在 encode()/flush() 内部被调用，那两条路径已经持有 m_pipelineMutex，
    // 所以这里不能再加锁（同一线程重复加非递归锁会自锁）。
    if (m_muxer == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "muxer is not open"};
    }

    // 编码器填的是它**自己的局部编号**，与封装器分配的全局索引无关：单轨时两者恰好
    // 相同，纯属巧合；两路一起来时音频也是从 0 开始。索引既然由封装器分配，就该由会话
    // 按 kind 查表改写，而不是要求每台编码器都知道全局编号。
    const int streamIndex = streamIndexFor(packet.kind());
    if (streamIndex < 0) {
        // 这是装配错误，不是调用方的错：包从会话自己开的编码器里出来，却没有对应的轨。
        // 宁可整场失败，也不能把包塞进别的轨——封装器只校验索引在不在范围内，
        // "这个包进错了轨"它发现不了，等用户拿到一个放不出声音的 mp4 就太晚了。
        return WpsRecStatus{WpsRecErrorCode::Internal,
                            "no muxer stream is registered for media kind " +
                                std::string(media::toString(packet.kind()))};
    }

    std::optional<media::WpsRecEncodedPacket> rewritten;
    if (packet.streamIndex() != streamIndex) {
        rewritten.emplace(packet.kind(), streamIndex, packet.buffer(), packet.size(),
                          packet.pts(), packet.dts(), packet.duration(), packet.keyframe());
    }
    const media::WpsRecEncodedPacket& outgoing = rewritten ? *rewritten : packet;

    const WpsRecStatus status = m_muxer->writePacket(outgoing);
    if (!status.ok()) {
        return status; // 由 encode()/flush() 的调用方记录，避免在锁内回调观察者
    }

    // 只数视频包：frameCount（"视频帧数"）和 fps（"实际采集帧率"）都按视频定义，
    // 音频包若也加进来，S5 之后两个值会同时偏大——这是接口承诺与实现打架，不是显示问题。
    if (outgoing.kind() == media::WpsRecMediaKind::Video) {
        m_videoPacketCount.fetch_add(1, std::memory_order_relaxed);
    }
    m_payloadBytes.fetch_add(static_cast<std::uint64_t>(outgoing.size()), std::memory_order_relaxed);
    noteStreamExtent(outgoing);
    return WpsRecStatus{};
}

int WpsRecRecordingSession::streamIndexFor(media::WpsRecMediaKind kind) const noexcept
{
    const auto slot = static_cast<std::size_t>(kind);
    if (slot >= m_streamSlots.size()) {
        // 枚举底层是 int，负值转成 size_t 会变成天文数字，这个判据一并挡住。
        return -1;
    }
    return m_streamSlots[slot].index;
}

#ifdef WPSREC_TEST_HOOKS
void WpsRecRecordingSession::registerStreamForTest(media::WpsRecMediaKind kind, int index)
{
    // 加锁而不是直接赋：真采集线程可能正在 routePacket 里查这张表。
    std::lock_guard lock(m_pipelineMutex);
    const auto slot = static_cast<std::size_t>(kind);
    if (slot < m_streamSlots.size()) {
        m_streamSlots[slot].index = index;
    }
}
#endif

void WpsRecRecordingSession::noteStreamExtent(const media::WpsRecEncodedPacket& packet) noexcept
{
    const std::size_t index = static_cast<std::size_t>(packet.kind());
    if (index >= m_streamExtents.size()) {
        // 编码器交上来一个不存在的 kind：账记不了，但也不该越界。封装器那边会拒它。
        return;
    }

    auto& extent = m_streamExtents[index];
    const std::int64_t pts = packet.pts().count();

    // 取最大值而不是覆盖。这条路径由 m_pipelineMutex 串成单写者，load+store 本可以；
    // 但 stats() 在别的线程随时读，S5 若把写盘挪进独立线程，load+store 会丢更新，
    // 而丢的正好是"最新进度"——所以用 CAS 把它写成与线程数无关的形式。
    std::int64_t seen = extent.lastPtsNs.load(std::memory_order_relaxed);
    while (pts > seen &&
           !extent.lastPtsNs.compare_exchange_weak(seen, pts, std::memory_order_relaxed)) {
    }

    // 时长只跟着"最大 pts 那个包"走：它是这条流的尾巴，别处的时长没有意义。
    // 循环结束时 seen 是最终值——CAS 成功即刚写进去的 pts，失败则是别人写的更大值。
    if (pts >= seen) {
        extent.lastDurationNs.store(packet.duration().count(), std::memory_order_relaxed);
    }
    extent.seen.store(true, std::memory_order_relaxed);
}

media::WpsRecVideoFrame WpsRecRecordingSession::rebaseIfNeeded(const media::WpsRecVideoFrame& frame)
{
    if (m_needsRebase.exchange(false, std::memory_order_acq_rel)) {
        // 暂停期间采集源重新对齐了零点，恢复后的第一帧 pts 会回到 0 附近。
        // 目标位置是"上一个**输入帧**之后一格"，用这一帧的真实 pts 反算偏移，
        // 避免多算一段空档。
        //
        // 基准必须是输入帧而不是输出包：编码器若有延迟（B 帧、lookahead、硬件 MFT），
        // 最后一帧交给编码器了但包还没出来，按包的 pts 接会落到那帧之前，
        // 编码器就收到非单调输入——表现是恢复后画面卡一下或时间戳告警。
        // 但**一帧都没进过编码器**时（暂停后立刻恢复），时间轴还是空白的：
        // 首帧该落在 0，而不是"上一帧(0) + 一格"——那样整段录制会平白多出 33 ms。
        const std::int64_t lastInputPts = m_lastInputPtsNs.load(std::memory_order_relaxed);
        const media::WpsRecMediaTime target =
            m_inputFrameCount.load(std::memory_order_relaxed) == 0
                ? media::WpsRecMediaTime{0}
                : media::WpsRecMediaTime{lastInputPts} + media::WpsRecMediaTime{m_intervalNs.load()};
        m_ptsOffsetNs.store((target - frame.pts()).count(), std::memory_order_release);
    }

    const std::int64_t offset = m_ptsOffsetNs.load(std::memory_order_acquire);
    if (offset == 0) {
        return frame;
    }

    std::array<media::WpsRecPlaneView, media::g_maxVideoPlanes> planes{};
    const auto views = frame.planes();
    // 构造函数不校验 planeCount（只有 valid() 校验），所以这里不能直接 std::copy：
    // 一个违规构造的帧（planeCount > g_maxVideoPlanes）会把 planes 写越界。
    // 截断之后 planeCount 与内容仍然自洽；下游 encode() 会按格式再拒一次。
    const std::size_t count = std::min(views.size(), planes.size());
    std::copy_n(views.begin(), count, planes.begin());
    return media::WpsRecVideoFrame(frame.format(),
                                   frame.pts() + media::WpsRecMediaTime{offset},
                                   frame.buffer(),
                                   planes,
                                   count,
                                   frame.duration());
}

void WpsRecRecordingSession::recordError(const WpsRecStatus& status)
{
    if (status.ok()) {
        return;
    }

    bool first = false;
    {
        std::lock_guard lock(m_errorMutex);
        if (!m_hasError) {
            m_error = status;
            m_hasError = true;
            first = true;
        }
    }
    if (!first) {
        return; // 只上报首个错误，后续的都只是它的余波
    }

    m_acceptingFrames.store(false, std::memory_order_release);

    port::IWpsRecSessionObserver* observer = nullptr;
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

    transition(port::WpsRecSessionState::Failed);
}

void WpsRecRecordingSession::transition(port::WpsRecSessionState next)
{
    {
        std::lock_guard lock(m_stateMutex);
        if (m_state == next) {
            return;
        }
        m_state = next;
    }
    notifyState(next);
}

void WpsRecRecordingSession::notifyState(port::WpsRecSessionState state)
{
    port::IWpsRecSessionObserver* observer = nullptr;
    {
        std::lock_guard lock(m_stateMutex);
        observer = m_observer;
    }
    if (observer != nullptr) {
        const CallbackScope scope{this};
        // 状态已经写进 m_state 了，通知只是"告知"；通知失败不能反过来撤销状态，
        // 更不能让异常从 start()/pause()/resume()/stop() 穿给调用方。
        runCallback(m_observerThrew, [&] { observer->onStateChanged(state); });
    }
}

WpsRecStatus WpsRecRecordingSession::firstError() const
{
    std::lock_guard lock(m_errorMutex);
    return m_hasError ? m_error : WpsRecStatus{};
}

bool WpsRecRecordingSession::hasError() const
{
    std::lock_guard lock(m_errorMutex);
    return m_hasError;
}

port::WpsRecSessionResult WpsRecRecordingSession::buildResult() const
{
    port::WpsRecSessionResult result;
    result.outputPath = m_outputPath;
    result.frameCount =
        static_cast<std::uint64_t>(m_videoPacketCount.load(std::memory_order_relaxed));
    result.bytes = fileSize(m_outputPath);
    result.recovered = false;

    // 与 stats().elapsed 用同一个函数：两个读数说的是同一段内容，就不该差一格。
    // 容器里的时长由 libavformat 按写入的包自行算出（封装器只填 avPacket 的 pts/duration），
    // 我们这只是回报值，两边一致才不会出现"JSON 说 10.00 s、播放器显示 10.03 s"。
    result.duration = media::WpsRecMediaTime{timelineEndNs()};
    return result;
}

std::int64_t WpsRecRecordingSession::timelineEndNs() const noexcept
{
    const auto interval = m_intervalNs.load(std::memory_order_relaxed);
    std::int64_t endNs = 0;
    for (const auto& extent : m_streamExtents) {
        if (!extent.seen.load(std::memory_order_relaxed)) {
            continue; // 这条流没有包：不能拿"区间补足"给它凭空造出时长。
        }
        const auto lastPts = extent.lastPtsNs.load(std::memory_order_relaxed);
        const auto lastDuration = extent.lastDurationNs.load(std::memory_order_relaxed);
        // 尾包没有时长时（部分编码器不填）用帧间隔补：否则产物时长会比画面短一格。
        const auto tail = lastDuration > 0 ? lastDuration : interval;
        endNs = std::max(endNs, lastPts + tail);
    }
    return endNs;
}

WpsRecResult<port::WpsRecSessionResult> WpsRecRecordingSession::finishWithError()
{
    WpsRecStatus error = firstError();
    teardown();
    if (error.ok()) {
        error = WpsRecStatus{WpsRecErrorCode::Internal, "session failed without a recorded error"};
    }
    return error;
}

void WpsRecRecordingSession::teardown() noexcept
{
    m_acceptingFrames.store(false, std::memory_order_release);

    if (m_source != nullptr && m_source->running()) {
        (void)m_source->stop();
    }
    {
        std::lock_guard lock(m_pipelineMutex);
        if (m_encoder != nullptr && m_encoder->isOpen()) {
            m_encoder->close();
        }
    }

    // 同上：sink 对象留到析构，避免"已停的源"与"已销毁的 sink"之间出现窗口期。
    if (m_muxer != nullptr) {
        // 半成品（没写 moov 的 mp4）既不能播也不能续写，留着只会让人误以为录成功了。
        m_muxer->abort();
    }

    // 对象本身也留到析构：调用方在 stop() 失败后往往还要查"到底哪一步坏了"，
    // 这时把封装器/编码器提前释放，能查到的只有野指针。
}

} // namespace wpsrec::session
