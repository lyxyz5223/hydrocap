#pragma once

/**
 * @file hydrocaplibavremuxer.h
 * @brief libavformat 的 IHydrocapRemuxer 实现：流拷贝换封装，不解码。
 *
 * 与 hydrocaplibavmuxer.h 同一规矩：本头不出现任何 AV* 类型，FFmpeg 的 include 全在 .cpp 里，
 * 调用方（会话层）只认识 IHydrocapRemuxer。
 *
 * 这个类刻意做成无状态：每次 remux() 自己开文件、搬包、关文件。收尾与事后修复共用同一个
 * 入口，因此没有"修复模式"和"收尾模式"两套代码需要保持同步。
 */

#include "hydrocap/port/ihydrocapremuxer.h"

namespace hydrocap::mux {

/**
 * @brief 基于 libavformat 的重封装器。
 */
class HydrocapLibavRemuxer final : public port::IHydrocapRemuxer {
public:
    HydrocapLibavRemuxer() = default;
    ~HydrocapLibavRemuxer() override = default;

    HydrocapLibavRemuxer(const HydrocapLibavRemuxer&) = delete;
    HydrocapLibavRemuxer& operator=(const HydrocapLibavRemuxer&) = delete;

    HydrocapStatus remux(const port::HydrocapRemuxConfig& config) override;
};

} // namespace hydrocap::mux
