#pragma once

/**
 * @file wpsrecrecordingconfig.h
 * @brief 录制配置：纯值对象，可拷贝、可序列化，不含任何第三方类型。
 * @note 采集/编码/封装模块读它，但**不修改**它——配置只在构造会话时传入一次。
 */

#include "wpsrec/media/wpsrecaudioformat.h"
#include "wpsrec/media/wpsrectimebase.h"
#include "wpsrec/media/wpsrecvideoformat.h"
#include "wpsrec/port/iwpsrecencoder.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace wpsrec::config {

/**
 * @brief 视频轨道配置。
 */
struct WpsRecVideoTrackConfig {
    bool enabled{true};                  /**< 是否录制视频。 */
    std::string deviceId;                /**< 设备标识，空表示主显示器。 */
    bool regionEnabled{false};           /**< 是否只录指定矩形。 */
    std::int32_t regionX{0};             /**< 区域左上角 X（虚拟桌面坐标）。 */
    std::int32_t regionY{0};             /**< 区域左上角 Y。 */
    std::int32_t regionWidth{0};         /**< 区域宽，regionEnabled 时必须为正。 */
    std::int32_t regionHeight{0};        /**< 区域高，regionEnabled 时必须为正。 */
    media::WpsRecVideoFormat format{};   /**< 期望格式；采集端可协商替换。 */
    port::WpsRecEncoderConfig encoder{}; /**< 视频编码参数。 */
    bool drawCursor{true};               /**< 画面里是否包含鼠标指针。 */
};

/**
 * @brief 音频轨道配置。
 */
struct WpsRecAudioTrackConfig {
    bool enabled{true};                  /**< 是否录制音频。 */
    std::string deviceId;                /**< 设备标识，空表示默认设备。 */
    bool loopback{false};                /**< true 表示录系统声音而非麦克风。 */
    media::WpsRecAudioFormat format{};   /**< 期望格式；采集端可协商替换。 */
    port::WpsRecEncoderConfig encoder{}; /**< 音频编码参数。 */
    double volume{1.0};                  /**< 软件增益，范围 0.0 ~ 2.0。 */
};

/**
 * @brief 输出配置。
 */
struct WpsRecOutputConfig {
    std::filesystem::path directory;           /**< 输出目录，不能为空。 */
    std::string nameTemplate{"{date}_{time}"}; /**< 文件名模板。 */
    std::string container{"mp4"};              /**< 容器："mp4" / "mkv"。 */
    bool fastStart{true};                      /**< moov 前置。 */
    bool keepSegments{false};                  /**< 保留分段文件，便于排障与续录。 */
};

/**
 * @brief 一次录制的完整配置。
 * @note 有两个字段目前**只是占位**，S4 的会话不会读取它们：countdown 与 timebase。
 *       它们仍在 validate() 里校验自身合法性（"写错了要能报出来"），但不影响行为。
 *       这是有意的取舍而不是漏做：接线要等到 S7 有 GUI/CLI 真正暴露这两个选项时。
 *       与 audio.enabled 的处理方式不同——那条是**明确报 NotSupported**，因为用户要的是
 *       带声音的录像，静默产出无声文件比报错更糟。这两个字段的"忽略"不会产出错的东西。
 */
struct WpsRecRecordingConfig {
    WpsRecVideoTrackConfig video{};          /**< 视频轨道。 */
    WpsRecAudioTrackConfig audio{};          /**< 音频轨道。 */
    WpsRecOutputConfig output{};             /**< 输出设置。 */

    /**
     * @brief 开始前倒计时秒数，0 表示立即开始。
     * @note **当前未接线**：start() 不会等待，传非零值也只是立即开始。
     */
    std::chrono::seconds countdown{0};

    /**
     * @brief 包时间基，默认毫秒。
     * @note **当前未接线**：包的时间基实际来自编码器协商出的
     *       WpsRecCodecParameters::timebase（现为 1/1'000'000），封装器直接沿用它。
     *       改这个字段不会改变产物的时间基，也不会改变包内时间戳的单位。
     */
    media::WpsRecTimebase timebase{1, 1000};
};

/**
 * @brief 结构性校验。
 * @param[in]  config 待校验的配置。
 * @param[out] reason 失败原因，可为 nullptr；失败时写入可读文本。
 * @return true 表示配置自洽。
 * @note 只检查"参数自身是否自洽"，不检查设备是否存在——那是 start() 时的事。
 */
[[nodiscard]] inline bool validate(const WpsRecRecordingConfig& config,
                                   std::string* reason = nullptr)
{
    auto fail = [reason](std::string_view why) {
        if (reason != nullptr) {
            *reason = std::string(why);
        }
        return false;
    };

    if (!config.video.enabled && !config.audio.enabled) {
        return fail("至少需要启用一路轨道（video 或 audio）");
    }
    if (config.video.enabled) {
        if (config.video.regionEnabled
            && (config.video.regionWidth <= 0 || config.video.regionHeight <= 0)) {
            return fail("区域录制的宽高必须为正");
        }
        if (!config.video.format.frameRate.valid()) {
            return fail("帧率不合法");
        }
    }
    if (config.audio.enabled && !config.audio.format.valid()) {
        return fail("音频格式不合法（采样率/声道数）");
    }
    if (config.output.directory.empty()) {
        return fail("输出目录为空");
    }
    if (config.output.container != "mp4" && config.output.container != "mkv") {
        return fail("仅支持 mp4 / mkv 容器");
    }
    if (!config.timebase.valid()) {
        return fail("时间基不合法");
    }
    if (config.audio.volume < 0.0 || config.audio.volume > 2.0) {
        return fail("音量增益超出 [0,2] 范围");
    }
    return true;
}

} // namespace wpsrec::config
