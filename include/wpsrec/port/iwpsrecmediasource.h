#pragma once

/**
 * @file iwpsrecmediasource.h
 * @brief 采集源抽象（视频 / 音频）。
 *
 * 生命周期（所有模态一致）：
 *   running() == false --start(sink)--> true --stop()--> false
 *   * start 在已运行状态调用 → FailedPrecondition
 *   * stop 在未运行状态调用 → Ok（幂等）
 *   * 源保证在 stop() 返回之后不会再回调 sink
 *   * 源自己决定采样节奏；接口不提供"取下一帧"，避免调用方被迫写调度循环
 */

#include "wpsrec/core/wpsrecstatus.h"
#include "wpsrec/media/wpsrecaudioformat.h"
#include "wpsrec/media/wpsrecmediakind.h"
#include "wpsrec/media/wpsrecvideoformat.h"
#include "wpsrec/port/iwpsrecframesink.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace wpsrec::port {

/**
 * @brief 视频采集源的能力声明。
 * @note 调用方**先读能力再决定参数**，而不是先尝试、失败后再猜。
 */
struct WpsRecVideoSourceCaps {
    bool supportsRegion{false};        /**< 是否支持只抓一块矩形。 */
    bool supportsCursorToggle{false};  /**< 是否能在画面里带/不带鼠标指针。 */
    std::int32_t maxFps{60};           /**< 该源能稳定输出的最高帧率。 */
    bool hardwareAccelerated{false};   /**< 是否走 GPU 抓屏（DDA / WGC）。 */
};

/**
 * @brief 音频采集源的能力声明。
 */
struct WpsRecAudioSourceCaps {
    bool isLoopback{false};               /**< true 表示录系统回放（扬声器）而非输入设备。 */
    std::int32_t nativeSampleRate{48000}; /**< 设备原生采样率，重采样前用它决策。 */
    std::uint16_t nativeChannels{2};      /**< 设备原生通道数。 */
    bool exclusiveModeRequired{false};    /**< 是否必须独占设备（会抢走其它程序的音频）。 */
};

/**
 * @brief 所有采集源的共同祖先：只暴露"我是谁、我在不在跑、怎么停"。
 * @note 会话层用 IWpsRecMediaSource& 统一持有两路源，遍历关闭时不需要知道模态。
 */
class IWpsRecMediaSource {
public:
    virtual ~IWpsRecMediaSource() = default;

    IWpsRecMediaSource(const IWpsRecMediaSource&) = delete;
    IWpsRecMediaSource& operator=(const IWpsRecMediaSource&) = delete;

    /**
     * @brief 取模态。
     * @return 视频或音频。
     * @note 在基接口上就能拿到，避免 dynamic_cast 或额外的枚举参数。
     */
    [[nodiscard]] virtual media::WpsRecMediaKind kind() const noexcept = 0;

    /**
     * @brief 取后端稳定标识。
     * @return 例如 "ddi:monitor:0"、"wasapi:loopback:default"；用于日志与配置回填。
     */
    [[nodiscard]] virtual std::string_view sourceId() const noexcept = 0;

    /**
     * @brief 判断是否正在采集。
     * @return true 表示已 start 且尚未 stop。
     */
    [[nodiscard]] virtual bool running() const noexcept = 0;

    /**
     * @brief 停止采集，并等待内部回调线程退出。
     * @return 成功返回 Ok；在未运行状态调用也返回 Ok（幂等）。
     * @post 返回后 sink 不再被触碰，调用方可以安全销毁 sink。
     */
    virtual WpsRecStatus stop() = 0;

protected:
    IWpsRecMediaSource() = default;
};

/**
 * @brief 视频采集源。
 */
class IWpsRecVideoSource : public IWpsRecMediaSource {
public:
    /**
     * @brief 取模态，固定为 video。
     * @return media::WpsRecMediaKind::Video。
     */
    [[nodiscard]] media::WpsRecMediaKind kind() const noexcept final
    {
        return media::WpsRecMediaKind::Video;
    }

    /**
     * @brief 开始采集，帧将异步推给 sink。
     * @param[in] sink 下游出口，调用方必须保证其生命周期覆盖运行期间。
     * @return 成功返回 Ok；已运行时返回 FailedPrecondition；设备不可用返回
     *         DeviceUnavailable / PermissionDenied。
     * @post 成功后可反复收到 onVideoFrame 回调，直到 stop() 返回。
     */
    virtual WpsRecStatus start(IWpsRecVideoFrameSink& sink) = 0;

    /**
     * @brief 取实际生效的帧格式。
     * @return 采集端协商后的格式；start 之前返回默认值。
     * @note 调用方应先用 capabilities() 判断能力，再决定是否要求重配。
     */
    [[nodiscard]] virtual media::WpsRecVideoFormat format() const = 0;

    /**
     * @brief 取能力声明。
     * @return 能力结构，可在 start 之前调用。
     */
    [[nodiscard]] virtual WpsRecVideoSourceCaps capabilities() const noexcept = 0;
};

/**
 * @brief 音频采集源。
 */
class IWpsRecAudioSource : public IWpsRecMediaSource {
public:
    /**
     * @brief 取模态，固定为 audio。
     * @return media::WpsRecMediaKind::Audio。
     */
    [[nodiscard]] media::WpsRecMediaKind kind() const noexcept final
    {
        return media::WpsRecMediaKind::Audio;
    }

    /**
     * @brief 开始采集，音频块将异步推给 sink。
     * @param[in] sink 下游出口，生命周期必须覆盖运行期间。
     * @return 成功返回 Ok；已运行时返回 FailedPrecondition；设备被独占返回 DeviceBusy。
     */
    virtual WpsRecStatus start(IWpsRecAudioFrameSink& sink) = 0;

    /**
     * @brief 取实际生效的音频格式。
     * @return 采集端协商后的格式；start 之前返回默认值。
     */
    [[nodiscard]] virtual media::WpsRecAudioFormat format() const = 0;

    /**
     * @brief 取能力声明。
     * @return 能力结构，可在 start 之前调用。
     */
    [[nodiscard]] virtual WpsRecAudioSourceCaps capabilities() const noexcept = 0;
};

} // namespace wpsrec::port
