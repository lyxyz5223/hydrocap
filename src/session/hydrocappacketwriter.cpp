#include "session/hydrocappacketwriter.h"

#include <utility>

namespace hydrocap::session {

HydrocapPacketWriter::HydrocapPacketWriter(port::IHydrocapMuxer& muxer) noexcept
    : m_muxer(muxer)
{
}

HydrocapPacketWriter::~HydrocapPacketWriter()
{
    abort(); // 线程还在跑就等于没人收尾：放弃文件并 join，绝不让 std::thread 析构时 terminate
}

HydrocapStatus HydrocapPacketWriter::start()
{
    std::lock_guard lock(m_mutex);
    if (m_thread.joinable()) {
        return HydrocapStatus{HydrocapErrorCode::AlreadyExists, "packet writer is already running"};
    }
    // 线程在等条件变量之前就置位，避免 start() 返回后、线程刚起跑之前 running() 还是 false。
    m_running.store(true, std::memory_order_release);
    m_shouldStop = false;
    m_hasFailure = false;
    m_failure = HydrocapStatus{};
    m_maxQueueDepth = 0;
    try {
        m_thread = std::thread(&HydrocapPacketWriter::run, this);
    } catch (...) {
        m_running.store(false, std::memory_order_release);
        return HydrocapStatus{HydrocapErrorCode::Internal, "cannot start the packet writer thread"};
    }
    return HydrocapStatus{};
}

HydrocapStatus HydrocapPacketWriter::write(const media::HydrocapEncodedPacket& packet)
{
    HydrocapWriterTask task;
    task.kind = HydrocapWriterTaskKind::Write;
    task.packet.emplace(packet);
    return submit(task, false);
}

HydrocapStatus HydrocapPacketWriter::finalize()
{
    HydrocapWriterTask task;
    task.kind = HydrocapWriterTaskKind::Finalize;
    const HydrocapStatus status = submit(task, true);
    stopThread();
    return status;
}

void HydrocapPacketWriter::abort() noexcept
{
    if (m_thread.joinable()) {
        try {
            HydrocapWriterTask task;
            task.kind = HydrocapWriterTaskKind::Abort;
            // forced：先前写盘失败过也要真的调一次 abort()，否则半成品会留在磁盘上。
            (void)submit(task, true);
        } catch (...) {
            // 任务入队失败（内存耗尽）不该让清理路径抛异常：join 之后照常收场。
        }
    }
    stopThread();
}

HydrocapStatus HydrocapPacketWriter::failure() const
{
    std::lock_guard lock(m_mutex);
    return m_hasFailure ? m_failure : HydrocapStatus{};
}

std::size_t HydrocapPacketWriter::takeMaxQueueDepth() noexcept
{
    try {
        std::lock_guard lock(m_mutex);
        const std::size_t peak = m_maxQueueDepth;
        m_maxQueueDepth = m_queue.size();
        return peak;
    } catch (...) {
        return 0;
    }
}

HydrocapStatus HydrocapPacketWriter::submit(HydrocapWriterTask& task, bool forced)
{
    std::unique_lock lock(m_mutex);
    if (!m_thread.joinable()) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "packet writer is not running"};
    }
    if (m_shouldStop) {
        // 停止请求已经发出：run() 看到"该停了且队列为空"就会退出主循环，而 m_thread 在
        // join 之前仍然是 joinable。此刻再入队，这个任务不会再有人执行，调用方会永远等在
        // 自己那条 done 上。停止之后本来就不该再写包，语义与 finalize 返回之后一致。
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "packet writer is stopping"};
    }
    if (!forced && m_hasFailure) {
        // 封装器失败后的内部状态不可信，继续喂包只会造出第二条错误、掩盖第一条。
        return m_failure;
    }

    try {
        m_queue.push_back(&task);
        if (m_queue.size() > m_maxQueueDepth) {
            m_maxQueueDepth = m_queue.size();
        }
    } catch (...) {
        // 入队要分配节点，内存耗尽时这里会抛 std::bad_alloc。调用链的尽头是采集线程的
        // std::thread 入口（onVideoFrame/onAudioFrame → acceptFrame → encode → routePacket
        // → write），异常穿过去就是 std::terminate，整场录制连同文件一起没。这里转成状态码
        // 返回，并且**没入队就立刻返回、不进下面的等待**——否则等的是一个永远不会被执行的任务。
        // 刻意不带说明文字：走到这里就是内存耗尽，再拼一段消息仍然要分配，异常会原样再抛一次。
        // 也不记进 m_hasFailure：封装器一次都没被碰过，状态仍然可信，下一次 write() 可以重试。
        return HydrocapStatus{HydrocapErrorCode::Internal};
    }
    m_cv.notify_all();
    m_cv.wait(lock, [&task] { return task.done; });
    return task.status;
}

void HydrocapPacketWriter::run() noexcept
{
    while (true) {
        HydrocapWriterTask* task = nullptr;
        {
            std::unique_lock lock(m_mutex);
            m_cv.wait(lock, [this] { return !m_queue.empty() || m_shouldStop; });
            if (m_queue.empty()) {
                // 停止请求 + 队列已空：所有包都写完了。
                m_running.store(false, std::memory_order_release);
                return;
            }
            task = m_queue.front();
            m_queue.pop_front();
        }

        execute(*task);

        {
            std::lock_guard lock(m_mutex);
            task->done = true;
        }
        m_cv.notify_all();
    }
}

void HydrocapPacketWriter::execute(HydrocapWriterTask& task) noexcept
{
    switch (task.kind) {
    case HydrocapWriterTaskKind::Write:
        task.status = task.packet.has_value()
            ? m_muxer.writePacket(*task.packet)
            : HydrocapStatus{HydrocapErrorCode::Internal, "packet writer received an empty task"};
        break;
    case HydrocapWriterTaskKind::Finalize: task.status = m_muxer.finalize(); break;
    case HydrocapWriterTaskKind::Abort:
        m_muxer.abort();
        task.status = HydrocapStatus{};
        break;
    }

    if (task.kind == HydrocapWriterTaskKind::Abort || task.status.ok()) {
        return;
    }
    std::lock_guard lock(m_mutex);
    if (!m_hasFailure) {
        m_failure = task.status;
        m_hasFailure = true;
    }
}

void HydrocapPacketWriter::stopThread() noexcept
{
    {
        std::lock_guard lock(m_mutex);
        m_shouldStop = true;
    }
    m_cv.notify_all();
    if (m_thread.joinable()) {
        try {
            m_thread.join();
        } catch (...) {
            // join 只会在"自己 join 自己"或无效线程上抛；两条都不该从收尾路径穿出去。
        }
    }
    m_running.store(false, std::memory_order_release);
}

} // namespace hydrocap::session
