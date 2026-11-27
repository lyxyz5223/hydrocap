#pragma once

/**
 * @file wpsrecliruntime.h
 * @brief CLI 的组合根：整个程序里只有这里认识"真实实现是哪几个"。
 *
 * 入口（--record / --start 后面的 worker）只拿到 `IWpsRecSessionFactory&`。测试要换掉
 * 采集或编码时，换的是这一层注入的对象，而不是入口里的分支——这也是为什么本文件里
 * 没有一处 `if (测试)`。
 */

#include "wpsrec/port/iwpsrecclock.h"
#include "wpsrec/port/iwpsrecfactories.h"

#include <memory>

namespace wpsrec::cli {

/**
 * @brief 一次 CLI 进程需要的全部后端。
 * @note 成员声明顺序就是依赖顺序：会话工厂引用前三个，所以它必须最后声明
 *       （逆序析构 → 会话工厂先走）。
 */
struct WpsRecCliRuntime {
    std::unique_ptr<port::IWpsRecClock> clock;             /**< 单调时钟，采集与会话共用。 */
    std::unique_ptr<port::IWpsRecSourceFactory> sources;   /**< 采集源工厂（Win32）。 */
    std::unique_ptr<port::IWpsRecEncoderFactory> encoders; /**< 编码器工厂（libav）。 */
    std::unique_ptr<port::IWpsRecMuxerFactory> muxers;     /**< 封装/重封装工厂（libav）。 */
    std::unique_ptr<port::IWpsRecSessionFactory> sessions; /**< 会话工厂（组合前三个）。 */
};

/**
 * @brief 装配一套真实后端。
 * @return 成功时携带运行时；装配失败（时钟或工厂造不出来）返回对应错误。
 * @note 这里**不**需要 FFmpeg 是否就绪的判断：`wpsrec_mux` / `wpsrec_codec` 不存在时
 *       CLI 目标根本不会被构建（见 src/cli/CMakeLists.txt）。
 */
[[nodiscard]] WpsRecResult<std::unique_ptr<WpsRecCliRuntime>> createRuntime();

} // namespace wpsrec::cli
