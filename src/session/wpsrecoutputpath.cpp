#include "session/wpsrecoutputpath.h"

#include <array>
#include <cstddef>
#include <ctime>
#include <string>
#include <system_error>

namespace wpsrec::session {
namespace {

/**
 * @brief 按本地时区格式化一个时刻。
 * @param[in] now    待格式化的时刻。
 * @param[in] format strftime 格式串。
 * @return 格式化结果；失败时返回空串。
 */
std::string formatLocalTime(std::chrono::system_clock::time_point now, const char* format)
{
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    std::tm local{};
#if defined(_MSC_VER)
    if (localtime_s(&local, &seconds) != 0) {
        return {};
    }
#else
    if (localtime_r(&seconds, &local) == nullptr) {
        return {};
    }
#endif
    std::array<char, 32> buffer{};
    const std::size_t written = std::strftime(buffer.data(), buffer.size(), format, &local);
    return written == 0 ? std::string{} : std::string{buffer.data(), written};
}

/**
 * @brief 把文本里所有 from 换成 to。
 * @param[in,out] text 待替换的文本。
 * @param[in]     from 被替换的子串，不允许为空。
 * @param[in]     to   替换成的文本。
 */
void replaceAll(std::string& text, std::string_view from, std::string_view to)
{
    if (from.empty()) {
        return;
    }
    std::size_t position = 0;
    while ((position = text.find(from, position)) != std::string::npos) {
        text.replace(position, from.size(), to);
        position += to.size();
    }
}

/**
 * @brief 把文件名里不能出现的字符换成下划线。
 * @param[in] name 原始文件名主干。
 * @return 安全的主干；全被清空时返回空串。
 * @note 模板来自配置文件，含 `\` 时整条路径会被改向，因此这里一律当成普通字符处理。
 */
std::string sanitizeFileName(std::string name)
{
    constexpr std::string_view kInvalid = "\\/:*?\"<>|";
    for (char& character : name) {
        const auto value = static_cast<unsigned char>(character);
        if (value < 0x20 || kInvalid.find(character) != std::string_view::npos) {
            character = '_';
        }
    }
    // Windows 会静默丢掉结尾的空格与点，留着会造成"写的名字"和"磁盘上的名字"不一致。
    while (!name.empty() && (name.back() == ' ' || name.back() == '.')) {
        name.pop_back();
    }
    const std::size_t first = name.find_first_not_of(' ');
    if (first == std::string::npos) {
        return {};
    }
    return name.substr(first);
}

/**
 * @brief 取容器对应的扩展名。
 * @param[in] container 容器名。
 * @return 带点的扩展名。
 */
std::string extensionFor(const std::string& container)
{
    return container == "mkv" ? ".mkv" : ".mp4";
}

} // namespace

std::string expandNameTemplate(std::string_view nameTemplate, std::chrono::system_clock::time_point now)
{
    const std::string date = formatLocalTime(now, "%Y%m%d");
    const std::string time = formatLocalTime(now, "%H%M%S");

    std::string name{nameTemplate};
    replaceAll(name, "{datetime}", date + "_" + time);
    replaceAll(name, "{date}", date);
    replaceAll(name, "{time}", time);

    name = sanitizeFileName(std::move(name));
    return name.empty() ? std::string{"wpsrec"} : name;
}

WpsRecResult<std::filesystem::path> resolveOutputPath(const config::WpsRecOutputConfig& output,
                                                      std::chrono::system_clock::time_point now)
{
    const std::string stem = expandNameTemplate(output.nameTemplate, now);
    const std::string extension = extensionFor(output.container);

    std::filesystem::path candidate = output.directory / (stem + extension);

    // 同一秒内连开两次会话时模板会算出同一个名字；加序号而不是覆盖，
    // 是因为"已经录好的那一段"比"新文件名好看"值钱得多。
    //
    // 注意这里把 exists 的返回值取出来单独判，而不是写成
    // `while (exists(candidate, error) && !error && ...)`：那种写法在 error 置位时
    // 只是安静地退出循环，然后把一个**可能已经存在**的候选路径交给调用方——
    // 于是"不覆盖"这个唯一的承诺在最需要它的场合（权限出错、网络盘掉线）失效。
    // 查不清楚就不录，丢一次录制远比丢一段素材轻。
    std::error_code error;
    bool taken = std::filesystem::exists(candidate, error);
    int index = 1;
    while (!error && taken && index < 10'000) {
        candidate = output.directory / (stem + "-" + std::to_string(index) + extension);
        ++index;
        taken = std::filesystem::exists(candidate, error);
    }

    if (error) {
        return WpsRecStatus{WpsRecErrorCode::IoError,
                            "cannot check whether the output file already exists: "
                                + error.message()};
    }
    if (taken) {
        // 一万个候选都被占用：再往下试也只是拖时间，而且目录状态本身就可疑。
        return WpsRecStatus{WpsRecErrorCode::IoError,
                            "cannot find a free output file name: " + candidate.filename().string()};
    }
    return candidate;
}

} // namespace wpsrec::session
