#pragma once

/**
 * @file hydrocapwgcgrabber.h
 * @brief Windows Graphics Capture（WGC）抓屏后端。
 *
 * 与 DXGI、GDI 后端**并存**，在 Auto 链里排第一。
 *
 * 为什么让它打头：WGC 的帧不是"直接去读显存"，而是由 DWM 把该窗口/该显示器**已经
 * 合成好**的画面交给调用方。这一句话同时绕开了 DDA 的两条硬限制：
 *   * **双显卡黑屏**：DDA 要求设备与桌面呈现在同一块适配器上，核显+独显机器上很容易
 *     建错设备而拿到全零纹理；WGC 由系统负责跨适配器合成，不关心是谁在渲染。
 *   * **同时只允许 4 个进程复制同一块屏**：那是 Desktop Duplication 的配额，WGC 不受
 *     这条限制，OBS、会议软件同时开着也不影响。
 *
 * 能力边界（工厂据此决定能不能走 WGC，见 `isWgcRegionSupported`）：
 *   * 捕获单位是**整块显示器**或**整扇窗口**。任意矩形是这样支持的：先捕获区域所在的
 *     那块显示器，再把区域那部分裁出来——所以"区域跨两块屏"是唯一不支持的形状。
 *   * 交帧节奏由系统决定，Win10 上无法指定最小帧间隔（`MinUpdateInterval` 要 Win11）。
 *   * 系统会把鼠标指针合成进帧里；能不能按 `drawCursor` 关掉它要 Win10 2004
 *     （见 `isWgcCursorExclusionSupported`）。
 *   * 系统在屏幕上画的那圈捕获边框**不会**进入录制的画面，它只是屏幕上的提示。
 *
 * 线程契约与 `HydrocapScreenGrabber` 一致：prepare()/grab()/release() 只在采集线程上
 * 串行调用，实现无需自带锁。
 */

#include "capture/hydrocapscreengrabber.h"

#include <memory>

namespace hydrocap::capture {

/**
 * @brief WGC 要捕获的目标。
 */
struct HydrocapWgcTarget {
    /** @brief 要录的显示器（`HMONITOR`）；为空表示用 `window`。 */
    void* monitor{nullptr};
    /** @brief 要录的窗口（`HWND`）；`monitor` 为空时用它。 */
    void* window{nullptr};
};

/**
 * @brief 试探 WGC 在这个系统上能不能用。
 * @return true 表示可以创建 WGC 后端。
 * @note 判据是 `GraphicsCaptureSession::IsSupported()`（Win10 1809+）**且**
 *       `IGraphicsCaptureItemInterop` 能拿到（非 picker 路径需要 Win10 1903+）。
 *       两者都过才返回 true——只有前者时还得弹系统选择器，本程序给不出那个界面。
 * @note 这是**建议性**的：系统支持不等于这次一定抓得到（例如目标窗口在此刻被销毁）。
 *       真正的可用性以 prepare() 为准。
 */
[[nodiscard]] bool isWgcAvailable() noexcept;

/**
 * @brief 判断 WGC 能不能录这个区域。
 * @param[in] region 要录的区域（虚拟桌面坐标）。
 * @return true 表示区域完整落在一块显示器内，可以先捕获整屏再裁剪。
 * @note WGC 的捕获单位是整块显示器，任意矩形靠裁剪实现；区域跨两块屏时裁不出来。
 *       这种情况 Auto 会继续往下降级到 DDA / GDI。
 */
[[nodiscard]] bool isWgcRegionSupported(const HydrocapGrabRegion& region) noexcept;

/**
 * @brief 找出完整包含指定区域的显示器。
 * @param[in] region 要录的区域（虚拟桌面坐标）。
 * @return 显示器句柄（`HMONITOR`）；区域跨屏或不在任何屏上时返回 nullptr。
 * @note 工厂用它把区域翻译成 WGC 的捕获目标：WGC 按整块显示器捕获，区域靠裁剪实现。
 */
[[nodiscard]] void* monitorForWgcRegion(const HydrocapGrabRegion& region) noexcept;

/**
 * @brief 判断系统能不能按需关掉 WGC 帧里的鼠标指针。
 * @return true 表示支持（Win10 2004 / 19041+）。
 * @note `IsCursorCaptureEnabled` 之前，WGC 一定把光标合成进帧里。用户要求
 *       `drawCursor == false` 时，老系统上只能换后端，不能假装满足。
 */
[[nodiscard]] bool isWgcCursorExclusionSupported() noexcept;

/**
 * @brief 创建 WGC 抓屏后端。
 * @param[in] target 捕获目标（显示器或窗口）。
 * @return 后端对象；两个目标都为空时返回 nullptr。
 * @note 真正的设备与帧池创建在 prepare() 里做。
 */
[[nodiscard]] std::unique_ptr<HydrocapScreenGrabber> createWgcScreenGrabber(
    const HydrocapWgcTarget& target);

} // namespace hydrocap::capture
