#pragma once

/**
 * @file hydrocaprecordingconfig.h
 * @brief 录制配置：值对象，可拷贝；除一个运行期处理器句柄外都可序列化。
 * @note 采集/编码/封装模块读它，但**不修改**它——配置只在构造会话时传入一次。
 */

#include "hydrocap/media/hydrocapaudioformat.h"
#include "hydrocap/media/hydrocaptimebase.h"
#include "hydrocap/media/hydrocapvideoformat.h"
#include "hydrocap/port/ihydrocapencoder.h"
#include "hydrocap/port/ihydrocapmediaprocessor.h"

#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace hydrocap::config {

/**
 * @brief 屏幕抓取方式。
 * @note 三种后端并存，不是替换关系：
 *         * **WGC**（Windows Graphics Capture）：系统级的窗口/显示器捕获。画面由 DWM
 *           合成后交给调用方，因此"这块屏由哪个 GPU 呈现"这种双显卡问题不存在——
 *           正是 DXGI Desktop Duplication 在核显+独显机器上录出全黑画面的成因。
 *         * **DXGI**（Desktop Duplication）：直接拿桌面纹理，理论上最省，但同一时刻
 *           全系统最多只允许 4 个进程持有同一块屏的复制接口，被别的录屏/OBS/会议软件
 *           占满时直接失败；双显卡、远程桌面、受保护内容上也常拿到空纹理。
 *         * **GDI**：BitBlt 抓屏，慢但几乎处处可用，作为最后兜底。
 *       默认 Auto：优先 WGC，不可用时回落 DXGI，再回落 GDI。
 */
enum class HydrocapCaptureBackend {
    Auto, /**< 优先 WGC，失败回落 DXGI，再回落 GDI。 */
    Gdi,  /**< 强制 GDI。 */
    Dxgi, /**< 强制 DXGI；环境不支持时**报错**而不是静默回落。 */
    Wgc,  /**< 强制 Windows Graphics Capture；系统不支持时**报错**而不是静默回落。 */
};

/**
 * @brief 抓取方式的可读名字。
 * @param[in] backend 枚举值。
 * @return "auto" / "gdi" / "dxgi" / "wgc"。
 */
[[nodiscard]] constexpr const char* captureBackendName(HydrocapCaptureBackend backend) noexcept
{
    switch (backend) {
    case HydrocapCaptureBackend::Gdi: return "gdi";
    case HydrocapCaptureBackend::Dxgi: return "dxgi";
    case HydrocapCaptureBackend::Wgc: return "wgc";
    case HydrocapCaptureBackend::Auto: break;
    }
    return "auto";
}

/**
 * @brief 从文本解析抓取方式。
 * @param[in] text "auto" / "gdi" / "dxgi" / "wgc"，大小写不敏感。
 * @param[out] backend 解析结果。
 * @return true 表示解析成功。
 */
[[nodiscard]] inline bool parseCaptureBackend(std::string_view text,
                                              HydrocapCaptureBackend& backend) noexcept
{
    std::string lowered{text};
    for (char& character : lowered) {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }
    if (lowered == "auto" || lowered.empty()) {
        backend = HydrocapCaptureBackend::Auto;
        return true;
    }
    if (lowered == "gdi") {
        backend = HydrocapCaptureBackend::Gdi;
        return true;
    }
    if (lowered == "dxgi" || lowered == "dda") {
        backend = HydrocapCaptureBackend::Dxgi;
        return true;
    }
    // "graphicscapture" 是这个名字的全称写法，方便命令行里自解释。
    if (lowered == "wgc" || lowered == "graphicscapture") {
        backend = HydrocapCaptureBackend::Wgc;
        return true;
    }
    return false;
}

/**
 * @brief 额外点击光圈的样式（除主路之外的每一路来源）。
 */
struct HydrocapClickHighlightConfig {
    bool enabled{true};
    std::uint32_t radius{36};
    std::uint32_t width{0};
    std::uint32_t durationMs{500};
    std::uint8_t red{255};
    std::uint8_t green{255};
    std::uint8_t blue{255};
    std::uint8_t shadowRed{0};
    std::uint8_t shadowGreen{0};
    std::uint8_t shadowBlue{0};
    std::uint8_t buttonMask{7};
    std::uint32_t rightColor{0xffffffff};
    std::uint32_t middleColor{0xffffffff};
    std::int32_t offsetX{0};
    std::int32_t offsetY{0};
    bool operator==(const HydrocapClickHighlightConfig&) const = default;
};

struct HydrocapCursorConfig {
    unsigned style{0};
    double scale{1.0};
    int offsetX{0};
    int offsetY{0};
    bool operator==(const HydrocapCursorConfig&) const = default;
};

/**
 * @brief 视频轨道配置。
 */
struct HydrocapCanvasPlacement {
    double x, y, width, height;
    bool operator==(const HydrocapCanvasPlacement&) const = default;
};

struct HydrocapVideoTrackConfig {
    bool enabled{true};                  /**< 是否录制视频。 */
    std::string deviceId;                /**< 设备标识，空表示主显示器。 */
    bool regionEnabled{false};           /**< 是否只录指定矩形。 */
    std::int32_t regionX{0};             /**< 区域左上角 X（虚拟桌面坐标）。 */
    std::int32_t regionY{0};             /**< 区域左上角 Y。 */
    std::int32_t regionWidth{0};         /**< 区域宽，regionEnabled 时必须为正。 */
    std::int32_t regionHeight{0};        /**< 区域高，regionEnabled 时必须为正。 */
    media::HydrocapVideoFormat format{};   /**< 期望格式；采集端可协商替换。宽高见 scaleToNativeSize()。 */
    /**
     * @brief 待编码帧队列的像素内存上限（字节）；0 表示不限制，只按帧数（最多 12 帧）。
     * @note 4K BGRA 一帧约 33 MB，不限字节时队列最多约 396 MB。设置上限后按字节
     *       丢最旧帧，内存有界但可能多丢帧；默认 0，优先保证帧数。
     */
    std::uint64_t queueMemoryLimitBytes{0};
    port::HydrocapEncoderConfig encoder{}; /**< 视频编码参数。 */
    /**
     * @brief 目标视频编码标识，如 `"h264"` / `"hevc"`；空表示由实现自选。
     * @note 容器会限制可选值（见 `HydrocapContainerProfile`）。为空时由封装层按容器
     *       挑第一个可用的；非空但容器不接受时由调用方报错，不静默改。
     */
    std::string codecId;
    /**
     * @brief 抓取方式：Auto（默认）/ Wgc / Dxgi / Gdi。
     * @note 三种后端并存。Auto 的优先顺序是 **WGC → DXGI → GDI**：WGC 由 DWM 合成后
     *       交帧，绕开了 DXGI 的双显卡黑屏与"同时只允许 4 个进程复制同一块屏"两条硬
     *       限制；DXGI 与 GDI 依次兜底。显式选 Wgc / Dxgi 而环境不支持时 start() 报
     *       DeviceUnavailable，**不静默回落**——用户点明了要哪个后端，偷偷换成别的
     *       只会让"为什么画面不对/这么卡"变成一个查不出原因的问题。
     */
    HydrocapCaptureBackend captureBackend{HydrocapCaptureBackend::Auto};
    bool drawCursor{true};               /**< 画面里是否包含鼠标指针。 */
    std::vector<HydrocapCursorConfig> cursorEffects;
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
    std::uint32_t clickHighlightWidth{0};       /**< 环宽（像素）；0 表示按半径自动计算。 */
    std::uint32_t clickHighlightDurationMs{500}; /**< 光圈从出现到消失的时长。 */
    std::uint8_t clickHighlightRed{255};        /**< 光圈主色：环本身。 */
    std::uint8_t clickHighlightGreen{255};      /**< 光圈主色。 */
    std::uint8_t clickHighlightBlue{255};       /**< 光圈主色。 */
    /*
     * 与主色同心的柔边颜色，用于在相近的背景色上保留对比。
     */
    std::uint8_t clickHighlightShadowRed{0};    /**< 光圈阴影色。 */
    std::uint8_t clickHighlightShadowGreen{0};  /**< 光圈阴影色。 */
    std::uint8_t clickHighlightShadowBlue{0};   /**< 光圈阴影色。 */
    /** 额外的点击光圈来源；每个元素是一路独立的样式。 */
    std::vector<HydrocapClickHighlightConfig> extraClickHighlights;
    // 录制场景内底层屏幕的归一化目的矩形，由支持的采集后端应用。
    std::optional<HydrocapCanvasPlacement> captureCanvasPlacement;
    std::function<bool(int, int)> captureCanvasVisible;
};

/**
 * @brief 判断这条视频轨是否要缩放。
 * @param[in] track 视频轨道配置。
 * @return true 表示 format 的宽高都是 0，即"用采集到的原生尺寸"。
 * @note 用"两个 0"而不是再加一个 `scaleEnabled` 开关：区域录制的人填的是区域尺寸，
 *       不缩放的人什么都不填，默认构造出来的就是 0/0 —— 少一个能互相矛盾的字段。
 *       只填一个 0 一个非 0 视为写错，由 validate() 拒掉。
 */
[[nodiscard]] constexpr bool scaleToNativeSize(const HydrocapVideoTrackConfig& track) noexcept
{
    return track.format.width == 0 && track.format.height == 0;
}

/**
 * @brief 音频轨道配置。
 */
struct HydrocapAudioTrackConfig {
    bool enabled{true};                  /**< 是否录制音频。 */
    std::string deviceId;                /**< 设备标识，空表示默认设备。 */
    bool loopback{false};                /**< true 表示录系统声音而非麦克风。 */
    media::HydrocapAudioFormat format{};   /**< 期望格式；采集端可协商替换。 */
    port::HydrocapEncoderConfig encoder{}; /**< 音频编码参数。 */
    /**
     * @brief 目标音频编码标识，如 `"aac"` / `"mp3"` / `"pcm_s16le"`；空表示由实现自选。
     * @note 容器会限制可选值。avi 不接受 aac（没有 AudioSpecificConfig 的位置），
     *       wav 只接受 pcm。`resolveAudioCodecForContainer()` 负责按容器把它落定。
     */
    std::string codecId;
    double volume{1.0};                  /**< 软件增益，范围 0.0 ~ 2.0。 */
    std::uint32_t loopbackProcessId{0};
    std::string loopbackProcessPath;
};

/**
 * @brief 输出配置。
 */
struct HydrocapOutputConfig {
    std::filesystem::path directory;           /**< 输出目录，不能为空。 */
    std::string nameTemplate{"{date}_{time}"}; /**< 文件名模板。 */
    std::string container{"mp4"};              /**< 容器名，见 allContainers()。 */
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
struct HydrocapRecordingConfig {
    HydrocapVideoTrackConfig video{};          /**< 视频轨道。 */
    HydrocapAudioTrackConfig audio{};          /**< 音频轨道（主路）。 */
    HydrocapOutputConfig output{};             /**< 输出设置。 */

    /**
     * @brief 混音的第二路（FR-B3-3）：除 `audio` 之外再录一路，两路相加后写进
     *        **同一条**音轨，输出固定 48 kHz / 立体声。
     * @note 为空表示单路。非空时：`audio.enabled` 必须为 true；`audio` 描述第一路，
     *       本字段描述第二路；两路的 `loopback` 必须一真一假（一路麦克风、一路系统声）。
     * @note 放在外层而不是塞进 `HydrocapAudioTrackConfig` 里：`std::optional` 不能以
     *       自身为模板参数（不完整类型）。
     * @note 默认关：CLI 的 `--audio` 默认 `none`，需求要求脚本可预测。
     */
    std::optional<HydrocapAudioTrackConfig> audioMixWith;

    /** 额外的音频来源；与 `audio`（及 `audioMixWith`）一起混进同一条音轨。 */
    std::vector<HydrocapAudioTrackConfig> extraAudioTracks;

    /**
     * @brief 判断这次录制是不是混音。
     * @return true 表示除主路外还有音频来源。
     */
    [[nodiscard]] bool isMixedAudio() const noexcept
    {
        return audioMixWith.has_value() || !extraAudioTracks.empty();
    }

    /**
     * @brief 开始前倒计时秒数，0 表示立即开始。
     * @note **当前未接线**：start() 不会等待，传非零值也只是立即开始。
     */
    std::chrono::seconds countdown{0};

    /**
     * @brief 包时间基，默认毫秒。
     * @note **当前未接线**：包的时间基实际来自编码器协商出的
     *       HydrocapCodecParameters::timebase（现为 1/1'000'000），封装器直接沿用它。
     *       改这个字段不会改变产物的时间基，也不会改变包内时间戳的单位。
     */
    media::HydrocapTimebase timebase{1, 1000};

    /**
     * @brief 附加在编码之前的视频处理器（如摄像头画中画）。
     * @note 这是**运行期对象**，不参与持久化/序列化：CLI 不设置它，GUI 把自己构造的
     *       合成器放进来，会话在 prepare() 时接管并在每一帧进入编码器前调用。
     * @note 为空表示不做任何附加合成。尺寸缩放仍由 `video.format` 决定，两者互不替代：
     *       缩放处理器先把画面缩到目标尺寸，overlay 再在目标尺寸上叠内容——所以摄像头
     *       框永远按最终画面的比例计算，区域/窗口改变尺寸时不会被拉伸。
     */
    std::shared_ptr<port::IHydrocapVideoProcessor> videoOverlay;
};

/**
 * @brief 拿当前配置去查"是否缩放"，写法短一点。
 * @param[in] config 完整录制配置。
 * @return true 表示用采集到的原生尺寸。
 */
[[nodiscard]] constexpr bool scaleToNativeSize(const HydrocapRecordingConfig& config) noexcept
{
    return scaleToNativeSize(config.video);
}

/**
 * @brief 一种输出容器的能力描述。
 * @note 这是"容器 ↔ 编码"约束的唯一数据来源。
 */
struct HydrocapContainerProfile {
    const char* name;                 /**< 容器名，如 "mp4"。 */
    const char* extension;            /**< 带点的扩展名，如 ".mp4"。 */
    bool acceptsVideo;                /**< 是否含视频流。 */
    bool acceptsAudio;                /**< 是否含音频流。 */
    const char* const* videoCodecs;   /**< 允许的视频编码，nullptr 结尾。 */
    const char* const* audioCodecs;   /**< 允许的音频编码，nullptr 结尾。 */
};

// ── 容器能力表 ──────────────────────────────────────────────────────────────
//
// 容器与编码器不是自由组合。这张表是**唯一**的约束来源：CLI 解析、GUI 构配置、
// 封装层写文件都读它，避免"提示说支持、实际不支持"或"解析过了、写文件才失败"。

namespace detail {

// 各容器允许的编码标识。以 nullptr 结尾，便于线性查找。
inline constexpr const char* g_mp4Video[] = {"h264", "hevc", nullptr};
inline constexpr const char* g_mp4Audio[] = {"aac", "mp3", "opus", nullptr};
inline constexpr const char* g_mkvVideo[] = {"h264", "hevc", nullptr};
inline constexpr const char* g_mkvAudio[] = {"aac", "mp3", "opus", nullptr};
// AVI 装不了 AAC：它的音频流头里没有 AudioSpecificConfig 的落脚处，只有固定码率的
// MP3 这类。所以这里只列 mp3。
inline constexpr const char* g_aviVideo[] = {"h264", nullptr};
inline constexpr const char* g_aviAudio[] = {"mp3", nullptr};
// FLV 允许 H.264，音频只认 AAC 与 MP3。
inline constexpr const char* g_flvVideo[] = {"h264", nullptr};
inline constexpr const char* g_flvAudio[] = {"aac", "mp3", nullptr};
// WAV 是纯音频容器，没有任何视频流。
inline constexpr const char* g_noVideo[] = {nullptr};
inline constexpr const char* g_wavAudio[] = {"pcm_s16le", nullptr};

/** @brief 容器表本体，顺序即"自动选格式"时的优先级。 */
inline constexpr HydrocapContainerProfile g_containers[] = {
    {"mp4", ".mp4", true, true, g_mp4Video, g_mp4Audio},
    {"mov", ".mov", true, true, g_mp4Video, g_mp4Audio},
    {"mkv", ".mkv", true, true, g_mkvVideo, g_mkvAudio},
    {"avi", ".avi", true, true, g_aviVideo, g_aviAudio},
    {"flv", ".flv", true, true, g_flvVideo, g_flvAudio},
    {"wav", ".wav", false, true, g_noVideo, g_wavAudio},
};

/**
 * @brief 容器表的指针数组，以 nullptr 结尾。
 * @note 由 g_containers 现场生成，不再手写第二份"表项地址"清单——加一种格式只改上面数组。
 */
inline constexpr std::array<const HydrocapContainerProfile*, std::size(g_containers) + 1>
    g_containerTable = [] {
        std::array<const HydrocapContainerProfile*, std::size(g_containers) + 1> table{};
        for (std::size_t index = 0; index < std::size(g_containers); ++index) {
            table[index] = &g_containers[index];
        }
        return table;
    }();

/** @brief 判断编码标识是否在允许列表里。 */
inline bool listContains(const char* const* list, std::string_view codecId) noexcept
{
    for (const char* const* item = list; *item != nullptr; ++item) {
        if (codecId == *item) {
            return true;
        }
    }
    return false;
}

} // namespace detail

/**
 * @brief 取全部容器描述。
 * @return 以 nullptr 结尾的指针表。
 */
inline const HydrocapContainerProfile* const* allContainers() noexcept
{
    return detail::g_containerTable.data();
}

/**
 * @brief 按名字查容器。
 * @param[in] container 容器名，如 "mp4"。
 * @return 描述指针；不认识时为空。
 */
inline const HydrocapContainerProfile* findContainer(std::string_view container) noexcept
{
    for (const HydrocapContainerProfile* const* item = allContainers(); *item != nullptr; ++item) {
        if (container == (*item)->name) {
            return *item;
        }
    }
    return nullptr;
}

/**
 * @brief 把所有可用容器的名字拼成一句可读清单。
 * @return 形如 `mp4 / mov / mkv / avi / flv / wav`。
 * @note 报错文案里"支持哪些格式"只能有这一个来源。
 */
inline std::string availableContainerList()
{
    std::string result;
    for (const HydrocapContainerProfile* const* item = allContainers(); *item != nullptr; ++item) {
        if (!result.empty()) {
            result += " / ";
        }
        result += (*item)->name;
    }
    return result;
}

/**
 * @brief 结构性校验。
 * @param[in]  config 待校验的配置。
 * @param[out] reason 失败原因，可为 nullptr；失败时写入可读文本。
 * @return true 表示配置自洽。
 * @note 只检查"参数自身是否自洽"，不检查设备是否存在——那是 start() 时的事。
 */
[[nodiscard]] inline bool validate(const HydrocapRecordingConfig& config,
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
        for (const HydrocapClickHighlightConfig& extra : config.video.extraClickHighlights) {
            if (!extra.enabled) {
                continue;
            }
            if (extra.radius == 0) {
                return fail("点击高亮半径必须为正");
            }
            if (extra.durationMs == 0) {
                return fail("点击高亮时长必须为正");
            }
        }
    }
    if (config.audio.enabled && !config.audio.format.valid()) {
        return fail("音频格式不合法（采样率/声道数）");
    }
    // 混音的第二路：两路的增益各自校，第二路本身不能再套一层混音（不做三层混音）。
    if (config.isMixedAudio()) {
        if (!config.audio.enabled) {
            return fail("混音需要启用音频轨道");
        }
        if (config.audioMixWith.has_value()) {
            const HydrocapAudioTrackConfig& second = *config.audioMixWith;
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
        for (const HydrocapAudioTrackConfig& extra : config.extraAudioTracks) {
            if (!extra.enabled) {
                continue;
            }
            if (!extra.format.valid()) {
                return fail("额外音频来源的音频格式不合法");
            }
            if (extra.volume < 0.0 || extra.volume > 2.0) {
                return fail("额外音频来源的音量增益超出 [0,2] 范围");
            }
        }
    }
    if (config.output.directory.empty()) {
        return fail("输出目录为空");
    }
    // 容器走能力表校验，新增格式时不用在这里再加一条 if。
    const HydrocapContainerProfile* profile = findContainer(config.output.container);
    if (profile == nullptr) {
        return fail("不支持的容器：" + config.output.container + "（可用 "
                    + availableContainerList() + "）");
    }
    // 有视频却选了纯音频容器（wav）是配置错误；反过来纯音频容器要求关掉视频。
    if (!profile->acceptsVideo && config.video.enabled) {
        return fail("容器 " + config.output.container + " 不含视频流，请关闭视频录制");
    }
    if (!profile->acceptsAudio && config.audio.enabled) {
        return fail("容器 " + config.output.container + " 不含音频流，请关闭音频录制");
    }
    if (!config.timebase.valid()) {
        return fail("时间基不合法");
    }
    if (config.audio.volume < 0.0 || config.audio.volume > 2.0) {
        return fail("音量增益超出 [0,2] 范围");
    }
    return true;
}

/**
 * @brief 扩展名 → 容器名。
 * @param[in] extension 带点的扩展名，不区分大小写。
 * @return 容器名；不支持时为空。
 */
inline std::string containerFromExtension(std::string_view extension)
{
    for (const HydrocapContainerProfile* const* item = allContainers(); *item != nullptr; ++item) {
        const std::string_view candidate{(*item)->extension};
        if (candidate.size() != extension.size()) {
            continue;
        }
        bool same = true;
        for (std::size_t i = 0; i < candidate.size(); ++i) {
            const auto lhs = static_cast<unsigned char>(candidate[i]);
            const auto rhs = static_cast<unsigned char>(extension[i]);
            if (std::tolower(lhs) != std::tolower(rhs)) {
                same = false;
                break;
            }
        }
        if (same) {
            return (*item)->name;
        }
    }
    return {};
}

/**
 * @brief 该容器是否接受该视频编码。
 * @param[in] profile 容器描述。
 * @param[in] codecId 视频编码标识。
 * @return true 表示允许。
 */
inline bool containerAcceptsVideoCodec(const HydrocapContainerProfile& profile,
                                       std::string_view codecId) noexcept
{
    if (!profile.acceptsVideo) {
        return false;
    }
    return detail::listContains(profile.videoCodecs, codecId);
}

/**
 * @brief 该容器是否接受该音频编码。
 * @param[in] profile 容器描述。
 * @param[in] codecId 音频编码标识。
 * @return true 表示允许。
 */
inline bool containerAcceptsAudioCodec(const HydrocapContainerProfile& profile,
                                       std::string_view codecId) noexcept
{
    if (!profile.acceptsAudio) {
        return false;
    }
    return detail::listContains(profile.audioCodecs, codecId);
}

/**
 * @brief 按容器落定音频编码。
 * @param[in]  profile   容器描述。
 * @param[in]  preferred 用户想要的编码；空表示没有偏好。
 * @param[out] rejected  被换掉的编码；没换时清空。
 * @return 最终使用的编码；容器不含音频时为空。
 * @note 容器存不了用户点的编码时**换成第一个可用的**，并把被换掉的写进 rejected，
 *       由调用方提示用户。不静默替换——用户以为录的是 aac、实际是 mp3，事后对不上。
 */
inline std::string resolveAudioCodecForContainer(const HydrocapContainerProfile& profile,
                                                 std::string_view preferred,
                                                 std::string& rejected)
{
    rejected.clear();
    if (!profile.acceptsAudio || profile.audioCodecs == nullptr
        || profile.audioCodecs[0] == nullptr) {
        return {};
    }
    if (preferred.empty()) {
        return profile.audioCodecs[0];
    }
    if (detail::listContains(profile.audioCodecs, preferred)) {
        return std::string{preferred};
    }
    rejected = std::string{preferred};
    return profile.audioCodecs[0];
}

} // namespace hydrocap::config
