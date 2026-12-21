#include "session/hydrocapoutputpath.h"
#include "hydrocaputf8path.h"

#include "hydrocap/config/hydrocaprecordingconfig.h"

#include <array>
#include <cstddef>
#include <ctime>
#include <string>
#include <system_error>

namespace hydrocap::session {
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
 * @return 带点的扩展名；容器不认识时退到 `.mp4`。
 * @note 扩展名从容器能力表取，不在这里另写对照表——之前这里是
 *       `container == "mkv" ? ".mkv" : ".mp4"`，加了 avi/flv/mov 之后它们全被
 *       写成 `.mp4`（文件名与内容对不上、双击会被播错）。
 */
std::string extensionFor(const std::string& container)
{
    if (const config::HydrocapContainerProfile* profile = config::findContainer(container)) {
        return std::string{profile->extension};
    }
    return ".mp4";
}

/**
 * @brief 这个候选名是不是已经被占了。
 * @param[in]  candidate 成品路径。
 * @param[out] error     查询失败时置位。
 * @return true 表示成品或它的 `.part` 已经存在。
 * @note 必须连 `<成品>.part` 一起看。录制期写的是它，成品要等收尾才出现——只查成品名
 *       时，第二个会话在第一个会话还没收尾的整个窗口里都算出同一个 workPath，随后
 *       `avio_open(..., AVIO_FLAG_WRITE)` 直接截断第一个会话正在写的文件。
 *       这仍然不是原子的（两个会话在同一瞬间各查一次都查不到），要彻底关掉得靠
 *       "独占创建"，那属于创建文件的那一层，不是路径解析能做的事。
 */
bool isNameTaken(const std::filesystem::path& candidate, std::error_code& error)
{
    if (std::filesystem::exists(candidate, error)) {
        return true;
    }
    if (error) {
        return false;
    }
    std::filesystem::path part = candidate;
    part += ".part";
    return std::filesystem::exists(part, error);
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
    return name.empty() ? std::string{"hydrocap"} : name;
}

HydrocapResult<std::filesystem::path> resolveOutputPath(const config::HydrocapOutputConfig& output,
                                                      std::chrono::system_clock::time_point now)
{
    const std::string stem = expandNameTemplate(output.nameTemplate, now);
    const std::string extension = extensionFor(output.container);

    std::filesystem::path candidate = output.directory / pathFromUtf8(stem + extension);

    // 同一秒内连开两次会话时模板会算出同一个名字；加序号而不是覆盖，
    // 是因为"已经录好的那一段"比"新文件名好看"值钱得多。
    //
    // 占用要连 `<候选>.part` 一起算（见 isNameTaken）：正在录的那个会话占的是 `.part`，
    // 成品名此刻在磁盘上还是空的。只查成品名等于对这个窗口完全失明。
    //
    // 注意这里把 exists 的返回值取出来单独判，而不是写成
    // `while (exists(candidate, error) && !error && ...)`：那种写法在 error 置位时
    // 只是安静地退出循环，然后把一个**可能已经存在**的候选路径交给调用方——
    // 于是"不覆盖"这个唯一的承诺在最需要它的场合（权限出错、网络盘掉线）失效。
    // 查不清楚就不录，丢一次录制远比丢一段素材轻。
    std::error_code error;
    bool taken = isNameTaken(candidate, error);
    int index = 1;
    while (!error && taken && index < 10'000) {
        candidate = output.directory / pathFromUtf8(stem + "-" + std::to_string(index) + extension);
        ++index;
        taken = isNameTaken(candidate, error);
    }

    if (error) {
        return HydrocapStatus{HydrocapErrorCode::IoError,
                            "cannot check whether the output file already exists: "
                                + error.message()};
    }
    if (taken) {
        // 一万个候选都被占用：再往下试也只是拖时间，而且目录状态本身就可疑。
        return HydrocapStatus{HydrocapErrorCode::IoError,
                            "cannot find a free output file name: " + utf8FromPath(candidate.filename())};
    }
    return candidate;
}

} // namespace hydrocap::session
