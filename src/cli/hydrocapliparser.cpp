#include "cli/hydrocapliparser.h"
#include "hydrocaputf8path.h"

#include <CLI/CLI.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string_view>
#include <system_error>
#include <utility>

namespace hydrocap::cli {
namespace {

using HydrocapResultOfRequest = HydrocapResult<HydrocapCliRequest>;

/**
 * @brief 构造一条参数错误。
 * @param[in] message 给用户看的说明。
 * @return 带 InvalidArgument 的失败结果（映射到退出码 2）。
 */
HydrocapResultOfRequest usageError(std::string_view message)
{
    return HydrocapStatus{HydrocapErrorCode::InvalidArgument, std::string{message}};
}

/**
 * @brief 严格解析一个非负整数。
 * @param[in]  text  待解析文本。
 * @param[out] value 解析结果。
 * @return true 表示整串都是数字且没有溢出、也没有负号。
 * @note 不用 std::stoi：它接受 "30abc" 这类前缀，还会抛异常。
 * @note 负号在这里统一拒掉。`std::from_chars` 对 signed 类型**接受**前导减号
 *       （`-30` 会解析成功），所以光靠"整串都是数字"这个条件拦不住 `1:-30`：
 *       那样的输入会在 `totalSeconds * 60 + number` 里变成 60 - 30 = 30 秒。
 *       宽、高、帧率、码率、时长、时间码的每一段都不该有负号，所以在这一处拒，
 *       而不是让每个调用方各自记得检查。
 */
bool parseUnsigned(std::string_view text, long long& value)
{
    if (text.empty() || text.front() == '-') {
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
 * @brief 把 `[[HH:]MM:]SS[.mmm]` 解析成纳秒。
 * @param[in]  text  待解析文本。
 * @param[out] value 解析结果。
 * @return true 表示格式合法。
 * @note 三种写法都要认：`90`（纯秒，脚本里最省事）、`1:30`、`0:01:30.500`（跟录制
 *       工具、播放器显示的时间码一致，照着屏幕上的位置抄就行）。纯数字按秒理解而不是
 *       按分钟——`--at 30` 想表达的显然是第 30 秒，不是第 30 分钟。
 */
bool parseTime(std::string_view text, media::HydrocapMediaTime& value)
{
    if (text.empty()) {
        return false;
    }
    // 单个字段的数值上限。int64 纳秒能表达约 292 年，这里再收一档到 100000 小时
    // （≈11 年）：远超任何课堂录制的合理长度，但**必须设**——不设的话
    // `totalSeconds * 60 + number` 会在 `--begin 9999999999999999:0:0` 这类输入上
    // 有符号溢出（C++ 里是 UB，Release 下可能直接把入点算成一个负数，
    // 转码器再拿它去 seek，行为完全不可预期）。
    // 有了这个上界，下面每一步乘 60、乘 1e9 都落在 int64 里，不会溢出。
    constexpr std::int64_t kMaxField = 100'000LL * 3600LL;
    // 负号由 parseUnsigned 统一拒（它自己会接受 std::from_chars 的前导减号），
    // 这里不再重复判断：`-5` 会让 whole 变成 "-5" 而被拒，`1:-30` 会让第二段被拒。

    // 小数秒单独切出来：时、分、秒三段只允许整数，省掉"哪一段带小数点"的分支。
    std::string_view whole = text;
    std::int64_t milliseconds = 0;
    if (const std::size_t dot = text.find('.'); dot != std::string_view::npos) {
        const std::string_view fraction = text.substr(dot + 1);
        whole = text.substr(0, dot);
        // 只到毫秒：精度再高也没有意义，帧间隔本来就在 16 ms 以上。
        if (fraction.empty() || fraction.size() > 3) {
            return false;
        }
        long long digits = 0;
        if (!parseUnsigned(fraction, digits)) {
            return false;
        }
        // `.5` 是 500 ms、`.05` 是 50 ms：按位数补零，不能直接把数字当毫秒。
        for (std::size_t index = fraction.size(); index < 3; ++index) {
            digits *= 10;
        }
        milliseconds = digits;
    }

    std::int64_t totalSeconds = 0;
    int parts = 0;
    std::size_t start = 0;
    // `.5` 这种写法前半段是空的，等价于 0 秒——上面已经确认过确实带了小数部分，
    // 所以这里放行空串是安全的，不会让 `--begin ""` 混进来。
    if (whole.empty()) {
        value = media::HydrocapMediaTime{milliseconds * 1'000'000};
        return true;
    }
    while (true) {
        const std::size_t colon = whole.find(':', start);
        const std::string_view part =
            colon == std::string_view::npos ? whole.substr(start) : whole.substr(start, colon - start);
        long long number = 0;
        if (!parseUnsigned(part, number) || number > kMaxField || (parts > 0 && number >= 60)) {
            return false;
        }
        // 乘之前先把上一次的结果也夹一遍：`1:1:1:...` 到第四段已经被 parts > 3 拒了，
        // 但累计值本身仍可能超过上界（`99:59:59` 合法，`99999:59:59` 不该放行）。
        if (totalSeconds > kMaxField) {
            return false;
        }
        totalSeconds = totalSeconds * 60 + number;
        if (totalSeconds > kMaxField) {
            return false;
        }
        ++parts;
        // HH:MM:SS 是上限；再多一段一定是把时间格式记错了。
        if (parts > 3) {
            return false;
        }
        if (colon == std::string_view::npos) {
            break;
        }
        start = colon + 1;
    }

    value = media::HydrocapMediaTime{totalSeconds * 1'000'000'000 + milliseconds * 1'000'000};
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
HydrocapStatus applyOutputPath(const std::filesystem::path& path, config::HydrocapOutputConfig& config)
{
    const std::string container = containerFromExtension(utf8FromPath(path.extension()));
    if (container.empty()) {
        // 支持哪些格式只能有一个出处（容器表），不在报错文案里写死一份清单。
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            "不支持的容器扩展名：\"" + utf8FromPath(path.extension()) + "\"（支持 "
                                + config::availableContainerList() + "，请使用对应的扩展名）"};
    }
    if (path.stem().empty()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                            "--output 缺少文件名：" + utf8FromPath(path)};
    }

    // 只给文件名时落到当前目录：脚本传相对路径是常态，凭空换到别的目录会让它找不到文件。
    config.directory = path.has_parent_path() ? path.parent_path() : std::filesystem::path{"."};
    // 文件名直接当模板用：模板展开只认 {date}/{time}/{datetime}，普通名字原样保留。
    config.nameTemplate = utf8FromPath(path.stem());
    config.container = container;
    return {};
}

bool parseRegion(std::string_view text, config::HydrocapVideoTrackConfig& video)
{
    for (auto* field : {&video.regionX, &video.regionY, &video.regionWidth, &video.regionHeight}) {
        const auto end = text.data() + text.size();
        const auto [ptr, error] = std::from_chars(text.data(), end, *field);
        if (error != std::errc{}) return false;
        if (field == &video.regionHeight) {
            if (ptr != end) return false;
        } else {
            if (ptr == end || *ptr != ',') return false;
            text.remove_prefix(static_cast<std::size_t>(ptr - text.data()) + 1);
        }
    }
    const auto valid = [](std::int32_t origin, std::int32_t size) {
        return size > 0 && size <= 16384 && size % 2 == 0 && origin <= INT32_MAX - size;
    };
    video.regionEnabled = valid(video.regionX, video.regionWidth) && valid(video.regionY, video.regionHeight);
    return video.regionEnabled;
}

using Command = HydrocapCliCommand;

// CLI11 负责命令结构、类型、必填项、互斥关系及帮助；解析后才做媒体配置转换。
struct HydrocapCliOptions {
    std::string logFile, logLevel;
    std::string topic, output, directory{"."}, duration, region, monitor;
    std::string resolution{"1920x1080"}, backend{"auto"}, encoder{"auto"};
    std::string audio{"none"}, micDevice, systemDevice;
    int fps{30}, bitrate{0};
    bool hideCursor{false};
    std::vector<std::string> inputs, cuts;
    std::string begin{"0"}, end{"0"};
};

// CLI11 允许选项值以 '-' 开头。路径等缺值时不能把下一项开关当作路径。
std::string checkValue(const std::string& value)
{
    if (value.empty() || value.starts_with("--")
        || (value.size() == 2 && value.front() == '-' && std::isalpha(static_cast<unsigned char>(value[1])))) {
        return "缺少取值；以短横线开头的文件名请加 ./ 前缀";
    }
    return {};
}

void addRecordingOptions(CLI::App& app, HydrocapCliOptions& options, HydrocapCliRequest& request)
{
    auto& video = request.config.video;
    app.add_option("-o,--output", options.output, "输出路径，默认按日期时间生成 MP4；支持 "
                   + config::availableContainerList())->type_name("文件")->check(checkValue);
    auto* monitor = app.add_option("--monitor", options.monitor, "显示器 ID，默认主屏；用 devices 查看")
                        ->type_name("ID")->check(checkValue);
    app.add_option("--region", options.region, "虚拟桌面坐标，宽高为 2–16384 的偶数")
        ->type_name("X,Y,W,H")->check(checkValue)->excludes(monitor);
    app.add_option("--res", options.resolution, "输出尺寸，native 保留采集尺寸")
        ->type_name("宽x高")->capture_default_str();
    app.add_option("--fps", options.fps, "每秒帧数，范围 1–120")->check(CLI::Range(1, 120).description(""))->capture_default_str();
    app.add_option("--bitrate", options.bitrate, "视频码率 500–50000 kbps，省略时按画质编码")
        ->check(CLI::Range(500, 50000).description(""));
    app.add_option("--backend", options.backend, "采集后端：auto / wgc / dxgi / gdi")
        ->capture_default_str()->check(checkValue);
    app.add_option("--encoder", options.encoder, "编码模式：auto / hardware / software")
        ->capture_default_str()->check(checkValue);
    app.add_option("--video-format", video.codecId, "视频编码：h264 / hevc，须与容器兼容")->check(checkValue);
    app.add_flag("--hide-cursor", options.hideCursor, "隐藏鼠标指针");
    app.add_flag("--highlight-clicks", video.clickHighlight, "高亮鼠标点击");
    app.add_option("--audio", options.audio, "来源：none 关闭 / mic 麦克风 / system 系统声音 / mix 混音")
        ->check(CLI::IsMember({"none", "mic", "system", "mix"}).description(""))->capture_default_str();
    app.add_option("--mic-device", options.micDevice, "mic 或 mix 的麦克风，ID 见 devices")
        ->type_name("ID")->check(checkValue);
    app.add_option("--system-device", options.systemDevice, "system 或 mix 的回放设备，ID 见 devices")
        ->type_name("ID")->check(checkValue);
    app.add_option("--audio-format", request.config.audio.codecId,
                   "音频编码：aac / mp3 / opus / pcm_s16le，不兼容时提示并调整")->check(checkValue);
}

using Commands = std::map<CLI::App*, Command>;

class HydrocapHelpFormatter final : public CLI::Formatter {
public:
    std::string make_description(const CLI::App* app) const override
    {
        return app->get_description();
    }

    std::string make_expanded(const CLI::App* sub, CLI::AppFormatMode mode) const override
    {
        // 互斥选项组不是子命令，只显示组内选项，不重复输出命令标题和帮助开关。
        if (sub->get_name().empty()) return make_groups(sub, mode);
        return CLI::Formatter::make_expanded(sub, mode);
    }

    std::string make_positionals(const CLI::App* app) const override
    {
        const auto positional = app->get_options([](const CLI::Option* option) {
            return option->get_positional() && !option->nonpositional();
        });
        return positional.empty() ? std::string{} : make_group("位置参数", true, positional);
    }
};

Commands registerCommands(CLI::App& app, HydrocapCliOptions& options, HydrocapCliRequest& request)
{
    app.require_subcommand(1);
    app.option_defaults()->disable_flag_override()->group("选项");
    app.set_help_flag("-h,--help", "显示当前命令的帮助");
    app.set_help_all_flag("--help-all", "展开所有子命令的帮助");
    auto formatter = std::make_shared<HydrocapHelpFormatter>();
    app.formatter(formatter);
    formatter->label("OPTIONS", "选项");
    formatter->label("SUBCOMMAND", "命令");
    formatter->label("REQUIRED", "必填");
    formatter->label("TEXT", "值");
    formatter->label("INT", "整数");
    formatter->label("Excludes", "互斥");
    formatter->column_width(36);
    formatter->right_column_width(100);
    formatter->footer_paragraph_width(140);

    // 诊断开关也在根命令上注册一份：CLI11 不会把子命令的选项提前匹配，
    // 只在子命令上注册时 `--verbose status`、`-v devices` 这类前置写法会报未知参数。
    // 根与子命令绑定同一组 request 字段，并通过 excludes 覆盖跨层级的互相冲突。
    constexpr const char* kQuietHelp = "只显示命令结果和必要错误，不影响文件日志";
    constexpr const char* kVerboseHelp = "详细诊断：等同 --log-level debug；录制显示统计，剪辑显示进度";
    auto* rootQuiet = app.add_flag("-q,--quiet", request.quiet, kQuietHelp)->group("诊断");
    auto* rootVerbose = app.add_flag("-v,--verbose", request.verbose, kVerboseHelp)->group("诊断");
    rootVerbose->excludes(rootQuiet);

    Commands commands;
    const auto add = [&](Command command, const char* group, const char* description) {
        auto* sub = app.add_subcommand(commandName(command), description)->group(group);
        if (command != Command::Help) sub->alias(std::string{"--"} + commandName(command));
        sub->set_help_flag("-h,--help", "显示当前命令的帮助");
        sub->set_help_all_flag();
        if (command != Command::Help && command != Command::Version) {
            auto* quiet = sub->add_flag("-q,--quiet", request.quiet, kQuietHelp)->group("诊断");
            auto* verbose = sub->add_flag("-v,--verbose", request.verbose, kVerboseHelp)->group("诊断");
            verbose->excludes(quiet);
            // 根层与子命令层各有一份开关：任意一侧的 -v 都不能与另一侧的 --quiet 同时出现。
            verbose->excludes(rootQuiet);
            quiet->excludes(rootVerbose);
            sub->add_option("--log-level", options.logLevel, "最低日志级别，默认 warn；文件默认 info，-v 默认 debug")
                ->check(CLI::IsMember({"trace", "debug", "info", "warn", "error"}))->group("诊断");
            sub->add_option("--log-file", options.logFile, command == Command::Start
                            ? "后台录制进程的日志路径（默认写入应用日志目录）" : "同时写入日志文件")
                ->type_name("文件")->check(checkValue)->group("诊断");
        }
        commands.emplace(sub, command);
        return sub;
    };
    auto* help = add(Command::Help, "查询", "查看命令总览或指定子命令的完整帮助");
    help->add_option("command", options.topic, "要查询的子命令，例如 record、split 或 help");
    help->footer("示例：hydrocap_cli help join\n全部命令：hydrocap_cli --help-all");
    add(Command::Version, "查询", "显示版本号和构建时间")->alias("-V");
    add(Command::Devices, "查询", "列出显示器、麦克风和回放设备，* 表示默认设备")
        ->add_flag("--json", request.json, "输出设备信息 JSON 数组");

    auto* record = add(Command::Record, "录制", "前台录制；省略时长时按 Ctrl+C 停止并保存");
    record->add_option("-d,--duration", options.duration, "整秒、分:秒或时:分:秒，最多 24 小时；旧式 --record 必填")
        ->type_name("时长")->check(checkValue);
    addRecordingOptions(*record, options, request);
    record->footer("示例：hydrocap_cli record -d 1:30 --region 0,0,1280,720 --res native -o demo.mp4");
    auto* start = add(Command::Start, "录制", "开始后台录制，用 status 查询状态，用 stop 停止并保存");
    addRecordingOptions(*start, options, request);
    start->footer("示例：hydrocap_cli start --audio system -o bg.mp4");
    auto* worker = start->add_flag("--worker", request.worker)->group("");
    auto* pipe = start->add_option("--pipe", request.pipeName)->group("")->check(checkValue);
    worker->needs(pipe);
    pipe->needs(worker);
    add(Command::Status, "录制", "输出单行状态 JSON；未录制时状态为 idle");
    add(Command::Stop, "录制", "停止后台录制并输出成品路径；前台录制请按 Ctrl+C");
    auto* recover = add(Command::Recover, "录制", "恢复异常退出留下的 .part 文件，输出 JSON 报告");
    recover->add_option("--dir", options.directory, "扫描目录，默认当前目录")->type_name("目录")->check(checkValue);
    auto* policy = recover->add_option_group("成品冲突策略（最多选一项）")->require_option(0, 1);
    policy->set_help_flag();
    const auto strategy = [&](const char* flag, HydrocapRecoveryPolicy value, const char* description) {
        policy->add_flag_callback(flag, [&request, value] { request.recoveryPolicy = value; }, description)
            ->group(policy->get_group());
    };
    strategy("--keep", HydrocapRecoveryPolicy::Keep, "保留并报告（默认）");
    strategy("--rename", HydrocapRecoveryPolicy::Rename, "改名恢复");
    strategy("--overwrite", HydrocapRecoveryPolicy::Overwrite, "备份已有成品后覆盖");
    strategy("--discard", HydrocapRecoveryPolicy::Discard, "删除冲突的 .part 文件");

    auto* trim = add(Command::Trim, "剪辑", "保留指定时间段，默认从开头到结尾");
    auto* split = add(Command::Split, "剪辑", "按时间点拆分并逐行输出文件路径");
    auto* join = add(Command::Join, "剪辑", "按输入顺序合并，要求各段流参数一致");
    for (auto* edit : {trim, split, join}) {
        auto* inputs = edit->add_option("input,-i,--input", options.inputs,
            edit == join ? "至少两个输入文件，可直接按顺序列出" : "输入文件，可直接写文件名")
                           ->type_name("文件")->required()->check(checkValue);
        if (edit == join) inputs->expected(2, -1);
        else inputs->expected(1)->allow_extra_args(false);
        if (edit != split) {
            edit->add_option("-o,--output", options.output, edit == join ? "输出文件（MP4 / MOV / MKV）" : "输出文件")
                ->type_name("文件")->required()->check(checkValue);
        }
    }
    trim->add_option("--begin", options.begin, "起点，默认 0")->type_name("时间");
    trim->add_option("--end", options.end, "终点，默认到结尾")->type_name("时间");
    trim->footer("示例：hydrocap_cli trim a.mp4 --begin 1:30 --end 2:00 -o b.mp4\n时间可写成 90、1:30 或 0:01:30.500。");
    split->add_option("--at", options.cuts, "切分点，可重复，支持秒数或时:分:秒.毫秒")
        ->type_name("时间")->required()->expected(1)->allow_extra_args(false)->take_all();
    split->add_option("--out-dir", options.directory, "输出目录")->type_name("目录")->required()->check(checkValue);
    split->footer("示例：hydrocap_cli split a.mp4 --at 30 --at 60 --out-dir parts");
    join->footer("示例：hydrocap_cli join a.mp4 b.mp4 -o merged.mp4");
    // help --record 等旧式拼法也从同一份别名定义生成，不再维护第二份命令表。
    help->require_option(0, 1);
    for (const auto& [sub, command] : commands) {
        for (const auto& alias : sub->get_aliases()) {
            help->add_flag_callback(alias, [&options, command] { options.topic = commandName(command); })->group("");
        }
    }
    app.footer("示例：hydrocap_cli record -d 30 -o demo.mp4 --audio mix\n"
               "帮助：hydrocap_cli help trim  或  hydrocap_cli trim -h\n"
               "退出码：0 成功，1 内部错误，2 参数错误，3 设备不可用，4 输出失败，5 状态冲突，130 中断。");
    return commands;
}

HydrocapResultOfRequest makeEditRequest(HydrocapCliRequest request, const HydrocapCliOptions& options)
{
    for (const auto& input : options.inputs) request.inputs.push_back(pathFromUtf8(input));
    if (request.command == Command::Split) {
        request.splitDirectory = pathFromUtf8(options.directory);
        for (const auto& cut : options.cuts) {
            media::HydrocapMediaTime time{};
            if (!parseTime(cut, time) || time.count() <= 0) return usageError("--at 需要正时间点：" + cut);
            request.splitPoints.push_back(time);
        }
        auto& points = request.splitPoints;
        std::sort(points.begin(), points.end());
        if (std::adjacent_find(points.begin(), points.end()) != points.end()) return usageError("--at 时间点不能重复");
        return request;
    }
    request.editOutput = pathFromUtf8(options.output);
    request.editContainer = containerFromExtension(utf8FromPath(request.editOutput.extension()));
    if (request.editContainer.empty()) return usageError("不支持的输出格式，支持 " + config::availableContainerList());
    if (request.command == Command::Trim) {
        if (!parseTime(options.begin, request.trimBegin)) return usageError("--begin 时间无效：" + options.begin);
        if (!parseTime(options.end, request.trimEnd)) return usageError("--end 时间无效：" + options.end);
        if (request.trimEnd.count() > 0 && request.trimEnd <= request.trimBegin) return usageError("--end 必须晚于 --begin");
    } else if (request.editContainer != "mp4" && request.editContainer != "mov" && request.editContainer != "mkv") {
        return usageError("join 的输出扩展名必须是 .mp4 / .mov / .mkv");
    }
    return request;
}

HydrocapResultOfRequest makeRecordingRequest(HydrocapCliRequest request, const HydrocapCliOptions& options)
{
    auto& video = request.config.video;
    auto& audio = request.config.audio;
    auto& output = request.config.output;
    output.directory = ".";
    output.nameTemplate = "hydrocap_{date}_{time}";
    if (!options.output.empty()) {
        auto status = applyOutputPath(pathFromUtf8(options.output), output);
        if (!status.ok()) return status;
    }
    if (!options.duration.empty()) {
        media::HydrocapMediaTime time{};
        if (!parseTime(options.duration, time) || time.count() <= 0 || time > std::chrono::hours{24}
            || (time % std::chrono::seconds{1}).count() != 0) {
            return usageError("--duration 需要正整数秒或时:分:秒，上限 24 小时");
        }
        request.duration = std::chrono::duration_cast<std::chrono::seconds>(time);
    }
    if (!options.region.empty() && !parseRegion(options.region, video)) {
        return usageError("--region 需要 X,Y,宽,高，宽高为 2–16384 的偶数");
    }
    if (!options.monitor.empty()) {
        long long index = 0;
        if (!options.monitor.starts_with("monitor:") || !parseUnsigned(std::string_view{options.monitor}.substr(8), index)
            || index > INT32_MAX) return usageError("--monitor 需要 devices 列出的 ID，如 monitor:0");
        video.deviceId = "monitor:" + std::to_string(index);
    }
    video.drawCursor = !options.hideCursor;
    if (options.resolution == "native") {
        video.format.width = video.format.height = 0;
    } else if (!parseSize(options.resolution, video.format.width, video.format.height)) {
        return usageError("--res 需要 native 或形如 1280x720 的偶数尺寸");
    }
    video.format.frameRate = media::HydrocapRational{options.fps, 1};
    video.encoder.quality = options.bitrate ? 0 : 23;
    if (options.bitrate) video.encoder.bitrateKbps = static_cast<std::uint32_t>(options.bitrate);
    video.encoder.preset = "veryfast";
    video.encoder.zeroLatency = true;
    if (!config::parseCaptureBackend(options.backend, video.captureBackend)) {
        return usageError("--backend 请选择 auto / wgc / dxgi / gdi");
    }
    if (!port::parseEncoderPreference(options.encoder, video.encoder.preference)) {
        return usageError("--encoder 请选择 auto / hardware / software");
    }
    audio.enabled = options.audio != "none";
    audio.loopback = options.audio == "system";
    if (!audio.enabled && !audio.codecId.empty()) return usageError("--audio-format 需要启用音频");
    if (!options.micDevice.empty() && (!audio.enabled || audio.loopback)) {
        return usageError("--mic-device 需要 --audio mic 或 mix");
    }
    if (!options.systemDevice.empty() && !audio.loopback && options.audio != "mix") {
        return usageError("--system-device 需要 --audio system 或 mix");
    }
    audio.deviceId = audio.loopback ? options.systemDevice : options.micDevice;
    if (options.audio == "mix") {
        request.config.audioMixWith = audio;
        request.config.audioMixWith->loopback = true;
        request.config.audioMixWith->deviceId = options.systemDevice;
    }

    const config::HydrocapContainerProfile* profile =
        config::findContainer(request.config.output.container);
    if (profile != nullptr) {
        if (!profile->acceptsVideo && request.config.video.enabled) {
            if (!request.config.video.codecId.empty()) return usageError("纯音频容器不接受 --video-format");
            // wav 是纯音频容器。用户选了 .wav 就是想要音频，自动关视频比报错更贴合
            // 意图——否则他还得再补一个不存在的 --no-video。
            request.config.video.enabled = false;
            request.appliedNotices.push_back("容器 " + request.config.output.container
                                             + " 只存音频，已自动关闭视频");
        }
        if (!request.config.video.enabled && !request.config.audio.enabled) {
            return usageError("容器 " + request.config.output.container
                              + " 无视频流，且音频已关闭，此配置不会产生任何内容");
        }

        if (request.config.audio.enabled) {
            std::string rejected;
            const std::string resolved = config::resolveAudioCodecForContainer(
                *profile, request.config.audio.codecId, rejected);
            if (resolved.empty()) {
                return usageError("容器 " + request.config.output.container
                                  + " 不支持任何音频编码，请使用 --audio none 关闭音频");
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
                                  + "，请改用该容器支持的编码或更换容器");
            }
        }
    }

    std::string reason;
    if (!config::validate(request.config, &reason)) return usageError(reason);
    return request;
}

} // namespace

HydrocapResult<HydrocapCliRequest> parseArguments(const std::vector<std::string>& args)
{
    if (args.size() < 2) return usageError("缺少子命令");
    HydrocapCliRequest request;
    HydrocapCliOptions options;
    CLI::App app{"Hydrocap 屏幕录制与剪辑", "hydrocap_cli"};
    const auto commands = registerCommands(app, options, request);
    const auto showHelp = [&](CLI::App* target, CLI::AppFormatMode mode = CLI::AppFormatMode::Normal) {
        request.showHelp = true;
        request.command = target == &app ? Command::Help : commands.at(target);
        const auto name = target == &app ? app.get_name() : app.get_name() + " " + target->get_name();
        request.helpText = target->get_formatter()->make_help(target, name, mode);
        return request;
    };
    try {
        // CLI11 的 vector 重载从尾部取参数，不含程序名。
        app.parse(std::vector<std::string>(args.rbegin(), args.rend() - 1));
    } catch (const CLI::CallForAllHelp&) {
        return showHelp(&app, CLI::AppFormatMode::All);
    } catch (const CLI::CallForHelp&) {
        const auto selected = app.get_subcommands();
        return showHelp(selected.empty() ? &app : selected.front());
    } catch (const CLI::ParseError& error) {
        return usageError(error.what());
    }
    request.command = commands.at(app.get_subcommands().front());
    // help / version 不参与统一诊断组，也不产生诊断输出；根层前置的开关同样不接受，
    // 避免“参数被收下但没有效果”。
    if ((request.command == Command::Help || request.command == Command::Version)
        && (request.verbose || request.quiet)) {
        return usageError("help 和 version 不接受 -v/--verbose 或 -q/--quiet");
    }
    if (request.command == Command::Help) {
        if (options.topic.empty()) return showHelp(&app);
        auto* target = app.get_subcommand_no_throw(options.topic);
        if (!target) return usageError("未知帮助主题：" + options.topic);
        return showHelp(target);
    }
    using Level = port::HydrocapLogLevel;
    if (!options.logFile.empty()) {
        request.logFile = pathFromUtf8(options.logFile);
        // 在日志后端打开文件之前阻止把日志追加到输入素材、已有成品或可恢复的临时文件。
        auto ext = utf8FromPath(request.logFile.extension());
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (request.logFile.filename().empty() || !containerFromExtension(ext).empty() || ext == ".part") {
            return usageError("--log-file 请指定日志文件，不要使用录制格式或 .part 扩展名");
        }
        for (const auto& input : options.inputs) {
            std::error_code error;
            if (std::filesystem::equivalent(request.logFile, pathFromUtf8(input), error)) {
                return usageError("--log-file 不能指向输入素材");
            }
        }
    }
    if (options.logLevel.empty()) {
        if (request.verbose) request.logLevel = Level::Debug;
        else if (request.worker || !request.logFile.empty()) request.logLevel = Level::Info;
    } else {
        for (auto level : {Level::Trace, Level::Debug, Level::Info, Level::Warn, Level::Error}) {
            if (options.logLevel == port::toString(level)) request.logLevel = level;
        }
    }
    if (!options.logLevel.empty() || request.verbose) request.consoleLevel = request.logLevel;
    if (isEditCommand(request.command)) return makeEditRequest(std::move(request), options);
    if (request.command == Command::Recover) request.recoveryDirectory = pathFromUtf8(options.directory);
    if (request.command == Command::Record || request.command == Command::Start) {
        // CLI11 将别名与主命令视为同一命令；仅旧脚本要求必须指定时长。
        if (args[1] == "--record" && options.duration.empty()) return usageError("--record 需要 --duration <秒>");
        return makeRecordingRequest(std::move(request), options);
    }
    return request;
}

} // namespace hydrocap::cli
