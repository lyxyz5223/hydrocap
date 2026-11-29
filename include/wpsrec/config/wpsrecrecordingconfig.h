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
#include <optional>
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
    media::WpsRecVideoFormat format{};   /**< 期望格式；采集端可协商替换。宽高见 scaleToNativeSize()。 */
    port::WpsRecEncoderConfig encoder{}; /**< 视频编码参数。 */
    bool drawCursor{true};               /**< 画面里是否包含鼠标指针。 */
    /**
     * @brief 只录这个窗口（`HWND` 的十进制字符串，如 `"196717"`）；空表示不按窗口录。
     * @note 解析接受十进制与 `0x` 前缀的十六进制两种写法；**不要写前导 0**——那一位会被
     *       当八进制，`"0755"` 解出来是 493，指向另一个窗口。GUI 写出去的固定是十进制
     *       （`std::to_string`），手改配置时照着写十进制就不会错。
     * @note 非空时以它为准，`deviceId` 与区域都不再生效。窗口被关掉时 `start()` 报
     *       `DeviceUnavailable`，不静默退化成整屏——录到的东西不对比明确失败更糟。
     */
    std::string windowId;
    bool clickHighlight{false};                 /**< 是否把点击画成光圈录进画面。 */
    std::uint32_t clickHighlightRadius{36};     /**< 光圈外圈半径（像素）。 */
    std::uint32_t clickHighlightDurationMs{500}; /**< 光圈从出现到消失的时长。 */
    std::uint8_t clickHighlightRed{255};        /**< 光圈颜色。 */
    std::uint8_t clickHighlightGreen{255};      /**< 光圈颜色。 */
    std::uint8_t clickHighlightBlue{255};       /**< 光圈颜色。 */
};

/**
 * @brief 判断这条视频轨是否要缩放。
 * @param[in] track 视频轨道配置。
 * @return true 表示 format 的宽高都是 0，即"用采集到的原生尺寸"。
 * @note 用"两个 0"而不是再加一个 `scaleEnabled` 开关：区域录制的人填的是区域尺寸，
 *       不缩放的人什么都不填，默认构造出来的就是 0/0 —— 少一个能互相矛盾的字段。
 *       只填一个 0 一个非 0 视为写错，由 validate() 拒掉。
 */
[[nodiscard]] constexpr bool scaleToNativeSize(const WpsRecVideoTrackConfig& track) noexcept
{
    return track.format.width == 0 && track.format.height == 0;
}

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
    WpsRecAudioTrackConfig audio{};          /**< 音频轨道（主路）。 */
    WpsRecOutputConfig output{};             /**< 输出设置。 */

    /**
     * @brief 混音的第二路（FR-B3-3）：除 `audio` 之外再录一路，两路相加后写进
     *        **同一条**音轨，输出固定 48 kHz / 立体声。
     * @note 为空表示单路。非空时：`audio.enabled` 必须为 true；`audio` 描述第一路，
     *       本字段描述第二路；两路的 `loopback` 必须一真一假（一路麦克风、一路系统声）。
     * @note 放在外层而不是塞进 `WpsRecAudioTrackConfig` 里：`std::optional` 不能以
     *       自身为模板参数（不完整类型）。
     * @note 默认关：CLI 的 `--audio` 默认 `none`，需求要求脚本可预测。
     */
    std::optional<WpsRecAudioTrackConfig> audioMixWith;

    /**
     * @brief 判断这次录制是不是混音。
     * @return true 表示 `audioMixWith` 有值。
     */
    [[nodiscard]] bool isMixedAudio() const noexcept { return audioMixWith.has_value(); }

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
 * @brief 拿当前配置去查"是否缩放"，写法短一点。
 * @param[in] config 完整录制配置。
 * @return true 表示用采集到的原生尺寸。
 */
[[nodiscard]] constexpr bool scaleToNativeSize(const WpsRecRecordingConfig& config) noexcept
{
    return scaleToNativeSize(config.video);
}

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
        // 宽高 0 表示"不缩放，用采集到的原生尺寸"；一旦给了就按缩放目标校验。
        // 奇数在这里就拒：H.264 的 4:2:0 编不进去，让用户在参数阶段看到原因，
        // 比录到一半被编码器回一句 InvalidArgument 好。
        if (!scaleToNativeSize(config)) {
            if (config.video.format.width <= 0 || config.video.format.height <= 0) {
                return fail("目标分辨率宽高必须为正");
            }
            if (config.video.format.width % 2 != 0 || config.video.format.height % 2 != 0) {
                return fail("目标分辨率宽高必须为偶数（4:2:0 编码要求）");
            }
        }
        // 高亮参数只在真的打开时校验：关着的时候填了 0 也不该拦住录制。
        if (config.video.clickHighlight) {
            if (config.video.clickHighlightRadius == 0) {
                return fail("点击高亮半径必须为正");
            }
            if (config.video.clickHighlightDurationMs == 0) {
                return fail("点击高亮时长必须为正");
            }
        }
    }
    if (config.audio.enabled && !config.audio.format.valid()) {
        return fail("音频格式不合法（采样率/声道数）");
    }
    // 混音的第二路：两路的增益各自校，第二路本身不能再套一层混音（不做三层混音）。
    if (config.isMixedAudio()) {
        const WpsRecAudioTrackConfig& second = *config.audioMixWith;
        if (!config.audio.enabled) {
            return fail("混音需要启用音频轨道");
        }
        if (!second.format.valid()) {
            return fail("混音第二路的音频格式不合法");
        }
        if (second.volume < 0.0 || second.volume > 2.0) {
            return fail("混音第二路的音量增益超出 [0,2] 范围");
        }
        // 两路都是同一方向没有意义，而且会抢同一台设备：混音就是"一个输入 + 一个回环"。
        if (second.loopback == config.audio.loopback) {
            return fail("混音的两路必须一路麦克风、一路系统声音");
        }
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
