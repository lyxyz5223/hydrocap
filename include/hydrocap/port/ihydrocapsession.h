#pragma once

/**
 * @file ihydrocapsession.h
 * @brief 一次录制会话的门面（facade）。
 *
 * 这是 GUI 与 CLI 唯一需要认识的接口：它们不创建采集源、不碰编码器、不拼封装参数，
 * 也就没有任何理由去读实现细节。具体装配由 IHydrocapSessionFactory 在实现层完成。
 *
 * 状态机（严格）：
 *   Idle → Preparing → Recording ⇄ Paused → Finalizing → Completed
 *   任一步失败 → Failed（终态，需重新创建会话）
 *   * pause/resume 在错误状态下返回 FailedPrecondition，不崩、不静默
 *   * stop 只接受 Recording/Paused；其余状态（Idle/Completed/Finalizing）返回 FailedPrecondition；
 *     已处于 Failed 时只做清理并返回首个错误（不复活会话）
 *
 * 停止序列（唯一的收尾路径，顺序不可换）：
 *   ① 停采集      source.stop() 返回后不会再有任何 onVideoFrame 回调；
 *   ② flush 编码器 把延迟帧逼出来交给封装器；**此后不得再向该编码器喂任何帧**
 *                 （flush 后编码器进入 drained 态，再 encode 一律 FailedPrecondition）；
 *   ③ close → finalize  先释放编码器，再写 trailer。
 *   ④ 发布产物          把录制期的工作文件 `<目标名>.part` 变成目标路径上的成品
 *                       （目标容器是 mkv 就改名，其它容器做流拷贝换封装）。必须在 finalize
 *                       之后——提前换封装会搬出一个没有尾部索引的文件。
 *   判据是 isOpen() && !isDrained()：编码阶段每次喂帧前都要检查，flush 之后必须为 false。
 *   顺序反过来（先 finalize 再 flush）会把 flush 出来的包写进已收尾的文件；②之后继续喂帧
 *   则撞上 drained 的编码器——两种都会在真机上炸、在替身上"看起来正常"，所以写进了契约。
 *   失败时走 abort()、状态转 Failed，目标路径上不留半截成品；但 `<目标名>.part` 会保留——
 *   它是流式容器，进程被强杀或收尾失败时里面已写的内容仍然可播，删掉等于丢素材。
 *
 * 回调线程：回调在**触发事件的线程**上同步执行（录制期间是采集线程，stop() 期间是调用
 *   stop() 的线程），实现方不得在回调里调用 start/pause/resume/stop——
 *   这四个方法与触发回调的那段代码共用同一把生命周期锁，重入会自锁。
 *   要清理请等回调返回之后再调 stop()：那时状态已是 Failed，它会走"只清理、交回首个错误"
 *   的分支（见 stop() 的说明）。
 */

#include "hydrocap/core/hydrocapresult.h"
#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocaptimebase.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string_view>

namespace hydrocap::port {

/**
 * @brief 会话状态。
 * @note 取值顺序即推进顺序；Failed 与 Completed 都是终态。
 */
enum class HydrocapSessionState : int {
    Idle = 0,   /**< 已创建，未开始。 */
    Preparing,  /**< 正在打开设备与编码器。 */
    Recording,  /**< 正在录。 */
    Paused,     /**< 已暂停，时间轴不计入时长。 */
    Finalizing, /**< 正在冲刷编码器、写 trailer。 */
    Completed,  /**< 正常完成，产物可用。 */
    Failed,     /**< 出错终止，需重新创建会话。 */
};

/**
 * @brief 会话状态转稳定字符串。
 * @param[in] state 待转换的状态。
 * @return 静态存储期的字符串视图。
 * @note CLI --json 与日志依赖它，取值不允许随意改名。
 */
constexpr std::string_view toString(HydrocapSessionState state) noexcept
{
    switch (state) {
    case HydrocapSessionState::Idle: return "idle";
    case HydrocapSessionState::Preparing: return "preparing";
    case HydrocapSessionState::Recording: return "recording";
    case HydrocapSessionState::Paused: return "paused";
    case HydrocapSessionState::Finalizing: return "finalizing";
    case HydrocapSessionState::Completed: return "completed";
    case HydrocapSessionState::Failed: return "failed";
    }
    return "unknown";
}

/**
 * @brief byCode 计数数组的容量。
 * @note 不再等于"当前枚举末项 + 1"：尾部新增错误码只要落在容量内就会自动按取值进入
 *       对应槽位，不需要再回来改数组大小与统计循环；越界的上报也不会被静默丢掉，
 *       而是累计到 HydrocapSessionFailureSummary::uncategorizedCodeReports 并写进快照。
 */
inline constexpr std::size_t g_hydrocapFailureCodeCapacity = 64;

static_assert(static_cast<std::size_t>(HydrocapErrorCode::Internal) < g_hydrocapFailureCodeCapacity,
              "byCode capacity must cover every known HydrocapErrorCode");
static_assert(static_cast<int>(HydrocapErrorCode::Ok) == 0,
              "byCode indexes error codes directly; Ok must stay at slot 0");

/** 会话内部失败报告的独立快照。按上报次数统计（同一错误可能经多层传播）。 */
struct HydrocapSessionFailureSummary {
    HydrocapStatus first;
    HydrocapStatus last;
    std::uint64_t count{0};
    std::array<std::uint64_t, g_hydrocapFailureCodeCapacity> byCode{};
    HydrocapSessionState stateAtFailure{HydrocapSessionState::Idle};
    std::uint64_t videoPacketsAtFailure{0};
    std::uint64_t droppedFramesAtFailure{0};  /**< 首个错误被记录时冻结的丢帧累计，与 videoPacketsAtFailure 同一时刻。 */
    std::uint64_t uncategorizedCodeReports{0};  /**< 取值超出 byCode 容量的错误上报次数；不允许静默丢弃。 */
};

/**
 * @brief 录制过程中的实时统计。
 */
struct HydrocapSessionStats {
    media::HydrocapMediaTime elapsed{0};  /**< 已录制时长，不含暂停区间。 */
    std::uint64_t bytesWritten{0};      /**< 已落盘字节数。 */
    std::uint64_t frameCount{0};        /**< 已写入容器的视频帧数；纯音频会话恒为 0。 */
    double fps{0.0};                    /**< 实际采集帧率。 */
    std::uint64_t droppedFrames{0};     /**< 因下游阻塞丢弃的帧数。 */
    double bitrateKbps{0.0};            /**< 当前平均码率。 */
};

/**
 * @brief 会话结束后的产物描述。
 */
struct HydrocapSessionResult {
    std::filesystem::path outputPath;   /**< 成品文件路径。 */
    media::HydrocapMediaTime duration{0}; /**< 成品时长。 */
    std::uint64_t bytes{0};             /**< 成品字节数。 */
    std::uint64_t frameCount{0};        /**< 视频帧数（纯音频会话为 0）。 */
    bool recovered{false};              /**< true 表示由中断恢复流程产出。 */
};

/**
 * @brief 会话观察者：所有方法都有默认空实现，入口只覆盖自己关心的那些。
 * @note 回调在内部线程触发，实现方不得在回调里做耗时操作，也不得调用
 *       start/pause/resume/stop（会与触发回调的代码争同一把生命周期锁）。
 *       本工程的实现把这种重入拒成 FailedPrecondition{...}，而不是挂死——
 *       但"回调里直接收尾"仍然不是被支持的用法，正确做法是等回调返回后再调 stop()。
 * @note 回调**不得抛出异常**。宿主代码（GUI、日志库、字符串拼接）抛出来的异常会被
 *       本工程的实现挡下并记成诊断信息，会话照常推进；但这是最后一道网，不是许可：
 *       错误回报路径上抛异常（acceptFrame → recordError → onError）会让"首个错误"
 *       与"状态推进"分家，别的实现未必有这道网。
 */
class IHydrocapSessionObserver {
public:
    virtual ~IHydrocapSessionObserver() = default;

    /**
     * @brief 状态发生变化。
     * @param[in] state 新状态。
     */
    virtual void onStateChanged(HydrocapSessionState /*state*/) {}

    /**
     * @brief 周期性统计上报（约 1 秒一次）。
     * @param[in] stats 当前统计快照。
     */
    virtual void onStats(const HydrocapSessionStats& /*stats*/) {}

    /**
     * @brief 发生错误。
     * @param[in] status 错误详情；随后状态会切换到 Failed。
     */
    virtual void onError(const HydrocapStatus& /*status*/) {}

    /**
     * @brief 录制期间的非致命告警（例如音频设备断开后切换静音兜底）。
     * @param[in] warning 告警详情；会话不会因此终止。
     */
    virtual void onWarning(const HydrocapStatus& /*warning*/) {}

    /**
     * @brief 正常结束。
     * @param[in] result 产物描述。
     */
    virtual void onCompleted(const HydrocapSessionResult& /*result*/) {}
};

/**
 * @brief 录制会话。
 * @note 一个对象对应一次录制；结束后要重新录制必须重新创建。
 */
class IHydrocapRecordingSession {
public:
    virtual ~IHydrocapRecordingSession() = default;

    IHydrocapRecordingSession(const IHydrocapRecordingSession&) = delete;
    IHydrocapRecordingSession& operator=(const IHydrocapRecordingSession&) = delete;

    /**
     * @brief 订阅回调。
     * @param[in] observer 观察者指针，传 nullptr 取消订阅。
     * @note 观察者的生命周期由调用方保证覆盖会话存续期；指针不得为空悬。
     */
    virtual void attach(IHydrocapSessionObserver* observer) = 0;

    /**
     * @brief 预先把设备、编码器和封装器准备好，但先不启动采集。
     * @return 成功返回 Ok；设备不可用/配置非法等错误原样返回。
     * @post 成功时状态为 Preparing，`start()` 只需启动采集源，耗时通常只有几十毫秒；
     *       失败或调用方不再需要时，直接销毁会话即可释放设备与编码器。
     * @note 默认实现什么都不做，保证只实现 `start()` 的替身仍然可用。真实实现会把
     *       打开设备、打开硬件编码器这些"首次要几秒"的动作放在这里。
     */
    virtual HydrocapStatus prepare() { return HydrocapStatus{}; }

    /**
     * @brief 开始录制。
     * @return 成功返回 Ok；重复开始返回 AlreadyExists；设备不可用返回 DeviceUnavailable。
     * @post 成功时状态从 Idle 进入 Preparing，随后进入 Recording；已经 `prepare()`
     *       过的会话直接从 Preparing 进入 Recording。
     */
    virtual HydrocapStatus start() = 0;

    /**
     * @brief 暂停录制。
     * @return 成功返回 Ok；非 Recording 状态返回 FailedPrecondition。
     * @post 停止采集，暂停区间不进入成品时间轴；**不 flush 编码器**（flush 会结束这次
     *       编码会话，暂停后就没法继续了），恢复时由会话把 pts 接上。
     */
    virtual HydrocapStatus pause() = 0;

    /**
     * @brief 继续录制。
     * @return 成功返回 Ok；非 Paused 状态返回 FailedPrecondition。
     */
    virtual HydrocapStatus resume() = 0;

    /**
     * @brief 停止录制，同步完成"停采集 → flush 编码器 → close → 写 trailer → 发布产物"。
     * @return 成功时携带产物描述；失败时携带错误原因。
     * @pre 状态为 Recording 或 Paused。
     * @post 成功：状态为 Completed，编码器已 close、封装器已 finalize，`result.output` 上的
     *       成品可播；
     *       失败：状态为 Failed，封装器已 abort，目标路径上不留半截成品（录制期的
     *       `<result.output>.part` 会保留，它是已录内容的唯一载体）。
     * @note Finalizing 是 stop() 自己设的中间态：它整段持着生命周期锁，别的线程这时调
     *       stop() 只会排队，看到的是收尾之后的状态。所以它既不是"可接受的入参"，
     *       也不会真的被外部观察到——把它写进 @pre 只会让人以为"调了会被拒"。
     * @note 录制期间已经出错（状态其实是 Failed）时调用它，不会"复活"会话：清理资源后
     *       原样返回首个错误，让调用方拿到原因而不是一句"状态不对"。
     */
    virtual HydrocapResult<HydrocapSessionResult> stop() = 0;

    /**
     * @brief 取当前状态。
     * @return 状态枚举值。
     */
    [[nodiscard]] virtual HydrocapSessionState state() const noexcept = 0;

    /**
     * @brief 取当前统计快照。
     * @return 统计值，可在任意时刻调用。
     */
    [[nodiscard]] virtual HydrocapSessionStats stats() const noexcept = 0;

    /**
     * @brief 取本次录制的成品路径。
     * @return 调用方请求的那个路径（已按重名规则去重后的结果）；start() 之前为空。
     * @note 为什么需要它：`stop()` 返回的 result 才有产物，但录制期间宿主就要显示
     *       "正在录到哪个文件"（CLI 的 `--status`、GUI 的状态栏都是）。让入口自己按
     *       模板再算一遍会得到与实现不同的名字——重名去重是会话层做的。
     */
    [[nodiscard]] virtual std::filesystem::path outputPath() const = 0;

    /**
     * @brief 观察者回调是否抛出过异常。
     * @return true 表示至少有一次回调抛了异常并被会话挡下（会话本身没有因此失败）。
     * @note 这是"会话对外可观测的事实"，不是测试专用的探针：工厂返回的是
     *       `unique_ptr<IHydrocapRecordingSession>`，具体实现类在 src/ 的内部头里，
     *       宿主编译期根本写不出那个类型名。原先它只挂在具体类上，结果是
     *       **只有测试能读到**——GUI 的观察者每帧抛一次，外面也一无所知。
     * @note 默认实现返回 false：新增这个查询是为了让实现有地方报告，
     *       不是为了强制每个实现都去统计；不统计的实现返回 false 也自洽。
     */
    [[nodiscard]] virtual bool observerThrew() const noexcept { return false; }

    /** 日志未启用或队列已满时仍可查询；不维护故障统计的实现返回空快照。 */
    [[nodiscard]] virtual HydrocapSessionFailureSummary failureSummary() const { return {}; }

protected:
    IHydrocapRecordingSession() = default;
};

} // namespace hydrocap::port
