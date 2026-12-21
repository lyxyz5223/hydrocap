#pragma once

#include <string_view>

namespace hydrocap::cli::console {

// stdout 只用于用户请求的结果。错误、提示、进度走 stderr，日志由独立后端接管。
void setQuiet(bool quiet) noexcept;
void print(std::string_view text) noexcept;
void println(std::string_view text) noexcept;
void error(std::string_view message) noexcept;
void notice(std::string_view message) noexcept;
void progress(int percent) noexcept;
void finishProgress() noexcept;
void logLine(std::string_view line) noexcept;

} // namespace hydrocap::cli::console
