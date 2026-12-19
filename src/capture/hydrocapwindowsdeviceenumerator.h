#pragma once

/**
 * @file hydrocapwindowsdeviceenumerator.h
 * @brief Win32 设备枚举：显示器走 EnumDisplayMonitors，音频走 WASAPI 端点枚举。
 */

#include "hydrocap/port/ihydrocapdeviceenumerator.h"

#include <memory>

namespace hydrocap::capture {

/**
 * @brief 创建 Win32 设备枚举器。
 * @return 枚举器对象，恒不为空。
 * @note 显示器与音频（麦克风 + 系统回放）都走这一套接口；音频端点的 id 与
 *       HydrocapWasapiSourceOptions::deviceId 是同一个值，选中之后原样回传即可。
 */
[[nodiscard]] std::unique_ptr<port::IHydrocapDeviceEnumerator> createWin32DeviceEnumerator();

} // namespace hydrocap::capture
