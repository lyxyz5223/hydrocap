#pragma once

/**
 * @file hydrocaplibavutil.h
 * @brief 封装与重封装共用的 libav 小工具。
 *
 * 这些函数原本只服务 hydrocaplibavmuxer.cpp，各自躺在它的匿名命名空间里。重封装器要用
 * 同一套错误映射与容器名映射，抄一份的代价不是"多几十行"，而是**两边会逐渐不一致**：
 * 新增一个容器别名或一条错误码只改了一边，表现是"能录不能收尾"，而且编译期不报。
 *
 * 本头只在 src/mux 内部使用，不属于公共接口——它包含 FFmpeg 头，include/ 下的任何东西
 * 都不许引用它。
 */

#include "hydrocap/core/hydrocapstatus.h"

#include <cerrno>
#include <filesystem>
#include <string>
#include <string_view>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavutil/error.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace hydrocap::mux::detail {

/**
 * @brief 把宽字符路径转成 FFmpeg 要求的 UTF-8。
 * @param[in] path 文件路径。
 * @return UTF-8 编码的路径字符串。
 * @note Windows 上 avio 走 win32 文件 API 并按 UTF-8 解码，直接传 ANSI 会中文乱码。
 */
inline std::string toUtf8Path(const std::filesystem::path& path)
{
    const std::u8string utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
}

/**
 * @brief 取 libav 的错误描述。
 * @param[in] code AVERROR 返回值。
 * @return 人类可读的错误文本。
 */
inline std::string avErrorText(int code)
{
    char buffer[AV_ERROR_MAX_STRING_SIZE]{};
    if (av_strerror(code, buffer, sizeof(buffer)) < 0) {
        return "unknown libav error";
    }
    return buffer;
}

/**
 * @brief 拼一条带 libav 原始错误的 HydrocapStatus。
 * @param[in] code  本工程的错误分类。
 * @param[in] what  正在做什么。
 * @param[in] avCode libav 的返回值，可为 0 表示没有额外信息。
 * @return 带上 "（错误文本）" 后缀的状态。
 * @note 保留原始错误文本是有意为之：容器写失败时"磁盘满"和"编解码参数缺失"都会返回负值，
 *       没有原文就只能靠猜。
 */
inline HydrocapStatus makeError(HydrocapErrorCode code, std::string_view what, int avCode)
{
    std::string message(what);
    if (avCode < 0) {
        message.append(" (");
        message.append(avErrorText(avCode));
        message.append(")");
    }
    return HydrocapStatus{code, std::move(message)};
}

/**
 * @brief 打开阶段的错误码映射。
 * @param[in] avCode libav 的返回值。
 * @return 权限类错误单独区分，其余归为 IoError。
 */
inline HydrocapErrorCode openErrorCode(int avCode) noexcept
{
    switch (avCode) {
    case AVERROR(EACCES): return HydrocapErrorCode::PermissionDenied;
    default: return HydrocapErrorCode::IoError;
    }
}

/**
 * @brief 写包/写尾阶段的错误码映射。
 * @param[in] avCode libav 的返回值。
 * @return 权限拒绝单独区分，磁盘满与管道断开算 IoError，其余算 MuxFailed。
 */
inline HydrocapErrorCode writeErrorCode(int avCode) noexcept
{
    switch (avCode) {
    case AVERROR(EACCES): return HydrocapErrorCode::PermissionDenied;
    case AVERROR(ENOSPC):
    case AVERROR(EPIPE): return HydrocapErrorCode::IoError;
    default: return HydrocapErrorCode::MuxFailed;
    }
}

/**
 * @brief 容器名到 libavformat 的格式名。
 * @param[in] container 配置里的容器名。
 * @return 格式名；不支持时返回 nullptr。
 * @note 空串按 mp4 处理：封装器的默认容器就是 mp4，让调用方少填一个字段。
 */
inline const char* containerFormatName(std::string_view container) noexcept
{
    if (container.empty() || container == "mp4" || container == "mov") {
        // .mov 用 mp4 复用器：两者同属 ISO BMFF，这里统一走 "mp4" 让 faststart
        // 这类选项行为一致。
        return "mp4";
    }
    if (container == "mkv" || container == "matroska") {
        return "matroska";
    }
    if (container == "avi") {
        return "avi";
    }
    if (container == "flv") {
        return "flv";
    }
    if (container == "wav") {
        return "wav";
    }
    return nullptr;
}

} // namespace hydrocap::mux::detail
