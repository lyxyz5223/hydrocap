#include "cli/wpsrecliparser.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string_view>
#include <system_error>
#include <utility>

namespace wpsrec::cli {
namespace {

using WpsRecResultOfRequest = WpsRecResult<WpsRecCliRequest>;

/**
 * @brief 构造一条参数错误。
 * @param[in] message 给用户看的说明。
 * @return 带 InvalidArgument 的失败结果（映射到退出码 2）。
 */
WpsRecResultOfRequest usageError(std::string_view message)
{
    return WpsRecStatus{WpsRecErrorCode::InvalidArgument, std::string{message}};
}

/**
 * @brief 严格解析一个非负整数。
 * @param[in]  text  待解析文本。
 * @param[out] value 解析结果。
 * @return true 表示整串都是数字且没有溢出。
 * @note 不用 std::stoi：它接受 "30abc" 这类前缀，还会抛异常。
 */
bool parseUnsigned(std::string_view text, long long& value)
{
    if (text.empty()) {
        return false;
    }
    const char* first = text.data();
    const char* last = text.data() + text.size();
    const auto parsed = std::from_chars(first, last, value);
    return parsed.ec == std::errc{} && parsed.ptr == last;
}

/**
 * @brief 把 `WxH` 拆成宽高。
 * @param[in]  text   形如 "1280x720"。
 * @param[out] width  宽。
 * @param[out] height 高。
 * @return true 表示格式与取值范围都合法。
 */
bool parseSize(std::string_view text, std::int32_t& width, std::int32_t& height)
{
    const std::size_t separator = text.find_first_of("xX");
    if (separator == std::string_view::npos) {
        return false;
    }
    long long parsedWidth = 0;
    long long parsedHeight = 0;
    if (!parseUnsigned(text.substr(0, separator), parsedWidth)
        || !parseUnsigned(text.substr(separator + 1), parsedHeight)) {
        return false;
    }
    // H.264 的 4:2:0 要求宽高为偶数；奇数在这里就拒掉，不要等编码器 open 失败
    // ——那时错误信息只剩一句 libav 的原文，用户看不出是分辨率的问题。
    if (parsedWidth <= 0 || parsedHeight <= 0 || (parsedWidth % 2) != 0 || (parsedHeight % 2) != 0) {
        return false;
    }
    if (parsedWidth > 16384 || parsedHeight > 16384) {
        return false;
    }
    width = static_cast<std::int32_t>(parsedWidth);
    height = static_cast<std::int32_t>(parsedHeight);
    return true;
}

/**
 * @brief 取容器名。
 * @param[in] extension 带点的扩展名（不区分大小写）。
 * @return 容器名；不支持时为空。
 * @note 直接查 config 层的容器能力表，不再自己写 if 链：加一种格式只改表一处，
 *       不会出现"CLI 认、封装不认"。
 */
std::string containerFromExtension(std::string extension)
{
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char character) {
        return static_cast<char>(std::tolower(character));
    });
    return config::containerFromExtension(extension);
}

/**
 * @brief 把 `--output` 的完整路径拆成目录 + 文件名模板 + 容器。
 * @param[in]  path   用户给的路径。
 * @param[out] config 待填的输出配置。
 * @return 成功返回空状态；扩展名不支持返回 NotSupported。
 */
WpsRecStatus applyOutputPath(const std::filesystem::path& path, config::WpsRecOutputConfig& config)
{
    const std::string container = containerFromExtension(path.extension().string());
    if (container.empty()) {
        // 支持哪些格式只能有一个出处（容器表），不在报错文案里写死一份清单。
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            "不支持的容器扩展名：\"" + path.extension().string() + "\"（支持 "
                                + config::availableContainerList() + "，写成对应的扩展名）"};
    }
    if (path.stem().empty()) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument,
                            "--output 缺少文件名：" + path.string()};
    }

    // 只给文件名时落到当前目录：脚本传相对路径是常态，凭空换到别的目录会让它找不到文件。
    config.directory = path.has_parent_path() ? path.parent_path() : std::filesystem::path{"."};
    // 文件名直接当模板用：模板展开只认 {date}/{time}/{datetime}，普通名字原样保留。
    config.nameTemplate = path.stem().string();
    config.container = container;
    return {};
}

/**
 * @brief 参数游标：统一处理 `--opt value` 与 `--opt=value` 两种写法。
 */
class WpsRecArgCursor {
public:
    /**
     * @brief 构造。
     * @param[in] args 去掉程序名之后的参数。
     */
    explicit WpsRecArgCursor(const std::vector<std::string>& args) : m_args(args) {}

    /**
     * @brief 是否还有参数。
     * @return true 表示可以继续取。
     */
    [[nodiscard]] bool hasNext() const noexcept { return m_index < m_args.size(); }

    /**
     * @brief 取下一个参数。
     * @return 当前参数并把游标后移。
     */
    std::string next()
    {
        return m_args[m_index++];
    }

    /**
     * @brief 取某个选项的取值。
     * @param[in]  option 选项名（含 `--`），用于报错文案。
     * @param[out] value  取到的值。
     * @return 成功返回空状态；缺值返回 InvalidArgument。
     * @note `--fps=30` 这种写法也支持：Windows 下脚本里拼接参数很常见。
     */
    WpsRecStatus valueFor(std::string_view option, std::string& value)
    {
        if (!hasNext()) {
            return WpsRecStatus{WpsRecErrorCode::InvalidArgument,
                                std::string(option) + " 缺少取值"};
        }
        value = next();
        return {};
    }

private:
    const std::vector<std::string>& m_args; /**< 参数表。 */
    std::size_t m_index{0};                 /**< 当前下标。 */
};

/**
 * @brief 把 `--res` 落成"输出分辨率"。
 * @param[in,out] config 录制配置。
 * @param[in]     width  目标宽（偶数）。
 * @param[in]     height 目标高（偶数）。
 *
 * 语义只做**缩放**，不碰区域。早先这里同时写了 `regionEnabled` + 区域尺寸，
 * 结果是两种完全不同的行为混在一个参数上：
 *   * 目标比屏幕小 → 只抓左上角那一块（裁切，画面内容被切掉）；
 *   * 目标比屏幕大 → 抓不满，会话层转而按 format 缩放（因为源尺寸与目标不同）。
 * 同一个 `--res` 在不同屏幕上含义不同，用户没法预测。
 *
 * 现在统一成"整屏采集 + 缩放到目标尺寸"：会话层看到 `format` 与源真实尺寸不同就会
 * 插一个缩放处理器（见 openPipeline）。这样 AC-02（ffprobe 显示 1280x720）在任意
 * 屏幕上都能满足，且画面内容始终是完整屏幕。
 */
void applyResolution(config::WpsRecRecordingConfig& config, std::int32_t width,
                     std::int32_t height)
{
    config.video.format.width = width;
    config.video.format.height = height;
    // 区域保持关闭：让采集层抓整屏，交给缩放处理器改尺寸。
    config.video.regionEnabled = false;
    config.video.regionX = 0;
    config.video.regionY = 0;
    config.video.regionWidth = 0;
    config.video.regionHeight = 0;
}

} // namespace

WpsRecResult<WpsRecCliRequest> parseArguments(const std::vector<std::string>& args)
{
    WpsRecCliRequest request;
    bool sawCommand = false;
    bool sawDuration = false;
    bool sawOutput = false;
    bool sawResolution = false;
    bool sawFps = false;
    bool sawBitrate = false;
    bool sawAudio = false;
    bool sawAudioFormat = false;
    bool sawBackend = false;
    bool sawEncoder = false;
    bool sawRecoveryPolicy = false;
    bool sawRecoveryDirectory = false;

    // 需求 §5.7.2 的默认值：CLI 的默认必须可预测，不跟随 GUI 的"开箱有声"。
    applyResolution(request.config, 1920, 1080);
    request.config.video.format.frameRate = media::WpsRecRational{30, 1};
    request.config.video.encoder.quality = 23;
    request.config.video.encoder.preset = "veryfast";
    request.config.video.encoder.zeroLatency = true;
    request.config.audio.enabled = false;
    request.config.output.directory = std::filesystem::path{"."};
    request.config.output.nameTemplate = "wpsrec_{date}_{time}";
    request.config.output.container = "mp4";
    request.config.output.fastStart = true;

    WpsRecArgCursor cursor{args};
    if (cursor.hasNext()) {
        cursor.next(); // 程序名
    }

    while (cursor.hasNext()) {
        std::string token = cursor.next();

        // `--opt=value` 拆成选项名与待取值，后面按选项名走同一条路。
        std::string inlineValue;
        bool hasInlineValue = false;
        if (token.rfind("--", 0) == 0) {
            if (const std::size_t equals = token.find('='); equals != std::string::npos) {
                inlineValue = token.substr(equals + 1);
                token = token.substr(0, equals);
                hasInlineValue = true;
            }
        }

        auto takeValue = [&](std::string& value) -> WpsRecStatus {
            if (hasInlineValue) {
                value = inlineValue;
                hasInlineValue = false;
                return {};
            }
            return cursor.valueFor(token, value);
        };
        // `--verbose=1` 这类"给开关带值"的写法必须报错：它多半意味着调用方以为
        // 这个选项能吃参数，静默当成开关用会让它以为设置生效了。
        auto rejectInlineValue = [&]() -> WpsRecStatus {
            if (hasInlineValue) {
                return WpsRecStatus{WpsRecErrorCode::InvalidArgument, token + " 不接受取值"};
            }
            return {};
        };

        if (token == "--version" || token == "--record" || token == "--start" || token == "--stop"
            || token == "--status" || token == "--recover") {
            if (sawCommand) {
                return usageError("只能指定一个子命令（--version / --record / --start / --stop "
                                  "/ --status / --recover）");
            }
            sawCommand = true;
            if (const WpsRecStatus rejected = rejectInlineValue(); !rejected.ok()) {
                return rejected;
            }
            if (token == "--version") {
                request.command = WpsRecCliCommand::Version;
            } else if (token == "--record") {
                request.command = WpsRecCliCommand::Record;
            } else if (token == "--start") {
                request.command = WpsRecCliCommand::Start;
            } else if (token == "--stop") {
                request.command = WpsRecCliCommand::Stop;
            } else if (token == "--status") {
                request.command = WpsRecCliCommand::Status;
            } else {
                request.command = WpsRecCliCommand::Recover;
            }
            continue;
        }

        // 恢复策略：只在 --recover 下有意义，四个之间互斥。
        if (token == "--keep" || token == "--rename" || token == "--overwrite"
            || token == "--discard") {
            if (const WpsRecStatus rejected = rejectInlineValue(); !rejected.ok()) {
                return rejected;
            }
            if (sawRecoveryPolicy) {
                return usageError("恢复策略只能指定一个（--keep / --rename / --overwrite / "
                                  "--discard）");
            }
            sawRecoveryPolicy = true;
            if (token == "--keep") {
                request.recoveryPolicy = WpsRecRecoveryPolicy::Keep;
            } else if (token == "--rename") {
                request.recoveryPolicy = WpsRecRecoveryPolicy::Rename;
            } else if (token == "--overwrite") {
                request.recoveryPolicy = WpsRecRecoveryPolicy::Overwrite;
            } else {
                request.recoveryPolicy = WpsRecRecoveryPolicy::Discard;
            }
            continue;
        }

        if (token == "--dir") {
            std::string value;
            if (const WpsRecStatus taken = takeValue(value); !taken.ok()) {
                return usageError(taken.message());
            }
            if (value.empty()) {
                return usageError("--dir 不能为空");
            }
            sawRecoveryDirectory = true;
            request.recoveryDirectory = std::filesystem::path{value};
            continue;
        }

        if (token == "--verbose") {
            if (const WpsRecStatus rejected = rejectInlineValue(); !rejected.ok()) {
                return rejected;
            }
            request.verbose = true;
            continue;
        }

        if (token == "--worker") {
            if (const WpsRecStatus rejected = rejectInlineValue(); !rejected.ok()) {
                return rejected;
            }
            request.worker = true;
            continue;
        }

        if (token == "--pipe") {
            std::string value;
            if (const WpsRecStatus taken = takeValue(value); !taken.ok()) {
                return usageError(taken.message());
            }
            if (value.empty()) {
                return usageError("--pipe 不能为空");
            }
            request.pipeName = value;
            continue;
        }

        if (token == "--output") {
            std::string value;
            if (const WpsRecStatus taken = takeValue(value); !taken.ok()) {
                return usageError(taken.message());
            }
            sawOutput = true;
            if (const WpsRecStatus applied = applyOutputPath(std::filesystem::path{value},
                                                             request.config.output);
                !applied.ok()) {
                return applied;
            }
            continue;
        }

        if (token == "--res") {
            std::string value;
            if (const WpsRecStatus taken = takeValue(value); !taken.ok()) {
                return usageError(taken.message());
            }
            sawResolution = true;
            std::int32_t width = 0;
            std::int32_t height = 0;
            if (!parseSize(value, width, height)) {
                return usageError("--res 取值非法：\"" + value
                                  + "\"（形如 1280x720，宽高须为偶数且大于 0）");
            }
            applyResolution(request.config, width, height);
            continue;
        }

        if (token == "--fps") {
            std::string value;
            if (const WpsRecStatus taken = takeValue(value); !taken.ok()) {
                return usageError(taken.message());
            }
            sawFps = true;
            long long fps = 0;
            if (!parseUnsigned(value, fps) || fps < 1 || fps > 120) {
                return usageError("--fps 取值非法：\"" + value + "\"（1–120 的整数）");
            }
            request.config.video.format.frameRate = media::WpsRecRational{
                static_cast<std::int32_t>(fps), 1};
            continue;
        }

        if (token == "--bitrate") {
            std::string value;
            if (const WpsRecStatus taken = takeValue(value); !taken.ok()) {
                return usageError(taken.message());
            }
            sawBitrate = true;
            long long kbps = 0;
            if (!parseUnsigned(value, kbps) || kbps < 500 || kbps > 50000) {
                return usageError("--bitrate 取值非法：\"" + value + "\"（500–50000 kbps）");
            }
            request.config.video.encoder.bitrateKbps = static_cast<std::uint32_t>(kbps);
            // 指定码率时 CRF 失效：两个都填会让"到底按哪个走"取决于编码器实现。
            request.config.video.encoder.quality = 0;
            continue;
        }

        if (token == "--audio") {
            std::string value;
            if (const WpsRecStatus taken = takeValue(value); !taken.ok()) {
                return usageError(taken.message());
            }
            sawAudio = true;
            if (value == "none") {
                request.config.audio.enabled = false;
            } else if (value == "mic") {
                request.config.audio.enabled = true;
                request.config.audio.loopback = false;
            } else if (value == "system") {
                request.config.audio.enabled = true;
                request.config.audio.loopback = true;
            } else if (value == "mix") {
                // 混音（FR-B3-3）：主路是麦克风（输入设备），第二路是系统回环。
                //
                // 方向固定成"麦克风 + 系统声"而不是让用户再选一次：需求原文就是这两个，
                // 而两路同向（都是麦克风或都是回环）既没意义也会抢同一台设备，
                // config::validate() 也会拒。
                request.config.audio.enabled = true;
                request.config.audio.loopback = false;
                config::WpsRecAudioTrackConfig systemTrack{};
                systemTrack.enabled = true;
                systemTrack.loopback = true;
                // 编码参数与增益留到最后统一同步（见函数末尾）：命令行里
                // `--audio mix` 可能写在 `--bitrate` 前面，此刻复制会拿到默认值。
                request.config.audioMixWith = systemTrack;
            } else {
                return usageError("--audio 取值非法：\"" + value
                                  + "\"（none / mic / system / mix）");
            }
            continue;
        }

        if (token == "--backend") {
            std::string value;
            if (const WpsRecStatus taken = takeValue(value); !taken.ok()) {
                return usageError(taken.message());
            }
            config::WpsRecCaptureBackend backend{};
            if (!config::parseCaptureBackend(value, backend)) {
                return usageError("--backend 取值非法：\"" + value + "\"（auto / gdi / dxgi）");
            }
            request.config.video.captureBackend = backend;
            sawBackend = true;
            continue;
        }

        if (token == "--encoder") {
            std::string value;
            if (const WpsRecStatus taken = takeValue(value); !taken.ok()) {
                return usageError(taken.message());
            }
            port::WpsRecEncoderPreference preference{};
            if (!port::parseEncoderPreference(value, preference)) {
                return usageError("--encoder 取值非法：\"" + value
                                  + "\"（auto / software / hardware）");
            }
            request.config.video.encoder.preference = preference;
            sawEncoder = true;
            continue;
        }

        if (token == "--audio-format") {
            std::string value;
            if (const WpsRecStatus taken = takeValue(value); !taken.ok()) {
                return usageError(taken.message());
            }
            // 只记下来；能不能用由后面的容器适配决定（avi 存不了 aac 等）。
            request.config.audio.codecId = value;
            sawAudioFormat = true;
            continue;
        }

        if (token == "--duration") {
            std::string value;
            if (const WpsRecStatus taken = takeValue(value); !taken.ok()) {
                return usageError(taken.message());
            }
            sawDuration = true;
            long long seconds = 0;
            if (!parseUnsigned(value, seconds) || seconds <= 0 || seconds > 24 * 3600) {
                return usageError("--duration 取值非法：\"" + value + "\"（正整数秒，上限 24 小时）");
            }
            request.duration = std::chrono::seconds{seconds};
            continue;
        }

        if (token.rfind("--", 0) == 0) {
            return usageError("未知参数：" + token);
        }
        return usageError("无法识别的参数：" + token);
    }

    if (!sawCommand) {
        return usageError("缺少子命令（--version / --record / --start / --stop / --status）");
    }

    // 录制参数只对 Record / Start 有意义。其余子命令带了就报错，而不是安静忽略：
    // `--stop --output b.mp4` 这种写法说明调用方以为输出路径能改，实际停的是另一个文件。
    const bool records = request.command == WpsRecCliCommand::Record
                         || request.command == WpsRecCliCommand::Start;
    if (!records) {
        if (sawOutput || sawResolution || sawFps || sawBitrate || sawAudio || sawDuration
            || sawAudioFormat || sawBackend || sawEncoder) {
            return usageError(std::string{"--"} + commandName(request.command)
                              + " 不接受录制参数（--output / --res / --fps / --bitrate / "
                                "--audio / --audio-format / --backend / --encoder / --duration）");
        }
    }

    // `--recover` 的两个专属参数：装到别的子命令上，说明调用方以为它们会生效。
    // 例如 `--record --rename` 看起来像"录制时顺手改名"，实际什么都不会发生。
    if (request.command != WpsRecCliCommand::Recover) {
        if (sawRecoveryPolicy) {
            return usageError("恢复策略（--keep / --rename / --overwrite / --discard）只能与 "
                              "--recover 一起使用");
        }
        if (sawRecoveryDirectory) {
            return usageError("--dir 只能与 --recover 一起使用");
        }
    }

    if (request.command == WpsRecCliCommand::Record && !sawDuration) {
        return usageError("--record 需要 --duration <秒>");
    }
    if (request.command == WpsRecCliCommand::Start && sawDuration) {
        return usageError("--start 不接受 --duration：后台录制由 --stop 结束");
    }
    if (request.worker) {
        // worker 只由 --start 生成：子命令必须是 --start，且必须带管道名。
        // 少了这两条约束，手敲出来的 `--worker` 会变成一个没人能停的录制进程。
        if (request.command != WpsRecCliCommand::Start) {
            return usageError("--worker 只能与 --start 一起使用");
        }
        if (request.pipeName.empty()) {
            return usageError("--worker 需要 --pipe <管道名>");
        }
    }
    // 混音的第二路复用第一路的编码参数与音量。
    //
    // 这不是"漏了第二个音量参数"：需求 §5.7.2 的 `--audio` 只接受一个取值
    // （none/mic/system/mix），**没有**为混音的两路各开一个音量开关。所以 CLI 层面
    // 一份音量、两路共用是符合契约的。
    // 真正需要分别调音量的场景（麦克风比系统声小很多）由配置对象承担：
    // `WpsRecRecordingConfig::audioMixWith->volume` 是独立字段，GUI 或手写配置可以填不同值，
    // 这里只在不被显式指定时沿用第一路的默认值。
    //
    // 必须放在解析结束之后做——`--audio mix` 与 `--bitrate` 的先后顺序不该影响结果。
    if (request.config.isMixedAudio()) {
        request.config.audioMixWith->encoder = request.config.audio.encoder;
        request.config.audioMixWith->volume = request.config.audio.volume;
        request.config.audioMixWith->codecId = request.config.audio.codecId;
    }

    // ── 按容器落定轨道与编码器 ──────────────────────────────────────────────
    // 容器与编码器不是自由组合（见 WpsRecContainerProfile）。这里做三件事：
    //   1. 纯音频容器（wav）自动关掉视频，并记一条提示；视频音频都关时明确报错。
    //   2. 用户指定了容器**存不了**的音频编码 → 换成容器支持的第一个，并把换掉的
    //      写进 appliedNotices，由 CLI 打印。不静默。
    //   3. 视频编码为空 → 用容器支持的第一个；非空但容器不接受 → 明确报错。
    //
    // 为什么音频可以自动换、视频不换：换音频只影响音质（aac→mp3 对这个用途几乎无差别），
    // 用户关心的"能听见"不受影响；换视频编码会改变整个产物的兼容性，用户点名了
    // h264/hevc 通常是有意的，静默换掉等于骗他。视频冲突交给 validate() 报错。
    if (records) {
        const config::WpsRecContainerProfile* profile =
            config::findContainer(request.config.output.container);
        if (profile != nullptr) {
            if (!profile->acceptsVideo && request.config.video.enabled) {
                // wav 是纯音频容器。用户选了 .wav 就是想要音频，自动关视频比报错更贴合
                // 意图——否则他还得再补一个不存在的 --no-video。
                request.config.video.enabled = false;
                request.appliedNotices.push_back("容器 " + request.config.output.container
                                                 + " 只存音频，已自动关闭视频");
            }
            if (!request.config.video.enabled && !request.config.audio.enabled) {
                return usageError("容器 " + request.config.output.container
                                  + " 无视频流，且音频已关闭，这样录不出任何内容");
            }

            if (request.config.audio.enabled) {
                std::string rejected;
                const std::string resolved = config::resolveAudioCodecForContainer(
                    *profile, request.config.audio.codecId, rejected);
                if (resolved.empty()) {
                    return usageError("容器 " + request.config.output.container
                                      + " 不支持任何音频编码，请用 --audio none 关闭音频");
                }
                if (!rejected.empty()) {
                    request.appliedNotices.push_back("容器 " + request.config.output.container
                                                     + " 不支持 " + rejected + " 音频，已自动改用 "
                                                     + resolved);
                }
                request.config.audio.codecId = resolved;
                if (request.config.audioMixWith) {
                    request.config.audioMixWith->codecId = resolved;
                }
            }

            if (request.config.video.enabled) {
                if (request.config.video.codecId.empty()) {
                    request.config.video.codecId =
                        profile->videoCodecs != nullptr && profile->videoCodecs[0] != nullptr
                            ? profile->videoCodecs[0]
                            : std::string{};
                } else if (!config::containerAcceptsVideoCodec(*profile,
                                                               request.config.video.codecId)) {
                    return usageError("容器 " + request.config.output.container
                                      + " 不支持视频编码 " + request.config.video.codecId
                                      + "，请改用该容器支持的编码或换容器");
                }
            }
        }
    }

    if (records) {
        // 用与会话工厂完全相同的校验：两处各写一套的话，"参数能过 CLI、过不了工厂"
        // 会变成一条只在某些取值下出现的失败路径。
        std::string reason;
        if (!config::validate(request.config, &reason)) {
            return usageError(reason);
        }
    }
    return request;
}

} // namespace wpsrec::cli
