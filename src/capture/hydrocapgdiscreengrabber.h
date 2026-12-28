#pragma once

/**
 * @file hydrocapgdiscreengrabber.h
 * @brief GDI BitBlt 抓屏后端。
 *
 * 定位：**兜底后端**。它不依赖 D3D11 与任何图形驱动特性，在远程桌面、虚拟机、
 * 无 WDDM 的会话里都能工作，因此在三级降级链（WGC → DDA → GDI）里排在最后。
 * 代价是全 CPU 拷贝，1080p@30 大约占 5%~10% 单核。
 */

#include "capture/hydrocapscreengrabber.h"

#include <memory>
#include <windows.h>

namespace hydrocap::capture {

/**
 * @brief 创建 GDI 抓屏后端。
 * @return 后端对象，恒不为空。
 */
[[nodiscard]] std::unique_ptr<HydrocapScreenGrabber> createGdiScreenGrabber();

/**
 * @brief 把当前进程设为"每显示器 DPI 感知"。
 * @return true 表示设置成功或此前已设置；false 表示系统不支持（Windows 7 之前）。
 * @note 必须在任何窗口/DC 创建之前调用一次。否则在 200% 缩放的主机上，
 *       GetSystemMetrics 与 BitBlt 拿到的是被系统虚拟化过的尺寸，录出来的画面会糊一圈。
 */
[[nodiscard]] bool enablePerMonitorDpiAwareness() noexcept;
void drawGdiCursor(HDC target, int originX, int originY, const HydrocapGrabRegion& region);

} // namespace hydrocap::capture
