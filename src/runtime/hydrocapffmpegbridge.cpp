#include "runtime/hydrocapffmpegbridge.h"

#include "logging/hydrocaplog.h"

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavutil/log.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <algorithm>
#include <cstdarg>
#include <mutex>
#include <string>
#include <string_view>

namespace hydrocap::runtime {
namespace {

logging::Level levelFor(int level) noexcept
{
    const int severity = level & 0xff;
    if (severity <= AV_LOG_ERROR) return logging::Level::Error;
    if (severity <= AV_LOG_WARNING) return logging::Level::Warn;
    if (severity <= AV_LOG_INFO) return logging::Level::Info;
    if (severity <= AV_LOG_VERBOSE) return logging::Level::Debug;
    return logging::Level::Trace;
}

std::string categoryFor(void* context)
{
    if (context == nullptr) return "ffmpeg";
    const auto* avClass = *static_cast<const AVClass* const*>(context);
    if (avClass == nullptr || avClass->class_name == nullptr) return "ffmpeg";
    std::string_view name{av_default_item_name(context)};
    if (name.empty()) name = avClass->class_name;
    std::string category{"ffmpeg."};
    // 类名由库提供，理论上不含控制字符；仍只保留可打印 ASCII，避免伪造多行日志。
    for (const unsigned char ch : name) {
        if (category.size() >= 96) break;
        category.push_back(ch >= 0x20 && ch < 0x7f ? static_cast<char>(ch) : '?');
    }
    return category;
}

void bridgeLog(void* context, int level, const char* format, va_list arguments)
{
    if (format == nullptr || level == AV_LOG_QUIET) return;
    const auto target = levelFor(level);
    if (!logging::detail::accepts(target)) return;
    try {
        // libav 用 print_prefix 决定下一次是否补上下文前缀。每个线程各记各的，
        // 与 FFmpeg 自身多线程日志的要求一致；格式化只在选中的级别进行。
        thread_local int printPrefix = 1;
        char buffer[4096];
        va_list copy;
        va_copy(copy, arguments);
        const int written = av_log_format_line2(context, level, format, copy, buffer,
                                                static_cast<int>(sizeof(buffer)), &printPrefix);
        va_end(copy);
        if (written < 0) {
            logging::write(target, "ffmpeg", "FFmpeg log formatting failed");
            return;
        }
        const auto length = std::min<std::size_t>(static_cast<std::size_t>(written), sizeof(buffer) - 1);
        std::string message{buffer, length};
        while (!message.empty() && (message.back() == '\n' || message.back() == '\r')) {
            message.pop_back();
        }
        for (char& ch : message) {
            if (ch == '\n' || ch == '\r' || ch == '\0') ch = ' ';
        }
        if (written >= static_cast<int>(sizeof(buffer))) message += " [truncated]";
        logging::write(target, categoryFor(context), message);
    } catch (...) {
        // 日志桥不能把异常越过 C 回调边界。日志系统自身的应急路径会处理失败。
        logging::write(logging::Level::Error, "logging", "FFmpeg log bridge failed");
    }
}

} // namespace

void installFfmpegLogBridge() noexcept
{
    static std::once_flag installed;
    std::call_once(installed, [] {
        // 全局门槛放到最宽，细粒度过滤由统一日志后端完成。探测用的临时静默器
        // 仍会保存并恢复这个值；静默期间连格式化和入队都不会发生。
        av_log_set_level(AV_LOG_TRACE);
        av_log_set_callback(bridgeLog);
    });
}

} // namespace hydrocap::runtime
