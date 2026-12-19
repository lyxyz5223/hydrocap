#pragma once

/**
 * @file hydrocapwindowssourcefactory.h
 * @brief 采集源工厂（Win32）：把配置翻译成具体的采集源。
 *
 * 决策都收敛在这里，GUI / CLI 与以后要写的会话层都看不到：
 *   * 区域怎么算（整屏 / 指定显示器 / 自定义矩形）；
 *   * 用哪个抓屏后端（本轮固定 GDI，等 DXGI 落地后在这里按能力探测切换）；
 *   * 帧率非法时如何兜底。
 */

#include "capture/hydrocapclickhighlight.h"
#include "hydrocap/port/ihydrocapclock.h"
#include "hydrocap/port/ihydrocapfactories.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace hydrocap::capture {

/**
 * @brief 点击高亮的接线：热点表由谁来填。
 * @note 采集源自己不认识 Windows 鼠标钩子（钩子必须挂在有消息循环的线程上，而采集线程
 *       没有）。所以工厂只把"热点表"交给调用方，由它决定谁来填、什么时候开始填。
 */
struct HydrocapClickHighlightHooks {
    /**
     * @brief 采集开始前调用，把要接收点击的热点表交出去。
     * @return 失败即中止本次 `start()`。
     */
    std::function<HydrocapStatus(HydrocapClickHotspot&)> onStart;

    /**
     * @brief 采集停止后调用，用来卸掉 `onStart` 挂的东西。
     * @note 不带参数：卸钩子不需要预热耗时那个数，它只给会话层用来算音画偏移
     *       （见 `IHydrocapVideoSource::startupDelayNs`）。
     */
    std::function<void()> onStop;

    /**
     * @brief 外部热点表，可为空。
     * @note 非空时采集源改用它——渲染与"写点击的一方"必须是**同一张**表，
     *       各建一张的话钩子写得再对，画面里也是一个圈都没有。
     */
    HydrocapClickHotspot* hotspot{nullptr};
};

/**
 * @brief 创建 Win32 采集源工厂。
 * @param[in] clock 单调时钟，生命周期必须长于工厂创建出的采集源。
 * @param[in] clickHooks 点击来源的接线，可为空（则点击高亮只会记录不到任何点击）。
 * @return 工厂对象，恒不为空。
 * @note 时钟由外部注入而不是工厂内部 new：会话层、采集源、统计必须共用同一把时钟，
 *       否则 pts 与录制时长会各算一套。
 */
[[nodiscard]] std::unique_ptr<port::IHydrocapSourceFactory> createWin32SourceFactory(
    port::IHydrocapClock& clock, HydrocapClickHighlightHooks clickHooks = {});

/**
 * @brief 把配置里的 `windowId` 解析成句柄值（纯算术，不碰任何窗口）。
 * @param[in] text 十进制，或 `0x` 前缀的十六进制。
 * @return 解析成功时为非零句柄值；空串、非法字符、前导垃圾、值为 0 都返回 0。
 * @note **只认十进制与 `0x` 前缀两种**。不用 `strtoull(..., 0)` 的自动判定：那会把
 *       前导 0 当八进制，`"0755"` 解成 493，悄悄指向另一个窗口——写错格式应当解不出来，
 *       而不是解成别的东西。
 * @note 单独暴露是为了能单测：句柄值合不合法只有系统知道，但"这段文本该解成哪个数"
 *       是纯算术，不该只能靠真窗口去撞。
 */
[[nodiscard]] std::uintptr_t parseWindowHandleText(const std::string& text) noexcept;

} // namespace hydrocap::capture
