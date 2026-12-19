// 写盘线程的单元测试：不碰真封装器、不碰编码器，只钉住三件事——
//   ① 封装器只被写盘线程触碰（线程亲和）；
//   ② write() 同步等这个包写完，封装器的失败原样报回调用方；
//   ③ 失败之后不再往封装器里塞包，但 cleanup（abort）仍然要真的执行。
//
// 为什么这条线程值得单测：会话层的所有音频/视频包都经过它，一旦它把两个采集线程
// 同时放进 writePacket，"同一线程按 DTS 交错写"的契约就静默失效了；而这种失效在
// 小文件上往往看不出来，只在长录制里偶发花屏/音画错位。

#include "session/hydrocappacketwriter.h"

#include "hydrocap/media/hydrocapencodedpacket.h"
#include "hydrocap/media/hydrocapframebuffer.h"
#include "hydrocap/port/ihydrocapmuxer.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace hydrocap {
namespace {

/**
 * @brief 记账用的封装器替身：记录调用它的线程、包序号，并能按需失败。
 */
class RecordingMuxer final : public port::IHydrocapMuxer {
public:
    HydrocapStatus open(const port::HydrocapMuxerConfig& /*config*/) override { return {}; }

    HydrocapResult<int> addStream(const media::HydrocapCodecParameters& /*parameters*/) override
    {
        return 0;
    }

    HydrocapStatus writeHeader() override { return {}; }

    HydrocapStatus writePacket(const media::HydrocapEncodedPacket& packet) override
    {
        std::lock_guard lock(m_mutex);
        m_writeThreads.insert(std::this_thread::get_id());
        m_writes.push_back(packet.pts().count());
        if (m_failOnWrite) {
            return HydrocapStatus{HydrocapErrorCode::MuxFailed, "simulated mux failure"};
        }
        return {};
    }

    HydrocapStatus finalize() override
    {
        std::lock_guard lock(m_mutex);
        m_finalizeThreads.insert(std::this_thread::get_id());
        m_finalizeCount += 1;
        if (m_failOnFinalize) {
            return HydrocapStatus{HydrocapErrorCode::MuxFailed, "simulated trailer failure"};
        }
        return {};
    }

    void abort() noexcept override
    {
        std::lock_guard lock(m_mutex);
        m_abortThreads.insert(std::this_thread::get_id());
        m_abortCount += 1;
    }

    void failOnWrite(bool value) noexcept { m_failOnWrite = value; }

    void failOnFinalize(bool value) noexcept { m_failOnFinalize = value; }

    [[nodiscard]] std::size_t writeCount() const
    {
        std::lock_guard lock(m_mutex);
        return m_writes.size();
    }

    [[nodiscard]] std::vector<std::int64_t> writtenPts() const
    {
        std::lock_guard lock(m_mutex);
        return m_writes;
    }

    [[nodiscard]] std::set<std::thread::id> writeThreads() const
    {
        std::lock_guard lock(m_mutex);
        return m_writeThreads;
    }

    [[nodiscard]] std::set<std::thread::id> finalizeThreads() const
    {
        std::lock_guard lock(m_mutex);
        return m_finalizeThreads;
    }

    [[nodiscard]] std::set<std::thread::id> abortThreads() const
    {
        std::lock_guard lock(m_mutex);
        return m_abortThreads;
    }

    [[nodiscard]] int abortCount() const
    {
        std::lock_guard lock(m_mutex);
        return m_abortCount;
    }

private:
    mutable std::mutex m_mutex;               /**< 替身自己也要线程安全：它被写盘线程调用。 */
    std::vector<std::int64_t> m_writes;       /**< 写入包的 pts，按写入顺序。 */
    std::set<std::thread::id> m_writeThreads; /**< 调用过 writePacket 的线程。 */
    std::set<std::thread::id> m_finalizeThreads; /**< 调用过 finalize 的线程。 */
    std::set<std::thread::id> m_abortThreads;    /**< 调用过 abort 的线程。 */
    int m_finalizeCount{0};
    int m_abortCount{0};
    bool m_failOnWrite{false};
    bool m_failOnFinalize{false};
};

/**
 * @brief 造一个包。
 * @param[in] pts 时间戳（ns）。
 * @return 携带 4 字节载荷的包。
 */
media::HydrocapEncodedPacket makePacket(std::int64_t pts)
{
    auto buffer = media::HydrocapFrameBuffer::allocate(4);
    std::memset(buffer->data(), 0x5A, buffer->size());
    return media::HydrocapEncodedPacket{media::HydrocapMediaKind::Video, 0, buffer, buffer->size(),
                                      media::HydrocapMediaTime{pts}, media::HydrocapMediaTime{pts},
                                      media::HydrocapMediaTime{33'333'333}, pts == 0};
}

TEST(PacketWriterTest, WritesOnASingleThreadOtherThanTheCaller)
{
    RecordingMuxer muxer;
    session::HydrocapPacketWriter writer{muxer};
    ASSERT_TRUE(writer.start().ok());

    for (int index = 0; index < 4; ++index) {
        ASSERT_TRUE(writer.write(makePacket(index * 33)).ok());
    }
    ASSERT_TRUE(writer.finalize().ok());

    const auto threads = muxer.writeThreads();
    ASSERT_EQ(threads.size(), 1U) << "封装器被不止一个线程写过，交错顺序就不受控了";
    EXPECT_NE(*threads.begin(), std::this_thread::get_id())
        << "写盘必须发生在这条专用线程上，而不是调用方的线程";
    EXPECT_EQ(muxer.finalizeThreads(), threads) << "finalize 也必须由同一条线程执行";
    EXPECT_FALSE(writer.running());
}

TEST(PacketWriterTest, WriteReturnsTheMuxerStatusAndHasAlreadyFinishedTheWrite)
{
    RecordingMuxer muxer;
    session::HydrocapPacketWriter writer{muxer};
    ASSERT_TRUE(writer.start().ok());

    muxer.failOnWrite(true);
    const HydrocapStatus status = writer.write(makePacket(0));
    EXPECT_EQ(status.code(), HydrocapErrorCode::MuxFailed)
        << "写盘失败必须同步回到调用方，否则 encode() 会以为这一帧已经落盘";

    // 同步交接的含义是"返回时已经写完"：计数必须在 write() 返回之后就等于 1。
    EXPECT_EQ(muxer.writeCount(), 1U);
    writer.abort();
}

TEST(PacketWriterTest, StopsTouchingTheMuxerAfterTheFirstFailure)
{
    RecordingMuxer muxer;
    session::HydrocapPacketWriter writer{muxer};
    ASSERT_TRUE(writer.start().ok());

    muxer.failOnWrite(true);
    ASSERT_EQ(writer.write(makePacket(0)).code(), HydrocapErrorCode::MuxFailed);
    muxer.failOnWrite(false); // 封装器"恢复了"也不该被再次调用

    const HydrocapStatus second = writer.write(makePacket(1));
    EXPECT_EQ(second.code(), HydrocapErrorCode::MuxFailed) << "失败状态必须粘住，不能时好时坏";
    EXPECT_EQ(muxer.writeCount(), 1U) << "失败之后仍然往封装器里塞包，第一条错误就会被淹没";
    EXPECT_EQ(writer.failure().code(), HydrocapErrorCode::MuxFailed);
    writer.abort();
}

TEST(PacketWriterTest, AbortRunsOnTheWriterThreadEvenAfterAFailure)
{
    RecordingMuxer muxer;
    session::HydrocapPacketWriter writer{muxer};
    ASSERT_TRUE(writer.start().ok());

    muxer.failOnWrite(true);
    ASSERT_EQ(writer.write(makePacket(0)).code(), HydrocapErrorCode::MuxFailed);

    writer.abort();
    EXPECT_EQ(muxer.abortCount(), 1) << "写盘失败后也必须真的放弃文件，否则半成品留在磁盘上";
    ASSERT_EQ(muxer.abortThreads().size(), 1U);
    EXPECT_EQ(muxer.abortThreads(), muxer.writeThreads()) << "abort 也要遵守线程亲和";
    EXPECT_FALSE(writer.running());
}

TEST(PacketWriterTest, FinalizeFailureIsReportedAndThreadStops)
{
    RecordingMuxer muxer;
    session::HydrocapPacketWriter writer{muxer};
    ASSERT_TRUE(writer.start().ok());
    ASSERT_TRUE(writer.write(makePacket(0)).ok());

    muxer.failOnFinalize(true);
    const HydrocapStatus status = writer.finalize();
    EXPECT_EQ(status.code(), HydrocapErrorCode::MuxFailed);
    EXPECT_FALSE(writer.running());

    // 线程退出之后再写：明确拒绝，而不是静默丢弃。
    EXPECT_EQ(writer.write(makePacket(1)).code(), HydrocapErrorCode::FailedPrecondition);
}

TEST(PacketWriterTest, RejectsWritesBeforeStart)
{
    RecordingMuxer muxer;
    session::HydrocapPacketWriter writer{muxer};
    EXPECT_EQ(writer.write(makePacket(0)).code(), HydrocapErrorCode::FailedPrecondition);
    EXPECT_EQ(writer.finalize().code(), HydrocapErrorCode::FailedPrecondition);
    EXPECT_EQ(muxer.writeCount(), 0U);
}

TEST(PacketWriterTest, TwoProducersNeverWriteConcurrently)
{
    RecordingMuxer muxer;
    session::HydrocapPacketWriter writer{muxer};
    ASSERT_TRUE(writer.start().ok());

    // 两路采集线程：各写 50 个包，交错进行。
    std::mutex errorMutex;
    std::vector<HydrocapErrorCode> errors;
    const auto produce = [&](int base) {
        for (int index = 0; index < 50; ++index) {
            const HydrocapStatus status = writer.write(makePacket(base + index));
            if (!status.ok()) {
                std::lock_guard lock(errorMutex);
                errors.push_back(status.code());
            }
        }
    };
    std::thread video{produce, 0};
    std::thread audio{produce, 1'000'000};
    video.join();
    audio.join();

    EXPECT_TRUE(errors.empty());
    EXPECT_EQ(muxer.writeCount(), 100U) << "两路的包都必须在 finalize 之前写完";
    EXPECT_EQ(muxer.writeThreads().size(), 1U) << "两个生产者不能变成两个写者";
    ASSERT_TRUE(writer.finalize().ok());
}

} // namespace
} // namespace hydrocap
