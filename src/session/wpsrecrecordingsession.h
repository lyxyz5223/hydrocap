#pragma once

/**
 * @file wpsrecrecordingsession.h
 * @brief 会话编排：把采集源、编码器、封装器按固定顺序串起来，对外只暴露 IWpsRecRecordingSession。
 *
 * 这一层是本工程唯一"知道全部顺序"的地方：
 *   Preparing：建目录 → 开封装器 → 建采集源 → 按源的真实格式开编码器 → addStream → writeHeader
 *   Recording：源推帧 → 编码 → 包写入封装器（全部在采集线程上同步完成）
 *   Finalizing：停采集 → flush 编码器 → close → finalize（见 iwpsrecsession.h 的"停止序列"）
 *
 * 它只依赖 wpsrec::api：不认识 Win32、不认识 FFmpeg，因此可以用三个假工厂在没有屏幕、
 * 没有编码器的机器上跑完整的会话行为测试。
 */

#include "wpsrec/config/wpsrecrecordingconfig.h"
#include "wpsrec/core/wpsrecresult.h"
#include "wpsrec/core/wpsrecstatus.h"
#include "wpsrec/media/wpsrectimebase.h"
#include "wpsrec/port/iwpsrecfactories.h"
#include "wpsrec/port/iwpsrecframesink.h"
#include "wpsrec/port/iwpsrecsession.h"

#include "wpsrec/media/wpsrecmediakind.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>

namespace wpsrec::session {

/**
 * @brief 录制会话实现。
 * @note 一个对象对应一次录制；状态到 Completed / Failed 之后只能重新创建。
 * @note 线程：start/pause/resume/stop 可在任意线程调用，四者由 m_lifecycleMutex 串成
 *       互斥的整体——只把状态检查放进锁里是不够的，"改完状态再去做动作"中间那个窗口，
 *       足以让 stop() 完整跑完收尾、然后 resume() 把采集源又启起来（僵尸采集线程）。
 *       录制期间的帧从采集线程进来，编码与写容器都在 m_pipelineMutex 内完成，
 *       因此封装器永远只有一个写者。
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
class WpsRecRecordingSession final : public port::IWpsRecRecordingSession {
public:
    /**
     * @brief 构造函数。
     * @param[in] sources  采集源工厂，生命周期必须长于本对象。
     * @param[in] encoders 编码器工厂，生命周期必须长于本对象。
     * @param[in] muxers   封装器工厂，生命周期必须长于本对象。
     * @param[in] config   录制配置，构造后不再修改。
     */
    WpsRecRecordingSession(port::IWpsRecSourceFactory& sources,
                           port::IWpsRecEncoderFactory& encoders,
                           port::IWpsRecMuxerFactory& muxers,
                           config::WpsRecRecordingConfig config);

    /**
     * @brief 析构：未正常结束的会话在此静默收尾（停采集、放弃半成品）。
     * @note 不调用 finalize——没走完 stop() 的文件本来就不该被当成成品。
     */
    ~WpsRecRecordingSession() override;

    void attach(port::IWpsRecSessionObserver* observer) override;
    WpsRecStatus start() override;
    WpsRecStatus pause() override;
    WpsRecStatus resume() override;
    WpsRecResult<port::WpsRecSessionResult> stop() override;
    [[nodiscard]] port::WpsRecSessionState state() const noexcept override;
    [[nodiscard]] port::WpsRecSessionStats stats() const noexcept override;

    /**
     * @brief 观察者回调是否抛出过异常。
     * @return true 表示有一次回调抛了异常并被会话挡下（会话本身没有因此失败）。
     * @note 契约在 IWpsRecRecordingSession 上；这里只是把诊断位读出来。
     *       异常被挡下之后它就不该影响任何行为，但宿主查"为什么我的回调日志缺了一段"时，
     *       这是唯一的线索。
     */
    [[nodiscard]] bool observerThrew() const noexcept override
    {
        return m_observerThrew.load(std::memory_order_relaxed);
    }

#ifdef WPSREC_TEST_HOOKS
    /**
     * @brief 登记一条流的封装器索引，模拟"这条轨道已经在容器里"。
     * @param[in] kind  媒体模态。
     * @param[in] index 封装器分配的索引。
     * @note 为什么需要它：会话目前只给视频调 addStream（音频要到 S5 才接），而
     *       "音频包必须写到自己那条轨，不能被改写成视频轨"这条用例必须有第二条
     *       在册的流才跑得起来。产品代码里没有这条路径——S5 把音频接进来之后，
     *       索引由 openPipeline 自己登记，这个钩子应当删掉。
     */
    void registerStreamForTest(media::WpsRecMediaKind kind, int index);
#endif

private:
    /** @brief 采集线程 → 会话的入口：先判"还收不收帧"，再交给编码器。 */
    class FrameSink;
    /** @brief 编码器 → 会话的入口：改写流索引并写进封装器。 */
    class PacketSink;

    /**
     * @brief 按固定顺序装配整条流水线。
     * @return 成功返回 Ok；任一步失败原样返回该步的错误码。
     */
    WpsRecStatus openPipeline();

    /**
     * @brief 停采集、关编码器、放弃封装器（半成品被删），幂等。
     */
    void teardown() noexcept;

    /**
     * @brief 接收一帧并编码。
     * @param[in] frame 采集线程给的帧。
     * @return 编码器的状态；会话已停止或编码器已 flush 时返回 FailedPrecondition。
     */
    WpsRecStatus acceptFrame(const media::WpsRecVideoFrame& frame);

    /**
     * @brief 把一个编码包写进封装器。
     * @param[in] packet 编码器交出的包。
     * @return 封装器的状态。
     * @note 只在 encode()/flush() 内部被调用，调用时 m_pipelineMutex 已被持有。
     */
    WpsRecStatus routePacket(const media::WpsRecEncodedPacket& packet);

    /**
     * @brief 查一条流在封装器里的索引。
     * @param[in] kind 媒体模态。
     * @return 封装器分配的索引；这条流还没注册（或枚举值越界）时返回 -1。
     * @note 调用时 m_pipelineMutex 已被持有（与 routePacket 同一路径）。
     */
    [[nodiscard]] int streamIndexFor(media::WpsRecMediaKind kind) const noexcept;

    /**
     * @brief 把包写进它所属那条流的时间账。
     * @param[in] packet 刚被封装器接受、且已经被记账的包。
     * @note 只取最大值，不覆盖：一条流内部 pts 单调，但"后写入的包"不一定更晚。
     *       调用时 m_pipelineMutex 已被持有（与 routePacket 同一路径）。
     */
    void noteStreamExtent(const media::WpsRecEncodedPacket& packet) noexcept;

    /**
     * @brief 取所有流里最晚的结束时刻。
     * @return 纳秒；一个包都没写过时返回 0（不拿帧间隔硬凑）。
     * @note 每条流取"最大 pts + 那个包的时长"，时长缺失时用帧间隔补；这是**已经覆盖到**
     *       的时间，不是最后一帧开始的时刻。`stats().elapsed` 与 `result.duration` 共用它，
     *       两个读数才不会一个少一格一个不少。
     */
    [[nodiscard]] std::int64_t timelineEndNs() const noexcept;

    /**
     * @brief 暂停后恢复时把源的 pts 接到会话时间轴上。
     * @param[in] frame 采集源刚给的第一帧。
     * @return 时间戳已平移的帧；不需要平移时原样返回。
     */
    [[nodiscard]] media::WpsRecVideoFrame rebaseIfNeeded(const media::WpsRecVideoFrame& frame);

    /**
     * @brief 记录首个错误并让会话转入 Failed。
     * @param[in] status 出错原因，成功状态会被忽略。
     */
    void recordError(const WpsRecStatus& status);

    /**
     * @brief 迁移状态并通知观察者。
     * @param[in] next 目标状态。
     */
    void transition(port::WpsRecSessionState next);

    /**
     * @brief 只通知观察者，不改变状态。
     * @param[in] state 已经在锁内设置好的状态。
     */
    void notifyState(port::WpsRecSessionState state);

    /**
     * @brief 取记录下来的首个错误。
     * @return 错误状态；没有错误时返回 Ok。
     */
    [[nodiscard]] WpsRecStatus firstError() const;

    /**
     * @brief 是否已经记录过错误。
     * @return true 表示有错误。
     */
    [[nodiscard]] bool hasError() const;

    /**
     * @brief 按当前统计组装产物描述。
     * @return 产物路径、时长、字节数、帧数。
     */
    [[nodiscard]] port::WpsRecSessionResult buildResult() const;

    /**
     * @brief 失败收尾：清理资源、转 Failed、通知观察者，返回首个错误。
     * @return 携带错误的结果。
     */
    WpsRecResult<port::WpsRecSessionResult> finishWithError();

    port::IWpsRecSourceFactory& m_sources;   /**< 采集源工厂（外部持有）。 */
    port::IWpsRecEncoderFactory& m_encoders; /**< 编码器工厂（外部持有）。 */
    port::IWpsRecMuxerFactory& m_muxers;     /**< 封装器工厂（外部持有）。 */
    config::WpsRecRecordingConfig m_config;  /**< 录制配置。 */
    std::filesystem::path m_outputPath;      /**< 本次录制的产物路径。 */

    mutable std::mutex m_stateMutex;                          /**< 保护 m_state/m_observer。 */
    port::WpsRecSessionState m_state{port::WpsRecSessionState::Idle}; /**< 当前状态。 */
    port::IWpsRecSessionObserver* m_observer{nullptr};        /**< 观察者，可为空。 */

    // 只串 start/pause/resume/stop 这四个生命周期方法，锁的是"整个函数体"而不是状态字段。
    // 非递归：本会话的回调里再调这四个方法会被上面的守卫拒掉（不是自锁）；
    // 别的会话的回调里调本会话则不受影响。
    std::mutex m_lifecycleMutex;                            /**< 生命周期动作互斥。 */

    std::mutex m_pipelineMutex;                            /**< 串行化 encode/flush/close。 */
    std::unique_ptr<port::IWpsRecVideoSource> m_source;    /**< 采集源，start 时创建。 */
    std::unique_ptr<port::IWpsRecVideoEncoder> m_encoder;  /**< 编码器，start 时创建。 */
    std::unique_ptr<port::IWpsRecMuxer> m_muxer;           /**< 封装器，start 时创建。 */
    // 存基类指针而不是具体类型：这两个小对象只在 .cpp 里定义，头文件里是不完整类型，
    // unique_ptr 的异常清理路径需要完整类型才能实例化。
    std::unique_ptr<port::IWpsRecVideoFrameSink> m_frameSink; /**< 采集源的出口。 */
    std::unique_ptr<port::IWpsRecPacketSink> m_packetSink;    /**< 编码器的出口。 */

    static constexpr std::size_t s_mediaKindCount =
        static_cast<std::size_t>(media::WpsRecMediaKind::Data) + 1;

    /** @brief 一条流在封装器里的位置。索引即 media::WpsRecMediaKind 的取值。 */
    struct WpsRecStreamSlot {
        int index{-1}; /**< addStream() 分配的索引；-1 表示这条流还没注册。 */
    };

    // 必须按 kind 分开记。编码器填进 WpsRecEncodedPacket 的是它**自己的局部编号**，
    // 与封装器分配的全局索引无关；单轨时两者恰好相等，纯属巧合。
    // 用一个下标改写所有包，音频包就会落到视频轨上——封装器只校验索引在不在范围内，
    // 不会替我们发现"这个包进错了轨"。
    std::array<WpsRecStreamSlot, s_mediaKindCount> m_streamSlots{};

    std::atomic<bool> m_acceptingFrames{false};  /**< false 表示 stop/pause 已开始，别再喂帧。 */
    std::atomic<bool> m_needsRebase{false};      /**< 下一帧是否需要接上暂停前的时间轴。 */
    std::atomic<std::int64_t> m_ptsOffsetNs{0};  /**< 暂停恢复时叠加的时间偏移。 */
    std::atomic<std::int64_t> m_intervalNs{0};   /**< 一帧的时长（纳秒），用于 pts 续接。 */

    // 只数**视频**包。frameCount 与 fps 在接口里的定义都是"视频帧"：
    // 音频包（48 kHz / 1024 采样 ≈ 47 包/秒）混进来会让两个值同时偏大两三倍。
    std::atomic<std::int64_t> m_videoPacketCount{0}; /**< 已写入的视频包数（= 视频帧数）。 */
    std::atomic<std::uint64_t> m_payloadBytes{0};    /**< 已写入的有效载荷字节数。 */

    /** @brief 一条流已经写到哪儿。索引即 media::WpsRecMediaKind 的取值。 */
    struct WpsRecStreamExtent {
        std::atomic<bool> seen{false};               /**< 这条流是否写过包。 */
        std::atomic<std::int64_t> lastPtsNs{0};      /**< 已写入包里的**最大** pts。 */
        std::atomic<std::int64_t> lastDurationNs{0}; /**< 最大 pts 那个包的时长。 */
    };

    // 每条流各自记账，不合并成一个"最后写进去的包"：音视频流各有自己的时间基与零点，
    // 交错写入时先后顺序由到达时间决定，后到的包 pts 完全可能更小。合并记就会出现
    // elapsed 倒退、fps 分母串流这类错——两路互不干扰，账就该各记各的。
    std::array<WpsRecStreamExtent, s_mediaKindCount> m_streamExtents{};
    // 暂停恢复的接续基准用的是**输入帧**的时间轴，不是输出包的 pts。两者只在
    // "编码器零延迟"时才相等：一旦换成带 B 帧 / lookahead 的编码器，恢复帧的 pts
    // 可能被算到编码器里还没吐出来的那一帧之前，编码器就收到了非单调输入。
    std::atomic<std::int64_t> m_lastInputPtsNs{0}; /**< 交给编码器的最后一帧的 pts（已 rebase）。 */
    std::atomic<std::int64_t> m_inputFrameCount{0}; /**< 已交给编码器的帧数。 */
    std::atomic<std::uint64_t> m_droppedFrames{0}; /**< 因会话已停止而丢弃的帧数。 */
    std::atomic<bool> m_observerThrew{false};      /**< 观察者回调抛过异常（诊断用，不影响行为）。 */

    mutable std::mutex m_errorMutex;  /**< 保护 m_error。 */
    bool m_hasError{false};           /**< 是否已经记录过错误。 */
    WpsRecStatus m_error;             /**< 首个错误，作为 stop() 的返回值。 */
};

} // namespace wpsrec::session
