#pragma once

/**
 * @file iwpsrecsession.h
 * @brief 一次录制会话的门面（facade）。
 *
 * 这是 GUI 与 CLI 唯一需要认识的接口：它们不创建采集源、不碰编码器、不拼封装参数，
 * 也就没有任何理由去读实现细节。具体装配由 IWpsRecSessionFactory 在实现层完成。
 *
 * 状态机（严格）：
 *   Idle → Preparing → Recording ⇄ Paused → Finalizing → Completed
 *   任一步失败 → Failed（终态，需重新创建会话）
 *   * pause/resume 在错误状态下返回 FailedPrecondition，不崩、不静默
 *   * stop 在 Idle/Completed 返回 FailedPrecondition；在 Recording/Paused/Finalizing 都安全
 *   * 所有回调都在**内部线程**触发，实现方不得在回调里调用 stop() 造成自锁
 */

#include "wpsrec/core/wpsrecresult.h"
#include "wpsrec/core/wpsrecstatus.h"
#include "wpsrec/media/wpsrectimebase.h"

#include <cstdint>
#include <filesystem>
#include <string_view>

namespace wpsrec::port {

/**
 * @brief 会话状态。
 * @note 取值顺序即推进顺序；Failed 与 Completed 都是终态。
 */
enum class WpsRecSessionState : int {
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
constexpr std::string_view toString(WpsRecSessionState state) noexcept
{
    switch (state) {
    case WpsRecSessionState::Idle: return "idle";
    case WpsRecSessionState::Preparing: return "preparing";
    case WpsRecSessionState::Recording: return "recording";
    case WpsRecSessionState::Paused: return "paused";
    case WpsRecSessionState::Finalizing: return "finalizing";
    case WpsRecSessionState::Completed: return "completed";
    case WpsRecSessionState::Failed: return "failed";
    }
    return "unknown";
}

/**
 * @brief 录制过程中的实时统计。
 */
struct WpsRecSessionStats {
    media::WpsRecMediaTime elapsed{0};  /**< 已录制时长，不含暂停区间。 */
    std::uint64_t bytesWritten{0};      /**< 已落盘字节数。 */
    double fps{0.0};                    /**< 实际采集帧率。 */
    std::uint64_t droppedFrames{0};     /**< 因下游阻塞丢弃的帧数。 */
    double bitrateKbps{0.0};            /**< 当前平均码率。 */
};

/**
 * @brief 会话结束后的产物描述。
 */
struct WpsRecSessionResult {
    std::filesystem::path outputPath;   /**< 成品文件路径。 */
    media::WpsRecMediaTime duration{0}; /**< 成品时长。 */
    std::uint64_t bytes{0};             /**< 成品字节数。 */
    std::uint64_t frameCount{0};        /**< 视频帧数（纯音频会话为 0）。 */
    bool recovered{false};              /**< true 表示由中断恢复流程产出。 */
};

/**
 * @brief 会话观察者：所有方法都有默认空实现，入口只覆盖自己关心的那些。
 * @note 回调在内部线程触发，实现方不得在回调里做耗时操作或调用 stop()。
 */
class IWpsRecSessionObserver {
public:
    virtual ~IWpsRecSessionObserver() = default;

    /**
     * @brief 状态发生变化。
     * @param[in] state 新状态。
     */
    virtual void onStateChanged(WpsRecSessionState /*state*/) {}

    /**
     * @brief 周期性统计上报（约 1 秒一次）。
     * @param[in] stats 当前统计快照。
     */
    virtual void onStats(const WpsRecSessionStats& /*stats*/) {}

    /**
     * @brief 发生错误。
     * @param[in] status 错误详情；随后状态会切换到 Failed。
     */
    virtual void onError(const WpsRecStatus& /*status*/) {}

    /**
     * @brief 正常结束。
     * @param[in] result 产物描述。
     */
    virtual void onCompleted(const WpsRecSessionResult& /*result*/) {}
};

/**
 * @brief 录制会话。
 * @note 一个对象对应一次录制；结束后要重新录制必须重新创建。
 */
class IWpsRecRecordingSession {
public:
    virtual ~IWpsRecRecordingSession() = default;

    IWpsRecRecordingSession(const IWpsRecRecordingSession&) = delete;
    IWpsRecRecordingSession& operator=(const IWpsRecRecordingSession&) = delete;

    /**
     * @brief 订阅回调。
     * @param[in] observer 观察者指针，传 nullptr 取消订阅。
     * @note 观察者的生命周期由调用方保证覆盖会话存续期；指针不得为空悬。
     */
    virtual void attach(IWpsRecSessionObserver* observer) = 0;

    /**
     * @brief 开始录制。
     * @return 成功返回 Ok；重复开始返回 AlreadyExists；设备不可用返回 DeviceUnavailable。
     * @post 成功时状态从 Idle 进入 Preparing，随后进入 Recording。
     */
    virtual WpsRecStatus start() = 0;

    /**
     * @brief 暂停录制。
     * @return 成功返回 Ok；非 Recording 状态返回 FailedPrecondition。
     * @post 暂停区间不进入成品时间轴（实现内部收尾当前分段，继续时开新分段）。
     */
    virtual WpsRecStatus pause() = 0;

    /**
     * @brief 继续录制。
     * @return 成功返回 Ok；非 Paused 状态返回 FailedPrecondition。
     */
    virtual WpsRecStatus resume() = 0;

    /**
     * @brief 停止录制，同步完成"停止采集 → 冲刷编码器 → 写 trailer"。
     * @return 成功时携带产物描述；失败时携带错误原因。
     * @pre 状态为 Recording / Paused / Finalizing 之一。
     */
    virtual WpsRecResult<WpsRecSessionResult> stop() = 0;

    /**
     * @brief 取当前状态。
     * @return 状态枚举值。
     */
    [[nodiscard]] virtual WpsRecSessionState state() const noexcept = 0;

    /**
     * @brief 取当前统计快照。
     * @return 统计值，可在任意时刻调用。
     */
    [[nodiscard]] virtual WpsRecSessionStats stats() const noexcept = 0;

protected:
    IWpsRecRecordingSession() = default;
};

} // namespace wpsrec::port
