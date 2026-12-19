#include "capture/hydrocapdesktopvideosource.h"

#include "capture/fakegrabber.h"
#include "fake/fakeclock.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <mutex>
#include <thread>
#include <vector>

namespace hydrocap::capture {
namespace {

using media::HydrocapMediaTime;
using media::HydrocapRational;

/** @brief 测试用的小区域：16×8，避免频繁分配几 MB 的缓冲。 */
constexpr std::int32_t g_testWidth = 16;
constexpr std::int32_t g_testHeight = 8;
constexpr std::int64_t g_thirtyFpsInterval = 33'333'333;

/**
 * @brief 采集视频帧的替身。
 * @note 线程安全：onVideoFrame 在采集线程上被调用，断言在主线程读。
 */
class HydrocapCollectingSink final : public port::IHydrocapVideoFrameSink {
public:
    /**
     * @brief 构造收集器。
     * @param[in] stopAfter 收满这么多帧后开始拒绝；0 表示永不拒绝。
     * @param[in] rejectCode 拒绝时返回的错误码。
     */
    explicit HydrocapCollectingSink(std::size_t stopAfter = 0,
                                  HydrocapErrorCode rejectCode = HydrocapErrorCode::Cancelled)
        : m_stopAfter(stopAfter)
        , m_rejectCode(rejectCode)
    {
    }

    HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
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

    [[nodiscard]] std::vector<HydrocapMediaTime> pts() const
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
    HydrocapErrorCode m_rejectCode{HydrocapErrorCode::Cancelled}; /**< 拒绝时返回的错误码。 */
    mutable std::mutex m_mutex;                     /**< 保护下面所有字段。 */
    std::size_t m_total{0};                         /**< 已收到帧数。 */
    std::vector<HydrocapMediaTime> m_pts;             /**< 每帧 pts。 */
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
        m_options.frameRate = HydrocapRational{30, 1};
    }

    /**
     * @brief 造一个采集源，等待钩子会把假时钟推进相应时长。
     * @param[in] grabber 后端；为空时创建一个新的假后端。
     * @return 采集源，所有权归调用方。
     */
    std::unique_ptr<HydrocapDesktopVideoSource> makeSource(
        std::unique_ptr<HydrocapScreenGrabber> grabber = nullptr)
    {
        if (grabber == nullptr) {
            auto fake = std::make_unique<test::HydrocapFakeScreenGrabber>();
            grabber = std::move(fake);
        }
        return std::make_unique<HydrocapDesktopVideoSource>(
            std::move(grabber), m_clock, m_options,
            [this](HydrocapMediaTime delta) { m_clock.advance(delta); });
    }

    test::HydrocapFakeClock m_clock;      /**< 手动时钟。 */
    HydrocapGrabRegion m_region{};        /**< 测试区域。 */
    HydrocapDesktopSourceOptions m_options; /**< 采集参数。 */
};

TEST_F(DesktopVideoSourceTest, ReportsFormatAndCapabilitiesBeforeStart)
{
    auto source = makeSource();

    const auto format = source->format();
    EXPECT_EQ(format.width, g_testWidth);
    EXPECT_EQ(format.height, g_testHeight);
    EXPECT_EQ(format.pixelFormat, media::HydrocapPixelFormat::Bgra);
    EXPECT_EQ(format.frameRate, (HydrocapRational{30, 1}));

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
    auto noGrabber = std::make_unique<HydrocapDesktopVideoSource>(
        nullptr, m_clock, m_options, [this](HydrocapMediaTime delta) { m_clock.advance(delta); });
    HydrocapCollectingSink sink;
    EXPECT_EQ(noGrabber->start(sink).code(), HydrocapErrorCode::InvalidArgument);

    m_options.region.width = 0;
    auto emptyRegion = makeSource();
    EXPECT_EQ(emptyRegion->start(sink).code(), HydrocapErrorCode::InvalidArgument);
}

TEST_F(DesktopVideoSourceTest, StartTwiceFailsWithFailedPrecondition)
{
    auto source = makeSource();
    HydrocapCollectingSink sink; // 永不拒绝，一直录

    ASSERT_TRUE(source->start(sink).ok());
    EXPECT_TRUE(source->running());
    EXPECT_EQ(source->start(sink).code(), HydrocapErrorCode::FailedPrecondition);

    EXPECT_TRUE(source->stop().ok());
}

TEST_F(DesktopVideoSourceTest, StopIsIdempotent)
{
    auto source = makeSource();
    HydrocapCollectingSink sink;

    EXPECT_TRUE(source->stop().ok()) << "未启动时 stop 应幂等成功";
    ASSERT_TRUE(source->start(sink).ok());
    EXPECT_TRUE(source->stop().ok());
    EXPECT_TRUE(source->stop().ok());
    EXPECT_FALSE(source->running());
}

TEST_F(DesktopVideoSourceTest, FramesCarryNormalizedPtsAndValidFormat)
{
    auto source = makeSource();
    HydrocapCollectingSink sink(5); // 收 5 帧后拒绝，循环自然结束

    ASSERT_TRUE(source->start(sink).ok());
    ASSERT_TRUE(waitFor([&] { return !source->running(); })) << "采集线程没有按时退出";

    const auto pts = sink.pts();
    ASSERT_EQ(pts.size(), 5U);
    // 首帧 pts = start() 里的预热耗时（假后端几乎为 0，但不是 0）：每帧都带同一个
    // startupOffset，所以第 n 帧是 startup + n × 间隔。
    const auto startup = HydrocapMediaTime{source->startupDelayNs()};
    for (std::size_t index = 0; index < pts.size(); ++index) {
        const auto expected =
            startup + HydrocapMediaTime{static_cast<std::int64_t>(index) * g_thirtyFpsInterval};
        EXPECT_EQ(pts[index], expected) << "第 " << index << " 帧的 pts 应为预热耗时 + n × 间隔";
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
    EXPECT_EQ(source->lastError().code(), HydrocapErrorCode::Cancelled)
        << "收满 5 帧后 sink 拒绝，这是预期终止路径";
}

TEST_F(DesktopVideoSourceTest, StartupDelayIsCountedIntoTheFrameTimestamps)
{
    // DDA 在 start() 里要等桌面真的产出第一帧（实测几十到几百毫秒）。第一帧的内容
    // 出现在这段等待**之后**，所以 pts 必须从"start() 被调用"那一刻起算：首帧 pts =
    // 预热耗时，后续帧在它上面加 n × 间隔。旧实现把 pacer 零点往前挪，首帧 pts=0、
    // 第二帧直接跳到预热之后——开头冻住一整段，画面还整体比声音超前同样的量。
    auto grabber = std::make_unique<test::HydrocapFakeScreenGrabber>();
    grabber->setFirstGrabHook([this] {
        // 真实睡眠让 start() 量到非零预热；假时钟推同样多，保证 pacer 的"现在"
        // 与真实经过的时间一致（否则测出来的是测试时钟的假象）。
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
        m_clock.advance(HydrocapMediaTime{std::chrono::milliseconds{100}});
    });
    auto source = makeSource(std::move(grabber));
    HydrocapCollectingSink sink(3); // 3 帧足够看出节拍

    ASSERT_TRUE(source->start(sink).ok());
    ASSERT_TRUE(waitFor([&] { return !source->running(); }));

    const auto startupNs = source->startupDelayNs();
    EXPECT_GE(startupNs, 90'000'000) << "第一次 grab 睡了 100 ms，预热耗时不该是 0";
    const auto pts = sink.pts();
    ASSERT_GE(pts.size(), 2U);
    EXPECT_EQ(pts[0], HydrocapMediaTime{startupNs})
        << "首帧 pts 应为预热耗时（内容出现在预热之后），不是 0";
    EXPECT_EQ(pts[1], HydrocapMediaTime{startupNs + g_thirtyFpsInterval})
        << "第二帧应与首帧隔一个帧间隔；跳一大格说明 pacer 零点被前移、开头冻住了";
}

TEST_F(DesktopVideoSourceTest, DownstreamRejectionIsReportedVerbatim)
{
    auto source = makeSource();
    HydrocapCollectingSink sink(3, HydrocapErrorCode::IoError);

    ASSERT_TRUE(source->start(sink).ok());
    ASSERT_TRUE(waitFor([&] { return !source->running(); }));

    EXPECT_EQ(sink.count(), 3U) << "拒绝之后不得再交付数据";
    EXPECT_EQ(source->lastError().code(), HydrocapErrorCode::IoError)
        << "错误码必须原样上报，不能被转义成别的码";
    EXPECT_EQ(source->emittedFrames(), 3) << "被拒的那一帧确实产出过，计入产出数";
}

TEST_F(DesktopVideoSourceTest, PrepareFailureIsReportedSynchronously)
{
    auto fake = std::make_unique<test::HydrocapFakeScreenGrabber>();
    fake->failPrepare(true);
    auto source = makeSource(std::move(fake));

    HydrocapCollectingSink sink;
    const auto status = source->start(sink);
    EXPECT_EQ(status.code(), HydrocapErrorCode::DeviceUnavailable);
    EXPECT_FALSE(source->running());
    EXPECT_EQ(sink.count(), 0U);
}

TEST_F(DesktopVideoSourceTest, GrabFailureStopsTheLoop)
{
    auto fake = std::make_unique<test::HydrocapFakeScreenGrabber>();
    fake->failGrab(true);
    auto* raw = fake.get();
    auto source = makeSource(std::move(fake));

    HydrocapCollectingSink sink;
    ASSERT_TRUE(source->start(sink).ok());
    ASSERT_TRUE(waitFor([&] { return !source->running(); })) << "抓屏持续失败时必须自行停止";

    EXPECT_EQ(source->lastError().code(), HydrocapErrorCode::DeviceUnavailable);
    EXPECT_EQ(sink.count(), 0U);
    EXPECT_EQ(raw->grabCalls(), 1) << "失败一次就该停，不该空转刷屏";

    EXPECT_TRUE(source->stop().ok());
}

TEST_F(DesktopVideoSourceTest, NoCallbacksAfterStopReturns)
{
    auto source = makeSource();
    HydrocapCollectingSink sink; // 永不拒绝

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
    HydrocapCollectingSink first(2, HydrocapErrorCode::Cancelled);
    ASSERT_TRUE(source->start(first).ok());
    ASSERT_TRUE(waitFor([&] { return !source->running(); })) << "采集线程没有按时退出";
    EXPECT_EQ(source->lastError().code(), HydrocapErrorCode::Cancelled);

    HydrocapCollectingSink second(3, HydrocapErrorCode::IoError);
    ASSERT_TRUE(source->start(second).ok()) << "自行退出之后必须能重新启动";
    EXPECT_TRUE(source->running());
    ASSERT_TRUE(waitFor([&] { return !source->running(); }));

    EXPECT_EQ(second.count(), 3U);
    EXPECT_EQ(source->emittedFrames(), 3) << "重新启动要从 0 重新计数";
    EXPECT_EQ(source->lastError().code(), HydrocapErrorCode::IoError)
        << "这一轮的终止原因必须是这一轮的，不能还留着上一轮的 Cancelled";
    EXPECT_TRUE(source->stop().ok());
}

TEST_F(DesktopVideoSourceTest, ReleasesBackendOnStop)
{
    auto fake = std::make_unique<test::HydrocapFakeScreenGrabber>();
    auto* raw = fake.get();
    auto source = makeSource(std::move(fake));

    HydrocapCollectingSink sink(2);
    ASSERT_TRUE(source->start(sink).ok());
    ASSERT_TRUE(waitFor([&] { return !source->running(); }));
    ASSERT_TRUE(source->stop().ok());

    EXPECT_EQ(raw->releaseCalls(), 1) << "stop 必须释放抓屏资源，避免句柄悬着";
    EXPECT_EQ(raw->prepareCalls(), 1) << "同一区域不应重复准备";
}

TEST_F(DesktopVideoSourceTest, StartAndStopHooksBracketTheRun)
{
    auto fake = std::make_unique<test::HydrocapFakeScreenGrabber>();
    auto* raw = fake.get();
    // 后端要声明"我自己画点击高亮"，采集源才会把热点表挂到区域上。
    auto counts = std::make_shared<std::pair<int, int>>(0, 0);
    HydrocapClickHotspot hotspotSeen;

    auto source = std::make_unique<HydrocapDesktopVideoSource>(
        std::move(fake), m_clock, m_options,
        [this](HydrocapMediaTime delta) { m_clock.advance(delta); },
        [&counts](HydrocapClickHotspot&) -> HydrocapStatus {
            ++counts->first;
            return {};
        },
        [counts](std::int64_t) -> HydrocapStopFn {
            // 计数写在返回的终点钩子里，不写在这个"造钩子"的函数里：后者在 start()
            // 里就会被调用，旧实现（生成器里直接执行 onStop、返回空函数）会让两种
            // 写法都在 start() 后读到 1，用例就再也抓不到那个 bug。
            return [counts](std::int64_t) { ++counts->second; };
        });
    (void)raw;
    (void)hotspotSeen;

    HydrocapCollectingSink sink(2);
    ASSERT_TRUE(source->start(sink).ok());
    EXPECT_EQ(counts->first, 1) << "起点钩子要在开抓之前跑，否则前面几百毫秒的点击会丢";
    EXPECT_EQ(counts->second, 0) << "停止回调在 start() 里只能被造出来，不能被调用";
    ASSERT_TRUE(waitFor([&] { return !source->running(); }));
    EXPECT_EQ(counts->second, 0)
        << "采集线程自己退出（runs<--2）也不等于 stop() 被调用过，终点钩子只该由 stop() 触发";
    ASSERT_TRUE(source->stop().ok());
    EXPECT_EQ(counts->second, 1) << "终点钩子要在线程退出之后才跑";
}

TEST_F(DesktopVideoSourceTest, FailedStartStillRunsTheStopHook)
{
    // 起点挂上的东西（鼠标钩子）必须在 start 失败时被摘掉，否则它一直留在系统里。
    auto fake = std::make_unique<test::HydrocapFakeScreenGrabber>();
    fake->failPrepare(true);

    int started = 0;
    int stopped = 0;
    auto source = std::make_unique<HydrocapDesktopVideoSource>(
        std::move(fake), m_clock, m_options,
        [this](HydrocapMediaTime delta) { m_clock.advance(delta); },
        [&started](HydrocapClickHotspot&) -> HydrocapStatus {
            ++started;
            return {};
        },
        [&stopped](std::int64_t) -> HydrocapStopFn {
            // 同上：计数放进返回的钩子，生成器里只造不执行。旧实现若在这里就
            // ++stopped，本用例照样会读到 1。
            return [&stopped](std::int64_t) { ++stopped; };
        });

    HydrocapCollectingSink sink(1);
    EXPECT_FALSE(source->start(sink).ok());
    EXPECT_EQ(started, 1);
    EXPECT_EQ(stopped, 1) << "准备失败之后没人会调 stop()，这里必须自己收拾";
}

TEST_F(DesktopVideoSourceTest, StopHookRunsOncePerStart)
{
    // 会话层在暂停续录里复用同一个源：pause() 会停它一次，之后 stop() 还可能再停一次，
    // 中间没有新的 start()。终点回调是"把起点挂上的东西摘掉"（鼠标钩子），
    // 同一个回调跑两遍就是把同一个钩子卸两遍。这里钉住"每个 start 的终点回调只跑一次"。
    int stops = 0;
    auto source = std::make_unique<HydrocapDesktopVideoSource>(
        std::make_unique<test::HydrocapFakeScreenGrabber>(), m_clock, m_options,
        [this](HydrocapMediaTime delta) { m_clock.advance(delta); },
        [](HydrocapClickHotspot&) -> HydrocapStatus { return {}; },
        [&stops](std::int64_t) -> HydrocapStopFn {
            return [&stops](std::int64_t) { ++stops; };
        });

    HydrocapCollectingSink sink(1);
    for (int round = 1; round <= 2; ++round) {
        ASSERT_TRUE(source->start(sink).ok()) << "第 " << round << " 次 start";
        ASSERT_TRUE(waitFor([&] { return !source->running(); })) << "采集线程没有自己退出";
        EXPECT_EQ(stops, round - 1) << "start() 本身不能调用终点回调";

        ASSERT_TRUE(source->stop().ok());
        EXPECT_EQ(stops, round) << "第 " << round << " 次 start 的终点回调要跑且只跑一次";

        ASSERT_TRUE(source->stop().ok()) << "stop() 必须保持幂等";
        EXPECT_EQ(stops, round)
            << "第二次 stop() 不该再跑上一次 start 留下的回调（第 " << round << " 轮）";
    }
}

TEST_F(DesktopVideoSourceTest, FailingStartHookAbortsTheStart)
{
    auto source = std::make_unique<HydrocapDesktopVideoSource>(
        std::make_unique<test::HydrocapFakeScreenGrabber>(), m_clock, m_options,
        [this](HydrocapMediaTime delta) { m_clock.advance(delta); },
        [](HydrocapClickHotspot&) -> HydrocapStatus {
            return {HydrocapErrorCode::PermissionDenied, "假钩子安装失败"};
        },
        [](std::int64_t) -> HydrocapStopFn { return {}; });

    HydrocapCollectingSink sink(1);
    const auto status = source->start(sink);
    EXPECT_EQ(status.code(), HydrocapErrorCode::PermissionDenied) << "起点钩子的失败要原样上报";
    EXPECT_FALSE(source->running());
    EXPECT_EQ(sink.count(), 0U);
}

TEST_F(DesktopVideoSourceTest, ExternalHotspotReplacesTheInternalOne)
{
    // 两张表并存是最隐蔽的一种坏：钩子往 A 表里写得没问题，渲染读的是 B 表，
    // 表现就是"钩子装成功了、画面里一个圈都没有"。这里钉住"只有一张表"。
    hydrocap::capture::HydrocapClickHotspot external;

    m_options.region.clickHighlight.enabled = true;
    auto source = std::make_unique<HydrocapDesktopVideoSource>(
        std::make_unique<test::HydrocapFakeScreenGrabber>(), m_clock, m_options,
        [this](HydrocapMediaTime delta) { m_clock.advance(delta); }, HydrocapStartFn{},
        HydrocapMakeStopFn{}, HydrocapSourceClickWiring{&external});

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
} // namespace hydrocap::capture
