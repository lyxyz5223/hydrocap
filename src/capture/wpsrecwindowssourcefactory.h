#pragma once

/**
 * @file wpsrecwindowssourcefactory.h
 * @brief 采集源工厂（Win32）：把配置翻译成具体的采集源。
 *
 * 决策都收敛在这里，GUI / CLI 与以后要写的会话层都看不到：
 *   * 区域怎么算（整屏 / 指定显示器 / 自定义矩形）；
 *   * 用哪个抓屏后端（本轮固定 GDI，等 DXGI 落地后在这里按能力探测切换）；
 *   * 帧率非法时如何兜底。
 */

#include "wpsrec/port/iwpsrecclock.h"
#include "wpsrec/port/iwpsrecfactories.h"

#include <memory>

namespace wpsrec::capture {

/**
 * @brief 创建 Win32 采集源工厂。
 * @param[in] clock 单调时钟，生命周期必须长于工厂创建出的采集源。
 * @return 工厂对象，恒不为空。
 * @note 时钟由外部注入而不是工厂内部 new：会话层、采集源、统计必须共用同一把时钟，
 *       否则 pts 与录制时长会各算一套。
 */
[[nodiscard]] std::unique_ptr<port::IWpsRecSourceFactory> createWin32SourceFactory(
    port::IWpsRecClock& clock);

} // namespace wpsrec::capture
