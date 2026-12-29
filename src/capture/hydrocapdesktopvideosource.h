#pragma once

/**
 * @file hydrocapdesktopvideosource.h
 * @brief 桌面视频采集源：把任意 HydrocapScreenGrabber 变成 IHydrocapVideoSource。
 *
 * 这个类只做四件事：节奏（定帧率）、时间戳（归一化 pts）、生命周期（start/stop/join）、
 * 以及把抓屏错误原样上报。画面怎么抓、走不走 GPU，全部由注入的后端决定。
 *
 * 因此它可以在没有屏幕的机器上被完整测试：注入假后端 + 假时钟 + 假等待即可。
 */

#include "capture/hydrocapclickhighlight.h"
#include "capture/hydrocapframepacer.h"
#include "capture/hydrocapscreengrabber.h"
#include "hydrocap/media/hydrocapvideoformat.h"
#include "hydrocap/port/ihydrocapclock.h"
#include "hydrocap/port/ihydrocapmediasource.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace hydrocap::capture {

/**
 * @brief 采集源的构造参数。
 */
struct HydrocapDesktopSourceOptions {
    std::string sourceId{"gdi:desktop"};              /**< 稳定标识，日志与配置回填用。 */
    HydrocapGrabRegion region{};                        /**< 目标区域，必须有效。 */
    media::HydrocapRational frameRate{30, 1};           /**< 目标帧率，必须有效。 */
    /** 待编码队列的像素内存上限（字节）；0 表示不限制，只按帧数。 */
    std::uint64_t maxQueueBytes{0};
};

/**
 * @brief 等待钩子：把"睡到某个时间点"抽出来，测试可注入"立即返回并推进假时钟"。
 * @note 默认实现按不超过 5ms 的切片睡眠，这样 stop() 不必等满一整帧才退出。
 */
using HydrocapWaitFn = std::function<void(media::HydrocapMediaTime)>;

/**
 * @brief 采集起点钩子：`start()` 在开抓之前调用一次。
 * @param[in] hotspot 采集源**自己的**热点表（渲染就靠它）。钩子实现可以往里写，
 *                    也可以把一个外部表的指针转交给采集源——见 `HydrocapSourceClickWiring`。
 * @return 失败即中止本次采集：`start()` 原样返回该状态。
 * @note 为什么在这里而不是构造时挂钩子：钩子必须挂在**有消息循环的线程**上，
 *       而采集线程天然没有消息循环。`start()` 在采集线程之外调用（GUI 主线程），
 *       正好是有消息循环的那条线程。
 */
using HydrocapStartFn = std::function<HydrocapStatus(HydrocapClickHotspot& hotspot)>;

/**
 * @brief 采集终点钩子：在 `stop()` 收完线程之后调用一次。
 * @param[in] startupDelayNs 本次 start() 在预热上花掉的时间（纳秒）。
 * @note 与 `HydrocapStartFn` 配对，用来卸钩子。必须幂等——`stop()` 本身是幂等的。
 *       带这个参数是因为调用方需要它来算音画偏移：首帧 pts 从"线程起跑"算 0，
 *       而录制零点记在 start() 被调用的时刻，两者之间就是这段等待。
 */
using HydrocapStopFn = std::function<void(std::int64_t startupDelayNs)>;

/**
 * @brief 采集终点钩子的生成器：每次 start() 用它现场生成一份本次专用的回调。
 * @param[in] startupDelayNs 本次 start() 在预热上花掉的时间（纳秒）。
 * @return 交给本次 stop() 的停止回调。
 * @note 为什么要生成器：同一个源会反复 start/stop（暂停续录），每次的预热耗时都不同。
 *       start() 里 bind 一次就把本次的值锁死了；若只是一份无参回调再去读成员变量，
 *       stop() 里读到的可能是下一次 start 已经覆盖掉的新值。
 */
using HydrocapMakeStopFn = std::function<HydrocapStopFn(std::int64_t startupDelayNs)>;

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
struct HydrocapSourceClickWiring {
    HydrocapClickHotspot* hotspot{nullptr}; /**< 外部热点表；空表示用采集源内部那张。 */
};

/**
 * @brief 桌面采集源。
 */
class HydrocapDesktopVideoSource final : public port::IHydrocapVideoSource {
public:
    /**
     * @brief 构造采集源（不占用任何设备，设备在 start() 时才被碰）。
     * @param[in] grabber  抓屏后端，所有权转交；为空时 start() 返回 InvalidArgument。
     * @param[in] clock    单调时钟，用于节奏与 pts，生命周期必须长于本对象。
     * @param[in] options  区域、帧率、标识。
     * @param[in] wait     等待钩子；为空表示使用真实睡眠。注入的钩子必须真的推进
     *                     注入时钟，否则采集线程会忙等。
     * @param[in] onStart  采集起点钩子，可为空；用来挂点击来源（见 `HydrocapStartFn`）。
     * @param[in] onStop   采集终点钩子，可为空；用来卸掉 `onStart` 挂的东西。
     *                     入参是"本次 start 的预热耗时"，见 `HydrocapStopFn`。
     * @param[in] wiring   点击表的移交方式；`hotspot` 非空就改用它，见 `HydrocapSourceClickWiring`。
     */
    HydrocapDesktopVideoSource(std::unique_ptr<HydrocapScreenGrabber> grabber,
                             port::IHydrocapClock& clock,
                             HydrocapDesktopSourceOptions options,
                             HydrocapWaitFn wait = {},
                             HydrocapStartFn onStart = {},
                             HydrocapMakeStopFn onStop = {},
                             HydrocapSourceClickWiring wiring = {});

    ~HydrocapDesktopVideoSource() override;

#ifdef _WIN32
    using PreviewTextureSink = std::function<void(std::shared_ptr<ID3D11ShaderResourceView>, media::HydrocapMediaTime)>;
    // Set before start(). GPU frames go to this sink, CPU frames use the normal sink.
    [[nodiscard]] bool supportsGpuPreview() const noexcept;
    [[nodiscard]] const HydrocapGrabRegion& previewRegion() const noexcept { return m_options.region; }
    bool setPreviewDevice(ID3D11Device* device, PreviewTextureSink sink);
#endif

    HydrocapDesktopVideoSource(const HydrocapDesktopVideoSource&) = delete;
    HydrocapDesktopVideoSource& operator=(const HydrocapDesktopVideoSource&) = delete;

    /**
     * @brief 打开后端并确定真实格式，但不开始采集。
     * @return 后端准备失败时原样返回其错误码。
     * @post 成功后 `format()` 反映的是**实际**会交付的宽高与像素格式。
     * @note 为什么必须有它：会话层要在建编码器之前知道格式，而 WGC 这类后端能直出
     *       NV12（省掉一次 21 MB 的 CPU 颜色转换），到底给不给 NV12 取决于后端能力
     *       与光圈开关。这些只有问过后端才知道，构造时定不下来。
     */
    HydrocapStatus prepare() override;

    /**
     * @brief 开始采集，帧将异步推给 sink。
     * @param[in] sink 下游出口，生命周期必须覆盖运行期间。
     * @return 成功返回 Ok；已在运行返回 FailedPrecondition；区域非法返回 InvalidArgument；
     *         后端准备失败时原样返回其错误码（DeviceUnavailable / PermissionDenied）。
     * @post 成功后 sink 会持续收到 onVideoFrame，直到 stop() 返回或下游拒绝数据。
     * @note 线程因下游拒绝/抓屏失败自行退出后，可以再次 start()：会先回收那条已结束的线程，
     *       再清零计数与错误重新开始。不需要先 stop()。
     */
    HydrocapStatus start(port::IHydrocapVideoFrameSink& sink) override;

    /**
     * @brief 停止采集并等待线程退出。
     * @return 恒为 Ok（幂等）；下游拒绝导致的失败通过 lastError() 取。
     * @post 返回后 sink 不再被触碰，可以安全销毁。
     */
    HydrocapStatus stop() override;

    /**
     * @brief 取实际生效的帧格式。
     * @return BGRA + 区域尺寸 + 目标帧率。
     */
    [[nodiscard]] media::HydrocapVideoFormat format() const override;

    /**
     * @brief 取能力声明。
     * @return 支持区域裁剪与光标开关；是否硬件加速取决于后端；点击高亮看后端能不能画。
     */
    [[nodiscard]] port::HydrocapVideoSourceCaps capabilities() const noexcept override;

    /**
     * @brief 当前生效的点击热点表。
     * @return 外部表（`HydrocapSourceClickWiring::hotspot` 非空时）或采集源内部那张。
     * @note 渲染读的就是它。上层要往里写点击，必须先拿到**同一个**引用，
     *       而不是自己另建一张——两张表会让光圈永远画不出来。
     */
    [[nodiscard]] HydrocapClickHotspot& clickHotspot() noexcept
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
    [[nodiscard]] std::int64_t skippedFrames() const noexcept override;

    /**
     * @brief 编码队列满而丢掉的帧数。
     * @return 累计数。
     * @note 与 skippedFrames 分开：那个是"采集没跟上节拍"，这个是"采集抓到了但排队排不下"。
     *       两者都算掉帧，但原因和修法完全不同，混成一个数就没法定位问题。
     */
    [[nodiscard]] std::int64_t droppedByQueue() const noexcept;

    /**
     * @brief 取 start() 里等待首帧花掉的时间。
     * @return 纳秒；本次 start 还没来得及抓到首帧时为 0。
     */
    [[nodiscard]] std::int64_t startupDelayNs() const noexcept override;

    /**
     * @brief 取导致采集终止的错误。
     * @return 成功状态表示没有发生过错误；线程已退出时也能安全读取。
     * @note 接口本身不提供运行时错误通道，会话层在 running() 变 false 后用它取原因。
     */
    [[nodiscard]] HydrocapStatus lastError() const;

private:
    // 每项仅由采集线程或编码线程中的一个写入。stop() 回收两条线程后才汇总，
    // 既不要求每帧抢锁，也不会把多个采集实例的统计混在一起。
    struct HydrocapCaptureProfile {
        std::int64_t grabNs{0};
        std::int64_t grabCount{0};
        std::int64_t emitNs{0};
        std::int64_t encodeNs{0};
        std::int64_t encodeCount{0};
        std::int64_t encodeMaxNs{0};
        std::int64_t queueFullWait{0};
        std::int64_t skipped{0};
        std::int64_t dropped{0};
        std::int64_t loopNs{0};
        std::int64_t waitNs{0};
        std::int64_t waitSlices{0};
    };
    HydrocapCaptureProfile m_profile;

    /** @brief 采集线程主体：等节拍 → 抓帧 → 入队。 */
    void runLoop();

    /** @brief 编码线程主体：从队列取帧 → 交给下游（缩放 + 编码在这里同步完成）。 */
    void encodeLoop();

    /**
     * @brief 抓一帧并交给下游。
     * @param[in] pts 本帧归一化时间戳。
     * @return sink 或后端返回的状态。
     */
    HydrocapStatus emitOneFrame(media::HydrocapMediaTime pts);

    /**
     * @brief 记录终止原因（线程安全）。
     * @param[in] status 失败状态。
     */
    void recordError(const HydrocapStatus& status);

    /**
     * @brief 睡到指定时刻，默认实现按切片睡眠。
     * @param[in] delta 需要等待的时长。
     */
    void waitFor(media::HydrocapMediaTime delta);

    std::unique_ptr<HydrocapScreenGrabber> m_grabber; /**< 抓屏后端。 */
    port::IHydrocapClock& m_clock;                    /**< 单调时钟。 */
    HydrocapDesktopSourceOptions m_options;           /**< 采集参数。 */
    HydrocapWaitFn m_wait;                            /**< 等待钩子，为空则真睡。 */
    HydrocapStartFn m_onStart;                        /**< 采集起点钩子，可为空。 */
    /**
     * @brief 采集终点钩子生成器：start() 用它把"这次 start 的预热耗时"带给 stop()。
     * @note 直接传一个无参函数做不到——回放与暂停续录时同一个源会被反复 start/stop，
     *       每次的预热耗时都不一样，读"当前值"可能读到下一次的。所以让 start() 在
     *       结束时现场生成一个绑定了本次耗时的回调，本次 stop() 用的就是本次的数。
     */
    HydrocapStopFn m_onStop;                          /**< 本次 start 生成、供本次 stop 用的终点钩子。 */
    HydrocapMakeStopFn m_makeOnStop;                  /**< 每次 start 用它生成本次的 m_onStop。 */
    HydrocapClickHotspot m_hotspot;                   /**< 内部热点表（没有外部表时用它）。 */
    HydrocapClickHotspot* m_externalHotspot{nullptr}; /**< 外部热点表，空表示用内部的。 */
    media::HydrocapVideoFormat m_format{};            /**< 对外的帧格式。 */
    media::HydrocapMediaTime m_interval{0};           /**< 帧间隔。 */
    /**
     * @brief 交给后端的区域。
     * @note 与 `m_options.region` 分开：后端能在帧里画圈时，这份多挂一张热点表指针，
     *       否则与 `m_options.region` 逐字段相同。
     */
    HydrocapGrabRegion m_grabRegion{};

#ifdef _WIN32
    PreviewTextureSink m_previewTextureSink;
#endif
    port::IHydrocapVideoFrameSink* m_sink{nullptr};   /**< 下游出口，仅在运行期间有效。 */
    std::thread m_thread;                           /**< 采集线程。 */
    std::atomic<bool> m_running{false};             /**< 是否在采集。 */
    std::atomic<bool> m_stopRequested{false};       /**< 停止信号。 */
    std::atomic<std::int64_t> m_emitted{0};         /**< 已出帧数。 */
    std::atomic<std::int64_t> m_skipped{0};         /**< 跳过帧数。 */

    // ── 采集与编码解耦 ──────────────────────────────────────────────────────
    // `onVideoFrame` 是同步的，里面做缩放与编码。实测（3072x1920 屏、输出 1280x720、
    // libx264 veryfast）grab 约 14 ms、编码约 18~23 ms，串在一条线程上合计 32~37 ms，
    // 而 30 fps 的帧间隔只有 33 ms——刚好卡在临界线，几乎每帧都被 pacer 判迟到而
    // 跳掉一帧，帧率硬顶 15；60 fps 更差（实测 26 fps）。
    //
    // 拆成两条线程后采集周期只剩 grab，编码在另一条线程并行。队列满时**丢最旧的帧**：
    // 录屏的价值在节拍稳定与时间戳准确，卡住采集会把整段节奏拖垮，丢一帧只是少一帧画面。
    std::thread m_encodeThread;                     /**< 编码线程。 */
    std::mutex m_queueMutex;                        /**< 保护 m_queue。 */
    std::condition_variable m_queueCv;              /**< 有帧 / 有空位 / 退出时唤醒。 */

    /** @brief 待编码的一帧。 */
    struct PendingFrame {
        std::shared_ptr<media::HydrocapFrameBuffer> buffer; /**< 像素。 */
        media::HydrocapMediaTime pts{0};                    /**< 时间戳。 */
        std::ptrdiff_t stride{0};                         /**< 第一平面的行跨度。 */
        std::ptrdiff_t stride2{0};                        /**< 第二平面的行跨度（NV12 的 UV）。 */
        media::HydrocapPixelFormat pixelFormat{media::HydrocapPixelFormat::Bgra}; /**< 像素格式。 */
        bool captureCanvasPlaced{false};
    };
    std::deque<PendingFrame> m_queue;               /**< 有界队列。 */
    std::size_t m_queueLimit{12};                    /**< 队列帧数上限，超出丢最旧。 */
    std::size_t m_queueBytes{0};                     /**< 队列里像素缓冲的总字节数。 */
    /**
     * @brief 队列像素缓冲的上限，0 表示不限制。
     * @note 只按帧数限队会在 4K 下失控：一帧 BGRA 4K 约 33 MB，12 帧就是 396 MB。
     *       用户在设置里填了上限就按字节限队；默认不填，仍然帧数优先。
     */
    std::size_t m_queueByteLimit{0};
    std::atomic<bool> m_encodeStop{false};          /**< 编码线程退出信号。 */
    std::atomic<std::int64_t> m_droppedByQueue{0};  /**< 队列满丢弃的帧数。 */

    /**
     * @brief 启动前那次预热抓屏是否失败。
     * @note 预热失败不改写 start() 的返回值：抓屏故障的既有契约是"线程起来后自行停止
     *       并记录原因"，调用方按 running()/lastError() 观察。置位后采集线程一进来就
     *       按这个原因收尾，不再重复抓一次（否则 grab 调用次数会比旧行为多一次）。
     */
    std::atomic<bool> m_warmupFailed{false};

    /**
     * @brief start() 里"等到第一帧真的能立刻出图"所花的时间。
     * @note 首帧的内容出现在这段时间**之后**，所以每帧 pts 都把它加进去
     *       （见 runLoop 的 startupOffset）。不能改 pacer 零点：零点前移会让
     *       advance() 把开头的帧当成迟到跳过，第一帧被冻住一整段预热。
     */
    std::atomic<std::int64_t> m_startupDelayNs{0};

    mutable std::mutex m_errorMutex;                /**< 保护 m_lastError。 */
    HydrocapStatus m_lastError;                       /**< 最近一次终止原因。 */
};

} // namespace hydrocap::capture
