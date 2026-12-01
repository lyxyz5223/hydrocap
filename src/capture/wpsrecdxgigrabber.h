#pragma once

/**
 * @file wpsrecdxgigrabber.h
 * @brief DXGI Desktop Duplication（DDA）抓屏后端。
 *
 * 与 GDI 后端**并存**，不是替换关系：DDA 走 GPU 纹理，在常规桌面会话里比 GDI 的
 * BitBlt 快得多；但它在远程桌面、无 WDDM 的虚拟机、受保护内容上会失败，
 * 那些环境由 GDI 兜底。
 *
 * 线程契约与 `WpsRecScreenGrabber` 一致：prepare()/grab()/release() 只在采集线程上
 * 串行调用，实现无需自带锁。
 */

#include "capture/wpsrecscreengrabber.h"

#include <memory>

namespace wpsrec::capture {

/**
 * @brief 试探 DDA 在这个会话里能不能用。
 * @return true 表示可以创建 DDA 后端。
 * @note 只做轻量探测（尝试建 D3D11 设备 + 任取一块屏试 DuplicateOutput），
 *       不抓帧。给工厂在 Auto 模式下选后端用。
 * @note 这是**建议性**的：探测通过不等于后续 prepare() 一定成功（例如录制中途
 *       切到 RDP、或进入受保护内容播放）。真正的可用性以 prepare() 为准。
 */
[[nodiscard]] bool isDxgiDuplicationAvailable() noexcept;

/**
 * @brief 创建 DDA 抓屏后端。
 * @return 后端对象，恒不为空（真正的设备创建在 prepare() 里）。
 */
[[nodiscard]] std::unique_ptr<WpsRecScreenGrabber> createDxgiScreenGrabber();

} // namespace wpsrec::capture
