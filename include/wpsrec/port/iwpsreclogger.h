#pragma once

/**
 * @file iwpsreclogger.h
 * @brief 日志接口。
 * @note 模块只依赖它，不直接 printf / qDebug，这样 CLI 能把日志写到 stderr、
 *       GUI 能显示在面板、测试能吞掉——日志去向不是模块该关心的事。
 */

#include <string_view>

namespace wpsrec::port {

/**
 * @brief 日志级别，取值越大越严重。
 */
enum class WpsRecLogLevel : int {
    Trace = 0, /**< 逐帧级别的细节，仅排障时打开。 */
    Debug,     /**< 调用流程与参数。 */
    Info,      /**< 正常状态变化。 */
    Warn,      /**< 可降级的问题（丢帧、重采样）。 */
    Error,     /**< 导致本次录制失败的错误。 */
};

/**
 * @brief 日志级别转稳定字符串。
 * @param[in] level 待转换的级别。
 * @return 静态存储期的字符串视图。
 */
constexpr std::string_view toString(WpsRecLogLevel level) noexcept
{
    switch (level) {
    case WpsRecLogLevel::Trace: return "trace";
    case WpsRecLogLevel::Debug: return "debug";
    case WpsRecLogLevel::Info: return "info";
    case WpsRecLogLevel::Warn: return "warn";
    case WpsRecLogLevel::Error: return "error";
    }
    return "unknown";
}

/**
 * @brief 日志接收器。
 */
class IWpsRecLogger {
public:
    virtual ~IWpsRecLogger() = default;

    IWpsRecLogger(const IWpsRecLogger&) = delete;
    IWpsRecLogger& operator=(const IWpsRecLogger&) = delete;

    /**
     * @brief 写一条日志。
     * @param[in] level    日志级别，调用方可用它做过滤。
     * @param[in] category 模块名，例如 "capture"、"mux"。
     * @param[in] message  内容，不得包含换行（换行由实现负责）。
     * @note 可能在任意线程调用，实现必须自身线程安全；不得阻塞采集线程。
     */
    virtual void log(WpsRecLogLevel level, std::string_view category,
                     std::string_view message) = 0;

protected:
    IWpsRecLogger() = default;
};

} // namespace wpsrec::port
