#pragma once

/**
 * @file ihydrocapdeviceenumerator.h
 * @brief 设备枚举。
 * @note GUI 的"选屏幕 / 选麦克风"下拉框、CLI 的 devices 子命令都只调它，
 *       因此新增一个采集后端（例如 WGC）不需要改任何 UI 代码。
 */

#include "hydrocap/core/hydrocapresult.h"
#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocapmediakind.h"

#include <cstdint>
#include <string>
#include <vector>

namespace hydrocap::port {

/**
 * @brief 一个可选设备的描述。
 * @note 视频与音频共用同一结构，未使用的字段保持 0 / false，调用方按 kind 取值。
 */
struct HydrocapDeviceInfo {
    std::string id;                                             /**< 后端稳定标识，start 时回传。 */
    std::string displayName;                                    /**< 给用户看的名称。 */
    media::HydrocapMediaKind kind{media::HydrocapMediaKind::Video}; /**< 设备类型。 */
    bool isDefault{false};                                      /**< 是否为系统默认设备。 */
    bool isLoopback{false};                                     /**< 音频专有：true 表示系统回放而非输入设备。 */
    std::int32_t width{0};                                      /**< 视频专有：当前分辨率宽。 */
    std::int32_t height{0};                                     /**< 视频专有：当前分辨率高。 */
    std::int32_t sampleRate{0};                                 /**< 音频专有：原生采样率。 */
    std::uint16_t channels{0};                                  /**< 音频专有：原生通道数。 */
};

/**
 * @brief 设备枚举器。
 */
class IHydrocapDeviceEnumerator {
public:
    virtual ~IHydrocapDeviceEnumerator() = default;

    IHydrocapDeviceEnumerator(const IHydrocapDeviceEnumerator&) = delete;
    IHydrocapDeviceEnumerator& operator=(const IHydrocapDeviceEnumerator&) = delete;

    /**
     * @brief 枚举可用的视频设备（显示器 / 窗口 / 采集卡）。
     * @return 成功时携带设备列表（可能为空但仍是成功）；后端初始化失败返回错误码。
     */
    virtual HydrocapResult<std::vector<HydrocapDeviceInfo>> videoDevices() const = 0;

    /**
     * @brief 枚举可用的音频设备（麦克风 / 回环设备）。
     * @return 成功时携带设备列表；后端不支持返回 NotSupported。
     */
    virtual HydrocapResult<std::vector<HydrocapDeviceInfo>> audioDevices() const = 0;

    /**
     * @brief 订阅设备热插拔通知。
     * @param[in] callback 变化时的回调，参数为 user。
     * @param[in] user     透传给回调的上下文指针。
     * @return 订阅成功返回 Ok；实现不支持时返回 NotSupported（调用方应退化为手动刷新）。
     */
    virtual HydrocapStatus subscribeChanges(void (*callback)(void*), void* user) = 0;

protected:
    IHydrocapDeviceEnumerator() = default;
};

} // namespace hydrocap::port
