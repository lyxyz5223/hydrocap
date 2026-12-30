#pragma once

#include "hydrocap/port/ihydrocaplogger.h"

#include <fmt/format.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace hydrocap::logging {

using Level = port::HydrocapLogLevel;

struct HydrocapLogOptions {
    std::filesystem::path file;
    Level level{Level::Info};
    bool console{false};
    std::function<void(std::string_view)> consoleWriter;
    Level consoleLevel{Level::Trace};
    std::filesystem::path diagnosticDirectory;
    std::size_t normalCapacity{8192};
    std::size_t criticalCapacity{1024};
    std::size_t rotationBytes{10 * 1024 * 1024};
    std::size_t backups{2};
    std::size_t maxDirectoryBytes{300ULL * 1024ULL * 1024ULL};
};
using Options = HydrocapLogOptions;

struct HydrocapLogStats {
    std::uint64_t aggregated{};
    // 无法写入主日志的 Info 及以下记录：普通队列满，或已配置主文件但不可用
    // （打开失败，或运行期写入/刷新失败后不再重试）。
    std::uint64_t droppedNormal{};
    std::uint64_t emergency{};
    std::uint64_t droppedCritical{};
    std::uint64_t writeFailures{};
    std::uint64_t droppedSnapshots{};
    std::uint64_t highWatermarkWarnings{};
};

class HydrocapLogBackend;

// 每个进程由入口持有一个会话。关闭时停止接收并排空队列，不依赖静态析构顺序。
class HydrocapLogSession final {
public:
    explicit HydrocapLogSession(Options options) noexcept;
    ~HydrocapLogSession();
    HydrocapLogSession(const HydrocapLogSession&) = delete;
    HydrocapLogSession& operator=(const HydrocapLogSession&) = delete;

private:
    std::shared_ptr<HydrocapLogBackend> m_backend;
};
using Session = HydrocapLogSession;

[[nodiscard]] std::filesystem::path defaultDirectory();
void pruneDiagnosticsDirectory(const std::filesystem::path& directory,
                               std::size_t maxTotalBytes = 300ULL * 1024ULL * 1024ULL) noexcept;
[[nodiscard]] bool fileReady() noexcept;
[[nodiscard]] HydrocapLogStats stats() noexcept;
void write(Level level, std::string_view category, std::string_view message) noexcept;
void submitSnapshot(std::string text) noexcept;
// 仅供非实时线程使用，等待调用前已入队的记录写完并刷新。
void flush() noexcept;

namespace detail {
// 仅供内置适配器使用：当调用方必须在消息构造前避免格式化或有状态处理时，
// 才需要提前询问后端。普通业务日志直接调用 log()，不要在调用点判断级别。
[[nodiscard]] bool accepts(Level level) noexcept;
} // namespace detail

template<class... Args>
void log(Level level, std::string_view category, fmt::format_string<Args...> format, Args&&... args) noexcept
{
    if (!detail::accepts(level)) return;
    try {
        write(level, category, fmt::format(format, std::forward<Args>(args)...));
    } catch (...) {
        write(Level::Error, "logging", "formatting failed");
    }
}

} // namespace hydrocap::logging
