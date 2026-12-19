#pragma once

/**
 * @file hydrocapframepacer.h
 * @brief 出帧节奏控制：把"现在该不该出一帧、这一帧的 pts 是多少"从采集线程里抠出来。
 *
 * 为什么单独一个类：这部分是纯算术，一旦和线程、睡眠、抓屏搅在一起就只能靠"跑一秒数一下帧数"
 * 来测，既慢又不稳定。抽出来之后，30fps 序列、慢半拍、丢帧补位全部可以用确定的数字验证。
 *
 * 时间基准：所有输入输出的 HydrocapMediaTime 都处在**同一把时钟**下（会话层的单调时钟），
 * 本类不做任何绝对时间/日历换算。
 */

#include "hydrocap/media/hydrocaptimebase.h"

#include <cstdint>

namespace hydrocap::capture {

/**
 * @brief 定帧率节拍器。
 * @note pts 一律取"第 n 帧 = n × 间隔"的归一化值，而不是抓屏完成时的墙钟时间：
 *       前者保证输出恒定帧率（容器里不会出现时长抖动），后者会让播放端的节奏跟着抓屏抖动。
 */
class HydrocapFramePacer final {
public:
    HydrocapFramePacer() = default;

    /**
     * @brief 重置节拍器。
     * @param[in] start     录制零点，处于注入时钟的同一时基下。
     * @param[in] frameRate 目标帧率；非法时进入"不停产但不动"的空转状态（interval 为 0）。
     * @post pts() == 0 且 nextDeadline() == start。
     */
    void reset(media::HydrocapMediaTime start, media::HydrocapRational frameRate) noexcept;

    /**
     * @brief 取帧间隔。
     * @return 一帧的时长；帧率非法时为 0。
     */
    [[nodiscard]] media::HydrocapMediaTime interval() const noexcept { return m_interval; }

    /**
     * @brief 取当前待出帧的 pts。
     * @return 归一化时间戳，等于帧序号 × 间隔。
     */
    [[nodiscard]] media::HydrocapMediaTime pts() const noexcept { return m_interval * m_frameIndex; }

    /**
     * @brief 取当前待出帧的绝对截止时间。
     * @return start + pts()。
     */
    [[nodiscard]] media::HydrocapMediaTime nextDeadline() const noexcept
    {
        return m_start + pts();
    }

    /**
     * @brief 取当前帧序号。
     * @return 已产出的帧数（即将产出的这一帧的序号）。
     */
    [[nodiscard]] std::int64_t frameIndex() const noexcept { return m_frameIndex; }

    /**
     * @brief 推进到下一帧，并把明显落后的部分跳过。
     * @param[in] now 当前时间。
     * @return 本次跳过的帧数（0 表示没落后）。
     * @note 抓屏偶尔卡顿（例如切全屏、GPU 重建）会落后好几格；若老老实实补帧，播放端
     *       会看到一段"快放"。所以这里直接快进到"下一次截止时间不早于 now"的那一格，
     *       丢掉的帧数如实返回，交给统计上报。
     * @note 快进的落点是"下一次截止时间仍不早于 now"的那一格，所以掉帧之后相位固定在
     *       比 now 落后不到一格的位置：延迟只在掉帧那一帧清算一次，不会在之后每一帧里
     *       被反复付账。返回值按"被越过的格子数"计，包含本该出却没来得及出的那一格。
     */
    std::int64_t advance(media::HydrocapMediaTime now) noexcept;

private:
    media::HydrocapMediaTime m_start{0};                /**< 录制零点。 */
    media::HydrocapMediaTime m_interval{0};             /**< 帧间隔。 */
    std::int64_t m_frameIndex{0};                     /**< 当前帧序号。 */
};

} // namespace hydrocap::capture
