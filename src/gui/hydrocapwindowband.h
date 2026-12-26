/**
 * @file hydrocapwindowband.h
 * @brief 实验性的 Windows window band 支持：尝试把截图/录屏相关工具条和录制范围框放到任务栏之上。
 *
 * window band 是 Windows 8 引入的未公开窗口层级。它能让普通窗口进入比
 * `HWND_TOPMOST` 更高的 band，从而盖住任务栏；但接口没有正式文档，行为随
 * 系统版本/补丁变化，失败时必须静默回退到普通 Topmost。
 */

#pragma once

class QWidget;

namespace hydrocap::gui {

/**
 * @brief 当前系统/构建是否支持 window band。
 *
 * 同时满足三个条件才返回 true：编译时启用了 `HYDROCAP_HAS_WINDOW_BAND`、
 * 运行在 Windows 8 及以上、user32 导出了 `SetWindowBand`。
 */
[[nodiscard]] bool isWindowBandSupported();

/**
 * @brief 打开/关闭截图/录屏与标注浮层、工具条的实验性高 band。
 * @return 成功返回 true；不支持或系统拒绝时返回 false。
 */
bool applyWindowBand(QWidget* widget, bool enabled);

} // namespace hydrocap::gui
