#pragma once

/**
 * @file wpsrecdesktopvideosource.h
 * @brief 桌面视频采集源：把任意 WpsRecScreenGrabber 变成 IWpsRecVideoSource。
 *
 * 这个类只做四件事：节奏（定帧率）、时间戳（归一化 pts）、生命周期（start/stop/join）、
 * 以及把抓屏错误原样上报。画面怎么抓、走不走 GPU，全部由注入的后端决定。
 *
 * 因此它可以在没有屏幕的机器上被完整测试：注入假后端 + 假时钟 + 假等待即可。
 */

#include "capture/wpsrecclickhighlight.h"
#include "capture/wpsrecframepacer.h"
#include "capture/wpsrecscreengrabber.h"
#include "wpsrec/media/wpsrecvideoformat.h"
#include "wpsrec/port/iwpsrecclock.h"
#include "wpsrec/port/iwpsrecmediasource.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace wpsrec::capture {

/**
 * @brief 采集源的构造参数。
 */
struct WpsRecDesktopSourceOptions {
    std::string sourceId{"gdi:desktop"};              /**< 稳定标识，日志与配置回填用。 */
    WpsRecGrabRegion region{};                        /**< 目标区域，必须有效。 */
    media::WpsRecRational frameRate{30, 1};           /**< 目标帧率，必须有效。 */
};

/**
 * @brief 等待钩子：把"睡到某个时间点"抽出来，测试可注入"立即返回并推进假时钟"。
 * @note 默认实现按不超过 5ms 的切片睡眠，这样 stop() 不必等满一整帧才退出。
 */
using WpsRecWaitFn = std::function<void(media::WpsRecMediaTime)>;

/**
 * @brief 采集起点钩子：`start()` 在开抓之前调用一次。
 * @param[in] hotspot 采集源**自己的**热点表（渲染就靠它）。钩子实现可以往里写，
 *                    也可以把一个外部表的指针转交给采集源——见 `WpsRecSourceClickWiring`。
 * @return 失败即中止本次采集：`start()` 原样返回该状态。
 * @note 为什么在这里而不是构造时挂钩子：钩子必须挂在**有消息循环的线程**上，
 *       而采集线程天然没有消息循环。`start()` 在采集线程之外调用（GUI 主线程），
 *       正好是有消息循环的那条线程。
 */
using WpsRecStartFn = std::function<WpsRecStatus(WpsRecClickHotspot& hotspot)>;

/**
 * @brief 采集终点钩子：在 `stop()` 收完线程之后调用一次。
 * @note 与 `WpsRecStartFn` 配对，用来卸钩子。必须幂等——`stop()` 本身是幂等的。
 */
using WpsRecStopFn = std::function<void()>;

/**
 * @brief 把"谁填热点表"接进采集源。
 *
 * 采集源内部有一张热点表（`clickHotspot()`），但它**只能被采集源自己看到**——鼠标钩子却
 * 要挂在 UI 线程上，而 UI 线程手里拿到的必须是同一条表。早先的写法是让 `onStart` 收到
 * 采集源那张表、由入口去写它，结果入口写的是**入口自己那张**，两张表谁也不懂谁，
 * 点击光圈永远画不出来（"钩子装成功了、圈一个没有"）。
 *
 * 所以改成显式移交：`hotspot` 不为空时，采集源**不再用内部那张**，改用它指的那张。
 * 表的生命周期由调用方保证（覆盖整段录制）。
 */
struct WpsRecSourceClickWiring {
    WpsRecClickHotspot* hotspot{nullptr}; /**< 外部热点表；空表示用采集源内部那张。 */
};

/**
 * @brief 桌面采集源。
 */
class WpsRecDesktopVideoSource final : public port::IWpsRecVideoSource {
public:
    /**
     * @brief 构造采集源（不占用任何设备，设备在 start() 时才被碰）。
     * @param[in] grabber  抓屏后端，所有权转交；为空时 start() 返回 InvalidArgument。
     * @param[in] clock    单调时钟，用于节奏与 pts，生命周期必须长于本对象。
     * @param[in] options  区域、帧率、标识。
     * @param[in] wait     等待钩子；为空表示使用真实睡眠。注入的钩子必须真的推进
     *                     注入时钟，否则采集线程会忙等。
     * @param[in] onStart  采集起点钩子，可为空；用来挂点击来源（见 `WpsRecStartFn`）。
     * @param[in] onStop   采集终点钩子，可为空；用来卸掉 `onStart` 挂的东西。
     * @param[in] wiring   点击表的移交方式；`hotspot` 非空就改用它，见 `WpsRecSourceClickWiring`。
     */
    WpsRecDesktopVideoSource(std::unique_ptr<WpsRecScreenGrabber> grabber,
                             port::IWpsRecClock& clock,
                             WpsRecDesktopSourceOptions options,
                             WpsRecWaitFn wait = {},
                             WpsRecStartFn onStart = {},
                             WpsRecStopFn onStop = {},
                             WpsRecSourceClickWiring wiring = {});

    ~WpsRecDesktopVideoSource() override;

    WpsRecDesktopVideoSource(const WpsRecDesktopVideoSource&) = delete;
    WpsRecDesktopVideoSource& operator=(const WpsRecDesktopVideoSource&) = delete;

    /**
     * @brief 开始采集，帧将异步推给 sink。
     * @param[in] sink 下游出口，生命周期必须覆盖运行期间。
     * @return 成功返回 Ok；已在运行返回 FailedPrecondition；区域非法返回 InvalidArgument；
     *         后端准备失败时原样返回其错误码（DeviceUnavailable / PermissionDenied）。
     * @post 成功后 sink 会持续收到 onVideoFrame，直到 stop() 返回或下游拒绝数据。
     * @note 线程因下游拒绝/抓屏失败自行退出后，可以再次 start()：会先回收那条已结束的线程，
     *       再清零计数与错误重新开始。不需要先 stop()。
     */
    WpsRecStatus start(port::IWpsRecVideoFrameSink& sink) override;

    /**
     * @brief 停止采集并等待线程退出。
     * @return 恒为 Ok（幂等）；下游拒绝导致的失败通过 lastError() 取。
     * @post 返回后 sink 不再被触碰，可以安全销毁。
     */
    WpsRecStatus stop() override;

    /**
     * @brief 取实际生效的帧格式。
     * @return BGRA + 区域尺寸 + 目标帧率。
     */
    [[nodiscard]] media::WpsRecVideoFormat format() const override;

    /**
     * @brief 取能力声明。
     * @return 支持区域裁剪与光标开关；是否硬件加速取决于后端；点击高亮看后端能不能画。
     */
    [[nodiscard]] port::WpsRecVideoSourceCaps capabilities() const noexcept override;

    /**
     * @brief 当前生效的点击热点表。
     * @return 外部表（`WpsRecSourceClickWiring::hotspot` 非空时）或采集源内部那张。
     * @note 渲染读的就是它。上层要往里写点击，必须先拿到**同一个**引用，
     *       而不是自己另建一张——两张表会让光圈永远画不出来。
     */
    [[nodiscard]] WpsRecClickHotspot& clickHotspot() noexcept
    {
        return m_externalHotspot != nullptr ? *m_externalHotspot : m_hotspot;
    }

    /**
     * @brief 取后端稳定标识。
     * @return 构造时传入的 sourceId。
     */
    [[nodiscard]] std::string_view sourceId() const noexcept override;

    /**
     * @brief 判断是否正在采集。
     * @return true 表示已 start 且线程尚未退出。
     */
    [[nodiscard]] bool running() const noexcept override;

    /**
     * @brief 已产出的帧数。每次 start 从 0 重新计数。
     * @return 成功抓到并交付给 sink 的帧数；被下游拒绝的那一帧也计入（它确实产出了）。
     */
    [[nodiscard]] std::int64_t emittedFrames() const noexcept override;

    /**
     * @brief 因为卡顿被跳过的帧数。
     * @return 累计跳过帧数。
     */
    [[nodiscard]] std::int64_t skippedFrames() const noexcept;

    /**
     * @brief 取导致采集终止的错误。
     * @return 成功状态表示没有发生过错误；线程已退出时也能安全读取。
     * @note 接口本身不提供运行时错误通道，会话层在 running() 变 false 后用它取原因。
     */
    [[nodiscard]] WpsRecStatus lastError() const;

private:
    /** @brief 采集线程主体：等节拍 → 抓帧 → 推给 sink。 */
    void runLoop();

    /**
     * @brief 抓一帧并交给下游。
     * @param[in] pts 本帧归一化时间戳。
     * @return sink 或后端返回的状态。
     */
    WpsRecStatus emitOneFrame(media::WpsRecMediaTime pts);

    /**
     * @brief 记录终止原因（线程安全）。
     * @param[in] status 失败状态。
     */
    void recordError(const WpsRecStatus& status);

    /**
     * @brief 睡到指定时刻，默认实现按切片睡眠。
     * @param[in] delta 需要等待的时长。
     */
    void waitFor(media::WpsRecMediaTime delta);

    std::unique_ptr<WpsRecScreenGrabber> m_grabber; /**< 抓屏后端。 */
    port::IWpsRecClock& m_clock;                    /**< 单调时钟。 */
    WpsRecDesktopSourceOptions m_options;           /**< 采集参数。 */
    WpsRecWaitFn m_wait;                            /**< 等待钩子，为空则真睡。 */
    WpsRecStartFn m_onStart;                        /**< 采集起点钩子，可为空。 */
    WpsRecStopFn m_onStop;                          /**< 采集终点钩子，可为空。 */
    WpsRecClickHotspot m_hotspot;                   /**< 内部热点表（没有外部表时用它）。 */
    WpsRecClickHotspot* m_externalHotspot{nullptr}; /**< 外部热点表，空表示用内部的。 */
    media::WpsRecVideoFormat m_format{};            /**< 对外的帧格式。 */
    media::WpsRecMediaTime m_interval{0};           /**< 帧间隔。 */
    /**
     * @brief 交给后端的区域。
     * @note 与 `m_options.region` 分开：后端能在帧里画圈时，这份多挂一张热点表指针，
     *       否则与 `m_options.region` 逐字段相同。
     */
    WpsRecGrabRegion m_grabRegion{};

    port::IWpsRecVideoFrameSink* m_sink{nullptr};   /**< 下游出口，仅在运行期间有效。 */
    std::thread m_thread;                           /**< 采集线程。 */
    std::atomic<bool> m_running{false};             /**< 是否在采集。 */
    std::atomic<bool> m_stopRequested{false};       /**< 停止信号。 */
    std::atomic<std::int64_t> m_emitted{0};         /**< 已出帧数。 */
    std::atomic<std::int64_t> m_skipped{0};         /**< 跳过帧数。 */

    mutable std::mutex m_errorMutex;                /**< 保护 m_lastError。 */
    WpsRecStatus m_lastError;                       /**< 最近一次终止原因。 */
};

} // namespace wpsrec::capture
