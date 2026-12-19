#pragma once

/**
 * @file hydrocapdxgigrabber.h
 * @brief DXGI Desktop Duplication（DDA）抓屏后端。
 *
 * 与 WGC、GDI 后端**并存**，不是替换关系：DDA 走 GPU 纹理，在常规桌面会话里比 GDI
 * 的 BitBlt 快；但它有两条硬限制——同一时刻全系统最多 4 个进程持有同一块屏的复制
 * 接口，以及双显卡机器上"设备建在核显、桌面由独显呈现"时拿到全零纹理。
 * 因此它在 Auto 链里排在 WGC 之后，由 WGC 兜住这两类场景，GDI 再兜底。
 *
 * 线程契约与 `HydrocapScreenGrabber` 一致：prepare()/grab()/release() 只在采集线程上
 * 串行调用，实现无需自带锁。
 */

#include "capture/hydrocapscreengrabber.h"

#include <memory>

namespace hydrocap::capture {

/**
 * @brief 试探 DDA 在这块屏上能不能用。
 * @param[in] region 要录的区域（虚拟桌面坐标）；只用到中心点决定"是哪块屏"。
 * @return true 表示可以创建 DDA 后端。
 *
 * @note 只做轻量探测（按区域中心点反查适配器 → 建 D3D11 设备 → 试
 *       DuplicateOutput → 300 ms 内试抓一帧），不读回像素，代价约 20~300 ms。
 *       给工厂在 Auto 模式下选后端用。
 * @note **必须带上要录的区域**。旧版本不带参数、只看默认适配器：双显卡机器上默认
 *       常是核显，而桌面由独显呈现，于是探测通过却录出全黑——本机就是这么失败的。
 *       现在先按区域所在屏反查适配器，核显看不到那块屏时会如实返回 false。
 * @note 这是**建议性**的：探测通过不等于后续 prepare() 一定成功（例如录制中途
 *       切到 RDP、或进入受保护内容播放、或别的程序随后占满 4 个复制名额）。
 *       真正的可用性以 prepare() 为准。
 */
[[nodiscard]] bool isDxgiDuplicationAvailable(const HydrocapGrabRegion& region) noexcept;

/**
 * @brief 创建 DDA 抓屏后端。
 * @return 后端对象，恒不为空（真正的设备创建在 prepare() 里）。
 */
[[nodiscard]] std::unique_ptr<HydrocapScreenGrabber> createDxgiScreenGrabber();

} // namespace hydrocap::capture
