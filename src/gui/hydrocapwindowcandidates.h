#pragma once

/**
 * @file hydrocapwindowcandidates.h
 * @brief 枚举"可以录的窗口"：选择列表与屏幕点选浮层共用同一份过滤规则。
 *
 * 过滤掉不可见、没有标题、工具窗口、系统外壳（桌面/任务栏）以及本进程自己的窗口。
 * 列表需要最小化窗口（能按标题认出来），点选浮层则跳过它们（屏幕上没有可框的矩形）。
 */

#include <QRect>
#include <QString>

#include <vector>

namespace hydrocap::gui {

/** @brief 一个候选窗口。 */
struct HydrocapWindowCandidate {
    quintptr handle{0};    /**< 原生 HWND，转成整数保存。 */
    QString title;         /**< 窗口标题。 */
    QString process;       /**< 进程可执行文件名（不带路径）。 */
    QRect physicalRect;    /**< DWM 可见边框（物理像素）；最小化时是还原矩形。 */
    bool minimized{false}; /**< 是否最小化。 */
};

/**
 * @brief 枚举当前可录窗口。
 * @return 按 Z 序（最上层在前）排列的候选。
 */
[[nodiscard]] std::vector<HydrocapWindowCandidate> enumerateWindowCandidates();

[[nodiscard]] bool hasVisibleWindowArea(quintptr handle);

} // namespace hydrocap::gui
