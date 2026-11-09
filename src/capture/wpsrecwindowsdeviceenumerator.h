#pragma once

/**
 * @file wpsrecwindowsdeviceenumerator.h
 * @brief Win32 设备枚举：显示器走 EnumDisplayMonitors，音频留给 WASAPI 实现。
 */

#include "wpsrec/port/iwpsrecdeviceenumerator.h"

#include <memory>

namespace wpsrec::capture {

/**
 * @brief 创建 Win32 设备枚举器。
 * @return 枚举器对象，恒不为空。
 * @note 音频设备本轮尚未实现，audioDevices() 会返回 NotSupported；等 WASAPI 模块落地后
 *       由它的枚举器接管，调用方（GUI 下拉框 / CLI devices）不需要改。
 */
[[nodiscard]] std::unique_ptr<port::IWpsRecDeviceEnumerator> createWin32DeviceEnumerator();

} // namespace wpsrec::capture
