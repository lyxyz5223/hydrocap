#pragma once

/**
 * @file hydrocaprecordingsession.h
 * @brief 会话编排：把采集源、编码器、封装器按固定顺序串起来，对外只暴露 IHydrocapRecordingSession。
 *
 * 这一层是本工程唯一"知道全部顺序"的地方：
 *   Preparing：建目录 → 开封装器 →（视频源/编码器/addStream）→（音频源/编码器/addStream）
 *              → writeHeader → 起写盘线程 → 先起音频源（预热等首块）再起视频源
 *   Recording：源推帧 → 各自线程上编码 → 交写盘线程落盘
 *   Finalizing：停两路采集 → flush 两个编码器 → close → （写盘线程上）finalize
 *
 * 媒体链路只依赖 hydrocap::api：不认识 Win32、不认识 FFmpeg，因此可以用三个假工厂在没有屏幕、
 * 没有编码器的机器上跑完整的会话行为测试。
 *
 * 时间轴：**音频是主时钟**。先起音频、再起视频，视频 pts 按"视频起点 - 音频首块内容起点"
 * 后移（`m_rebase[Video].offsetNs`）——首块内容覆盖 [到达 - 一块, 到达]，所以量级是一块，
 * 与设备打开延迟无关。视频自己的预热由采集源记进 pts，这里不重复加。
 * 两种情况下视频偏移保持 0、由视频当主时钟：没有音频轨，以及预热超时都没等到音频首块
 * （此时视频先录；音频之后才来的首块由 `acceptAudioFrame` 按到达时刻整体后移，
 * 不会把几秒后的声音写到文件开头）。
 */

#include "hydrocap/config/hydrocaprecordingconfig.h"
#include "hydrocap/core/hydrocapresult.h"
#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocaptimebase.h"
#include "hydrocap/port/ihydrocapfactories.h"
#include "hydrocap/port/ihydrocapframesink.h"
#include "hydrocap/port/ihydrocapmediaprocessor.h"
#include "hydrocap/port/ihydrocapsession.h"

#include "hydrocap/media/hydrocapmediakind.h"
#include "session/hydrocapflighthistory.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <vector>

namespace hydrocap::session {

/**
 * @brief 从固定样本数组中计算 P95 延迟（纳秒，不进行堆分配）。
 * @param[in] samples 样本指针。
 * @param[in] count   样本个数。
 * @return P95 耗时（纳秒）；无样本时返回 0。
 */
[[nodiscard]] std::int64_t computeLatencyP95Ns(const std::int64_t* samples,
                                               std::size_t count) noexcept;

/** @brief 独占封装器的写盘线程（定义在 hydrocappacketwriter.h）。 */
class HydrocapPacketWriter;

/**
 * @brief 录制会话实现。
 * @note 一个对象对应一次录制；状态到 Completed / Failed 之后只能重新创建。
 * @note 线程：start/pause/resume/stop 可在任意线程调用，四者由 m_lifecycleMutex 串成
 *       互斥的整体——只把状态检查放进锁里是不够的，"改完状态再去做动作"中间那个窗口，
 *       足以让 stop() 完整跑完收尾、然后 resume() 把采集源又启起来（僵尸采集线程）。
 *       录制期间两路帧从各自的采集线程进来，各自在 m_pipelineMutexes[kind] 内编码，
 *       包交给 m_writer 这条唯一的写盘线程落盘，因此封装器永远只有一个写者。
 * @note 回调重入：观察者回调期间，**本会话**的这四个方法一律返回 FailedPrecondition
 *       {"called from a session callback"}。判据是"这个回调属于哪个会话"，不是"本线程
 *       在不在回调里"：会话 A 的回调里调会话 B 的 stop() 撞不上同一把锁，拦它只会变成
 *       莫名其妙的失败——多会话（S6 的屏幕 + 摄像头、S7 的多窗口）一来就会遇到。
 *       两种真实后果，都不该让调用方自己去撞：
 *         - 生命周期锁那条路（start/stop 里通知观察者）：回调来自"持着锁的那段代码"，
 *           再进来就是同一线程重复加锁——MSVC 抛 std::system_error（会从回调里穿出去），
 *           别的实现可能直接挂住；
 *         - 采集线程那条路（acceptFrame → recordError → onError）：这里**没有**持生命周期锁，
 *           真实后果是 stop() 要 join 的正是当前线程，即自己 join 自己。
 *       所以守卫**不能**改成"只在持锁时拦"——那样自我 join 就回来了。加锁本身也不是
 *       "为了防住这个问题"，而是为了让状态与随后的动作成为一个整体。
 * @note 回调异常：观察者抛出的异常在会话内部被挡下（见 .cpp 的 runCallback），
 *       只记在 observerThrew() 里供诊断；不改变状态机、不覆盖首个错误、不穿给调用方。
 */
class HydrocapRecordingSession final : public port::IHydrocapRecordingSession {
public:
    /**
     * @brief 构造函数。
     * @param[in] sources  采集源工厂，生命周期必须长于本对象。
     * @param[in] encoders 编码器工厂，生命周期必须长于本对象。
     * @param[in] muxers   封装器工厂，生命周期必须长于本对象。
     * @param[in] config   录制配置，构造后不再修改。
     */
    HydrocapRecordingSession(port::IHydrocapSourceFactory& sources,
                           port::IHydrocapEncoderFactory& encoders,
                           port::IHydrocapMuxerFactory& muxers,
                           config::HydrocapRecordingConfig config);

    /**
     * @brief 析构：未正常结束的会话在此静默收尾（停采集、放弃半成品）。
     * @note 不调用 finalize——没走完 stop() 的文件本来就不该被当成成品。
     */
    ~HydrocapRecordingSession() override;

    void attach(port::IHydrocapSessionObserver* observer) override;
    HydrocapStatus prepare() override;
    HydrocapStatus start() override;
    HydrocapStatus pause() override;
    HydrocapStatus resume() override;
    HydrocapResult<port::HydrocapSessionResult> stop() override;
    [[nodiscard]] port::HydrocapSessionState state() const noexcept override;
    [[nodiscard]] port::HydrocapSessionStats stats() const noexcept override;
    [[nodiscard]] port::HydrocapSessionFailureSummary failureSummary() const override;
    [[nodiscard]] std::filesystem::path outputPath() const override;

    /**
     * @brief 观察者回调是否抛出过异常。
     * @return true 表示有一次回调抛了异常并被会话挡下（会话本身没有因此失败）。
     * @note 契约在 IHydrocapRecordingSession 上；这里只是把诊断位读出来。
     *       异常被挡下之后它就不该影响任何行为，但宿主查"为什么我的回调日志缺了一段"时，
     *       这是唯一的线索。
     */
    [[nodiscard]] bool observerThrew() const noexcept override
    {
        return m_observerThrew.load(std::memory_order_relaxed);
    }

private:
    /** @brief 采集线程 → 会话的入口：先判"还收不收帧"，再交给编码器。 */
    class FrameSink;
    /** @brief 音频采集线程 → 会话的入口。 */
    class AudioFrameSink;
    /** @brief 缩放处理器的下游：把缩好的帧送回 encodeVideoFrame。 */
    class ScaledFrameSink;
    /**
     * @brief 缩放处理器与附加处理器（摄像头画中画）之间的转接。
     * @note 只在"既要缩放又要叠内容"时存在：缩放输出进这里，这里调 overlay，
     *       overlay 的输出再进 ScaledFrameSink。没有缩放时 overlay 直接接 ScaledFrameSink，
     *       少一层没有意义的转发。
     */
    class OverlayFrameSink;
    /** @brief 混音器的下游：把混好的帧送回 encodeAudioFrame。 */
    class MixedAudioSink;
    /** @brief 编码器 → 会话的入口：改写流索引并交给写盘线程。 */
    class PacketSink;

    /**
     * @brief 按固定顺序装配整条流水线。
     * @return 成功返回 Ok；任一步失败原样返回该步的错误码。
     */
    HydrocapStatus openPipeline();

    /**
     * @brief 停采集、关编码器、放弃封装器（半成品被删），幂等。
     */
    void teardown() noexcept;

    /**
     * @brief 接收一帧并编码。
     * @param[in] frame 采集线程给的帧。
     * @return 编码器的状态；会话已停止或编码器已 flush 时返回 FailedPrecondition。
     */
    HydrocapStatus acceptFrame(const media::HydrocapVideoFrame& frame);

    /**
     * @brief 视频帧真正交给编码器的那一步（经过处理器之后）。
     * @param[in] frame 处理器交出来的帧，或者没有处理器时的原始帧。
     * @return 编码器的状态。
     * @note 拆成两层是为了让 `FrameSink` 能同时充当"处理器的下游"：
     *       `acceptFrame` 先判闸门、再喂处理器，处理器回调回来落到 `encodeVideoFrame`。
     */
    HydrocapStatus encodeVideoFrame(const media::HydrocapVideoFrame& frame);

    /**
     * @brief 帧率已达标后，用后一帧的内容补上偶尔缺的那一格。
     * @param[in] frame 即将交给编码器的视频帧（已 rebase）。
     * @note 只补"下游被调度挤掉"造成的单帧空洞：采集线程按 pacer 的节拍产帧，
     *       时间戳只是序号×间隔，编码线程一旦某帧超时，下一帧的序号就跳过一格，
     *       文件里留下一个空洞。单次下游最长实测 25 ms（预算 16.7 ms），内容本来是连续的，
     *       补上才是真实节拍；而达标**之前**跳过的帧属于采集真的跟不上，必须如实留空。
     */
    HydrocapStatus padVideoCadence(const media::HydrocapVideoFrame& frame);

    /**
     * @brief 接收一段音频并编码。
     * @param[in] frame 音频采集线程给的帧。
     * @return 编码器的状态；会话已停止或编码器已 flush 时返回 FailedPrecondition。
     * @note 与 acceptFrame 的关系是"各走各的锁"：两路各有自己的编码器与流水线锁，
     *       所以视频编码慢不会把音频采集线程堵住（音频断块就是爆音）。
     */
    HydrocapStatus acceptAudioFrame(const media::HydrocapAudioFrame& frame, std::size_t input = 0);

    /**
     * @brief 一段音频真正交给编码器的那一步（经过混音器之后）。
     * @param[in] frame 混音器交出来的帧，或者没有混音时的原始帧。
     * @return 编码器的状态。
     * @note 与视频的 acceptFrame/encodeVideoFrame 同构：`acceptAudioFrame` 判闸门、
     *       喂混音器，混音器回调回来落到这里。
     */
    HydrocapStatus encodeAudioFrame(const media::HydrocapAudioFrame& frame);

    /**
     * @brief 把一个编码包写进封装器。
     * @param[in] packet 编码器交出的包。
     * @return 封装器的状态。
     * @note 只在 encode()/flush() 内部被调用，调用时 m_pipelineMutex 已被持有。
     */
    HydrocapStatus routePacket(const media::HydrocapEncodedPacket& packet);

    /**
     * @brief 查一条流在封装器里的索引。
     * @param[in] kind 媒体模态。
     * @return 封装器分配的索引；这条流还没注册（或枚举值越界）时返回 -1。
     * @note 调用时 m_pipelineMutex 已被持有（与 routePacket 同一路径）。
     */
    [[nodiscard]] int streamIndexFor(media::HydrocapMediaKind kind) const noexcept;

    /**
     * @brief 把包写进它所属那条流的时间账。
     * @param[in] packet 刚被封装器接受、且已经被记账的包。
     * @note 只取最大值，不覆盖：一条流内部 pts 单调，但"后写入的包"不一定更晚。
     * @note 尾包时长只跟着**最大 pts** 的那个包走（首包不论 pts 都是尾包）；pts 相同时
     *       保留先到的那个，后到的同 pts 包不改写时长——否则尾包时长会随到达顺序漂移。
     *       调用时 m_pipelineMutex 已被持有（与 routePacket 同一路径）。
     */
    void noteStreamExtent(const media::HydrocapEncodedPacket& packet) noexcept;

    /**
     * @brief 取所有流里最晚的结束时刻。
     * @return 纳秒；一个包都没写过时返回 0（不拿帧间隔硬凑）。
     * @note 每条流取"最大 pts + 那个包的时长"，时长缺失时用帧间隔补；这是**已经覆盖到**
     *       的时间，不是最后一帧开始的时刻。`stats().elapsed` 与 `result.duration` 共用它，
     *       两个读数才不会一个少一格一个不少。
     */
    [[nodiscard]] std::int64_t timelineEndNs() const noexcept;

    /**
     * @brief 取某一路的流水线锁。
     * @param[in] kind 媒体模态。
     * @return 该路锁的引用；枚举越界时返回视频那把（只为不让调用方处理异常）。
     * @note 每路一把而不是全局一把：两路的编码互不阻塞，同一路内部仍然只有一个写者。
     */
    [[nodiscard]] std::mutex& pipelineMutexFor(media::HydrocapMediaKind kind) noexcept;
    struct VideoLockProfile {
        std::int64_t count{0};
        std::int64_t totalNs{0};
        std::int64_t maxNs{0};
    };
    [[nodiscard]] std::unique_lock<std::mutex> lockVideoPipeline(VideoLockProfile& profile);

    /**
     * @brief 暂停后恢复时把视频帧的 pts 接到会话时间轴上。
     * @param[in] frame 采集源刚给的第一帧。
     * @return 时间戳已平移的帧；不需要平移时原样返回。
     */
    [[nodiscard]] media::HydrocapVideoFrame rebaseIfNeeded(const media::HydrocapVideoFrame& frame);

    /**
     * @brief 暂停后恢复时把音频帧的 pts 接到会话时间轴上。
     * @param[in] frame 音频源刚给的第一块。
     * @return 时间戳已平移的帧；不需要平移时原样返回。
     * @note 两路用**同一个 anchor**（暂停时算出的时间轴终点），所以恢复后音视频仍然对齐。
     */
    [[nodiscard]] media::HydrocapAudioFrame rebaseIfNeeded(const media::HydrocapAudioFrame& frame);

    /**
     * @brief 取某一路本次要叠加的 pts 偏移，并在第一次调用时把它定下来。
     * @param[in] kind 媒体模态。
     * @param[in] pts  这一帧的原始 pts。
     * @return 偏移量（ns），调用方把 pts 加上它。
     * @note 初始化阶段（录制开始）偏移由 openPipeline 直接写入；只有暂停恢复才走这里
     *       的"按首帧反算"。两条路径共用同一个成员，后面的帧自然延续同一偏移。
     */
    [[nodiscard]] std::int64_t resolveOffsetNs(media::HydrocapMediaKind kind, std::int64_t pts);

    /**
     * @brief 记下"这一路已经交到编码器哪一帧"，用于暂停恢复的接续基准。
     * @param[in] kind     媒体模态。
     * @param[in] pts      已平移过的 pts。
     * @param[in] duration 这一帧的时长；0 表示未知，按格式推算。
     */
    void noteInputFrame(media::HydrocapMediaKind kind,
                        std::int64_t pts,
                        std::int64_t duration) noexcept;

    /**
     * @brief 起两路采集源：先音频（预热等首块），再视频。
     * @return 成功返回 Ok；任一路启动失败原样返回它的错误。
     * @note 顺序不是偏好：音频起点是文件时间轴的 0，视频的偏移要靠它算出来。
     */
    HydrocapStatus startSources();

    /**
     * @brief 停两路采集源，幂等；返回后两条采集线程都已退出。
     * @return 成功返回 Ok；任一路报错时返回它，并附上"停的是哪一路"。
     */
    /**
     * @brief 停两路采集源，并在**真正收尾时**检查混音是否从未收到某一路的数据。
     * @param[in] finalizing true 表示这是最后一次停源（stop / teardown），
     *                       false 表示只是暂停（pause 之后还会 resume）。
     * @note 零帧检查只该在 finalizing 时做：pause 之后两路会重新启动、继续交帧，
     *       "暂停那一刻某一路还没交过帧"不代表它有问题。
     */
    HydrocapStatus stopSources(bool finalizing = true);

    /**
     * @brief 把录制期间写的 `<目标>.part` 变成用户要的成品。
     * @return 成功返回 Ok；改名/重封装失败返回对应的错误。
     * @pre `.part` 已经 finalize（写完 trailer 或至少有完整的数据）。
     * @note 两条路径，由配置里的目标容器决定：
     *         - mkv：`.part` 本身就是成品容器，finalize 已写出 cues，改名即可；
     *         - 其它：流拷贝重封装进目标容器（不重编码，画质音质零损失）。
     *       失败时源 `.part` 一律保留——它是崩溃恢复与事后修复的唯一依据。
     *       目标路径上的半截文件由重封装器删（它知道目标是不是本次创建的），
     *       本函数**不碰** target：会话层分不清"自己写的半截"与"别人的成品"，
     *       无差别删除会在同一个成品名上抹掉另一个会话已经录完的文件。
     */
    HydrocapStatus publishOutput();

    /**
     * @brief 取某一路"一格"的时长，用于接续与尾包补足。
     * @param[in] kind 媒体模态。
     * @return 纳秒；这一路还没交过帧时返回 0（视频退到配置帧率算出的间隔）。
     */
    [[nodiscard]] std::int64_t fallbackDurationNs(media::HydrocapMediaKind kind) const noexcept;

    /**
     * @brief 这条轨道是否装配起来了。
     * @param[in] kind 媒体模态。
     * @return true 表示这一路有采集源。
     */
    [[nodiscard]] bool isKindEnabled(media::HydrocapMediaKind kind) const noexcept;

    /**
     * @brief 放预热信号，表示"音频首块已经处理到可交付的位置"。
     * @note 两处调用，对应两条音频路径：
     *       * 直接编码路径：`encodeAudioFrame` 里编码+写盘**之后**放（语义最严）；
     *       * 混音路径：`acceptAudioFrame` 里混音器 `process()` 成功之后放。
     *         混音器在 `setInputStartTimes()` 之前不输出，所以这条路走不到
     *         `encodeAudioFrame`——不在 `acceptAudioFrame` 里放，信号就永远等不到。
     */
    void notifyFirstAudioFrame() noexcept;

    /**
     * @brief 等音频首块**处理完**（已交给编码器与封装器），最多等 kAudioPreheatTimeout。
     * @return true 表示首块在超时前处理完；false 表示等满超时，一块都没来。
     * @note 单路音频时信号是在编码之后放的（见 encodeAudioFrame），写盘又是同步交接，
     *       所以返回 true 时首块已经落在封装器里了——调用方可以在 start() 之后立刻读包表。
     *       混音时信号改在混音器的 process() 之后放：那条路径在预热阶段还没有任何输出
     *       （见 acceptAudioFrame 里的说明），"已落盘"在这个时刻不可能成立。
     *       两处都保证"音频确实出过数据"，这正是 startSources 判断要不要平移视频所需的。
     *       编码器拒绝首块时同样放信号：那种情况等下去也没有结果，只是白等满 300 ms。
     *       超时**不算失败**，但结果要分两种情况处理：回环空闲时设备可能一块都不出
     *       （见 `docs/04` §7 的实测），这时"音频起点"背后没有任何数据，视频就不该
     *       按它后移（由 startSources 决定），否则文件开头会白空 0.3 秒。
     */
    [[nodiscard]] bool waitForFirstAudioFrame();

    /**
     * @brief 视频轨是否启用。
     * @return true 表示有视频源与视频编码器。
     */
    [[nodiscard]] bool videoEnabled() const noexcept { return m_source != nullptr; }

    /**
     * @brief 音频轨是否启用。
     * @return true 表示有音频源与音频编码器。
     */
    [[nodiscard]] bool audioEnabled() const noexcept { return m_audioSource != nullptr; }

    /**
     * @brief 记录首个错误并让会话转入 Failed。
     * @param[in] status 出错原因，成功状态会被忽略。
     */
    void recordError(const HydrocapStatus& status, const char* operation);
    /** 仅在采集源和编解码链路均已停下后调用。 */
    void finishDiagnostics() noexcept;

    /**
     * @brief 迁移状态并通知观察者。
     * @param[in] next 目标状态。
     */
    void transition(port::HydrocapSessionState next);

    /**
     * @brief 只通知观察者，不改变状态。
     * @param[in] state 已经在锁内设置好的状态。
     */
    void notifyState(port::HydrocapSessionState state);

    /**
     * @brief 向观察者上报运行期非致命告警（不改变会话状态）。
     * @param[in] warning 告警详情；成功状态会被忽略。
     */
    void notifyWarning(const HydrocapStatus& warning);

    /**
     * @brief 取记录下来的首个错误。
     * @return 错误状态；没有错误时返回 Ok。
     */
    [[nodiscard]] HydrocapStatus firstError() const;

    /**
     * @brief 是否已经记录过错误。
     * @return true 表示有错误。
     */
    [[nodiscard]] bool hasError() const;

    /**
     * @brief 按当前统计组装产物描述。
     * @return 产物路径、时长、字节数、帧数。
     */
    [[nodiscard]] port::HydrocapSessionResult buildResult() const;

    /**
     * @brief 失败收尾：清理资源、转 Failed、通知观察者，返回首个错误。
     * @return 携带错误的结果。
     */
    HydrocapResult<port::HydrocapSessionResult> finishWithError();

    port::IHydrocapSourceFactory& m_sources;   /**< 采集源工厂（外部持有）。 */
    port::IHydrocapEncoderFactory& m_encoders; /**< 编码器工厂（外部持有）。 */
    port::IHydrocapMuxerFactory& m_muxers;     /**< 封装器工厂（外部持有）。 */
    config::HydrocapRecordingConfig m_config;  /**< 录制配置。 */
    std::filesystem::path m_outputPath;      /**< 成品路径，用户要的那个（result.outputPath）。 */

    /**
     * @brief 录制期间实际写入的文件：`<目标名>.part`，容器固定 matroska。
     * @note 带完整目标名（`a.mp4.part` 而不是 `a.part`）：崩溃之后能从文件名反推该收尾成
     *       什么容器，不必去读配置。扩展名对容器选择没有影响——封装器是按 format 名开的，
     *       恢复时也靠 MKV 的 EBML 魔数认格式。
     */
    std::filesystem::path m_workPath;

    mutable std::mutex m_stateMutex;                          /**< 保护 m_state/m_observer。 */
    port::HydrocapSessionState m_state{port::HydrocapSessionState::Idle}; /**< 当前状态。 */
    port::IHydrocapSessionObserver* m_observer{nullptr};        /**< 观察者，可为空。 */

    // 只串 start/pause/resume/stop 这四个生命周期方法，锁的是"整个函数体"而不是状态字段。
    // 非递归：本会话的回调里再调这四个方法会被上面的守卫拒掉（不是自锁）；
    // 别的会话的回调里调本会话则不受影响。
    std::mutex m_lifecycleMutex;                            /**< 生命周期动作互斥。 */

    static constexpr std::size_t s_mediaKindCount =
        static_cast<std::size_t>(media::HydrocapMediaKind::Data) + 1;

    // 每路一把流水线锁，串行化"这一路的 encode 与 flush/close"。
    // 不用一把全局锁：视频编码一慢，音频采集线程就被堵住，表现是爆音——两路必须并行。
    // 封装器那一侧不靠这把锁，它由 m_writer 单线程独占。
    std::array<std::mutex, s_mediaKindCount> m_pipelineMutexes{};

    std::unique_ptr<port::IHydrocapVideoSource> m_source;      /**< 视频源，start 时创建。 */
    std::unique_ptr<port::IHydrocapAudioSource> m_audioSource; /**< 音频源，start 时创建。 */
    /**
     * @brief 除主音源之外的所有音频源（按混音输入顺序：audioMixWith 在前，
     *       随后是各条已启用的 extraAudioTracks），可为空。
     * @note 与 `m_audioSource` 一起进混音器，之后**只有一条**音轨与一个音频编码器。
     */
    std::vector<std::unique_ptr<port::IHydrocapAudioSource>> m_extraAudioSources;
    /**
     * @brief 混音器，可为空。
     * @note 非空时所有音频都先过它，再进 `encodeAudioFrame`。对齐算术全在它内部，
     *       会话层不参与——那份逻辑只允许有一处实现。
     */
    std::unique_ptr<port::IHydrocapAudioProcessor> m_audioProcessor;
    /** @brief 混音器的输出口，可为空（与 m_audioProcessor 同生共死）。 */
    std::unique_ptr<port::IHydrocapAudioFrameSink> m_mixedSink;
    std::unique_ptr<port::IHydrocapVideoEncoder> m_encoder;    /**< 视频编码器。 */
    /**
     * @brief 视频处理器（缩放），可为空。
     * @note 只有"配置要求的目标尺寸与采集到的真实尺寸不同"时才创建，否则整条路原样直通。
     *       它的输出直接调 `encodeVideoFrame`：处理器的下游就是编码入口，中间不再有对象。
     */
    std::unique_ptr<port::IHydrocapVideoProcessor> m_videoProcessor;
    /**
     * @brief 处理器的出口对象。
     * @note 存基类指针：`ScaledFrameSink` 只在 .cpp 里定义，头文件里是不完整类型，
     *       unique_ptr 的异常清理路径要完整类型才能实例化。
     */
    std::unique_ptr<port::IHydrocapVideoFrameSink> m_scaledSink;
    /**
     * @brief 附加视频处理器（运行时从 config.videoOverlay 取），可为空。
     * @note 用 shared_ptr：GUI 侧还持有同一个对象，用来在 start/stop 之间控制摄像头，
     *       会话只在录制期间延长它的生命周期。它不改变输出格式，只改像素内容。
     */
    std::shared_ptr<port::IHydrocapVideoProcessor> m_overlay;
    /** @brief overlay 的下游（只在缩放与 overlay 同时存在时创建）。 */
    std::unique_ptr<port::IHydrocapVideoFrameSink> m_overlaySink;
    std::unique_ptr<port::IHydrocapAudioEncoder> m_audioEncoder; /**< 音频编码器。 */
    std::unique_ptr<port::IHydrocapMuxer> m_muxer;             /**< 封装器。 */
    std::unique_ptr<HydrocapPacketWriter> m_writer; /**< 唯一触碰封装器的写盘线程。 */
    // 存基类指针而不是具体类型：这几个小对象只在 .cpp 里定义，头文件里是不完整类型，
    // unique_ptr 的异常清理路径需要完整类型才能实例化。
    std::unique_ptr<port::IHydrocapVideoFrameSink> m_frameSink;   /**< 视频源的出口。 */
    std::unique_ptr<port::IHydrocapAudioFrameSink> m_audioFrameSink; /**< 音频源的出口。 */
    /** @brief 附加音频源的出口，与 m_extraAudioSources 一一对应（同下标）。 */
    std::vector<std::unique_ptr<port::IHydrocapAudioFrameSink>> m_extraAudioFrameSinks;
    std::unique_ptr<port::IHydrocapPacketSink> m_packetSink;      /**< 两个编码器共用的包出口。 */

    /** @brief 一条流在封装器里的位置。索引即 media::HydrocapMediaKind 的取值。 */
    struct HydrocapStreamSlot {
        int index{-1}; /**< addStream() 分配的索引；-1 表示这条流还没注册。 */
    };

    // 必须按 kind 分开记。编码器填进 HydrocapEncodedPacket 的是它**自己的局部编号**，
    // 与封装器分配的全局索引无关；单轨时两者恰好相等，纯属巧合。
    // 用一个下标改写所有包，音频包就会落到视频轨上——封装器只校验索引在不在范围内，
    // 不会替我们发现"这个包进错了轨"。
    std::array<HydrocapStreamSlot, s_mediaKindCount> m_streamSlots{};

    std::atomic<bool> m_acceptingFrames{false};  /**< false 表示 stop/pause 已开始，别再喂帧。 */
    /** @brief 设备与编码器是否已经在 prepare() 里装配好，start() 是否只差起采集。 */
    bool m_pipelinePrepared{false};
    std::atomic<std::int64_t> m_intervalNs{0};   /**< 视频一帧的时长（ns），用于接续与 stats。 */

    /**
     * @brief 混音时**每一路**到目前为止有没有交过帧（下标是路号）。
     * @note 与采集源的 `emittedFrames()` 不同：那个每次 `start()` 都归零，
     *       只代表"本轮"；这个**跨暂停恢复累计**，且只在 `start()` 时清零。
     *
     *       为什么需要两者：`stopSources()` 要判"某一路设备整场没供数"（该报错），
     *       又不能在"暂停恢复后刚起、首包还没到"时报错（那是正常的）。
     *       只看本轮的计数分不开这两件事——真实 WASAPI 的 `start()` 只打开设备就返回，
     *       首包要等一个缓冲周期；恢复后立刻 stop 时本轮计数必然是 0。
     *       跨段累计就不一样：只要这一路在**任何一段**交过帧，就说明设备是好的。
     */
    std::vector<std::atomic<bool>> m_audioEverDelivered{};

    /**
     * @brief 标记某一路在本轮里交过帧。
     * @param[in] input 路号；越界时忽略。
     * @note 在 `acceptAudioFrame` 混音分支里调，与 `m_audioEverDelivered` 一起更新。
     */
    void noteAudioDelivered(std::size_t input) noexcept;

    /**
     * @brief 一路的时间轴接续状态。
     * @note 基准用的是**输入帧**的时间轴，不是输出包的 pts：两者只在"编码器零延迟"时相等，
     *       换成带 B 帧 / lookahead 的编码器，恢复帧的 pts 可能被算到编码器里还没吐出来的
     *       那一帧之前，编码器就收到非单调输入。
     */
    struct HydrocapStreamRebase {
        std::atomic<bool> needsRebase{false};             /**< 下一帧是否按 anchor 反算偏移。 */
        std::atomic<std::int64_t> offsetNs{0};            /**< 当前叠加的偏移。 */
        std::atomic<std::int64_t> lastInputPtsNs{0};      /**< 交给编码器的最后一帧（已平移）。 */
        std::atomic<std::int64_t> lastInputDurationNs{0}; /**< 那一帧的时长，接续时当一格用。 */
        std::atomic<std::int64_t> inputCount{0};          /**< 已交给编码器的帧数。 */
        /**
         * @brief 本次运行交给编码器的帧是否已达到目标帧率。
         * @note 只有**已达标**之后才允许挪动 offsetNs 去填空洞：达标前丢的帧是 pacer
         *       主动跳过的（采集真的跟不上），补上等于谎报帧率；而达标之后偶尔缺的那一帧，
         *       是编码线程被调度挤了一下（单次下游最长实测 25 ms，预算 16.7 ms），
         *       内容本来就是连续的，补上是还原本来的节拍。
         */
        std::atomic<bool> cadenceReached{false};
        /** @brief 本次运行里"自己补上"的帧数，只用于诊断。 */
        std::atomic<std::int64_t> filledFrames{0};
    };

    // 两路各记各的：视频的一格是 33 ms，音频的一块是 10 ms，混用会把恢复点算错。
    std::array<HydrocapStreamRebase, s_mediaKindCount> m_rebase{};
    // 暂停时算出的"恢复后从哪儿接着写"。两路共用同一个值，音视频才不会在恢复后错开。
    std::atomic<std::int64_t> m_resumeAnchorNs{0};
    std::atomic<bool> m_hasResumeAnchor{false};

    // 音频预热：等首块。判据用标志位 + 条件变量，不用"计数 > 0"——首块 pts 可以是 0，
    // 拿 0 当哨兵会让每一次都重设。
    std::mutex m_preheatMutex;              /**< 保护 m_audioFirstFrameArrived。 */
    std::condition_variable m_preheatCv;    /**< 首块已被处理到可交付的位置。 */
    /**
     * @brief 音频首块是否已经处理到可交付的位置。
     * @note 两条路径的"可交付"不一样，这里取的是**较弱**的那个：
     *       * 单路音频：编码 + 写盘之后置位（`encodeAudioFrame` 里）；
     *       * 混音：被混音器接收就置位（`acceptAudioFrame` 里）——混音器在
     *         `setInputStartTimes()` 之前不输出，那条路径走不到 `encodeAudioFrame`。
     *       调用方（startSources）只拿它判断"音频到底有没有出过数据"，
     *       别把它当"音频包已经落盘"来用。
     */
    bool m_audioFirstFrameArrived{false};

    /**
     * @brief 音频时间轴的零点：`m_audioSource->start()` 返回的时刻（单调时钟，纳秒）。
     * @note 采集源的 pts 从这一刻起算 0。预热超时之后才到的首块要靠它算"晚了多少"。
     *       在启动音频源之后立刻写入，所以音频序列里第一个回调发生时它已经有值。
     */
    std::atomic<std::int64_t> m_audioOriginNs{0};

    /**
     * @brief 预热等待的截止时刻（单调时钟，纳秒）；0 表示还没有开始等。
     * @note 首块在这个时刻**之后**到达，就说明 `startSources()` 已经按"音频没数据"
     *       放过视频了。那时音频的第 0 块不能还标成 0：它的内容是刚刚才录到的，
     *       标成 0 会让几秒后的声音出现在文件开头（听感上"声音比画面早几秒"）。
     *       判据放在到达时刻上，而不是"等待返回之后再置一个标志位"——后者与采集线程
     *       赛跑，首块恰好落在窗口里就会漏平移。
     */
    std::atomic<std::int64_t> m_audioPreheatDeadlineNs{0};

    /**
     * @brief 音频首块**到达**（进入会话）的时刻（单调时钟，纳秒）；0 表示还没到。
     * @note 与"处理完"分开记：预热信号在编码/写盘之后才放，但视频偏移要的是到达时刻。
     *       用处理完的时刻会把编码与写盘的耗时算进音频起点，视频就会提前同样的量。
     *       在 `acceptAudioFrame()` 的最前面写一次，后续块不再改。
     */
    std::atomic<std::int64_t> m_audioFirstFrameArrivalNs{0};

    /**
     * @brief 最近一块音频的时长（纳秒）。
     * @note 用来给视频零点补"一块"的余量：采集线程是每 5 ms 轮询一次设备，
     *       首块被叫醒时，这一块的内容其实属于叫醒之前的最后那段时间。
     */
    std::atomic<std::int64_t> m_audioBlockNs{0};

    // 只数**视频**包。frameCount 与 fps 在接口里的定义都是"视频帧"：
    // 音频包（48 kHz / 1024 采样 ≈ 47 包/秒）混进来会让两个值同时偏大两三倍。
    std::atomic<std::int64_t> m_videoPacketCount{0}; /**< 已写入的视频包数（= 视频帧数）。 */
    std::atomic<std::uint64_t> m_payloadBytes{0};    /**< 已写入的有效载荷字节数。 */

    /** @brief 一条流已经写到哪儿。索引即 media::HydrocapMediaKind 的取值。 */
    struct HydrocapStreamExtent {
        std::atomic<bool> seen{false};               /**< 这条流是否写过包。 */
        std::atomic<std::int64_t> lastPtsNs{0};      /**< 已写入包里的**最大** pts。 */
        std::atomic<std::int64_t> lastDurationNs{0}; /**< 最大 pts 那个包的时长（pts 相同时取先到的）。 */
    };

    // 每条流各自记账，不合并成一个"最后写进去的包"：音视频流各有自己的时间基与零点，
    // 交错写入时先后顺序由到达时间决定，后到的包 pts 完全可能更小。合并记就会出现
    // elapsed 倒退、fps 分母串流这类错——两路互不干扰，账就该各记各的。
    std::array<HydrocapStreamExtent, s_mediaKindCount> m_streamExtents{};
    std::atomic<std::uint64_t> m_droppedFrames{0}; /**< 因会话已停止而丢弃的帧数。 */
    std::atomic<bool> m_observerThrew{false};      /**< 观察者回调抛过异常（诊断用，不影响行为）。 */

    mutable std::mutex m_errorMutex; // 保护下面直到 m_failureUnixMs 的失败快照字段（m_failureNs 是原子量）
    port::HydrocapSessionFailureSummary m_failures;
    const char* m_failedOperation{""}; // 静态步骤名，不引用临时字符串
    std::atomic<std::int64_t> m_failureNs{0}; // 非零时两路都停止覆盖帧历史
    std::int64_t m_failureUnixMs{0}; // 写方与快照读方都必须持 m_errorMutex
    HydrocapFlightHistory m_videoHistory, m_audioHistory;
    std::atomic<std::int64_t> m_processNs{0}, m_processCount{0};
    /** @brief 记录单帧编码+写盘耗时，每秒输出一次低开销性能摘要（慢帧时升级为 Warn）。 */
    void recordEncodePerf(std::int64_t endNs, std::int64_t durationNs) noexcept;

    struct VideoPerfWindow {
        static constexpr std::size_t s_maxSamples = 128;
        std::array<std::int64_t, s_maxSamples> samplesNs{};
        std::size_t sampleCount{0};
        std::uint64_t frames{0};
        std::uint64_t slowFrames{0};
        std::int64_t sumNs{0};
        std::int64_t minNs{0};
        std::int64_t maxNs{0};
        std::int64_t windowStartNs{0};
    };

    // 在视频流水线锁内更新，所有采集源收尾后读取。
    VideoLockProfile m_videoPrecheckLockProfile, m_videoEncodeLockProfile;
    VideoPerfWindow m_videoPerf;
    bool m_diagnosticsChecked{false};   // 已检查过"有无错误"并输出过 profile 汇总；无错时不能吞掉之后的兜底提交
    bool m_diagnosticsSubmitted{false}; // 已确认有错误并尝试提交过快照，此后不再重复提交
};

} // namespace hydrocap::session
