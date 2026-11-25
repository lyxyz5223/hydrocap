#pragma once

/**
 * @file wpsrecwindowsdeviceenumerator.h
 * @brief Win32 设备枚举：显示器走 EnumDisplayMonitors，音频走 WASAPI 端点枚举。
 */

#include "wpsrec/port/iwpsrecdeviceenumerator.h"

#include <memory>

namespace wpsrec::capture {

/**
 * @brief 创建 Win32 设备枚举器。
 * @return 枚举器对象，恒不为空。
 * @note 显示器与音频（麦克风 + 系统回放）都走这一套接口；音频端点的 id 与
 *       WpsRecWasapiSourceOptions::deviceId 是同一个值，选中之后原样回传即可。
 */
[[nodiscard]] std::unique_ptr<port::IWpsRecDeviceEnumerator> createWin32DeviceEnumerator();

} // namespace wpsrec::capture
