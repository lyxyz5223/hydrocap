#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace hydrocap {

// Windows 的 path(string) 使用系统代码页，CLI 参数和文件名模板则始终是 UTF-8。
inline std::filesystem::path pathFromUtf8(std::string_view text)
{
    return std::filesystem::path{std::u8string(text.begin(), text.end())};
}

inline std::string utf8FromPath(const std::filesystem::path& path)
{
    const auto bytes = path.u8string();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

} // namespace hydrocap
