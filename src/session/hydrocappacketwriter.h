#pragma once

/**
 * @file hydrocappacketwriter.h
 * @brief 唯一的写盘线程：封装器只被这一条线程触碰。
 *
 * 为什么要单开一条线程：`IHydrocapMuxer` 的线程契约是"writePacket 必须由**同一线程**按 DTS
 * 交错调用"，而 S5 之后视频、音频各在自己的采集线程上编码。两路直接写同一个封装器既违反
 * 契约，也会让交错顺序取决于线程调度。
 *
 * 本类的取舍是**同步交接**：write() 把包交给写盘线程，然后一直等到这个包真正写完，再把
 * 封装器的返回值原样交回调用方。于是：
 *   * 封装器只有一个线程碰，契约成立；
 *   * 写盘失败仍然同步报回 encode()，调用方不需要另开一条异步错误通道；
 *   * 采集线程只为一个包的写盘耗时买单（亚毫秒级），与 S4 在采集线程上同步写是同一量级。
 *
 * 队列容量、背压、"满了丢最旧帧"不在这里：那是把写盘真正改成异步之后才需要定的策略，
 * 本类故意没有那些旋钮，免得"看起来是异步的、实际还是同步"。
 *
 * 生命周期：
 *   start() → write()* → finalize()（收尾后线程退出）
 *   abort() 任意时刻可调：在写盘线程上放弃当前文件，然后线程退出；幂等
 *   start() 之前或线程退出之后调用 write() 返回 FailedPrecondition
 *
 * 失败语义：写盘线程第一次拿到失败状态后记下来，后续 write() 直接返回同一条错误、
 * **不再触碰封装器**——封装器在失败之后的状态是不可信的，继续喂包只会把错误变成
 * 另一条错误。finalize 与 abort 不受这条限制：它们要做的正是"收尾"和"清理"。
 */

#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocapencodedpacket.h"
#include "hydrocap/port/ihydrocapmuxer.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>

namespace hydrocap::session {

/**
 * @brief 独占封装器的写盘线程。
 * @note 可被多个采集线程调用 write()：它们各自等自己那个包写完，互不踩踏。
 * @warning 不得在写盘线程自己的回调里调用 write()/finalize()/abort()（会等自己）；本工程
 *          的写盘线程只执行封装器操作，不会触发回调，所以这条只是留个明确边界。
 */
class HydrocapPacketWriter final {
public:
    /**
     * @brief 绑定封装器。
     * @param[in] muxer 封装器，生命周期必须长于本对象。
     * @post 线程未启动，此时 write() 返回 FailedPrecondition。
     */
    explicit HydrocapPacketWriter(port::IHydrocapMuxer& muxer) noexcept;

    /**
     * @brief 析构：等于 abort()（放弃未收尾的文件并 join 线程）。
     */
    ~HydrocapPacketWriter();

    HydrocapPacketWriter(const HydrocapPacketWriter&) = delete;
    HydrocapPacketWriter& operator=(const HydrocapPacketWriter&) = delete;

    /**
     * @brief 启动写盘线程。
     * @return 成功返回 Ok；重复启动返回 AlreadyExists。
     */
    HydrocapStatus start();

    /**
     * @brief 写一个包，等它真正写完再返回。
     * @param[in] packet 已按 kind 改写好的包。
     * @return 封装器的返回值；线程未启动返回 FailedPrecondition；先前已失败时返回那条错误。
     * @note 调用方在返回 Ok 之后才能把包计入统计——计数与"真的写进去了"必须同一时刻成立。
     */
    HydrocapStatus write(const media::HydrocapEncodedPacket& packet);

    /**
     * @brief 在写盘线程上收尾（写文件尾），然后结束线程。
     * @return 封装器的 finalize 返回值；线程未启动返回 FailedPrecondition。
     * @note 返回之后 write() 一律返回 FailedPrecondition。
     */
    HydrocapStatus finalize();

    /**
     * @brief 在写盘线程上放弃当前文件，然后结束线程。幂等且不抛异常。
     */
    void abort() noexcept;

    /**
     * @brief 线程是否还在跑。
     * @return true 表示 start() 成功且尚未 finalize/abort。
     */
    [[nodiscard]] bool running() const noexcept { return m_running.load(std::memory_order_acquire); }

    /**
     * @brief 第一次写盘失败的状态。
     * @return 失败状态；没失败过时返回 Ok。
     */
    [[nodiscard]] HydrocapStatus failure() const;

    /**
     * @brief 读取并重置自上次查询以来的写盘队列峰值深度（供每秒性能聚合）。
     * @return 峰值队列长度。
     */
    [[nodiscard]] std::size_t takeMaxQueueDepth() noexcept;

private:
    /** @brief 交给写盘线程做的一件事。 */
    enum class HydrocapWriterTaskKind {
        Write,   /**< 写一个包。 */
        Finalize,/**< 写文件尾。 */
        Abort,   /**< 放弃当前文件。 */
    };

    /**
     * @brief 一件事及其结果。
     * @note 由调用方放在**自己的栈**上、等 done 之后才离开作用域，所以队列里存裸指针是安全的：
     *       谁在等，谁就保证这个对象还活着。
     */
    struct HydrocapWriterTask {
        HydrocapWriterTaskKind kind{HydrocapWriterTaskKind::Write}; /**< 要做什么。 */
        std::optional<media::HydrocapEncodedPacket> packet;       /**< 写包时的数据。 */
        HydrocapStatus status{};                                  /**< 执行结果。 */
        bool done{false};                                       /**< 是否已执行完。 */
    };

    /**
     * @brief 把一件事交给写盘线程并等它做完。
     * @param[in] task   调用方栈上的任务对象。
     * @param[in] forced true 表示忽略"先前已失败"，用于 abort。
     * @return 任务的执行结果。
     * @note 线程未启动或停止请求已发出时返回 FailedPrecondition，且不碰 task；入队失败
     *       （内存耗尽）返回 Internal 并**立即返回、不进入等待**——没交出去的任务永远不会
     *       有人执行完，等它就是死等。本函数只在这两种情况下不等待。
     */
    HydrocapStatus submit(HydrocapWriterTask& task, bool forced);

    /**
     * @brief 写盘线程主循环：按入队顺序执行任务，直到收到停止请求且队列为空。
     */
    void run() noexcept;

    /**
     * @brief 执行一件事并记录结果。
     * @param[in,out] task 待执行的任务。
     */
    void execute(HydrocapWriterTask& task) noexcept;

    /**
     * @brief 让线程退出并 join。
     */
    void stopThread() noexcept;

    port::IHydrocapMuxer& m_muxer;             /**< 被独占的封装器。 */
    mutable std::mutex m_mutex;              /**< 保护队列与失败状态。 */
    std::condition_variable m_cv;            /**< 队列非空 / 任务完成 / 停止请求。 */
    std::deque<HydrocapWriterTask*> m_queue;   /**< 待执行的任务，FIFO。 */
    std::size_t m_maxQueueDepth{0};          /**< 周期内写盘队列峰值深度。 */
    std::thread m_thread;                    /**< 写盘线程。 */
    bool m_shouldStop{false};                /**< 停止请求。 */
    bool m_hasFailure{false};                /**< 是否已经失败过。 */
    HydrocapStatus m_failure;                  /**< 第一次失败的状态。 */
    std::atomic<bool> m_running{false};      /**< 线程是否在跑（无锁查询用）。 */
};

} // namespace hydrocap::session
