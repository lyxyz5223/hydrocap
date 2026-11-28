#include "capture/wpsrecdesktopvideosource.h"

#include "capture/fakegrabber.h"
#include "fake/fakeclock.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <mutex>
#include <thread>
#include <vector>

namespace wpsrec::capture {
namespace {

using media::WpsRecMediaTime;
using media::WpsRecRational;

/** @brief 测试用的小区域：16×8，避免频繁分配几 MB 的缓冲。 */
constexpr std::int32_t g_testWidth = 16;
constexpr std::int32_t g_testHeight = 8;
constexpr std::int64_t g_thirtyFpsInterval = 33'333'333;

/**
 * @brief 采集视频帧的替身。
 * @note 线程安全：onVideoFrame 在采集线程上被调用，断言在主线程读。
 */
class WpsRecCollectingSink final : public port::IWpsRecVideoFrameSink {
public:
    /**
     * @brief 构造收集器。
     * @param[in] stopAfter 收满这么多帧后开始拒绝；0 表示永不拒绝。
     * @param[in] rejectCode 拒绝时返回的错误码。
     */
    explicit WpsRecCollectingSink(std::size_t stopAfter = 0,
                                  WpsRecErrorCode rejectCode = WpsRecErrorCode::Cancelled)
        : m_stopAfter(stopAfter)
        , m_rejectCode(rejectCode)
    {
    }

    WpsRecStatus onVideoFrame(const media::WpsRecVideoFrame& frame) override
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        ++m_total;
        m_pts.push_back(frame.pts());
        m_valid.push_back(frame.valid());
        m_widths.push_back(frame.format().width);
        m_strides.push_back(frame.planes().empty() ? 0 : frame.planes()[0].stride);
        if (m_stopAfter != 0 && m_total >= m_stopAfter) {
            return {m_rejectCode, "测试：下游拒绝"};
        }
        return {};
    }

    [[nodiscard]] std::size_t count() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_total;
    }

    [[nodiscard]] std::vector<WpsRecMediaTime> pts() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_pts;
    }

    [[nodiscard]] std::vector<bool> validFlags() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_valid;
    }

    [[nodiscard]] std::vector<std::int32_t> widths() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_widths;
    }

    [[nodiscard]] std::vector<std::ptrdiff_t> strides() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_strides;
    }

private:
    std::size_t m_stopAfter{0};                     /**< 收满多少帧后开始拒绝。 */
    WpsRecErrorCode m_rejectCode{WpsRecErrorCode::Cancelled}; /**< 拒绝时返回的错误码。 */
    mutable std::mutex m_mutex;                     /**< 保护下面所有字段。 */
    std::size_t m_total{0};                         /**< 已收到帧数。 */
    std::vector<WpsRecMediaTime> m_pts;             /**< 每帧 pts。 */
    std::vector<bool> m_valid;                      /**< 每帧结构性自检结果。 */
    std::vector<std::int32_t> m_widths;             /**< 每帧宽度。 */
    std::vector<std::ptrdiff_t> m_strides;          /**< 每帧行跨度。 */
};

/**
 * @brief 轮询等待条件成立。
 * @param[in] predicate 条件。
 * @param[in] timeout   超时。
 * @return true 表示条件在超时前成立。
 */
template <typename Predicate>
bool waitFor(Predicate predicate, std::chrono::milliseconds timeout = std::chrono::milliseconds(2000))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

/**
 * @brief 测试夹具：假后端 + 假时钟 + "立即返回并推进假时钟"的等待钩子。
 * @note 等待钩子把真实睡眠省掉，于是采集循环在几微秒内就能跑完几十帧，测试既快又确定。
 */
class DesktopVideoSourceTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        m_region.x = 0;
        m_region.y = 0;
        m_region.width = g_testWidth;
        m_region.height = g_testHeight;
        m_region.drawCursor = true;

        m_options.sourceId = "fake:desktop";
        m_options.region = m_region;
        m_options.frameRate = WpsRecRational{30, 1};
    }

    /**
     * @brief 造一个采集源，等待钩子会把假时钟推进相应时长。
     * @param[in] grabber 后端；为空时创建一个新的假后端。
     * @return 采集源，所有权归调用方。
     */
    std::unique_ptr<WpsRecDesktopVideoSource> makeSource(
        std::unique_ptr<WpsRecScreenGrabber> grabber = nullptr)
    {
        if (grabber == nullptr) {
            auto fake = std::make_unique<test::WpsRecFakeScreenGrabber>();
            grabber = std::move(fake);
        }
        return std::make_unique<WpsRecDesktopVideoSource>(
            std::move(grabber), m_clock, m_options,
            [this](WpsRecMediaTime delta) { m_clock.advance(delta); });
    }

    test::WpsRecFakeClock m_clock;      /**< 手动时钟。 */
    WpsRecGrabRegion m_region{};        /**< 测试区域。 */
    WpsRecDesktopSourceOptions m_options; /**< 采集参数。 */
};

TEST_F(DesktopVideoSourceTest, ReportsFormatAndCapabilitiesBeforeStart)
{
    auto source = makeSource();

    const auto format = source->format();
    EXPECT_EQ(format.width, g_testWidth);
    EXPECT_EQ(format.height, g_testHeight);
    EXPECT_EQ(format.pixelFormat, media::WpsRecPixelFormat::Bgra);
    EXPECT_EQ(format.frameRate, (WpsRecRational{30, 1}));

    const auto caps = source->capabilities();
    EXPECT_TRUE(caps.supportsRegion);
    EXPECT_TRUE(caps.supportsCursorToggle);
    EXPECT_FALSE(caps.hardwareAccelerated) << "假后端不是 GPU 路径";
    EXPECT_EQ(caps.maxFps, 60);

    EXPECT_EQ(source->sourceId(), "fake:desktop");
    EXPECT_FALSE(source->running());
    EXPECT_EQ(source->format().valid(), true);
}

TEST_F(DesktopVideoSourceTest, RejectsMissingGrabberAndInvalidRegion)
{
    auto noGrabber = std::make_unique<WpsRecDesktopVideoSource>(
        nullptr, m_clock, m_options, [this](WpsRecMediaTime delta) { m_clock.advance(delta); });
    WpsRecCollectingSink sink;
    EXPECT_EQ(noGrabber->start(sink).code(), WpsRecErrorCode::InvalidArgument);

    m_options.region.width = 0;
    auto emptyRegion = makeSource();
    EXPECT_EQ(emptyRegion->start(sink).code(), WpsRecErrorCode::InvalidArgument);
}

TEST_F(DesktopVideoSourceTest, StartTwiceFailsWithFailedPrecondition)
{
    auto source = makeSource();
    WpsRecCollectingSink sink; // 永不拒绝，一直录

    ASSERT_TRUE(source->start(sink).ok());
    EXPECT_TRUE(source->running());
    EXPECT_EQ(source->start(sink).code(), WpsRecErrorCode::FailedPrecondition);

    EXPECT_TRUE(source->stop().ok());
}

TEST_F(DesktopVideoSourceTest, StopIsIdempotent)
{
    auto source = makeSource();
    WpsRecCollectingSink sink;

    EXPECT_TRUE(source->stop().ok()) << "未启动时 stop 应幂等成功";
    ASSERT_TRUE(source->start(sink).ok());
    EXPECT_TRUE(source->stop().ok());
    EXPECT_TRUE(source->stop().ok());
    EXPECT_FALSE(source->running());
}

TEST_F(DesktopVideoSourceTest, FramesCarryNormalizedPtsAndValidFormat)
{
    auto source = makeSource();
    WpsRecCollectingSink sink(5); // 收 5 帧后拒绝，循环自然结束

    ASSERT_TRUE(source->start(sink).ok());
    ASSERT_TRUE(waitFor([&] { return !source->running(); })) << "采集线程没有按时退出";

    const auto pts = sink.pts();
    ASSERT_EQ(pts.size(), 5U);
    for (std::size_t index = 0; index < pts.size(); ++index) {
        EXPECT_EQ(pts[index], WpsRecMediaTime{static_cast<std::int64_t>(index) * g_thirtyFpsInterval})
            << "第 " << index << " 帧的 pts 应为 n × 间隔";
    }
    for (const bool ok : sink.validFlags()) {
        EXPECT_TRUE(ok) << "帧结构性自检失败（平面数/缓冲/格式）";
    }
    for (const std::int32_t width : sink.widths()) {
        EXPECT_EQ(width, g_testWidth);
    }
    for (const std::ptrdiff_t stride : sink.strides()) {
        EXPECT_EQ(stride, static_cast<std::ptrdiff_t>(g_testWidth) * 4);
    }
    EXPECT_EQ(source->emittedFrames(), 5);
    EXPECT_EQ(source->lastError().code(), WpsRecErrorCode::Cancelled)
        << "收满 5 帧后 sink 拒绝，这是预期终止路径";
}

TEST_F(DesktopVideoSourceTest, DownstreamRejectionIsReportedVerbatim)
{
    auto source = makeSource();
    WpsRecCollectingSink sink(3, WpsRecErrorCode::IoError);

    ASSERT_TRUE(source->start(sink).ok());
    ASSERT_TRUE(waitFor([&] { return !source->running(); }));

    EXPECT_EQ(sink.count(), 3U) << "拒绝之后不得再交付数据";
    EXPECT_EQ(source->lastError().code(), WpsRecErrorCode::IoError)
        << "错误码必须原样上报，不能被转义成别的码";
    EXPECT_EQ(source->emittedFrames(), 3) << "被拒的那一帧确实产出过，计入产出数";
}

TEST_F(DesktopVideoSourceTest, PrepareFailureIsReportedSynchronously)
{
    auto fake = std::make_unique<test::WpsRecFakeScreenGrabber>();
    fake->failPrepare(true);
    auto source = makeSource(std::move(fake));

    WpsRecCollectingSink sink;
    const auto status = source->start(sink);
    EXPECT_EQ(status.code(), WpsRecErrorCode::DeviceUnavailable);
    EXPECT_FALSE(source->running());
    EXPECT_EQ(sink.count(), 0U);
}

TEST_F(DesktopVideoSourceTest, GrabFailureStopsTheLoop)
{
    auto fake = std::make_unique<test::WpsRecFakeScreenGrabber>();
    fake->failGrab(true);
    auto* raw = fake.get();
    auto source = makeSource(std::move(fake));

    WpsRecCollectingSink sink;
    ASSERT_TRUE(source->start(sink).ok());
    ASSERT_TRUE(waitFor([&] { return !source->running(); })) << "抓屏持续失败时必须自行停止";

    EXPECT_EQ(source->lastError().code(), WpsRecErrorCode::DeviceUnavailable);
    EXPECT_EQ(sink.count(), 0U);
    EXPECT_EQ(raw->grabCalls(), 1) << "失败一次就该停，不该空转刷屏";

    EXPECT_TRUE(source->stop().ok());
}

TEST_F(DesktopVideoSourceTest, NoCallbacksAfterStopReturns)
{
    auto source = makeSource();
    WpsRecCollectingSink sink; // 永不拒绝

    ASSERT_TRUE(source->start(sink).ok());
    ASSERT_TRUE(waitFor([&] { return sink.count() >= 2; }));

    ASSERT_TRUE(source->stop().ok());
    const std::size_t afterStop = sink.count();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    EXPECT_EQ(sink.count(), afterStop) << "stop() 返回后不允许再触碰 sink";
}

TEST_F(DesktopVideoSourceTest, StartAgainAfterTheLoopExitedOnItsOwn)
{
    // 采集线程会因为下游拒绝自行退出（m_running 变 false），但这条 std::thread 仍然 joinable。
    // 此时直接再 start() 而不先 stop()，如果 start() 不回收旧线程，就会对 joinable 的
    // std::thread 赋值 → std::terminate，整个进程带走。这条用例的存在本身就是那个断言。
    auto source = makeSource();
    WpsRecCollectingSink first(2, WpsRecErrorCode::Cancelled);
    ASSERT_TRUE(source->start(first).ok());
    ASSERT_TRUE(waitFor([&] { return !source->running(); })) << "采集线程没有按时退出";
    EXPECT_EQ(source->lastError().code(), WpsRecErrorCode::Cancelled);

    WpsRecCollectingSink second(3, WpsRecErrorCode::IoError);
    ASSERT_TRUE(source->start(second).ok()) << "自行退出之后必须能重新启动";
    EXPECT_TRUE(source->running());
    ASSERT_TRUE(waitFor([&] { return !source->running(); }));

    EXPECT_EQ(second.count(), 3U);
    EXPECT_EQ(source->emittedFrames(), 3) << "重新启动要从 0 重新计数";
    EXPECT_EQ(source->lastError().code(), WpsRecErrorCode::IoError)
        << "这一轮的终止原因必须是这一轮的，不能还留着上一轮的 Cancelled";
    EXPECT_TRUE(source->stop().ok());
}

TEST_F(DesktopVideoSourceTest, ReleasesBackendOnStop)
{
    auto fake = std::make_unique<test::WpsRecFakeScreenGrabber>();
    auto* raw = fake.get();
    auto source = makeSource(std::move(fake));

    WpsRecCollectingSink sink(2);
    ASSERT_TRUE(source->start(sink).ok());
    ASSERT_TRUE(waitFor([&] { return !source->running(); }));
    ASSERT_TRUE(source->stop().ok());

    EXPECT_EQ(raw->releaseCalls(), 1) << "stop 必须释放抓屏资源，避免句柄悬着";
    EXPECT_EQ(raw->prepareCalls(), 1) << "同一区域不应重复准备";
}

TEST_F(DesktopVideoSourceTest, StartAndStopHooksBracketTheRun)
{
    auto fake = std::make_unique<test::WpsRecFakeScreenGrabber>();
    auto* raw = fake.get();
    // 后端要声明"我自己画点击高亮"，采集源才会把热点表挂到区域上。
    auto counts = std::make_shared<std::pair<int, int>>(0, 0);
    WpsRecClickHotspot hotspotSeen;

    auto source = std::make_unique<WpsRecDesktopVideoSource>(
        std::move(fake), m_clock, m_options,
        [this](WpsRecMediaTime delta) { m_clock.advance(delta); },
        [&counts](WpsRecClickHotspot&) -> WpsRecStatus {
            ++counts->first;
            return {};
        },
        [&counts] { ++counts->second; });
    (void)raw;
    (void)hotspotSeen;

    WpsRecCollectingSink sink(2);
    ASSERT_TRUE(source->start(sink).ok());
    EXPECT_EQ(counts->first, 1) << "起点钩子要在开抓之前跑，否则前面几百毫秒的点击会丢";
    ASSERT_TRUE(waitFor([&] { return !source->running(); }));
    ASSERT_TRUE(source->stop().ok());
    EXPECT_EQ(counts->second, 1) << "终点钩子要在线程退出之后才跑";
}

TEST_F(DesktopVideoSourceTest, FailedStartStillRunsTheStopHook)
{
    // 起点挂上的东西（鼠标钩子）必须在 start 失败时被摘掉，否则它一直留在系统里。
    auto fake = std::make_unique<test::WpsRecFakeScreenGrabber>();
    fake->failPrepare(true);

    int started = 0;
    int stopped = 0;
    auto source = std::make_unique<WpsRecDesktopVideoSource>(
        std::move(fake), m_clock, m_options,
        [this](WpsRecMediaTime delta) { m_clock.advance(delta); },
        [&started](WpsRecClickHotspot&) -> WpsRecStatus {
            ++started;
            return {};
        },
        [&stopped] { ++stopped; });

    WpsRecCollectingSink sink(1);
    EXPECT_FALSE(source->start(sink).ok());
    EXPECT_EQ(started, 1);
    EXPECT_EQ(stopped, 1) << "准备失败之后没人会调 stop()，这里必须自己收拾";
}

TEST_F(DesktopVideoSourceTest, FailingStartHookAbortsTheStart)
{
    auto source = std::make_unique<WpsRecDesktopVideoSource>(
        std::make_unique<test::WpsRecFakeScreenGrabber>(), m_clock, m_options,
        [this](WpsRecMediaTime delta) { m_clock.advance(delta); },
        [](WpsRecClickHotspot&) -> WpsRecStatus {
            return {WpsRecErrorCode::PermissionDenied, "假钩子安装失败"};
        },
        [] {});

    WpsRecCollectingSink sink(1);
    const auto status = source->start(sink);
    EXPECT_EQ(status.code(), WpsRecErrorCode::PermissionDenied) << "起点钩子的失败要原样上报";
    EXPECT_FALSE(source->running());
    EXPECT_EQ(sink.count(), 0U);
}

TEST_F(DesktopVideoSourceTest, ExternalHotspotReplacesTheInternalOne)
{
    // 两张表并存是最隐蔽的一种坏：钩子往 A 表里写得没问题，渲染读的是 B 表，
    // 表现就是"钩子装成功了、画面里一个圈都没有"。这里钉住"只有一张表"。
    wpsrec::capture::WpsRecClickHotspot external;

    m_options.region.clickHighlight.enabled = true;
    auto source = std::make_unique<WpsRecDesktopVideoSource>(
        std::make_unique<test::WpsRecFakeScreenGrabber>(), m_clock, m_options,
        [this](WpsRecMediaTime delta) { m_clock.advance(delta); }, WpsRecStartFn{},
        WpsRecStopFn{}, WpsRecSourceClickWiring{&external});

    EXPECT_EQ(&source->clickHotspot(), &external) << "外部给了表就必须用外部的";
}

TEST_F(DesktopVideoSourceTest, InternalHotspotIsUsedWhenNoExternalOneIsGiven)
{
    auto source = makeSource();
    // 没给外部表时仍然是可用的表（而不是空指针），渲染照常跑。
    EXPECT_NO_THROW((void)source->clickHotspot());
    EXPECT_EQ(source->clickHotspot().size(), 0U);
}

} // namespace
} // namespace wpsrec::capture
