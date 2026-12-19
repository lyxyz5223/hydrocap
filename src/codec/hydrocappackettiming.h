#pragma once

/**
 * @file hydrocappackettiming.h
 * @brief 编码包时间戳的兜底策略（纯函数）。
 *
 * 为什么单独拎出来：`avcodec_receive_packet` 理论上可能给 `AV_NOPTS_VALUE`
 * （编码器不填 pts）。若实现此时拿 0 顶替，时间轴就被拉回零点，封装器随后以
 * "non monotonically increasing dts" 报 MuxFailed——错误落在封装层，极难定位。
 * 正确的补法是"上一包 pts + 一个帧间隔"，只有首包才退回当前输入帧的 pts。
 *
 * 现有三个后端（nvenc / qsv / libx264）都没丢过 pts，这条分支端到端不可达，
 * 所以策略做成不依赖 AV* 类型的纯函数，由 tests/codec 逐分支钉住。
 */

#include <cstdint>
#include <optional>

namespace hydrocap::codec {

/**
 * @brief 给一个编码包定出 pts。
 * @param[in] packetPts         编码器给的 pts；缺失为 nullopt（对应 AV_NOPTS_VALUE）。
 * @param[in] lastPtsTicks      上一个成功定出的 pts（最近一次调用为 nullopt）。
 * @param[in] frameIntervalTicks 一个帧间隔（编码时间基下的 tick）。
 * @param[in] framePts          这一包对应的输入帧 pts；缺失为 nullopt。
 * @return 单调递增的 pts（编码时间基下的 tick）。
 * @note 优先级：编码器给的 pts > 上一包 + 帧间隔 > 输入帧的 pts > 0。
 *       第二档优先于第三档是刻意的：输入帧 pts 可能因重试/补帧与上一包倒挂，
 *       而封装器只认单调性；只有"还没有上一包"时才允许回到输入帧。
 * @note 三个参数都可能缺失，是给防御性路径留的；正常路径永远走第一档。
 */
[[nodiscard]] inline std::int64_t resolvePacketPts(std::optional<std::int64_t> packetPts,
                                                   std::optional<std::int64_t> lastPtsTicks,
                                                   std::int64_t frameIntervalTicks,
                                                   std::optional<std::int64_t> framePts) noexcept
{
    if (packetPts.has_value()) {
        return *packetPts;
    }
    if (lastPtsTicks.has_value()) {
        return *lastPtsTicks + frameIntervalTicks;
    }
    if (framePts.has_value()) {
        return *framePts;
    }
    return 0;
}

} // namespace hydrocap::codec
