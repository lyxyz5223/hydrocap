#pragma once

/**
 * @file hydrocapwasapierrors.h
 * @brief WASAPI / MMDevice 的 HRESULT 到本工程错误码的映射。
 * @note 设备枚举器（hydrocapwindowsdeviceenumerator.cpp）与采集源（hydrocapwasapiaudiosource.cpp）
 *       走的是同一条链路：CoCreateInstance(MMDeviceEnumerator) → GetDevice → Activate(IAudioClient)。
 *       同一个 HRESULT 在两边映射成不同的错误码，排障时会得到互相矛盾的结论——一次说"设备不可用"，
 *       一次说"没有访问权限"。所以映射只留这一份，两边都从这里取。
 */

#include "hydrocap/core/hydrocapstatus.h"

#include <windows.h>

// 映射表里的宏分成两层来源，都得显式引入：
// AUDCLNT_E_* 在 audioclient.h（音频客户端），E_NOTFOUND 在 mmdeviceapi.h（端点层）。
// 漏了只报"未声明的标识符"，看起来像宏名拼错，其实是头文件缺一个。
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <cstdio>
#include <string>

namespace hydrocap::capture {

/**
 * @brief 把 HRESULT 转成可读的十六进制文本。
 * @param[in] hr 待转换的结果码。
 * @return 形如 "0x88890004" 的字符串。
 * @note 所有失败信息都拼上原始码：错误码本身只有十几类，同一个类别下真正的原因要靠它区分。
 */
inline std::string formatHresult(HRESULT hr)
{
    const auto value = static_cast<unsigned long>(hr);
    char buffer[16]{};
    std::snprintf(buffer, sizeof(buffer), "0x%08lX", value);
    return std::string{buffer};
}

/**
 * @brief 把设备返回的 HRESULT 映射成本工程的错误码。
 * @param[in] hr 设备调用结果。
 * @return 对应的错误码。
 * @note 只区分调用方真正能处理的那几类；其余归到 Internal 并带上原始码。
 */
inline HydrocapErrorCode mapHresult(HRESULT hr) noexcept
{
    switch (hr) {
    case AUDCLNT_E_DEVICE_IN_USE:
        return HydrocapErrorCode::DeviceBusy;
    case AUDCLNT_E_DEVICE_INVALIDATED:
    case AUDCLNT_E_ENDPOINT_CREATE_FAILED:
    case E_NOTFOUND:
        return HydrocapErrorCode::DeviceUnavailable;
    // Windows Audio 服务没在跑（0x88890010）。服务停掉时这台机器上没有任何可用端点，
    // 对调用方来说就是"现在没有可用的音频设备"，与"被拔掉"是同一类处置（重试/换设备）；
    // 报 Internal 会让人以为是库的 bug。原始码仍拼在 message 里，排障时能看出是服务的问题。
    case AUDCLNT_E_SERVICE_NOT_RUNNING:
        return HydrocapErrorCode::DeviceUnavailable;
    case AUDCLNT_E_UNSUPPORTED_FORMAT:
        return HydrocapErrorCode::NotSupported;
    case E_ACCESSDENIED:
        return HydrocapErrorCode::PermissionDenied;
    case E_INVALIDARG:
        // 实测：GetDevice() 拿到一个不存在的设备 id 会返回 0x80070057，而不是"找不到"。
        // 配置里写错了设备 id 属于参数问题，不该报成设备不可用——排障时要能分清这两件事。
        return HydrocapErrorCode::InvalidArgument;
    default:
        return HydrocapErrorCode::Internal;
    }
}

} // namespace hydrocap::capture
