#pragma once

/**
 * @file wpsreclibavremuxer.h
 * @brief libavformat 的 IWpsRecRemuxer 实现：流拷贝换封装，不解码。
 *
 * 与 wpsreclibavmuxer.h 同一规矩：本头不出现任何 AV* 类型，FFmpeg 的 include 全在 .cpp 里，
 * 调用方（会话层）只认识 IWpsRecRemuxer。
 *
 * 这个类刻意做成无状态：每次 remux() 自己开文件、搬包、关文件。收尾与事后修复共用同一个
 * 入口，因此没有"修复模式"和"收尾模式"两套代码需要保持同步。
 */

#include "wpsrec/port/iwpsrecremuxer.h"

namespace wpsrec::mux {

/**
 * @brief 基于 libavformat 的重封装器。
 */
class WpsRecLibavRemuxer final : public port::IWpsRecRemuxer {
public:
    WpsRecLibavRemuxer() = default;
    ~WpsRecLibavRemuxer() override = default;

    WpsRecLibavRemuxer(const WpsRecLibavRemuxer&) = delete;
    WpsRecLibavRemuxer& operator=(const WpsRecLibavRemuxer&) = delete;

    WpsRecStatus remux(const port::WpsRecRemuxConfig& config) override;
};

} // namespace wpsrec::mux
