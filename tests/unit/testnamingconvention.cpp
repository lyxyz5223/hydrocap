// 命名规范守卫：把以下五条约定变成可执行的断言。
//   1. 文件名全小写连写，且以 hydrocap 开头（hydrocapvideoframe.h）；
//   2. 类型名 Hydrocap / IHydrocap 前缀 + 驼峰；
//   3. 接口文件（port/ 目录）文件名保留 i 前缀且保留前缀名（ihydrocapencoder.h）；
//   4. 成员函数首字母小写驼峰，成员变量 m_ / 静态成员 s_，全局变量 g_；
//   5. 代码里不出现自定义的全小写 + 下划线标识符（std 等第三方名字不在此列）。
//
// 手工遵守约定靠不住，于是让 CI 来记这件事：谁新增一个 VideoSource.h 或者一个裸名字的
// 结构体，这里立刻红。检查范围是 include/hydrocap/**/*.h 与 src/**/*.{h,cpp}；
// tests/ 与 tools/ 不在此列（测试文件靠 test 前缀被 gtest 发现，工具入口固定叫 main.cpp）。

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace hydrocap {
namespace {

namespace fs = std::filesystem;

/**
 * @brief 一个公共头文件及其全文。
 */
struct HeaderDoc {
    fs::path path;
    std::string text;

};

fs::path utf8Path(std::string_view text)
{
    return fs::path{std::u8string(text.begin(), text.end())};
}

/**
 * @brief 递归读取公共头文件。
 * @return 按路径排序的头文件列表。
 */
std::vector<HeaderDoc> loadHeaders()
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
        if (entry.path().extension().string() == ".h") {
            paths.push_back(entry.path());
        }
    }
    std::sort(paths.begin(), paths.end());

    std::vector<HeaderDoc> docs;
    docs.reserve(paths.size());
    for (const auto& p : paths) {
        std::ifstream in(p, std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        docs.push_back({p, ss.str()});
    }
    return docs;
}

/**
 * @brief 判断某行是否是注释的续行（以 * 或 // 开头）。
 * @param[in] line 原始行。
 * @return true 表示该行不参与类型声明扫描。
 */
bool isCommentLine(const std::string& line)
{
    const auto first = line.find_first_not_of(" \t");
    if (first == std::string::npos) {
        return true;
    }
    const std::string trimmed = line.substr(first);
    return trimmed.rfind("//", 0) == 0 || trimmed.rfind("*", 0) == 0
        || trimmed.rfind("/*", 0) == 0;
}

/**
 * @brief 判断类型名是否符合"前缀 + 驼峰"约定。
 * @param[in] name 类型名。
 * @return true 表示带 Hydrocap 或 IHydrocap 前缀。
 */
bool hasProjectPrefix(const std::string& name)
{
    return name.rfind("Hydrocap", 0) == 0 || name.rfind("IHydrocap", 0) == 0;
}

/**
 * @brief 判断某个关键字是否只是"enum class"里的修饰词而非类型名。
 * @param[in] token 正则第二个捕获组的内容。
 * @return true 表示应当跳过，例如 "enum class X" 里的 "class"。
 */
bool isElaboratedModifier(const std::string& token)
{
    return token == "class" || token == "struct" || token == "union" || token == "enum";
}

TEST(NamingConventionTest, AllPublicHeaderFileNamesAreLowercase)
{
    for (const auto& header : loadHeaders()) {
        const std::string name = header.path.filename().string();
        std::string lowered = name;
        std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        EXPECT_EQ(name, lowered)
            << "头文件名必须全小写（多单词不加分隔符）：" << header.path.string();
    }
}

TEST(NamingConventionTest, HeaderDirectoryNamesAreLowercase)
{
    // 只检查 include/hydrocap 这一棵树：工程外的上级目录（例如课程目录 ClassExamProject）
    // 不归命名规范管，也不该让测试变红。
    const fs::path root = utf8Path(HYDROCAP_PUBLIC_INCLUDE_DIR);
    for (const auto& header : loadHeaders()) {
        for (const auto& part : header.path.lexically_relative(root)) {
            const std::string name = part.string();
            if (name.empty() || name == "/" || name == "\\" || name == "." || name == "..") {
                continue;
            }
            std::string lowered = name;
            std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            EXPECT_EQ(name, lowered) << "目录名也必须全小写：" << header.path.string();
        }
    }
}

/**
 * @brief 判断文件名是否带工程前缀：hydrocap 开头，接口文件允许 i 前缀。
 * @param[in] name 不含路径的文件名。
 * @return true 表示带 hydrocap / ihydrocap 前缀。
 */
bool hasFilePrefix(const std::string& name)
{
    return name.rfind("hydrocap", 0) == 0 || name.rfind("ihydrocap", 0) == 0;
}

TEST(NamingConventionTest, PublicHeaderFileNamesCarryProjectPrefix)
{
    // include/hydrocap/ 这一层已经有路径前缀，但文件名自己也要带。理由很实际：编译错误、
    // 崩溃栈、IDE 的 "Open File" 里看到的只是基名，没有前缀就分不清是哪个库的头。
    std::size_t checked = 0;
    for (const auto& header : loadHeaders()) {
        const std::string name = header.path.filename().string();
        ++checked;
        EXPECT_TRUE(hasFilePrefix(name))
            << "公共头文件名必须带 hydrocap 前缀（接口为 ihydrocap）：" << header.path.string();
    }
    EXPECT_GT(checked, 20U) << "未扫描到公共头文件，检查 include 根路径是否配置正确";
}

/**
 * @brief 收集目录下指定后缀的文件。
 * @param[in] root       根目录。
 * @param[in] extensions 关心的后缀（含点，例如 ".h"）。
 * @return 按路径排序的文件列表。
 */
std::vector<fs::path> collectFiles(const fs::path& root, const std::vector<std::string>& extensions)
{
    std::vector<fs::path> paths;
    if (!fs::exists(root)) {
        return paths;
    }
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string ext = entry.path().extension().string();
        if (std::find(extensions.begin(), extensions.end(), ext) != extensions.end()) {
            paths.push_back(entry.path());
        }
    }
    std::sort(paths.begin(), paths.end());
    return paths;
}

TEST(NamingConventionTest, ImplementationFileNamesCarryProjectPrefix)
{
    // src/ 下的文件不在 hydrocap/ 目录里，路径帮不了忙，只能靠文件名自己带前缀：
    // 否则 #include "capture/framepacer.h" 会把内部实现头伪装成一个通用工具头。
    const fs::path sourceRoot = utf8Path(HYDROCAP_SOURCE_DIR);
    const auto files = collectFiles(sourceRoot / "src", {".h", ".cpp"});

    std::size_t checked = 0;
    for (const auto& file : files) {
        const std::string name = file.filename().string();
        ++checked;
        EXPECT_TRUE(hasFilePrefix(name))
            << "实现层文件名必须带 hydrocap 前缀（例如 hydrocapframepacer.cpp）：" << file.string();
    }
    EXPECT_GT(checked, 5U) << "未扫描到实现层文件，检查 HYDROCAP_SOURCE_DIR 是否配置正确";
}

TEST(NamingConventionTest, InterfaceHeaderFileNamesKeepInterfacePrefix)
{
    // port/ 目录专放接口，因此文件名必须保留 i 前缀，且不能把 Hydrocap 前缀名吃掉：
    // 接口类型叫 IHydrocapEncoder，文件就叫 ihydrocapencoder.h，一眼能对回类型。
    const fs::path portRoot = utf8Path(HYDROCAP_PUBLIC_INCLUDE_DIR) / "hydrocap" / "port";

    std::size_t checked = 0;
    for (const auto& header : loadHeaders()) {
        const fs::path rel = header.path.lexically_relative(portRoot);
        const std::string relText = rel.generic_string();
        if (relText.empty() || relText.rfind("..", 0) == 0) {
            continue; // 不在 port/ 目录下
        }
        ++checked;

        const std::string name = header.path.filename().string();
        EXPECT_EQ(name.rfind("ihydrocap", 0), 0U)
            << "接口文件名必须为 ihydrocap<名字>.h（保留 i 前缀与 Hydrocap 前缀名）："
            << header.path.string();

        EXPECT_NE(header.text.find("class IHydrocap"), std::string::npos)
            << "port/ 下的文件应声明接口，但没有找到 class IHydrocap…："
            << header.path.string();
    }

    EXPECT_GT(checked, 5U) << "未扫描到接口头文件，检查 include 根路径是否配置正确";
}

TEST(NamingConventionTest, EveryTypeDeclarationUsesProjectPrefix)
{
    // 只匹配 class / struct / union / enum 后紧跟的标识符；
    // 模板参数写成 typename T，因此不会被误判。
    const std::regex declaration(R"(\b(class|struct|union|enum)\s+([A-Za-z_][A-Za-z0-9_]*))");

    for (const auto& header : loadHeaders()) {
        std::istringstream stream(header.text);
        std::string line;
        int lineNumber = 0;
        while (std::getline(stream, line)) {
            ++lineNumber;
            if (isCommentLine(line)) {
                continue;
            }
            for (auto it = std::sregex_iterator(line.begin(), line.end(), declaration);
                 it != std::sregex_iterator(); ++it) {
                const std::string name = (*it)[2].str();
                if (isElaboratedModifier(name)) {
                    continue; // "enum class X" 里的 class 不是类型名
                }
                EXPECT_TRUE(hasProjectPrefix(name))
                    << header.path.string() << ":" << lineNumber << " 类型 " << name
                    << " 缺少 Hydrocap / IHydrocap 前缀";
            }
        }
    }
}

TEST(NamingConventionTest, ScannedSomething)
{
    // 防止正则写错导致"永远通过"的假绿：至少应该扫到一批类型
    const auto headers = loadHeaders();
    ASSERT_FALSE(headers.empty());
    std::size_t declarations = 0;
    const std::regex declaration(R"(\b(class|struct|union|enum)\s+([A-Za-z_][A-Za-z0-9_]*))");
    for (const auto& header : headers) {
        std::istringstream stream(header.text);
        std::string line;
        while (std::getline(stream, line)) {
            if (isCommentLine(line)) {
                continue;
            }
            for (auto it = std::sregex_iterator(line.begin(), line.end(), declaration);
                 it != std::sregex_iterator(); ++it) {
                if (!isElaboratedModifier((*it)[2].str())) {
                    ++declarations;
                }
            }
        }
    }
    EXPECT_GT(declarations, 20U) << "扫描到的类型声明过少，检查正则是否失效";
}

/**
 * @brief 把注释与字符串/字符字面量抹成空格，只留下可分析的代码。
 * @param[in] text 原始文本。
 * @return 与输入等长（保留换行）的代码文本。
 * @note 注释里出现的旧名字、字符串里的 "mp4" 都不该参与命名检查。
 */
std::string stripCommentsAndLiterals(const std::string& text)
{
    enum class State { code, lineComment, blockComment, stringLiteral, charLiteral };

    std::string out;
    out.reserve(text.size());
    State state = State::code;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        const char next = (i + 1 < text.size()) ? text[i + 1] : '\0';
        switch (state) {
        case State::code:
            if (ch == '/' && next == '/') {
                state = State::lineComment;
                out.append(2, ' ');
                ++i;
            } else if (ch == '/' && next == '*') {
                state = State::blockComment;
                out.append(2, ' ');
                ++i;
            } else if (ch == '"') {
                state = State::stringLiteral;
                out.push_back(' ');
            } else if (ch == '\'' && (i == 0 || !std::isalnum(static_cast<unsigned char>(text[i - 1])))) {
                state = State::charLiteral;
                out.push_back(' ');
            } else {
                // 数字分隔符 1'000'000 里的单引号不是字符字面量
                out.push_back(ch);
            }
            break;
        case State::lineComment:
            if (ch == '\n') {
                state = State::code;
                out.push_back('\n');
            } else {
                out.push_back(' ');
            }
            break;
        case State::blockComment:
            if (ch == '*' && next == '/') {
                state = State::code;
                out.append(2, ' ');
                ++i;
            } else {
                out.push_back(ch == '\n' ? '\n' : ' ');
            }
            break;
        case State::stringLiteral:
        case State::charLiteral: {
            const char quote = (state == State::stringLiteral) ? '"' : '\'';
            if (ch == '\\' && next != '\0') {
                out.append(2, ' ');
                ++i;
            } else if (ch == quote) {
                state = State::code;
                out.push_back(' ');
            } else {
                out.push_back(ch == '\n' ? '\n' : ' ');
            }
            break;
        }
        }
    }
    return out;
}

/**
 * @brief 去掉行首尾空白。
 * @param[in] text 原始行。
 * @return 去掉空白后的副本。
 */
std::string trimmed(const std::string& text)
{
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

/**
 * @brief 判断一行是否是一条"纯数据成员"声明（不含函数、using、嵌套类型）。
 * @param[in]  line     一行代码（已去注释与字面量）。
 * @param[out] name     成员名。
 * @param[out] isStatic 是否为静态成员。
 * @return true 表示这行是一条数据成员声明。
 */
bool parseDataMemberLine(const std::string& line, std::string& name, bool& isStatic)
{
    const std::string s = trimmed(line);
    if (s.size() < 3 || s.back() != ';' || s.find('(') != std::string::npos) {
        return false;
    }
    for (const char* prefix : {"using", "typedef", "friend", "class", "struct", "enum",
                               "static_assert", "template", "return", "#", "}"}) {
        if (s.rfind(prefix, 0) == 0) {
            return false;
        }
    }

    isStatic = s.find("static ") != std::string::npos;

    std::string body = s.substr(0, s.size() - 1);
    const auto eq = body.find('=');
    if (eq != std::string::npos) {
        body = body.substr(0, eq);
    }
    const auto brace = body.find('{');
    if (brace != std::string::npos) {
        body = body.substr(0, brace);
    }

    const std::regex tail(R"(([A-Za-z_][A-Za-z0-9_]*)\s*$)");
    std::smatch match;
    if (!std::regex_search(body, match, tail)) {
        return false;
    }
    name = match[1].str();
    // 至少要像 "类型 名字" 两段，排除单独一行的宏或续行
    return body.find_first_of(" \t") != std::string::npos;
}

TEST(NamingConventionTest, NoSnakeCaseIdentifiers)
{
    // 本工程自己的标识符一律不出现"全小写 + 下划线"；m_ / s_ / g_ 是唯一允许的下划线前缀。
    // std:: 限定的名字（std::int32_t、std::bad_variant_access …）不归本工程管，先整体抹掉。
    const std::regex stdQualified(R"(\bstd::[A-Za-z0-9_:]*)");
    // 成员访问与限定名后面的标识符不归本工程命名规则管：`it->has_value()`、
    // `std::optional::has_value`、`foo.bar_baz` 里的 `has_value` / `bar_baz` 都是
    // 别人的接口。早先只看"行首是不是 std::"，于是 `std::optional` 被抹掉之后
    // 剩下的 `has_value` 被当成裸标识符，逼得业务代码把 `x.has_value()` 写成
    // `x ? true : false` 来躲检查——那是检查器的 bug，不该让业务代码迁就。
    const std::regex memberAccess(R"((?:->|\.|::)\s*[A-Za-z_][A-Za-z0-9_]*)");
    // 但 `::` 会连**本工程自己的**类外定义一起抹掉：`void HydrocapFoo::do_thing()` 里
    // 整个 `::do_thing` 被抹，`do_thing` 就不再受检查。所以额外把类外定义的
    // "类名::函数名" 抓出来单独验一遍——只验后半个名字是不是 snake_case。
    const std::regex qualifiedDefinition(R"(\b([A-Za-z_][A-Za-z0-9_]*)::~?([A-Za-z_][A-Za-z0-9_]*)\s*\()");
    const std::regex snake(R"(\b([a-z][A-Za-z0-9]*_[A-Za-z0-9_]+)\b)");
    const std::vector<std::string> allowedPrefix{"m_", "s_", "g_"};
    const std::vector<std::string> languageKeywords{
        "static_assert", "static_cast", "dynamic_cast", "reinterpret_cast", "const_cast"};

    std::size_t scanned = 0;
    for (const auto& header : loadHeaders()) {
        std::string code = stripCommentsAndLiterals(header.text);

        // 先把"类外定义"的函数名挑出来单独查：`void HydrocapFoo::do_thing() {` 里的
        // `do_thing` 会被下面的 memberAccess 连 `::` 一起抹掉，不在这里查就漏了。
        {
            std::istringstream rawStream(code);
            std::string rawLine;
            int rawLineNumber = 0;
            while (std::getline(rawStream, rawLine)) {
                ++rawLineNumber;
                for (auto it = std::sregex_iterator(rawLine.begin(), rawLine.end(),
                                                    qualifiedDefinition);
                     it != std::sregex_iterator(); ++it) {
                    const std::string functionName = (*it)[2].str();
                    // 构造/析构函数名与类同名，必然是驼峰（类名本来就是驼峰）。
                    if (functionName == (*it)[1].str()) {
                        continue;
                    }
                    ++scanned;
                    if (std::any_of(allowedPrefix.begin(), allowedPrefix.end(),
                                    [&functionName](const std::string& p) {
                                        return functionName.rfind(p, 0) == 0;
                                    })) {
                        continue;
                    }
                    if (std::regex_match(functionName, snake)) {
                        ADD_FAILURE() << header.path.string() << ":" << rawLineNumber
                                      << " 类外定义的 " << (*it)[1].str() << "::" << functionName
                                      << " 使用了全小写+下划线；成员函数请用 camelCase";
                    }
                }
            }
        }

        code = std::regex_replace(code, memberAccess, " ");
        code = std::regex_replace(code, stdQualified, " ");

        std::istringstream stream(code);
        std::string line;
        int lineNumber = 0;
        while (std::getline(stream, line)) {
            ++lineNumber;
            if (trimmed(line).rfind('#', 0) == 0) {
                continue; // #include <string_view> 这类头文件名不是本工程的标识符
            }
            for (auto it = std::sregex_iterator(line.begin(), line.end(), snake);
                 it != std::sregex_iterator(); ++it) {
                const std::string token = (*it)[1].str();
                ++scanned;
                if (std::any_of(allowedPrefix.begin(), allowedPrefix.end(),
                                [&token](const std::string& p) { return token.rfind(p, 0) == 0; })) {
                    continue;
                }
                if (std::find(languageKeywords.begin(), languageKeywords.end(), token)
                    != languageKeywords.end()) {
                    continue;
                }
                ADD_FAILURE() << header.path.string() << ":" << lineNumber << " 标识符 " << token
                              << " 使用了全小写+下划线；成员函数/变量请用 camelCase，"
                                 "成员变量 m_ / 静态 s_ / 全局 g_";
            }
        }
    }
    EXPECT_GT(scanned, 0U) << "未扫描到任何带下划线的标识符，检查扫描逻辑是否失效";
}

TEST(NamingConventionTest, ClassDataMembersUseMemberPrefix)
{
    // class / struct 体内（private / protected 区）的数据成员必须 m_ 前缀，静态成员用 s_。
    // 公开字段的纯值对象（HydrocapVideoFormat 之类）属于 POD，不在本条约束内。
    const std::regex classOpen(R"(^\s*(class|struct)\s+([A-Za-z_][A-Za-z0-9_]*))");
    const std::regex accessSpec(R"(^\s*(public|protected|private)\s*:)");

    struct Scope {
        bool isClass = false;
        int depth = 0;
        std::string access;
    };

    std::size_t checked = 0;
    for (const auto& header : loadHeaders()) {
        const std::string code = stripCommentsAndLiterals(header.text);
        std::istringstream stream(code);
        std::string line;
        int lineNumber = 0;
        int depth = 0;
        std::vector<Scope> scopes;

        while (std::getline(stream, line)) {
            ++lineNumber;
            std::smatch match;
            if (std::regex_search(line, match, classOpen)) {
                // 花括号可能在本行，也可能在下一行
                scopes.push_back({match[1].str() == "class", depth + 1,
                                  match[1].str() == "class" ? "private" : "public"});
            }

            if (!scopes.empty()) {
                Scope& top = scopes.back();
                if (std::regex_search(line, match, accessSpec)) {
                    top.access = match[1].str();
                } else if (depth == top.depth) {
                    std::string name;
                    bool isStatic = false;
                    if (parseDataMemberLine(line, name, isStatic)) {
                        ++checked;
                        if (top.access == "public") {
                            // 值对象（HydrocapVideoFormat 之类）的公开字段就是它的对外契约，
                            // 保持 camelCase 才能写 {.width = 1920} 这种可读的聚合初始化。
                            EXPECT_NE(name.rfind("m_", 0), 0U)
                                << header.path.string() << ":" << lineNumber << " 公开字段 " << name
                                << " 不应带 m_ 前缀：值对象公开字段保持 camelCase，"
                                   "m_ 只用于 class 内部状态";
                        } else {
                            const std::string want = isStatic ? "s_" : "m_";
                            EXPECT_EQ(name.rfind(want, 0), 0U)
                                << header.path.string() << ":" << lineNumber << " 成员 " << name
                                << " 缺少 " << want << " 前缀";
                        }
                    }
                }
            }

            for (const char ch : line) {
                if (ch == '{') {
                    ++depth;
                } else if (ch == '}') {
                    --depth;
                }
            }
            while (!scopes.empty() && depth < scopes.back().depth) {
                scopes.pop_back();
            }
        }
    }
    EXPECT_GT(checked, 5U) << "未扫描到类数据成员，检查扫描逻辑是否失效";
}

TEST(NamingConventionTest, NamespaceScopeVariablesUseGlobalPrefix)
{
    // 命名空间作用域的变量（含 inline constexpr 常量）一律 g_ 前缀，
    // 这样在函数体里看到 g_ 就知道它是全局状态，不需要翻定义。
    std::size_t checked = 0;

    for (const auto& header : loadHeaders()) {
        const std::string code = stripCommentsAndLiterals(header.text);
        std::istringstream stream(code);
        std::string line;
        int lineNumber = 0;
        int depth = 0;

        while (std::getline(stream, line)) {
            ++lineNumber;
            std::string name;
            bool isStatic = false;
            if (depth == 1 && parseDataMemberLine(line, name, isStatic)) {
                ++checked;
                EXPECT_EQ(name.rfind("g_", 0), 0U)
                    << header.path.string() << ":" << lineNumber << " 全局变量 " << name
                    << " 缺少 g_ 前缀";
            }
            for (const char ch : line) {
                if (ch == '{') {
                    ++depth;
                } else if (ch == '}') {
                    --depth;
                }
            }
        }
    }
    EXPECT_GT(checked, 2U) << "未扫描到命名空间作用域变量，检查扫描逻辑是否失效";
}

TEST(NamingConventionTest, MemberFunctionsAreLowerCamel)
{
    // 成员函数（接口里的 virtual 声明）一律首字母小写驼峰：isOpen / onPacket / writeHeader。
    // 构造函数与析构函数天然是大写/带 ~，不在本条约束内。
    const std::regex virtualDecl(R"(virtual\s+[^();]*?\b([A-Za-z_][A-Za-z0-9_]*)\s*\()");
    std::size_t checked = 0;

    for (const auto& header : loadHeaders()) {
        const std::string code = stripCommentsAndLiterals(header.text);
        std::istringstream stream(code);
        std::string line;
        int lineNumber = 0;
        while (std::getline(stream, line)) {
            ++lineNumber;
            if (line.find('~') != std::string::npos) {
                continue; // 析构函数
            }
            for (auto it = std::sregex_iterator(line.begin(), line.end(), virtualDecl);
                 it != std::sregex_iterator(); ++it) {
                const std::string name = (*it)[1].str();
                ++checked;
                const bool lowerCamel = std::islower(static_cast<unsigned char>(name.front())) != 0;
                EXPECT_TRUE(lowerCamel)
                    << header.path.string() << ":" << lineNumber << " 成员函数 " << name
                    << " 应为首字母小写的驼峰命名";
            }
        }
    }
    EXPECT_GT(checked, 10U) << "未扫描到 virtual 成员函数，检查扫描逻辑是否失效";
}

TEST(NamingConventionTest, EnumValuesUseUpperCamel)
{
    // 枚举值一律大写驼峰：HydrocapErrorCode::InvalidArgument、HydrocapPixelFormat::Yuv420p。
    // 这样"首字母大写的标识符"在库里只有类型名和枚举值两类，扫一眼就能分辨角色。
    const std::regex enumBlock(R"(enum\s+class\s+([A-Za-z_][A-Za-z0-9_]*)[^{]*\{([^}]*)\})");
    const std::regex valueLine(R"(^\s*([A-Za-z_][A-Za-z0-9_]*))");
    std::size_t checked = 0;

    for (const auto& header : loadHeaders()) {
        const std::string code = stripCommentsAndLiterals(header.text);
        for (auto it = std::sregex_iterator(code.begin(), code.end(), enumBlock);
             it != std::sregex_iterator(); ++it) {
            const std::string enumName = (*it)[1].str();
            std::istringstream body((*it)[2].str());
            std::string line;
            while (std::getline(body, line)) {
                std::smatch match;
                if (!std::regex_search(line, match, valueLine)) {
                    continue;
                }
                const std::string value = match[1].str();
                ++checked;
                const bool upperCamel = std::isupper(static_cast<unsigned char>(value.front())) != 0;
                EXPECT_TRUE(upperCamel) << header.path.string() << " 枚举 " << enumName << "::" << value
                                        << " 应为首字母大写的驼峰（如 InvalidArgument）";
            }
        }
    }
    EXPECT_GT(checked, 40U) << "未扫描到枚举值，检查扫描逻辑是否失效";
}

TEST(NamingConventionTest, FakeEventNamesCarryKindPrefix)
{
    // 会话测试靠事件名区分"谁在什么阶段做了什么"：video:encode / audio:flush / mux:finalize。
    // 前缀本身是纯约定，没有机制强制：谁写一条不带前缀的事件，按名字查询的断言就会静默
    // 变弱（indexOf 找不到就返回 size()，EXPECT 直接放过）。所以拿替身源码里的
    // record("…") 字面量当输入，把约定变成断言。
    //
    // 边界：正则只认字面量。若将来写成 record(name)（变量/拼接），这条守卫会静默漏掉它。
    // 目前 14 处全是字面量；真需要动态事件名时，得改成运行时登记或让 record 自己校验。跨过去之前先想清楚这一点。
    const fs::path fakeRoot = utf8Path(HYDROCAP_SOURCE_DIR) / "tests" / "fake";
    const auto files = collectFiles(fakeRoot, {".h"});
    ASSERT_FALSE(files.empty()) << "未找到替身头文件，检查 HYDROCAP_SOURCE_DIR 是否配置正确";

    // 自定义定界符：正则里的 `")` 会提前结束默认的 R"(…)"。
    const std::regex recordCall(R"re(record\("([^"]*)"\))re");
    std::size_t checked = 0;
    for (const auto& file : files) {
        std::ifstream in(file, std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        const std::string text = ss.str();

        for (auto it = std::sregex_iterator(text.begin(), text.end(), recordCall);
             it != std::sregex_iterator(); ++it) {
            const std::string event = (*it)[1].str();
            ++checked;
            const auto colon = event.find(':');
            EXPECT_NE(colon, std::string::npos)
                << file.string() << " 事件名 " << event
                << " 缺少 kind 前缀（形如 video:encode / audio:flush / mux:finalize）";
            if (colon == std::string::npos) {
                continue;
            }
            EXPECT_GT(colon, 0U) << file.string() << " 事件名 " << event << " 的 kind 前缀为空";
            EXPECT_LT(colon + 1, event.size())
                << file.string() << " 事件名 " << event << " 冒号后面没有内容";
        }
    }
    EXPECT_GE(checked, 13U)
        << "扫描到的事件名只有 " << checked
        << " 条（实际应有 14 条）：要么正则失效，要么有人删/改了替身里的事件名，核对一下";
}

} // namespace
} // namespace hydrocap
