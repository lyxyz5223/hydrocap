// 架构守卫：接口头文件不许出现第三方/平台类型。
//
// 这条测试是"解耦"的自动化保障。谁在 public 头里 include 了 <QImage>、<libavcodec/...>
// 或 <windows.h>，CI 立刻红，而不是等到某天想把 Qt 换成 WGC 时才发现全工程被污染。

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace hydrocap {
namespace {

namespace fs = std::filesystem;

/**
 * @brief 一个公共头文件及其全文。
 */
struct HeaderFile {
    fs::path path;
    std::string text;
};

fs::path utf8Path(std::string_view text)
{
    return fs::path{std::u8string(text.begin(), text.end())};
}

/**
 * @brief 递归读取公共头文件。
 * @return 按路径排序的头文件列表；目录不存在时返回空。
 */
std::vector<HeaderFile> loadPublicHeaders()
{
    const fs::path root = utf8Path(HYDROCAP_PUBLIC_INCLUDE_DIR);
    std::vector<fs::path> paths;

    if (!fs::exists(root)) {
        return {};
    }
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const auto ext = entry.path().extension().string();
        if (ext == ".h" || ext == ".hpp") {
            paths.push_back(entry.path());
        }
    }
    std::sort(paths.begin(), paths.end());

    std::vector<HeaderFile> headers;
    headers.reserve(paths.size());
    for (const auto& p : paths) {
        std::ifstream in(p, std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        headers.push_back({p, ss.str()});
    }
    return headers;
}

/**
 * @brief 抽出所有 #include 行。
 * @param[in] text 文件全文。
 * @return 去掉行首空白后的 include 行。
 */
std::vector<std::string> includeLines(const std::string& text)
{
    std::vector<std::string> lines;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos) {
            continue;
        }
        if (line.compare(first, 8, "#include") == 0) {
            lines.push_back(line);
        }
    }
    return lines;
}

TEST(HeaderHygieneTest, PublicHeadersExist)
{
    const auto headers = loadPublicHeaders();
    EXPECT_FALSE(headers.empty()) << "未找到公共头文件，检查 HYDROCAP_PUBLIC_INCLUDE_DIR="
                                  << HYDROCAP_PUBLIC_INCLUDE_DIR;
}

TEST(HeaderHygieneTest, EveryHeaderIsSelfContained)
{
    // 真正的"自包含"由 CMake 里的 hydrocap_header_check 目标保证（每个头单独编译一次）。
    // 这里做补充检查：每个头都必须有 #pragma once，防止重复包含导致的重复定义。
    for (const auto& header : loadPublicHeaders()) {
        EXPECT_NE(header.text.find("#pragma once"), std::string::npos)
            << header.path.string() << " 缺少 #pragma once";
    }
}

TEST(HeaderHygieneTest, NoThirdPartyIncludesLeakIntoInterfaces)
{
    // 这些子串一旦出现在 #include 行里，说明抽象层被具体实现污染了
    const std::vector<std::string> forbidden = {
        "<Q",                  // Qt（QtCore/QtGui/QtWidgets...）
        "libavcodec", "libavformat", "libavutil", "libswscale", "libswresample",
        "<windows.h>", "audioclient", "<d3d11", "<dxgi", "<objbase", "mmsystem",
        "<gtest",              // 测试框架不许进公共头
        "<QImage", "AVFrame", "AVPacket", "AVFormatContext", "IMFSample",
    };

    for (const auto& header : loadPublicHeaders()) {
        for (const auto& line : includeLines(header.text)) {
            for (const auto& token : forbidden) {
                EXPECT_EQ(line.find(token), std::string::npos)
                    << header.path.string() << " 泄漏了平台/第三方依赖：" << line;
            }
        }
    }
}

TEST(HeaderHygieneTest, InterfacesDoNotUseStdio)
{
    // 抽象层不做 I/O：日志走 IHydrocapLogger，错误走 HydrocapStatus
    for (const auto& header : loadPublicHeaders()) {
        for (const auto& line : includeLines(header.text)) {
            EXPECT_EQ(line.find("<cstdio>"), std::string::npos)
                << header.path.string() << " 不应在接口层使用 C 标准 I/O";
            EXPECT_EQ(line.find("<iostream>"), std::string::npos)
                << header.path.string() << " 不应在接口层使用 iostream";
        }
    }
}

} // namespace
} // namespace hydrocap
