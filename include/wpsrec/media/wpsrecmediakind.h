#pragma once

/**
 * @file wpsrecmediakind.h
 * @brief 模态（modality）标识。
 * @note "多模态"在本工程的含义：视频、音频（预留字幕/元数据）共用同一套生命周期与
 *       错误语义，只在帧与包的具体类型上分叉。因此所有模块的**基接口**只暴露
 *       WpsRecMediaKind，不暴露具体格式。
 */

#include <string_view>

namespace wpsrec::media {

/**
 * @brief 媒体模态。
 */
enum class WpsRecMediaKind : int {
    Video = 0,    /**< 视频（屏幕画面）。 */
    Audio = 1,    /**< 音频（麦克风 / 系统回放）。 */
    Subtitle = 2, /**< 预留：字幕轨。 */
    Data = 3,     /**< 预留：传感器、事件流。 */
};

/**
 * @brief 模态转稳定字符串。
 * @param[in] kind 待转换的模态。
 * @return 静态存储期的字符串视图。
 * @note 日志与 CLI --json 依赖这些取值，不允许随意改名。
 */
constexpr std::string_view toString(WpsRecMediaKind kind) noexcept
{
    switch (kind) {
    case WpsRecMediaKind::Video: return "video";
    case WpsRecMediaKind::Audio: return "audio";
    case WpsRecMediaKind::Subtitle: return "subtitle";
    case WpsRecMediaKind::Data: return "data";
    }
    return "unknown";
}

} // namespace wpsrec::media
