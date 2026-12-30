#pragma once

/**
 * @file hydrocapsessioncontroller.h
 * @brief GUI 与录制内核之间唯一的接触面：一次录制 = 一个会话 = 一个控制器。
 *
 * 它只做四件事，全部围绕 `IHydrocapRecordingSession`：
 *   ① 取录制锁、造会话、`start()`、`stop()`；
 *   ② 把内核在**媒体线程**上触发的回调转成 Qt 信号（一律 QueuedConnection）；
 *   ③ 每 200 ms 把统计与状态刷进 `session.json`，让 `hydrocap_cli --status`
 *      在 GUI 录制期间也能读到同一条事实；
 *   ④ 把会阻塞的 `stop()` 放到后台线程——正常停止要同步做完 flush + finalize + 换封装，
 *      在 1080p 长录像上要几百毫秒到数秒；录制期失败后的 `stop()` 走内核的 teardown，
 *      同样要 join 采集线程、关编码器、abort 封装。两种都放 UI 线程就是界面假死。
 *
 * 为什么不是"GUI 去调 CLI 子进程"：管道协议只有 status / stop，做不了暂停、
 * 拿不到逐秒统计，停止后的产物路径也只能靠 session.json 二次推理。GUI 与 CLI
 * 本来就是同一套内核的两个壳（docs/02 §7），壳之间再套一层 RPC 只是多一处不一致。
 *
 * ## 世代号（generation）
 *
 * 内核在 `start()` 内部就会同步发 `Preparing`，失败时再发 `onError` + `Failed`。
 * 这些回调经 QueuedConnection 排到 UI 线程，而 `start()` 返回失败时它们还躺在队列里；
 * `attach(nullptr)` 只能挡住"之后"的回调，挡不住"已经排上队"的。若照旧处理，用户会
 * 先看到界面倒回"正在准备…"，再被第二个弹窗盖住。
 *
 * 所以每次录制领一个世代号，回调带着自己的世代号入队；`start()` 失败时把当前世代
 * 加一，旧世代的事件在 `handleState` / `handleSessionError` 里被直接丢弃。
 */

#include "ipc/hydrocaplisessionlock.h"
#include "hydrocap/config/hydrocaprecordingconfig.h"
#include "hydrocap/port/ihydrocapsession.h"

#include <QElapsedTimer>
#include <QRectF>
#include <QObject>
#include <QString>
#include <QTimer>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace hydrocap::runtime {
struct HydrocapRuntime;
}

namespace hydrocap::gui {

/**
 * @brief 一次录制的生命周期与状态上报。
 */
class HydrocapSessionController final : public QObject {
    Q_OBJECT

public:
    /**
     * @brief 构造。
     * @param[in] runtime 组合根，生命周期必须长于本对象；这里只借它的会话工厂。
     * @param[in] parent  Qt 父对象。
     */
    explicit HydrocapSessionController(runtime::HydrocapRuntime& runtime, QObject* parent = nullptr);

    /**
     * @brief 析构：仍在录就同步保存，避免关窗丢素材。
     */
    ~HydrocapSessionController() override;

    /**
     * @brief 是否处在"占着设备"的阶段。
     * @return Preparing / Recording / Paused / Finalizing 时为 true。
     */
    [[nodiscard]] bool isBusy() const;

    /**
     * @brief 开始一次录制。
     * @param[in] config 完整录制配置。
     * @return 成功返回空字符串；失败返回给用户看的原因。
     * @note `start()` 在调用线程里同步跑完整条流水线：建目录、解析输出路径、开封装器、
     *       打开采集设备、协商并打开编码器。耗时由设备和编码器决定，没有可靠上界，
     *       期间界面不重绘（所以窗口要先自己把"正在准备…"画出来，见
     *       `HydrocapMainWindow::startRecording`）。
     * @note 失败时本函数会把本次录制的排队回调作废（世代号加一），调用方只需把界面
     *       复位到空闲；`failed` 信号不会为"开始失败"再发一次。
     */
    [[nodiscard]] QString start(const config::HydrocapRecordingConfig& config);

    /**
     * @brief 在倒计时开始前把设备、编码器和封装器准备好。
     * @param[in] config 完整录制配置。
     * @return 成功返回空字符串；失败返回给用户看的原因。
     * @note 这是同步调用，和 `start()` 一样会占住调用线程。成功后 `start()` 只启动
     *       采集源，通常几十毫秒就能进入 Recording。倒计时被取消时调用
     *       `discardPrepared()` 释放设备和编码器。
     */
    [[nodiscard]] QString prepare(const config::HydrocapRecordingConfig& config);

    /**
     * @brief 丢弃 `prepare()` 建好但还没 `start()` 的会话。
     * @note 只处理"已准备、未开始"的会话；没有可丢弃的会话时什么都不做。
     */
    void discardPrepared();

    /**
     * @brief 请求停止；真正的保存在后台线程，完成时发 finished / failed。
     * @note 已经停止或在停止中调用它不会重复保存。
     */
    void stop();

    /**
     * @brief 暂停录制。
     * @return 成功返回空字符串；失败返回给用户看的原因。
     * @note 内核的 pause() 会停掉采集线程（join），耗时在几十毫秒量级，与 stop() 的
     *       flush + finalize + 换封装不是一回事，所以留在调用线程上跑。
     * @note 状态判断交给内核：不在 Recording 时它返回 FailedPrecondition，这里只把
     *       原因翻译成文案，不在 GUI 侧复刻一份状态机。
     */
    [[nodiscard]] QString pause();

    /**
     * @brief 从暂停继续。
     * @return 成功返回空字符串；失败返回给用户看的原因。
     */
    [[nodiscard]] QString resume();

    /**
     * @brief 关窗路径上的同步保存：停计时、等后台线程、把会话停掉。
     * @note 这里不关心失败原因——关窗时用户要的是"文件尽量完整"，不是错误码。
     */
    void shutdown();
    [[nodiscard]] bool startInputActivity(const config::HydrocapVideoTrackConfig& video,
                                          const QRectF& screenPlacement, unsigned shortcutKey,
                                          unsigned shortcutModifiers);
    /** @brief 停止并释放输入钩子；准备失败等尚未进入录制的路径也要调用。 */
    void stopInputActivity();

signals:
    /** @brief 会话状态变化（已切到 UI 线程）。 */
    void stateChanged(port::HydrocapSessionState state);

    /** @brief 已录制毫秒数（不含暂停区间），约 200 ms 一次。 */
    void elapsedChanged(qint64 milliseconds);

    /** @brief 帧数 / 丢弃帧 / 实际帧率 / 已写字节，约 200 ms 一次。 */
    void metricsChanged(quint64 frames, quint64 droppedFrames, double fps, quint64 bytes);

    /** @brief 保存成功，产物在 outputPath。 */
    void finished(const QString& outputPath);

    /** @brief 录制中失败；message 可直接展示。 */
    void failed(const QString& message);
    /** @brief 录制期间非致命告警（例如音频设备热拔出后切换静音兜底）。 */
    void warningOccurred(const QString& message);
    void inputActivitySaveFailed();

private:
    /**
     * @brief 内核对外的观察者：所有方法都在媒体线程上被调用，只做转发。
     *
     * 每个会话一个新实例，构造时把世代号固定下来——回调因此永远带着"自己属于哪次录制"，
     * 不需要在跨线程调用时去读控制器上的可变状态。
     */
    class Observer;
    class InputActivity;
    std::unique_ptr<InputActivity> m_inputActivity;
    std::atomic<bool> m_inputCapture{false}; /**< 录制已开始，输入事件才进入采集状态。 */

    void handleState(port::HydrocapSessionState state, std::uint64_t generation);
    void handleSessionError(const QString& message, std::uint64_t generation);
    void handleSessionWarning(const QString& message, std::uint64_t generation);
    void handleFinished(const QString& outputPath, const QString& error);

    /**
     * @brief 失败路径的保存结束：join、放锁、报一次 failed。
     * @param[in] message 展示给用户的原因；空表示保存本身也没交出原因，用兜底文案。
     */
    void handleFailure(const QString& message);

    void poll();

    /**
     * @brief 把一条记录写进 `session.json`。
     * @param[in] state 要写进记录的状态。
     * @note 状态必须由调用方给：`handleState` 拿到的是**回调发生时**的状态，而
     *       `m_session->state()` 读的是**此刻**的状态。保存很快时内核发完 `Finalizing`
     *       紧接着就 `Completed`，UI 处理 `Finalizing` 那一刻会话早已是 `Completed`——
     *       这时去读成员，记录就会写成 `completed`，与界面、与回调都对不上。
     */
    void publishRecord(port::HydrocapSessionState state);

    /** @brief 放掉会话与观察者；调用前必须保证保存线程已 join。 */
    void releaseSession();

    /** @brief 墙钟已录毫秒数（扣掉暂停区间），线程安全，供输入钩子读取。 */
    [[nodiscard]] qint64 recordingElapsedMs() const;

    /** @brief 输入事件当前是否应当采集（已开始且未暂停），线程安全。 */
    [[nodiscard]] bool recordingInputActive() const;

    runtime::HydrocapRuntime& m_runtime;                          /**< 后端来源，不拥有。 */
    std::unique_ptr<port::IHydrocapRecordingSession> m_session;   /**< 当前会话，空表示空闲。 */
    bool m_prepared{false};                                     /**< 已 prepare、还没 start。 */
    std::unique_ptr<Observer> m_observer;                       /**< 观察者，必须活过会话。 */
    std::thread m_stopThread;                                   /**< 后台保存线程。 */
    QTimer m_pollTimer;                                         /**< 200 ms 统计与 session.json 刷新。 */
    /**
     * @brief 录制墙钟。
     *
     * UI 上的"已录制"不能只读 `stats.elapsed`：后者是"已经编码到哪儿"，
     * 编码线程被 4K 合成拖慢时它会停住，用户看到计时卡死。墙钟按真实时间走，
     * 暂停区间扣掉，再与 stats 取较大值保证单调。
     */
    QElapsedTimer m_wallClock;
    qint64 m_pausedMs{0};                                       /**< 之前暂停累计的毫秒数。 */
    qint64 m_pauseBeganMs{-1};                                  /**< 本次暂停开始的墙钟毫秒；-1 表示未暂停。 */
    mutable std::mutex m_timeMutex;                            /**< 保护墙钟与暂停计时的跨线程读写。 */
    ipc::HydrocapSessionLock m_sessionLock;                       /**< 录制独占锁，只在录制期间持有。 */
    std::uint64_t m_generation{0};                              /**< 当前世代号，只在 UI 线程读写。 */
    std::filesystem::path m_outputPath;                         /**< 目标路径（start 后可用）。 */
    std::string m_startedAt;                                    /**< 开始时刻，ISO 8601，写进 session.json。 */
    QString m_pendingError;                                     /**< onError 带到 Failed 分支的文案。 */
    std::int64_t m_lastDurationMs{0};                           /**< 最近一次已录毫秒数，供 session.json 写入。 */
    std::uint64_t m_lastFramesWritten{0};                       /**< 最近一次已写帧数，供 session.json 写入。 */
    std::uint64_t m_lastDroppedFrames{0};                       /**< 最近一次丢帧数，供 session.json 写入。 */
    bool m_recordWritten{false};                                /**< 本次录制是否成功写过 session.json。 */
};

} // namespace hydrocap::gui
