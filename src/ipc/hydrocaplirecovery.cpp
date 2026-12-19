#include "ipc/hydrocaplirecovery.h"

#include <algorithm>
#include <ctime>
#include <ostream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace hydrocap::ipc {
namespace {

namespace fs = std::filesystem;

/**
 * @brief 后缀是否属于本程序的中间文件。
 * @param[in] path 候选路径。
 * @return true 表示 `.mp4.part` 或 `.mkv.part`。
 */
bool isOurPartFile(const fs::path& path)
{
    if (path.extension() != ".part") {
        return false;
    }
    // 去掉 .part 之后再看一层扩展名：这一层才是容器，它决定了怎么收尾。
    const fs::path inner = path.stem();
    const std::string container = inner.extension().string();
    return container == ".mp4" || container == ".mkv";
}

/**
 * @brief 取 `.part` 对应的成品路径。
 * @param[in] part `.part` 文件。
 * @return 去掉 `.part` 之后的路径。
 */
fs::path targetOf(const fs::path& part)
{
    return part.parent_path() / part.stem();
}

/**
 * @brief 路径转 UTF-8。
 * @param[in] path 路径。
 * @return UTF-8 文本。
 */
std::string toUtf8(const fs::path& path)
{
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

/**
 * @brief 写一行日志。
 * @param[in,out] log     目标流，可为空。
 * @param[in]     message 文本。
 */
void report(std::ostream* log, const std::string& message)
{
    if (log != nullptr) {
        *log << message << '\n';
    }
}

/**
 * @brief 判断路径是否存在，不抛异常。
 * @param[in] path 路径。
 * @return true 表示存在。
 */
bool fileExists(const fs::path& path)
{
    std::error_code error;
    const bool found = fs::exists(path, error);
    return found && !error;
}

/**
 * @brief 当前本地时间，`yyyyMMdd-HHmmss`。
 * @return 时间戳文本。
 */
std::string timestampNow()
{
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    if (localtime_s(&local, &now) != 0) {
        return "unknown";
    }
    char buffer[32]{};
    if (std::strftime(buffer, sizeof(buffer), "%Y%m%d-%H%M%S", &local) == 0) {
        return "unknown";
    }
    return buffer;
}

/**
 * @brief 同名时追加序号，直到不冲突。
 * @param[in] path 期望路径。
 * @return 可用的路径（极端情况下 999 个都占满时原样返回，交给后面的系统调用报错）。
 */
fs::path uniquePath(fs::path path)
{
    if (!fileExists(path)) {
        return path;
    }
    const std::wstring stem = path.stem().wstring();
    const std::wstring extension = path.extension().wstring();
    for (int index = 2; index < 1000; ++index) {
        const fs::path candidate =
            path.parent_path() / (stem + L"-" + std::to_wstring(index) + extension);
        if (!fileExists(candidate)) {
            return candidate;
        }
    }
    return path;
}

/**
 * @brief 在 stem 与扩展名之间插入 `.<时间戳><中缀>`。
 * @param[in] target 成品路径。
 * @param[in] infix  时间戳之后的中缀（`""` 或 `L".bak"`）。
 * @return 不冲突的新路径。
 * @note 例：`x.mp4` + `""` → `x.20261126-133045.mp4`；带 `L".bak"` →
 *       `x.20261126-133045.bak.mp4`。扩展名留在最后，双击能正常播放。
 */
fs::path stampedSibling(const fs::path& target, const std::wstring& infix)
{
    const std::string stamp = timestampNow();
    const std::wstring wideStamp(stamp.begin(), stamp.end());
    return uniquePath(target.parent_path()
                      / (target.stem().wstring() + L"." + wideStamp + infix
                         + target.extension().wstring()));
}

/**
 * @brief 收尾一个 `.part`。
 * @param[in] part   源。
 * @param[in] target 目标（已确保可用）。
 * @param[in] muxers 封装器工厂。
 * @return 成功返回空状态。
 * @note mkv 的 `.part` 本身就是成品容器，改名即可；别的容器走流拷贝换封装。
 */
HydrocapStatus finishPart(const fs::path& part, const fs::path& target,
                        port::IHydrocapMuxerFactory& muxers)
{
    if (target.extension() == ".mkv") {
        std::error_code error;
        fs::rename(part, target, error);
        if (error) {
            return HydrocapStatus{HydrocapErrorCode::IoError,
                                "cannot rename " + toUtf8(part) + ": " + error.message()};
        }
        return {};
    }

    auto remuxer = muxers.createRemuxer();
    if (!remuxer.ok()) {
        return remuxer.status();
    }
    port::HydrocapRemuxConfig config;
    config.source = part;
    config.target = target;
    config.container = "mp4";
    config.fastStart = true;
    return remuxer.value()->remux(config);
}

/**
 * @brief 收尾成功后清掉源 `.part`；删不掉就原样留着并告警。
 * @param[in]     part    源。
 * @param[in,out] log     日志。
 * @param[in,out] result_ 统计。
 * @note 这里没有"退一步改名"的降级：Windows 上删除与改名共用同一套
 *       `FILE_SHARE_DELETE` / `DELETE` 检查，被别的进程占着时两者都会失败
 *       （实测均返回 `ERROR_SHARING_VIOLATION`）。改名分支写了也走不到，索性不留。
 */
void retireSource(const fs::path& part, std::ostream* log, HydrocapRecoveryReport& result_)
{
    std::error_code removeError;
    fs::remove(part, removeError);
    if (!removeError) {
        return;
    }

    ++result_.leftovers;
    report(log, "已收尾，但源文件删不掉：" + toUtf8(part) + "（" + removeError.message()
                    + "）。成品已生成，源原样保留，确认无用后可手动删除");
}

} // namespace

HydrocapRecoveryReport recoverStaleParts(const fs::path& directory,
                                       port::IHydrocapMuxerFactory& muxers,
                                       HydrocapRecoveryPolicy policy, std::ostream* log)
{
    HydrocapRecoveryReport result_;
    std::error_code error;
    if (!fs::is_directory(directory, error)) {
        // 目录不存在不算错误：--start 会自己创建它。这里只是"没有可恢复的东西"。
        return result_;
    }

    std::vector<fs::path> candidates;
    for (const auto& entry : fs::directory_iterator{directory, error}) {
        if (error) {
            report(log, "回收残留文件时读目录失败：" + error.message());
            return result_;
        }
        if (entry.is_regular_file(error) && isOurPartFile(entry.path())) {
            candidates.push_back(entry.path());
        }
    }

    // 固定顺序：目录遍历顺序取决于文件系统，日志与测试需要可复现。
    std::sort(candidates.begin(), candidates.end());

    for (const auto& part : candidates) {
        fs::path target = targetOf(part);
        fs::path backup;

        if (fileExists(target)) {
            switch (policy) {
            case HydrocapRecoveryPolicy::Keep:
                ++result_.conflicts;
                report(log, "冲突：" + toUtf8(part) + " 的成品 " + toUtf8(target)
                                + " 已经存在，两份都保留。要处理请显式指定 --rename / --overwrite "
                                  "/ --discard");
                continue;

            case HydrocapRecoveryPolicy::Discard: {
                std::error_code removeError;
                fs::remove(part, removeError);
                if (removeError) {
                    ++result_.failed;
                    report(log, "丢弃失败，保留 " + toUtf8(part) + "：" + removeError.message());
                } else {
                    ++result_.discarded;
                    report(log, "已丢弃 " + toUtf8(part) + "，成品 " + toUtf8(target) + " 未动");
                }
                continue;
            }

            case HydrocapRecoveryPolicy::Rename:
                target = stampedSibling(target, L"");
                report(log, "成品已存在，改收尾为 " + toUtf8(target));
                break;

            case HydrocapRecoveryPolicy::Overwrite: {
                backup = stampedSibling(target, L".bak");
                std::error_code renameError;
                fs::rename(target, backup, renameError);
                if (renameError) {
                    ++result_.failed;
                    report(log, "无法备份成品 " + toUtf8(target) + "：" + renameError.message()
                                    + "，保留 " + toUtf8(part) + " 不动");
                    continue;
                }
                ++result_.backups;
                report(log, "成品已备份为 " + toUtf8(backup));
                break;
            }
            }
        }

        const HydrocapStatus status = finishPart(part, target, muxers);
        if (!status.ok()) {
            ++result_.failed;
            report(log, "收尾失败，保留 " + toUtf8(part) + "：" + std::string{status.message()});

            // 备份已经把成品挪走了，收尾又失败：把成品换回原名，否则用户眼里成品"消失"了。
            if (!backup.empty()) {
                std::error_code rollbackError;
                fs::rename(backup, target, rollbackError);
                if (rollbackError) {
                    report(log, "回滚失败，成品仍在 " + toUtf8(backup) + "："
                                    + rollbackError.message());
                } else {
                    --result_.backups;
                    report(log, "已把成品恢复为 " + toUtf8(target));
                }
            }
            continue;
        }

        ++result_.recovered;
        report(log, "已收尾 " + toUtf8(part) + " → " + toUtf8(target));
        retireSource(part, log, result_);
    }
    return result_;
}

} // namespace hydrocap::ipc
