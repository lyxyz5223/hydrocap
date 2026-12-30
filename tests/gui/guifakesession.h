#pragma once

/**
 * @file guifakesession.h
 * @brief GUI 控制器测试用的假会话与假工厂：按剧本发出与真内核同样的回调序列。
 *
 * 它存在的理由不是"不想开设备"，而是**顺序**：真内核在 `start()` 内部同步发
 * `Preparing`，失败时再发 `onError` + `Failed`，这些回调经 QueuedConnection 排在
 * UI 线程的队列里。"start 失败后界面倒回准备中、再弹第二个窗"这个缺陷只有把
 * 回调顺序复现出来才测得到。
 *
 * 剧本与 `src/session/hydrocaprecordingsession.cpp` 对齐：
 *   * 成功：Preparing → Recording；
 *   * start 失败：Preparing → onError → Failed，`start()` 返回错误；
 *   * 停止：Finalizing → Completed + onCompleted，`stop()` 返回产物；
 *   * 已经失败后 stop()：只清理并原样交回首个错误（不发新状态）。
 */

#include "hydrocap/port/ihydrocapfactories.h"
#include "hydrocap/port/ihydrocapsession.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace hydrocap::test {

/**
 * @brief 可编排的录制会话替身。
 */
class HydrocapFakeGuiSession final : public port::IHydrocapRecordingSession {
public:
    /** @brief 本次会话的剧本。 */
    enum class Mode {
        Succeed,       /**< start 成功进入 Recording。 */
        FailOnStart,   /**< start 在 openPipeline 阶段失败。 */
        FailOnPrepare, /**< prepare 在装配阶段失败。 */
        SlowPrepare,   /**< prepare 阻塞 300 ms，用来验证准备期间界面仍能处理事件。 */
    };

    /**
     * @brief 构造。
     * @param[in] mode 剧本。
     */
    explicit HydrocapFakeGuiSession(Mode mode) noexcept
        : m_mode(mode)
    {
    }

    void attach(port::IHydrocapSessionObserver* observer) override
    {
        m_observer.store(observer, std::memory_order_release);
    }

    HydrocapStatus prepare() override
    {
        ++m_prepareCalls;
        if (m_mode == Mode::FailOnPrepare) {
            return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable,
                                "fake: 编码器不可用（prepare 阶段失败）"};
        }
        if (m_mode == Mode::SlowPrepare) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
        m_state.store(port::HydrocapSessionState::Preparing, std::memory_order_release);
        return {};
    }

    HydrocapStatus start() override
    {
        ++m_startCalls;
        m_state.store(port::HydrocapSessionState::Preparing, std::memory_order_release);
        notify(port::HydrocapSessionState::Preparing);

        if (m_mode == Mode::FailOnStart) {
            const HydrocapStatus failure{HydrocapErrorCode::IoError,
                                       "fake: 输出目录不可写（start 阶段失败）"};
            fail(failure);
            return failure;
        }

        m_state.store(port::HydrocapSessionState::Recording, std::memory_order_release);
        notify(port::HydrocapSessionState::Recording);
        return {};
    }

    HydrocapStatus pause() override
    {
        const auto current = m_state.load(std::memory_order_acquire);
        if (current != port::HydrocapSessionState::Recording) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                "fake: pause() requires Recording"};
        }
        m_state.store(port::HydrocapSessionState::Paused, std::memory_order_release);
        notify(port::HydrocapSessionState::Paused);
        return {};
    }

    HydrocapStatus resume() override
    {
        const auto current = m_state.load(std::memory_order_acquire);
        if (current != port::HydrocapSessionState::Paused) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                "fake: resume() requires Paused"};
        }
        // 与真内核一致：恢复发的是 Recording 这一跳，界面正是靠它把"已暂停"改回来。
        m_state.store(port::HydrocapSessionState::Recording, std::memory_order_release);
        notify(port::HydrocapSessionState::Recording);
        return {};
    }

    HydrocapResult<port::HydrocapSessionResult> stop() override
    {
        const port::HydrocapSessionState current = m_state.load(std::memory_order_acquire);
        if (current == port::HydrocapSessionState::Completed
            || current == port::HydrocapSessionState::Idle) {
            // 与真内核的 default 分支一致：没有活动会话时不重跑一遍保存，直接报状态错误。
            // 关窗路径（shutdown）会对着已经收完的会话再调一次 stop()，靠的就是这一条。
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                "fake: stop() requires an active session"};
        }
        if (current == port::HydrocapSessionState::Failed) {
            // 契约：已经失败时 stop() 只清理，原样交回首个错误，不发新状态。
            // 但"只清理"在真内核里是 teardown()：join 两条采集线程、关两个编码器、
            // abort 封装器，全是同步等待。这里照样能按住，用来验它在哪个线程上跑。
            waitAtStopGate();
            return m_firstError;
        }

        m_state.store(port::HydrocapSessionState::Finalizing, std::memory_order_release);
        notify(port::HydrocapSessionState::Finalizing);

        // 真内核在 Finalizing 上要待几百毫秒到数秒（flush + finalize + 换封装），
        // 需要观察这一段的用例把闸门设成 StopHold::AtFinalizing。
        if (m_stopHold == StopHold::AtFinalizing) {
            waitAtStopGate();
        }

        // 内核发完 Finalizing 紧接着就 transition(Completed)，两个事件几乎同时入队；
        // `stop()` 还要做完换封装才返回结果。这里照同样的顺序走，不故意把它拉长。
        m_state.store(port::HydrocapSessionState::Completed, std::memory_order_release);
        notify(port::HydrocapSessionState::Completed);

        // 按在"已经 Completed、但还没返回结果"这里：此刻 UI 一条事件都还没处理，
        // 而会话状态已经是 Completed。这正是"保存很快"的真实时序。
        if (m_stopHold != StopHold::AtFinalizing) {
            waitAtStopGate();
        }

        port::HydrocapSessionResult result;
        result.outputPath = m_outputPath;
        if (auto* observer = m_observer.load(std::memory_order_acquire)) {
            observer->onCompleted(result);
        }
        return result;
    }

    [[nodiscard]] port::HydrocapSessionState state() const noexcept override
    {
        return m_state.load(std::memory_order_acquire);
    }

    [[nodiscard]] port::HydrocapSessionStats stats() const noexcept override { return m_stats; }

    /**
     * @brief 让之后的 stats() 返回这组值。
     * @param[in] stats 已录制时长、帧数、字节数、帧率。
     * @note 不加锁：`stats()` 由控制器的 `poll()` 在 UI 线程调用，测试也在同一个线程
     *       写它（QTimer 回调不会与测试代码并发）。
     */
    void setStats(const port::HydrocapSessionStats& stats) noexcept { m_stats = stats; }

    [[nodiscard]] std::filesystem::path outputPath() const override { return m_outputPath; }

    /** @brief prepare() 被调用过几次。 */
    [[nodiscard]] int prepareCalls() const noexcept { return m_prepareCalls; }

    /** @brief start() 被调用过几次。 */
    [[nodiscard]] int startCalls() const noexcept { return m_startCalls; }

    /**
     * @brief 保存可以被按住的位置。
     */
    enum class StopHold {
        AfterCompleted, /**< 已经 Completed、`stop()` 还没返回（"保存很快"的真实瞬间）。 */
        AtFinalizing,   /**< 刚发完 Finalizing，内核还在 flush/finalize（要几百毫秒到数秒）。 */
    };

    /**
     * @brief 让下一次 stop() 在指定位置停住，直到 releaseStop()。
     * @param[in] where 停在哪里；默认 `AfterCompleted`。
     * @note 用来观察两个瞬间：①"已经 Completed、记录必须写 finalizing"；②"保存进行中"。
     *       失败态的 stop()（teardown 等价物）同样会被按住，用来验它跑在哪个线程上。
     */
    void blockNextStop(StopHold where = StopHold::AfterCompleted) noexcept
    {
        std::lock_guard gate(m_stopGate);
        m_stopGateOpen = false;
        m_stopEntered = false;
        m_stopHold = where;
    }

    /**
     * @brief 等 stop() 走到被按住的那一点。
     * @param[in] timeoutMs 上限。
     * @return 是否等到了。超时多半是控制器压根没派保存线程。
     */
    [[nodiscard]] bool waitStopEntered(int timeoutMs = 5000)
    {
        std::unique_lock gate(m_stopGate);
        return m_stopCv.wait_for(gate, std::chrono::milliseconds(timeoutMs),
                                 [this] { return m_stopEntered; });
    }

    /** @brief 放行被 blockNextStop() 按住的保存。 */
    void releaseStop()
    {
        {
            std::lock_guard gate(m_stopGate);
            m_stopGateOpen = true;
        }
        m_stopCv.notify_all();
    }

    /**
     * @brief 从外部制造一次录制期失败，发出与内核相同的一对回调。
     * @param[in] status      错误原因。
     * @param[in] reportError 是否发 onError；传 false 模拟"onError 没送到"，
     *                        用来验证控制器会退回去用 stop() 的返回值。
     */
    void failNow(const HydrocapStatus& status, bool reportError = true)
    {
        if (reportError) {
            fail(status);
            return;
        }
        m_firstError = status;
        m_state.store(port::HydrocapSessionState::Failed, std::memory_order_release);
        notify(port::HydrocapSessionState::Failed);
    }

    /** @brief 从外部制造一条运行期非致命告警，不改变会话状态。 */
    void warnNow(const HydrocapStatus& warning)
    {
        if (auto* observer = m_observer.load(std::memory_order_acquire)) {
            observer->onWarning(warning);
        }
    }

private:
    /**
     * @brief 保存闸门：默认直接通过，`blockNextStop()` 之后按住。
     * @note 上限 1 秒。按住期间如果 stop() 被压在 UI 线程上，用例表现为"超时后继续"
     *       （断言变红），而不是把整个测试挂死。
     */
    void waitAtStopGate()
    {
        std::unique_lock gate(m_stopGate);
        m_stopEntered = true;
        m_stopCv.notify_all();
        m_stopCv.wait_for(gate, std::chrono::milliseconds(1000),
                          [this] { return m_stopGateOpen; });
    }

    void fail(const HydrocapStatus& status)
    {
        m_firstError = status;
        if (auto* observer = m_observer.load(std::memory_order_acquire)) {
            observer->onError(status);
        }
        m_state.store(port::HydrocapSessionState::Failed, std::memory_order_release);
        notify(port::HydrocapSessionState::Failed);
    }

    void notify(port::HydrocapSessionState state)
    {
        if (auto* observer = m_observer.load(std::memory_order_acquire)) {
            observer->onStateChanged(state);
        }
    }

    Mode m_mode;
    int m_prepareCalls{0};             /**< prepare() 调用次数，验证倒计时前预初始化。 */
    int m_startCalls{0};               /**< start() 调用次数，验证 start 没有重复装配。 */
    std::atomic<port::HydrocapSessionState> m_state{port::HydrocapSessionState::Idle};
    std::atomic<port::IHydrocapSessionObserver*> m_observer{nullptr};
    HydrocapStatus m_firstError{};
    port::HydrocapSessionStats m_stats{};
    std::filesystem::path m_outputPath{L"fake-output.mp4"};
    std::mutex m_stopGate;             /**< 保护下面三个标志。 */
    std::condition_variable m_stopCv;  /**< 保存暂停/放行与"已进入保存"的通知。 */
    bool m_stopGateOpen{true};         /**< 默认不拦；blockNextStop() 关一次。 */
    bool m_stopEntered{false};         /**< stop() 是否已经走到被按住的那一点。 */
    StopHold m_stopHold{StopHold::AfterCompleted}; /**< 这次按在哪里。 */
};

/**
 * @brief 造 HydrocapFakeGuiSession 的工厂替身。
 */
class HydrocapFakeGuiSessionFactory final : public port::IHydrocapSessionFactory {
public:
    /**
     * @brief 构造。
     * @param[in] mode 之后每个会话都用这个剧本。
     */
    explicit HydrocapFakeGuiSessionFactory(HydrocapFakeGuiSession::Mode mode) noexcept
        : m_mode(mode)
    {
    }

    HydrocapResult<std::unique_ptr<port::IHydrocapRecordingSession>> create(
        const config::HydrocapRecordingConfig& config) override
    {
        m_frameRate = config.video.format.frameRate;
        m_video = config.video;
        m_videoOverlay = config.videoOverlay;
        ++m_created;
        auto session = std::make_unique<HydrocapFakeGuiSession>(m_mode);
        m_last = session.get();
        return std::unique_ptr<port::IHydrocapRecordingSession>{std::move(session)};
    }

    /** @brief 被创建过几次会话。 */
    [[nodiscard]] int created() const noexcept { return m_created; }
    // 与 last() 一样，在窗口收到后台 prepare 的完成通知后读取。
    [[nodiscard]] media::HydrocapRational frameRate() const noexcept { return m_frameRate; }
    [[nodiscard]] const config::HydrocapVideoTrackConfig& video() const noexcept { return m_video; }
    [[nodiscard]] const std::shared_ptr<port::IHydrocapVideoProcessor>& videoOverlay() const noexcept
    {
        return m_videoOverlay;
    }

    /** @brief 之后的会话改用另一种剧本；用来在同一个 harness 里制造 prepare 失败。 */
    void setMode(HydrocapFakeGuiSession::Mode mode) noexcept { m_mode = mode; }

    /**
     * @brief 最近造出来的那个会话。
     * @return 裸指针；**只在控制器还持有它时有效**（保存完成之前）。
     */
    [[nodiscard]] HydrocapFakeGuiSession* last() const noexcept { return m_last; }

private:
    HydrocapFakeGuiSession::Mode m_mode;
    media::HydrocapRational m_frameRate{};
    config::HydrocapVideoTrackConfig m_video;
    std::shared_ptr<port::IHydrocapVideoProcessor> m_videoOverlay;
    int m_created{0};
    HydrocapFakeGuiSession* m_last{nullptr};
};

} // namespace hydrocap::test
