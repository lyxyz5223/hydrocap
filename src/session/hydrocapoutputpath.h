#pragma once

/**
 * @file hydrocapoutputpath.h
 * @brief 把 `HydrocapOutputConfig` 展开成一个具体的输出文件路径。
 *
 * 单独拆出来的理由：文件名里带日期时间，直接写在会话里就只能"跑一遍看看"；
 * 把"时间点"变成入参之后，同一段逻辑可以用固定时刻断言，不需要等一秒再比字符串。
 */

#include "hydrocap/config/hydrocaprecordingconfig.h"
#include "hydrocap/core/hydrocapresult.h"

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>

namespace hydrocap::session {

/**
 * @brief 展开文件名模板。
 * @param[in] nameTemplate 模板，支持 `{date}`（YYYYMMDD）、`{time}`（HHMMSS）、
 *                         `{datetime}`（YYYYMMDD_HHMMSS）；未知占位符原样保留。
 * @param[in] now          用于取日期时间的时刻（本地时区）。
 * @return 展开后的文件名主干；模板为空或全是非法字符时返回 "hydrocap"。
 * @note 路径分隔符与 Windows 保留字符会被替换成 '_'：模板来自配置文件，不该有能力
 *       把产物写到别的目录去。
 */
[[nodiscard]] std::string expandNameTemplate(std::string_view nameTemplate,
                                             std::chrono::system_clock::time_point now);

/**
 * @brief 解析出本次录制的输出路径，并在重名时自动加序号。
 * @param[in] output 输出配置（目录、模板、容器）。
 * @param[in] now    用于展开模板的时刻。
 * @return 成功时给出形如 `<dir>/<stem>.mp4` 的路径；同名文件已存在时依次尝试
 *         `<stem>-1.mp4`、`-2` …
 * @retval IoError 判断"是否已存在"这一步本身出错（权限、长路径、网络盘掉线）
 *         或一万个候选全被占用。此时**宁可不录**，也不返回一个可能已存在的路径：
 *         本函数唯一的承诺就是"不盖掉用户已经录好的那一段"，返回一个无法确认的
 *         路径等于把这个承诺作废，而代价是用户丢素材。
 * @note 只负责"算路径"，不创建目录、不碰文件内容；目录由调用方建，失败要报 IoError。
 */
[[nodiscard]] HydrocapResult<std::filesystem::path> resolveOutputPath(
    const config::HydrocapOutputConfig& output,
    std::chrono::system_clock::time_point now);

} // namespace hydrocap::session
