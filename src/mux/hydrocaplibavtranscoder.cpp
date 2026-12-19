#include "mux/hydrocaplibavtranscoder.h"

#include "mux/hydrocaplibavutil.h"

// 与其它 mux 实现同一套边界：FFmpeg 是纯 C 头，必须自己包 extern "C"；
// 第三方头的警告一律关掉，/W4 是给我们自己的代码用的。
#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cmath>
#include <set>
#include <chrono>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace hydrocap::mux {
namespace {

using detail::avErrorText;
using detail::containerFormatName;
using detail::openErrorCode;
using detail::toUtf8Path;
using detail::writeErrorCode;

/**
 * @brief 这条流搬不搬。
 */
bool carriesMedia(const AVStream& stream) noexcept
{
    const AVMediaType type = stream.codecpar->codec_type;
    return type == AVMEDIA_TYPE_VIDEO || type == AVMEDIA_TYPE_AUDIO;
}

/**
 * @brief 把包的时间戳换算成纳秒。
 * @param[in] value  时间戳（可能是 AV_NOPTS_VALUE）。
 * @param[in] inBase 来源时间基。
 * @param[out] outNs 纳秒结果；输入是 AV_NOPTS_VALUE 时置 0。
 * @return 是否拿到了一个有意义的时间戳。
 *
 * @note 为什么必须先判 AV_NOPTS_VALUE——**理由与"溢出"无关**，实测（ffmpeg 8.0）：
 *       `av_rescale_q(AV_NOPTS_VALUE, ...)` 原样返回 INT64_MIN，不溢出。
 *       但它是个**合法可比的极小值**：
 *         * 拿它去 `std::max` 会静默被其他值盖掉，问题不显；
 *         * 拿它去**加减**（例如加上 packet->duration）会得到 INT64_MIN + 正数，
 *           仍然是巨大的负数；一旦后续有人再取绝对值、再参与乘法，就会真正溢出。
 *         * 更要紧的是语义：没有时间戳的包**不该**被当成"位于 INT64_MIN 时刻"参与
 *           任何区间判断或段落终点计算。提前返回 false，调用方各自决定丢弃还是跳过。
 *       文件里三处换算都走这里，避免再出现"某一处记得判、另一处忘了"。
 */
bool packetPtsToNs(std::int64_t value, AVRational inBase, std::int64_t& outNs) noexcept
{
    if (value == AV_NOPTS_VALUE) {
        outNs = 0;
        return false;
    }
    outNs = av_rescale_q(value, inBase, AVRational{1, 1'000'000'000});
    return true;
}

/**
 * @brief 两段的编码参数是否"能直接拼"。
 * @param[in] a 前一段（第一段）的编码参数。
 * @param[in] b 待比较段的编码参数。
 * @return true 表示可以直接按顺序重排 packets。
 *
 * @note 只比 7 个标量（类型/编码 id/宽高/采样率/声道数）是**不够**的，实测这两种情况都
 *       会静默产出错文件而不是报错：
 *         * `extradata`（H.264 的 SPS/PPS、AAC 的 AudioSpecificConfig）不同：第二段的
 *           包按第一段的参数集解码 → 花屏 / 解码器报 "non-existing PPS" / 音轨变静音。
 *           分辨率相同的两段完全可能因为 x264 的 `repeat-headers`、profile/level 不同而
 *           带不同的 SPS。
 *         * `pix_fmt` 不同（NV12 vs YUV420P）：mp4 里没有 per-stream 的 pix_fmt 字段，
 *           拼出来不会立刻报错，播放器按第一个 SPS 的颜色信息解第二段 → 色调错乱。
 *         * 帧率不同：时间戳按各自 time_base 平移，播放速度就变了；再叠上 avg_frame_rate
 *           取第一段的值，索引里写的帧率与实际帧数对不上。
 *       所以这里把这三样也纳入比较，宁可误报（用户改用重编码）也不要静默产出坏文件。
 */
bool sameCodecParameters(const AVCodecParameters& a, const AVCodecParameters& b) noexcept
{
    if (a.codec_type != b.codec_type || a.codec_id != b.codec_id) {
        return false;
    }
    // profile/level 一起比：H.264 的 High@4.1 与 Baseline@3.1 不能共用同一个参数集。
    if (a.profile != b.profile || a.level != b.level) {
        return false;
    }
    if (a.codec_type == AVMEDIA_TYPE_VIDEO) {
        // ffmpeg 8 没有 `pix_fmt` 成员：像素格式与采样格式共用 `format` 这一个字段
        // （见 codec_par.h 的注释：video 时是 AVPixelFormat，audio 时是 AVSampleFormat）。
        if (a.width != b.width || a.height != b.height || a.format != b.format
            || a.sample_aspect_ratio.num != b.sample_aspect_ratio.num
            || a.sample_aspect_ratio.den != b.sample_aspect_ratio.den) {
            return false;
        }
    } else if (a.codec_type == AVMEDIA_TYPE_AUDIO) {
        if (a.sample_rate != b.sample_rate || a.ch_layout.nb_channels != b.ch_layout.nb_channels
            || a.format != b.format) {
            return false;
        }
    }
    // extradata 是"解码器需要但不属于每一包"的带外数据，两段的字节必须完全一致。
    // 长度不同直接不等；长度相同要逐字节比——只比长度会漏掉"同长度不同 SPS"。
    if (a.extradata_size != b.extradata_size) {
        return false;
    }
    if (a.extradata_size > 0 && a.extradata != nullptr && b.extradata != nullptr) {
        if (std::memcmp(a.extradata, b.extradata, static_cast<std::size_t>(a.extradata_size)) != 0) {
            return false;
        }
    }
    return true;
}

/**
 * @brief 两段的帧率是否相同（同时比 avg_frame_rate 与 r_frame_rate）。
 * @return true 表示帧率一致；任一侧没有可信帧率时按"不一致"处理。
 *
 * @note 时间基不同无所谓——平移用的是 rescale，不是直接相加；但**帧率**不同意味着
 *       每秒的帧数不一样，拼起来就是变速。取不到帧率（num/den 为 0）时保守判为不一致：
 *       这种情况下 offset 的累计也会失真（segmentEndNs 靠 pts+duration 推），拼出来
 *       的时长对不上，不如让调用方重编码。
 */
bool sameFrameRate(const AVStream& a, const AVStream& b) noexcept
{
    const auto equal = [](const AVRational& lhs, const AVRational& rhs) {
        if (lhs.num <= 0 || lhs.den <= 0 || rhs.num <= 0 || rhs.den <= 0) {
            return false;
        }
        // 交叉相乘比较，避开 double 的精度问题：30000/1001 与 30/1 不相等，这是对的。
        return static_cast<std::int64_t>(lhs.num) * rhs.den
            == static_cast<std::int64_t>(rhs.num) * lhs.den;
    };
    return equal(a.avg_frame_rate, b.avg_frame_rate) && equal(a.r_frame_rate, b.r_frame_rate);
}

/**
 * @brief 关闭输入上下文，幂等。
 */
void closeInput(AVFormatContext*& context) noexcept
{
    if (context != nullptr) {
        avformat_close_input(&context);
    }
}

/**
 * @brief 关闭输出上下文，幂等。
 */
void closeOutput(AVFormatContext*& context) noexcept
{
    if (context == nullptr) {
        return;
    }
    if (context->pb != nullptr) {
        avio_closep(&context->pb);
    }
    avformat_free_context(context);
    context = nullptr;
}

/**
 * @brief 找第一个视频流的下标。
 * @param[in] context 输入上下文。
 * @return 下标；没有视频流返回 -1。
 */
int firstVideoIndex(const AVFormatContext& context) noexcept
{
    for (unsigned i = 0; i < context.nb_streams; ++i) {
        if (context.streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

/**
 * @brief 判断某个时间点是否落在关键帧上。
 * @param[in]  path     输入文件。
 * @param[in]  at       时间点（纳秒）。
 * @param[out] keyframeNs 命中的关键帧自己的 pts（纳秒）。容差内它可能略早于 at，
 *                        调用方拿它当"实际起点"才能既不丢关键帧、又不破坏相对偏移。
 * @return true 表示存在一个 pts 在 at 附近的（容差内）关键帧。
 * @note FR-B5-6 的判据："剪切点不在关键帧时自动改重编码"。流拷贝只能从关键帧开始，
 *       否则解码器拿不到参考帧，画面会花到下一个 IDR。
 * @note 容差取一帧的时长：容器时间基是毫秒，浮点换算会有舍入。
 */
bool startsOnKeyframe(const std::string& path, std::int64_t atNs,
                      std::int64_t* keyframeNs = nullptr)
{
    AVFormatContext* input = nullptr;
    if (avformat_open_input(&input, path.c_str(), nullptr, nullptr) < 0 || input == nullptr) {
        return false;
    }
    if (avformat_find_stream_info(input, nullptr) < 0) {
        closeInput(input);
        return false;
    }

    const int videoIndex = firstVideoIndex(*input);
    if (videoIndex < 0) {
        // 纯音频文件没有关键帧概念，流拷贝总能从任意位置开始（AAC 每帧都是独立可解的
        // 1024 采样块）。这里返回 true，让它走流拷贝而不是平白重编码一遍。
        closeInput(input);
        return true;
    }

    // av_seek_frame 的 timestamp 必须是**该流时间基**下的值，不是纳秒。
    // 曾经直接把纳秒丢进去：1e9 被当成 1e9 个 tick（1/1e6 秒），seek 到 1000 秒处，
    // 超出文件长度 → av_read_frame 立刻 EOF → 判成"不在关键帧上" → 静默改走重编码。
    // 表现为"裁剪出来的文件没有包"，而 seek 本身没报错。
    const int64_t seekTarget =
        av_rescale_q(atNs, AVRational{1, 1'000'000'000}, input->streams[videoIndex]->time_base);
    const int ret = av_seek_frame(input, videoIndex, seekTarget, AVSEEK_FLAG_BACKWARD);
    if (ret < 0) {
        closeInput(input);
        return false;
    }

    AVPacket* packet = av_packet_alloc();
    if (packet == nullptr) {
        closeInput(input);
        return false;
    }

    bool found = false;
    while (av_read_frame(input, packet) >= 0) {
        if (packet->stream_index == videoIndex) {
            const AVStream* stream = input->streams[videoIndex];
            std::int64_t ptsNs = 0;
            // 没有 pts 的包无法判断是否落在关键帧上：跳过（继续 read_frame）。
            if (!packetPtsToNs(packet->pts, stream->time_base, ptsNs)) {
                av_packet_unref(packet);
                continue;
            }
            // 容差 = 一帧的时长，单位必须是**纳秒**（要跟 ptsNs 比）。
            // 早先这里写 1'000'000（换算出来是微秒），30 fps 时只得到 33333 ns ≈ 33 µs，
            // 容器时间基是毫秒、舍入差 1 ms 就判成"不在关键帧上"，于是每次裁剪都静默
            // 降级成重编码——不报错，但慢一遍、掉一次画质。
            const std::int64_t tolerance = stream->avg_frame_rate.den > 0
                ? av_rescale(stream->avg_frame_rate.den, 1'000'000'000,
                             std::max(1, stream->avg_frame_rate.num))
                : 1'000'000'000;
            if ((packet->flags & AV_PKT_FLAG_KEY) != 0 && ptsNs <= atNs + tolerance
                && ptsNs >= atNs - tolerance) {
                found = true;
                if (keyframeNs != nullptr) {
                    *keyframeNs = ptsNs;
                }
            }
            av_packet_unref(packet);
            break; // 只看定位之后的第一个视频包
        }
        av_packet_unref(packet);
    }

    av_packet_free(&packet);
    closeInput(input);
    return found;
}

/**
 * @brief 报告进度。
 * @param[in] observer 观察者。
 * @param[in] done     已处理到的时间点（纳秒）。
 * @param[in] total    总时长（纳秒），0 表示未知。
 */
void reportProgress(port::IHydrocapProgressObserver& observer, std::int64_t done,
                    std::int64_t total)
{
    if (total <= 0) {
        observer.onProgress(0.0);
        return;
    }
    const double fraction = static_cast<double>(done) / static_cast<double>(total);
    observer.onProgress(std::clamp(fraction, 0.0, 1.0));
}

bool applyClickFocus(AVFrame* frame, media::HydrocapMediaTime time,
                     const std::vector<port::HydrocapClickFocus>& effects)
{
    constexpr auto duration = std::chrono::milliseconds(800);
    const auto match = std::upper_bound(effects.begin(), effects.end(), time,
        [](auto position, const auto& effect) { return position < effect.time; });
    if (match == effects.begin() || time - std::prev(match)->time >= duration) {
        return true;
    }

    const auto& focus = *std::prev(match);
    const auto* format = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
    if (!format || (format->flags & AV_PIX_FMT_FLAG_RGB) || format->comp[0].depth != 8
        || format->comp[0].plane != 0 || format->comp[0].step != 1
        || av_frame_make_writable(frame) < 0) {
        return false;
    }

    const int cx = static_cast<int>(focus.x * (frame->width - 1));
    const int cy = static_cast<int>(focus.y * (frame->height - 1));
    const int radius = std::max(8, std::min(frame->width, frame->height) / 12);
    for (int y = 0; y < frame->height; ++y) {
        auto* row = frame->data[0] + y * frame->linesize[0];
        const auto dy = static_cast<std::int64_t>(y) - cy;
        for (int x = 0; x < frame->width; ++x) {
            const auto dx = static_cast<std::int64_t>(x) - cx;
            const auto distance = dx * dx + dy * dy;
            if (distance > radius * radius) {
                row[x] = static_cast<std::uint8_t>(16 + (std::max(16, int(row[x])) - 16) / 2);
            } else if (distance >= (radius - 2) * (radius - 2)) {
                row[x] = 235;
            }
        }
    }
    return true;
}

} // namespace

HydrocapStatus HydrocapLibavTranscoder::run(const port::HydrocapTranscodeRequest& request,
                                        port::IHydrocapProgressObserver& observer)
{
    if (request.input.empty() || request.output.empty()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                            "transcode needs both an input and an output path"};
    }
    const char* formatName = containerFormatName(request.container);
    if (formatName == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            "unsupported transcode target container: " + request.container};
    }
    if (request.trimEnd.count() > 0 && request.trimEnd < request.trimBegin) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                            "trimEnd must not be earlier than trimBegin"};
    }

    std::error_code fsError;
    if (!std::filesystem::exists(request.input, fsError) || fsError) {
        return HydrocapStatus{HydrocapErrorCode::IoError,
                            "transcode source does not exist: " + request.input.string()};
    }
    // 目标必须为空：覆盖用户已有的成品是最坏的一种失败。
    if (std::filesystem::exists(request.output, fsError) && !fsError) {
        return HydrocapStatus{HydrocapErrorCode::AlreadyExists,
                            "transcode target already exists: " + request.output.string()};
    }

    const std::string sourcePath = toUtf8Path(request.input);
    const std::string targetPath = toUtf8Path(request.output);

    AVFormatContext* input = nullptr;
    AVFormatContext* output = nullptr;
    AVPacket* packet = nullptr;
    bool targetCreated = false;

    // 所有失败走同一条出口：关上下文、删自己建的目标、源一律不动。
    const auto fail = [&](HydrocapErrorCode code, std::string message) {
        if (packet != nullptr) {
            av_packet_free(&packet);
        }
        closeOutput(output);
        closeInput(input);
        if (targetCreated) {
            std::error_code ignored;
            std::filesystem::remove(request.output, ignored);
        }
        return HydrocapStatus{code, std::move(message)};
    };

    int ret = avformat_open_input(&input, sourcePath.c_str(), nullptr, nullptr);
    if (ret < 0) {
        return fail(openErrorCode(ret), "cannot open the transcode source: " + avErrorText(ret));
    }
    ret = avformat_find_stream_info(input, nullptr);
    if (ret < 0) {
        return fail(HydrocapErrorCode::FailedPrecondition,
                    "cannot read the stream info of the transcode source: " + avErrorText(ret));
    }

    bool hasMedia = false;
    for (unsigned i = 0; i < input->nb_streams && !hasMedia; ++i) {
        hasMedia = carriesMedia(*input->streams[i]);
    }
    if (!hasMedia) {
        return fail(HydrocapErrorCode::FailedPrecondition,
                    "the transcode source has no audio or video stream");
    }

    // ── 决定走流拷贝还是重编码 ───────────────────────────────────────────
    // 流拷贝的前提：调用方要求拷贝，且剪切点落在关键帧上（纯音频没有这个约束）。
    // 不满足就重编码，而不是报错——FR-B5-6 明确要求"自动改重编码"。
    //
    // 判定必须放在**建输出上下文之前**：早先放在后面，降级时会白建一遍
    // 输出上下文与所有流再全部丢掉，纯属浪费；这段代码还留下一个空的 if 分支。
    if (!std::is_sorted(request.clickFocus.begin(), request.clickFocus.end(),
                        [](const auto& a, const auto& b) { return a.time < b.time; })
        || std::any_of(request.clickFocus.begin(), request.clickFocus.end(), [](const auto& effect) {
            return effect.time.count() < 0 || !std::isfinite(effect.x) || !std::isfinite(effect.y)
                || effect.x < 0 || effect.x > 1 || effect.y < 0 || effect.y > 1;
        })) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid click focus track"};
    }
    bool copyStreams = request.copyStreams && request.clickFocus.empty();
    // 命中关键帧的**实际**时刻。裁剪点落在容差内时，它可能与 trimBegin 差最多一帧
    // （命中关键帧略早于 trimBegin）。流拷贝的时间轴基准必须用这个实际时刻，
    // 而不是 trimBegin：否则那个略早的关键帧会被起点过滤丢掉，成品从下一个 IDR 开始。
    std::int64_t actualBeginNs = request.trimBegin.count();
    if (copyStreams && request.trimBegin.count() > 0) {
        if (!startsOnKeyframe(sourcePath, request.trimBegin.count(), &actualBeginNs)) {
            copyStreams = false;
        }
    }
    if (!copyStreams) {
        closeInput(input);
        // 重编码路走单独一段代码（要解码每一帧再重新编码，状态比流拷贝多得多）。
        return runReencode(request, observer, sourcePath, targetPath);
    }

    ret = avformat_alloc_output_context2(&output, nullptr, formatName, targetPath.c_str());
    if (ret < 0 || output == nullptr) {
        return fail(HydrocapErrorCode::NotSupported,
                    "cannot create the transcode target context for " + std::string(formatName));
    }

    // 输入流 → 输出流映射。-1 表示这一路不搬。
    std::vector<int> mapping(input->nb_streams, -1);
    for (unsigned i = 0; i < input->nb_streams; ++i) {
        const AVStream* sourceStream = input->streams[i];
        if (!carriesMedia(*sourceStream)) {
            continue;
        }
        AVStream* targetStream = avformat_new_stream(output, nullptr);
        if (targetStream == nullptr) {
            return fail(HydrocapErrorCode::Internal, "cannot allocate an output stream");
        }
        ret = avcodec_parameters_copy(targetStream->codecpar, sourceStream->codecpar);
        if (ret < 0) {
            return fail(HydrocapErrorCode::Internal,
                        "cannot copy the codec parameters: " + avErrorText(ret));
        }
        targetStream->codecpar->codec_tag = 0;
        targetStream->time_base = sourceStream->time_base;
        targetStream->avg_frame_rate = sourceStream->avg_frame_rate;
        mapping[i] = static_cast<int>(targetStream->index);
    }


    if (request.container == "mp4" && av_opt_find(output->priv_data, "movflags", nullptr, 0, 0)
        != nullptr) {
        ret = av_opt_set(output->priv_data, "movflags", "faststart", 0);
        if (ret < 0) {
            return fail(HydrocapErrorCode::InvalidArgument,
                        "cannot enable faststart on the transcode target: " + avErrorText(ret));
        }
    }

    ret = avio_open(&output->pb, targetPath.c_str(), AVIO_FLAG_WRITE);
    if (ret < 0) {
        return fail(openErrorCode(ret), "cannot open the transcode target: " + avErrorText(ret));
    }
    targetCreated = true;

    ret = avformat_write_header(output, nullptr);
    if (ret < 0) {
        return fail(writeErrorCode(ret),
                    "cannot write the transcode target header: " + avErrorText(ret));
    }

    // ── 定位到起点 ───────────────────────────────────────────────────────
    const std::int64_t beginNs = request.trimBegin.count();
    if (beginNs > 0) {
        // 流拷贝要求从关键帧起。用 BACKWARD 定位到"不晚于 beginNs 的最近一个关键帧"。
        const int videoIndex = firstVideoIndex(*input);
        const int seekStream = videoIndex >= 0 ? videoIndex : 0;
        const std::int64_t seekTarget = av_rescale_q(beginNs, AVRational{1, 1'000'000'000},
                                                     input->streams[seekStream]->time_base);
        ret = av_seek_frame(input, seekStream, seekTarget, AVSEEK_FLAG_BACKWARD);
        if (ret < 0) {
            return fail(openErrorCode(ret),
                        "cannot seek the transcode source: " + avErrorText(ret));
        }
    }

    // 目标流的时间基在 write_header 之后才定下来，所以起点换算放在这之后。
    const std::int64_t endNs = request.trimEnd.count();
    const std::int64_t totalNs = endNs > beginNs ? endNs - beginNs : 0;

    packet = av_packet_alloc();
    if (packet == nullptr) {
        return fail(HydrocapErrorCode::Internal, "cannot allocate a packet for transcoding");
    }


    // 每一路是否已经"过了起点过滤"。
    //
    // 这是个**纯布尔**，不是基准。基准是全局的 actualBeginNs（见下）——
    // 两路必须减同一个数，否则音画的相对偏移会被抹掉。
    //
    // 踩过（本人上一轮亲手引入）：曾经把这里做成"每路各记自己的基准"，即每路第一个
    // 通过过滤的包各自定基准、各自减到 0。后果是录制产物必然音画错位：本程序的录制
    // 里视频被整体后移了 videoOriginNs - audioOriginNs（见 hydrocaprecordingsession.cpp
    // 的 kMinVideoOffsetNs 那段，通常几十到几百毫秒），流拷贝时视频基准=0.3s、
    // 音频基准=0，两者都归零 → 视频整体前移 0.3 s，音画错开整整这段。
    // 用布尔 + 全局基准，"每路各管自己是否已过关"的好处还在，偏移也保住了。
    std::vector<bool> streamStarted(mapping.size(), false);
    // 已经越过 trimEnd 的媒体流；全部越界就提前收工。
    std::set<int> endedStreams;
    int mediaStreamCount = 0;
    for (const int index : mapping) {
        if (index >= 0) {
            ++mediaStreamCount;
        }
    }

    std::int64_t reportedNs = -1;
    // 写出去多少个媒体包。收尾时要断言它不为 0：区间整个落在文件之后（或两帧之间）时，
    // 复用器只会写出一个文件头，`av_write_trailer` 照样成功——早先这里直接返回成功，
    // 用户拿到的是一个 535 字节、ffprobe 打不开的"成品"，退出码 0。
    std::int64_t writtenPackets = 0;
    while (true) {
        if (observer.cancelled()) {
            // 取消：删掉半成品。FR-B5-7 要求"中断/失败删除临时文件，原文件不受影响"。
            return fail(HydrocapErrorCode::Cancelled, "transcode cancelled by the caller");
        }

        ret = av_read_frame(input, packet);
        if (ret == AVERROR_EOF) {
            break;
        }
        if (ret < 0) {
            return fail(openErrorCode(ret),
                        "cannot read a packet from the transcode source: " + avErrorText(ret));
        }

        const std::size_t sourceIndex = static_cast<std::size_t>(packet->stream_index);
        const int outputIndex = packet->stream_index >= 0 && sourceIndex < mapping.size()
            ? mapping[sourceIndex]
            : -1;
        if (outputIndex < 0) {
            av_packet_unref(packet);
            continue;
        }

        const AVStream* sourceStream = input->streams[sourceIndex];
        // 没有 pts 的包在这里丢掉。
        //
        // 实话实说：下面 `packetPtsNs < actualBeginNs` 的过滤本来也会挡住它
        // （INT64_MIN 小于任何起点）。显式判断的价值在于**语义明确**——把"这包没有
        // 时间戳"与"这包早于起点"分开，而不是靠一个负无穷大碰巧落进过滤条件里。
        std::int64_t packetPtsNs = 0;
        if (!packetPtsToNs(packet->pts, sourceStream->time_base, packetPtsNs)) {
            av_packet_unref(packet);
            continue;
        }

        // 跳过起点之前的包。起点用**实际**起点 actualBeginNs（命中关键帧的时刻），
        // 不是 request.trimBegin：两者在容差内可能差最多一帧，用 trimBegin 会把那个
        // 略早的关键帧丢掉，成品从下一个 IDR 开始（最多丢一两秒）。
        //
        // 每路是否已过关由自己的 streamStarted 记（音频可能比视频早交出包），
        // 但**减去的基准是同一个 actualBeginNs**——这是音画相对偏移得以保留的前提。
        const std::size_t outIdx = static_cast<std::size_t>(outputIndex);
        if (!streamStarted[outIdx] && packetPtsNs < actualBeginNs) {
            av_packet_unref(packet);
            continue;
        }
        // 越过终点就收工。这里不能 break——另一条流可能还有更早的包在缓冲里。
        // 但要记下"这一路已经越界"，等两路都越界之后整体退出，否则长文件裁短会白读整个尾部。
        if (endNs > 0 && packetPtsNs >= endNs) {
            av_packet_unref(packet);
            endedStreams.insert(static_cast<int>(sourceIndex));
            if (endedStreams.size() >= mediaStreamCount) {
                break; // 所有媒体流都越过终点，不必再读
            }
            continue;
        }
        streamStarted[outIdx] = true;

        // 时间戳整体平移：两路都减**同一个** actualBeginNs，成品从 0 秒开始，
        // 而两路之间的原始偏移原样保留。
        // AV_NOPTS_VALUE（INT64_MIN）必须跳过：对它做有符号减法会溢出。
        const std::int64_t shift =
            av_rescale_q(actualBeginNs, AVRational{1, 1'000'000'000}, sourceStream->time_base);
        if (packet->pts != AV_NOPTS_VALUE) {
            packet->pts -= shift;
        }
        if (packet->dts != AV_NOPTS_VALUE) {
            packet->dts -= shift;
        }

        const AVStream* targetStream = output->streams[static_cast<unsigned>(outputIndex)];
        av_packet_rescale_ts(packet, sourceStream->time_base, targetStream->time_base);
        packet->stream_index = outputIndex;
        packet->pos = -1;

        ret = av_interleaved_write_frame(output, packet);
        if (ret < 0) {
            return fail(writeErrorCode(ret),
                        "cannot write a transcoded packet: " + avErrorText(ret));
        }
        ++writtenPackets;

        // 进度按"已写到的位置"报，最多每 100 ms 报一次：每个包都报会把观察者刷爆。
        // 基准用 actualBeginNs（实际起点）：包是两路交错的，用某一路的时刻算进度
        // 会让两路各自报出一套进度。
        if (packetPtsNs - reportedNs >= 100'000'000LL) {
            reportedNs = packetPtsNs;
            reportProgress(observer, std::max<std::int64_t>(0, packetPtsNs - actualBeginNs),
                           totalNs);
        }
    }

    ret = av_write_trailer(output);
    if (ret < 0) {
        return fail(writeErrorCode(ret),
                    "cannot write the transcode target trailer: " + avErrorText(ret));
    }

    if (writtenPackets == 0) {
        // 没有包可写：多半是区间整体越界（--begin 超过文件时长），或落点之间没有媒体。
        // 必须删掉只写了头的文件并报错——"成功导出一个打不开的空壳"是最坏的一种假成功。
        return fail(HydrocapErrorCode::MuxFailed,
                    "所选区间内没有可导出的帧：起点可能超出文件时长，或区间落在两帧之间");
    }

    reportProgress(observer, totalNs > 0 ? totalNs : 1, totalNs > 0 ? totalNs : 1);
    av_packet_free(&packet);
    closeOutput(output);
    closeInput(input);
    return HydrocapStatus{};
}


HydrocapStatus HydrocapLibavTranscoder::runReencode(const port::HydrocapTranscodeRequest& request,
                                                port::IHydrocapProgressObserver& observer,
                                                const std::string& sourcePath,
                                                const std::string& targetPath)
{
    AVFormatContext* input = nullptr;
    AVFormatContext* output = nullptr;
    AVPacket* inPacket = nullptr;
    AVPacket* outPacket = nullptr;
    AVFrame* frame = nullptr;
    bool targetCreated = false;

    // 每条流一套解码器 + 编码器。用定长数组而不是 map：媒体流最多几十条，
    // 而"按流下标索引"本来就比哈希更直接。
    struct StreamState {
        AVCodecContext* decoder{nullptr};
        AVCodecContext* encoder{nullptr};
        int outIndex{-1};
        bool video{false};
    };
    std::vector<StreamState> states;

    const auto fail = [&](HydrocapErrorCode code, std::string message) {
        for (auto& state : states) {
            avcodec_free_context(&state.decoder);
            avcodec_free_context(&state.encoder);
        }
        av_frame_free(&frame);
        av_packet_free(&inPacket);
        av_packet_free(&outPacket);
        closeOutput(output);
        closeInput(input);
        if (targetCreated) {
            std::error_code ignored;
            std::filesystem::remove(request.output, ignored);
        }
        return HydrocapStatus{code, std::move(message)};
    };

    int ret = avformat_open_input(&input, sourcePath.c_str(), nullptr, nullptr);
    if (ret < 0) {
        return fail(openErrorCode(ret), "cannot open the source for re-encoding: " + avErrorText(ret));
    }
    if (avformat_find_stream_info(input, nullptr) < 0) {
        return fail(HydrocapErrorCode::FailedPrecondition,
                    "cannot read the stream info for re-encoding");
    }

    const char* formatName = containerFormatName(request.container);
    if (avformat_alloc_output_context2(&output, nullptr, formatName, targetPath.c_str()) < 0
        || output == nullptr) {
        return fail(HydrocapErrorCode::NotSupported, "cannot create the re-encode target context");
    }

    states.resize(input->nb_streams);
    for (unsigned i = 0; i < input->nb_streams; ++i) {
        const AVStream* sourceStream = input->streams[i];
        if (!carriesMedia(*sourceStream)) {
            continue;
        }
        StreamState& state = states[i];
        state.video = sourceStream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;

        // 解码器按源流的编码参数开。
        const AVCodec* decoder = avcodec_find_decoder(sourceStream->codecpar->codec_id);
        if (decoder == nullptr) {
            return fail(HydrocapErrorCode::NotSupported,
                        "no decoder for the source stream " + std::to_string(i));
        }
        state.decoder = avcodec_alloc_context3(decoder);
        if (state.decoder == nullptr
            || avcodec_parameters_to_context(state.decoder, sourceStream->codecpar) < 0) {
            return fail(HydrocapErrorCode::NotSupported,
                        "cannot open the decoder for the source stream " + std::to_string(i));
        }
        // **必须显式给解码器上下文设 time_base**：`avcodec_parameters_to_context`
        // 只搬 AVCodecParameters 里有的字段，而 time_base 属于 AVStream、不在 codecpar 里，
        // 不设的话它保持 0/1，之后 av_rescale_q 拿 0/1 换算——结果恒为 0。
        // 踩过：所有帧的时间戳都算成 0，全部被 `frameNs < beginNs` 过滤掉，
        // 产物只有 header、一个包都没有，而 run() 还返回成功。
        state.decoder->time_base = sourceStream->time_base;
        if (avcodec_open2(state.decoder, decoder, nullptr) < 0) {
            return fail(HydrocapErrorCode::NotSupported,
                        "cannot open the decoder for the source stream " + std::to_string(i));
        }

        // 编码器：沿用同一套编码类型；参数留给后端自选（沿用录制时的默认档）。
        const AVCodec* encoder = avcodec_find_encoder(sourceStream->codecpar->codec_id);
        if (encoder == nullptr) {
            // 找不到同名编码器时退到"同名系列里第一个可用"的常见编码器：
            // 例如源是 h264，本机可能只有 h264_mf / h264_nvenc / libx264。
            if (state.video) {
                static const char* const candidates[]{"libx264", "h264_mf", "libopenh264"};
                for (const char* name : candidates) {
                    encoder = avcodec_find_encoder_by_name(name);
                    if (encoder != nullptr) {
                        break;
                    }
                }
            } else {
                static const char* const candidates[]{"aac", "libmp3lame"};
                for (const char* name : candidates) {
                    encoder = avcodec_find_encoder_by_name(name);
                    if (encoder != nullptr) {
                        break;
                    }
                }
            }
        }
        if (encoder == nullptr) {
            return fail(HydrocapErrorCode::NotSupported,
                        "no encoder for the source stream " + std::to_string(i));
        }

        state.encoder = avcodec_alloc_context3(encoder);
        if (state.encoder == nullptr) {
            return fail(HydrocapErrorCode::Internal, "cannot allocate an encoder context");
        }
        if (state.video) {
            // 沿用源的分辨率、帧率与像素格式；时间基取编码器习惯的 1/fps。
            state.encoder->width = sourceStream->codecpar->width;
            state.encoder->height = sourceStream->codecpar->height;
            state.encoder->pix_fmt = state.decoder->pix_fmt != AV_PIX_FMT_NONE
                ? state.decoder->pix_fmt
                : AV_PIX_FMT_YUV420P;
            const AVRational frameRate = sourceStream->avg_frame_rate.num > 0
                ? sourceStream->avg_frame_rate
                : AVRational{30, 1};
            // 编码器时间基必须**足够细**，否则相邻帧会被换算成同一个 tick。
            //
            // 踩过：设成 1/30（帧率倒数）时，第 2、3 帧的 pts 都算出 2，
            // 封装器直接报 "Invalid argument"，整条重编码路失败。
            // 用 MP4 的 1/15360 这种细粒度时间基就不会撞。取"输入流时间基"是稳妥选择：
            // 源里能表达的时间点，这里也一定能表达。
            state.encoder->time_base = sourceStream->time_base;
            state.encoder->framerate = frameRate;
        } else {
            state.encoder->sample_rate = sourceStream->codecpar->sample_rate;
            state.encoder->ch_layout = state.decoder->ch_layout;
            state.encoder->sample_fmt = state.decoder->sample_fmt;
            state.encoder->time_base = AVRational{1, sourceStream->codecpar->sample_rate};
        }
        if ((output->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
            state.encoder->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        }
        if (avcodec_open2(state.encoder, encoder, nullptr) < 0) {
            return fail(HydrocapErrorCode::NotSupported,
                        "cannot open the encoder for the source stream " + std::to_string(i));
        }

        AVStream* targetStream = avformat_new_stream(output, nullptr);
        if (targetStream == nullptr) {
            return fail(HydrocapErrorCode::Internal, "cannot allocate an output stream");
        }
        if (avcodec_parameters_from_context(targetStream->codecpar, state.encoder) < 0) {
            return fail(HydrocapErrorCode::Internal, "cannot describe the re-encoded stream");
        }
        targetStream->time_base = state.encoder->time_base;
        state.outIndex = static_cast<int>(targetStream->index);
    }

    if (avio_open(&output->pb, targetPath.c_str(), AVIO_FLAG_WRITE) < 0) {
        return fail(HydrocapErrorCode::IoError, "cannot open the re-encode target");
    }
    targetCreated = true;
    if (avformat_write_header(output, nullptr) < 0) {
        return fail(HydrocapErrorCode::MuxFailed, "cannot write the re-encode target header");
    }

    inPacket = av_packet_alloc();
    outPacket = av_packet_alloc();
    frame = av_frame_alloc();
    if (inPacket == nullptr || outPacket == nullptr || frame == nullptr) {
        return fail(HydrocapErrorCode::Internal, "cannot allocate packet or frame");
    }

    const std::int64_t beginNs = request.trimBegin.count();
    const std::int64_t endNs = request.trimEnd.count();
    const std::int64_t totalNs = endNs > beginNs ? endNs - beginNs : 0;

    // 重编码可以从任意帧起，所以先 seek 到起点之前最近的关键帧，不必从头解到尾。
    // 早先不 seek，裁掉前面 10 秒也要把整场解码一遍；长文件上这是主要的耗时。
    // 净出点（beginNs）之前的帧随后靠 frameNs < beginNs 丢掉——seek 到关键帧本身
    // 不等于"那一帧就是起点"，只是"从那里开始解是安全的"。
    if (beginNs > 0) {
        const int videoIndex = firstVideoIndex(*input);
        const int seekStream = videoIndex >= 0 ? videoIndex : 0;
        const std::int64_t seekTarget = av_rescale_q(
            beginNs, AVRational{1, 1'000'000'000}, input->streams[seekStream]->time_base);
        // seek 失败不致命：退回"从头解"，只是慢一点。
        (void)av_seek_frame(input, seekStream, seekTarget, AVSEEK_FLAG_BACKWARD);
    }

    // 先把每一路编码出来的包写出去；解码与编码共用这一个 lambda，避免两处各写一遍。
    std::string drainError;
    // 与流拷贝路径同理：0 个包说明区间里根本没解出帧（起点超时长、或窗口短于一帧），
    // 此时复用器只写出文件头，`av_write_trailer` 仍然成功——必须在收尾处拦下来。
    std::int64_t writtenPackets = 0;
    const auto drainEncoder = [&](StreamState& state) -> bool {
        while (true) {
            const int got = avcodec_receive_packet(state.encoder, outPacket);
            if (got == AVERROR(EAGAIN) || got == AVERROR_EOF) {
                return true;
            }
            if (got < 0) {
                drainError = "receive_packet: " + avErrorText(got);
                return false;
            }
            AVStream* targetStream = output->streams[static_cast<unsigned>(state.outIndex)];
            av_packet_rescale_ts(outPacket, state.encoder->time_base, targetStream->time_base);
            outPacket->stream_index = state.outIndex;
            const int written = av_interleaved_write_frame(output, outPacket);
            if (written < 0) {
                drainError = "write_frame: " + avErrorText(written);
            } else {
                ++writtenPackets;
            }
            av_packet_unref(outPacket);
            if (written < 0) {
                return false;
            }
        }
    };

    // 逐包喂解码器；解出来的帧按相对起点的时间戳重新编码。
    std::int64_t reportedNs = -1;
    while (true) {
        if (observer.cancelled()) {
            return fail(HydrocapErrorCode::Cancelled, "transcode cancelled by the caller");
        }
        ret = av_read_frame(input, inPacket);
        if (ret == AVERROR_EOF) {
            break;
        }
        if (ret < 0) {
            return fail(openErrorCode(ret), "cannot read a packet for re-encoding");
        }

        const std::size_t index = static_cast<std::size_t>(inPacket->stream_index);
        if (inPacket->stream_index < 0 || index >= states.size() || states[index].outIndex < 0) {
            av_packet_unref(inPacket);
            continue;
        }
        StreamState& state = states[index];

        if (avcodec_send_packet(state.decoder, inPacket) < 0) {
            av_packet_unref(inPacket);
            continue; // 坏包跳过：裁剪场景下丢一包比整场失败好
        }
        av_packet_unref(inPacket);

        while (avcodec_receive_frame(state.decoder, frame) >= 0) {
            // 帧时间戳（解码器给的是 best_effort_timestamp，没有就用 pts）。
            const std::int64_t frameTs = frame->best_effort_timestamp >= 0
                ? frame->best_effort_timestamp
                : frame->pts;
            const std::int64_t frameNs = frameTs >= 0
                ? av_rescale_q(frameTs, state.decoder->time_base, AVRational{1, 1'000'000'000})
                : 0;

            if (frameNs < beginNs) {
                av_frame_unref(frame);
                continue;
            }
            if (endNs > 0 && frameNs >= endNs) {
                av_frame_unref(frame);
                continue;
            }

            // 平移回 0：裁剪后的成品从 0 秒开始。
            if (state.video && !request.clickFocus.empty()
                && !applyClickFocus(frame, media::HydrocapMediaTime{frameNs}, request.clickFocus)) {
                return fail(HydrocapErrorCode::NotSupported, "unsupported click focus pixel format");
            }
            const std::int64_t relative = frameNs - beginNs;
            frame->pts = av_rescale_q(relative, AVRational{1, 1'000'000'000},
                                      state.encoder->time_base);
            frame->pict_type = AV_PICTURE_TYPE_NONE;

            const int sent = avcodec_send_frame(state.encoder, frame);
            av_frame_unref(frame);
            if (sent < 0) {
                return fail(HydrocapErrorCode::EncodeFailed, "cannot send a frame to the encoder");
            }
            if (!drainEncoder(state)) {
                return fail(HydrocapErrorCode::EncodeFailed,
                            "cannot write a re-encoded packet: " + drainError);
            }

            if (relative - reportedNs >= 100'000'000LL) {
                reportedNs = relative;
                reportProgress(observer, relative, totalNs);
            }
        }
    }

    // 冲刷：先解码器后编码器，末尾几帧才不会丢。
    for (auto& state : states) {
        if (state.decoder == nullptr || state.outIndex < 0) {
            continue;
        }
        avcodec_send_packet(state.decoder, nullptr);
        while (avcodec_receive_frame(state.decoder, frame) >= 0) {
            const std::int64_t frameTs = frame->best_effort_timestamp >= 0
                ? frame->best_effort_timestamp
                : frame->pts;
            const std::int64_t frameNs = frameTs >= 0
                ? av_rescale_q(frameTs, state.decoder->time_base, AVRational{1, 1'000'000'000})
                : 0;
            if (frameNs >= beginNs && (endNs <= 0 || frameNs < endNs)) {
                if (state.video && !request.clickFocus.empty()
                    && !applyClickFocus(frame, media::HydrocapMediaTime{frameNs}, request.clickFocus)) {
                    return fail(HydrocapErrorCode::NotSupported, "unsupported click focus pixel format");
                }
                frame->pts = av_rescale_q(frameNs - beginNs, AVRational{1, 1'000'000'000},
                                          state.encoder->time_base);
                frame->pict_type = AV_PICTURE_TYPE_NONE;
                if (avcodec_send_frame(state.encoder, frame) >= 0) {
                    if (!drainEncoder(state)) {
                        av_frame_unref(frame);
                        return fail(HydrocapErrorCode::EncodeFailed,
                                    "cannot write a re-encoded packet during flush");
                    }
                }
            }
            av_frame_unref(frame);
        }
        avcodec_send_frame(state.encoder, nullptr);
        if (!drainEncoder(state)) {
            return fail(HydrocapErrorCode::EncodeFailed,
                        "cannot flush the re-encoder");
        }
    }

    if (av_write_trailer(output) < 0) {
        return fail(HydrocapErrorCode::MuxFailed, "cannot write the re-encode target trailer");
    }

    if (writtenPackets == 0) {
        return fail(HydrocapErrorCode::MuxFailed,
                    "所选区间内没有可导出的帧：起点可能超出文件时长，或区间落在两帧之间");
    }

    reportProgress(observer, totalNs > 0 ? totalNs : 1, totalNs > 0 ? totalNs : 1);
    for (auto& state : states) {
        avcodec_free_context(&state.decoder);
        avcodec_free_context(&state.encoder);
    }
    av_frame_free(&frame);
    av_packet_free(&inPacket);
    av_packet_free(&outPacket);
    closeOutput(output);
    closeInput(input);
    return HydrocapStatus{};
}

HydrocapResult<std::filesystem::path> HydrocapLibavSegmentJoiner::join(
    const std::vector<std::filesystem::path>& segments, const std::filesystem::path& output,
    port::IHydrocapProgressObserver& observer)
{
    if (segments.empty()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "no segments to join"};
    }
    if (output.empty()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "join needs an output path"};
    }
    std::error_code fsError;
    if (std::filesystem::exists(output, fsError) && !fsError) {
        return HydrocapStatus{HydrocapErrorCode::AlreadyExists,
                            "join target already exists: " + output.string()};
    }

    // 先开第一段：它的编码参数决定整个拼接的流描述，也用来校验后面每段是否一致。
    const std::string firstPath = toUtf8Path(segments.front());
    AVFormatContext* first = nullptr;
    if (avformat_open_input(&first, firstPath.c_str(), nullptr, nullptr) < 0 || first == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::IoError,
                            "cannot open the first segment: " + segments.front().string()};
    }
    if (avformat_find_stream_info(first, nullptr) < 0) {
        avformat_close_input(&first);
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                            "cannot read the stream info of the first segment"};
    }

    // 容器按**输出**扩展名推断，不能按第一段推断。
    //
    // 早先按源段推断、非 .mkv 一律当 mp4：输出给个 .avi 就会得到"mp4 内容配 avi 扩展名"，
    // 双击打不开、播放器按扩展名解错。推断不出来就直接报错，不猜。
    std::string container;
    std::string extension = output.extension().string();
    // 扩展名大小写不敏感：Windows 上 "OUT.MP4" 与 "out.mp4" 是同一类文件。
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (extension == ".mp4" || extension == ".mov") {
        container = "mp4";
    } else if (extension == ".mkv") {
        container = "mkv";
    } else {
        avformat_close_input(&first);
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            "join target extension must be .mp4 / .mov / .mkv, got: "
                                + (extension.empty() ? std::string{"<none>"} : extension)};
    }

    const std::string targetPath = toUtf8Path(output);
    AVFormatContext* out = nullptr;
    AVPacket* packet = nullptr;
    bool targetCreated = false;

    const auto fail = [&](HydrocapErrorCode code, std::string message) {
        if (packet != nullptr) {
            av_packet_free(&packet);
        }
        closeOutput(out);
        avformat_close_input(&first);
        if (targetCreated) {
            std::error_code ignored;
            std::filesystem::remove(output, ignored);
        }
        return HydrocapResult<std::filesystem::path>{
            HydrocapStatus{code, std::move(message)}};
    };

    if (avformat_alloc_output_context2(&out, nullptr, containerFormatName(container),
                                       targetPath.c_str()) < 0
        || out == nullptr) {
        return fail(HydrocapErrorCode::NotSupported, "cannot create the join target context");
    }

    std::vector<int> mapping(first->nb_streams, -1);
    for (unsigned i = 0; i < first->nb_streams; ++i) {
        const AVStream* sourceStream = first->streams[i];
        if (!carriesMedia(*sourceStream)) {
            continue;
        }
        AVStream* targetStream = avformat_new_stream(out, nullptr);
        if (targetStream == nullptr) {
            return fail(HydrocapErrorCode::Internal, "cannot allocate an output stream");
        }
        if (avcodec_parameters_copy(targetStream->codecpar, sourceStream->codecpar) < 0) {
            return fail(HydrocapErrorCode::Internal, "cannot copy the codec parameters");
        }
        targetStream->codecpar->codec_tag = 0;
        targetStream->time_base = sourceStream->time_base;
        targetStream->avg_frame_rate = sourceStream->avg_frame_rate;
        mapping[i] = static_cast<int>(targetStream->index);
    }

    if (avio_open(&out->pb, targetPath.c_str(), AVIO_FLAG_WRITE) < 0) {
        return fail(HydrocapErrorCode::IoError, "cannot open the join target");
    }
    targetCreated = true;
    if (avformat_write_header(out, nullptr) < 0) {
        return fail(HydrocapErrorCode::MuxFailed, "cannot write the join target header");
    }

    packet = av_packet_alloc();
    if (packet == nullptr) {
        return fail(HydrocapErrorCode::Internal, "cannot allocate a packet for joining");
    }

    // 取消检查点：合并动辄要拷几百 MB，调用方（关窗、Ctrl+C）必须能在段与段之间、
    // 以及段内每处理一小批包之后拿到控制权；命中就删掉半成品并返回 cancelled。
    const auto cancelled = [&]() { return observer.cancelled(); };
    const auto cancelNow = [&]() {
        av_packet_free(&packet);
        closeOutput(out);
        avformat_close_input(&first);
        std::error_code ignored;
        std::filesystem::remove(output, ignored);
        return HydrocapResult<std::filesystem::path>{
            HydrocapStatus{HydrocapErrorCode::Cancelled, "join cancelled by the caller"}};
    };
    if (cancelled()) {
        return cancelNow();
    }

    // 累计到当前段为止的时长：每段的包时间戳都要整体后移这么多，否则后一段会从 0 重新开始，
    // 播放器看到 pts 倒退，文件要么只播第一段、要么索引全乱。
    std::int64_t offsetNs = 0;
    std::int64_t writtenPackets = 0;

    for (std::size_t segmentIndex = 0; segmentIndex < segments.size(); ++segmentIndex) {
        if (cancelled()) {
            return cancelNow();
        }
        AVFormatContext* context = nullptr;
        if (segmentIndex == 0) {
            context = first; // 已经打开，复用
        } else {
            const std::string path = toUtf8Path(segments[segmentIndex]);
            if (avformat_open_input(&context, path.c_str(), nullptr, nullptr) < 0
                || context == nullptr) {
                return fail(HydrocapErrorCode::IoError,
                            "cannot open segment: " + segments[segmentIndex].string());
            }
            if (avformat_find_stream_info(context, nullptr) < 0) {
                avformat_close_input(&context);
                return fail(HydrocapErrorCode::FailedPrecondition,
                            "cannot read the stream info of segment "
                                + segments[segmentIndex].string());
            }
            // 参数一致性：编码参数（见 sameCodecParameters）与视频帧率都要相同。
            // 不一致时按接口约定报 InvalidArgument，由调用方改用重编码。
            if (context->nb_streams != first->nb_streams) {
                avformat_close_input(&context);
                return fail(HydrocapErrorCode::InvalidArgument,
                            "segment stream count differs: "
                                + segments[segmentIndex].string());
            }
            for (unsigned i = 0; i < context->nb_streams; ++i) {
                const AVStream* segmentStream = context->streams[i];
                const AVStream* firstStream = first->streams[i];
                if (!sameCodecParameters(*segmentStream->codecpar, *firstStream->codecpar)) {
                    avformat_close_input(&context);
                    return fail(HydrocapErrorCode::InvalidArgument,
                                "segment codec parameters differ at stream "
                                    + std::to_string(i) + ": "
                                    + segments[segmentIndex].string());
                }
                // 帧率只对视频流有意义；音频的 avg_frame_rate 通常为空，拿它去比会把
                // 一切合法音频段都判成不一致。
                if (segmentStream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO
                    && !sameFrameRate(*segmentStream, *firstStream)) {
                    avformat_close_input(&context);
                    return fail(HydrocapErrorCode::InvalidArgument,
                                "segment frame rate differs at stream " + std::to_string(i)
                                    + ": " + segments[segmentIndex].string());
                }
            }
        }

        std::int64_t segmentEndNs = 0;
        while (av_read_frame(context, packet) >= 0) {
            const std::size_t sourceIndex = static_cast<std::size_t>(packet->stream_index);
            const int outputIndex = packet->stream_index >= 0 && sourceIndex < mapping.size()
                ? mapping[sourceIndex]
                : -1;
            if (outputIndex < 0) {
                av_packet_unref(packet);
                continue;
            }
            const AVStream* sourceStream = context->streams[sourceIndex];
            const AVStream* targetStream = out->streams[static_cast<unsigned>(outputIndex)];

            // 先换到目标时间基，再叠加前面各段的时长。
            av_packet_rescale_ts(packet, sourceStream->time_base, targetStream->time_base);
            const std::int64_t offsetTarget = av_rescale_q(offsetNs, AVRational{1, 1'000'000'000},
                                                           targetStream->time_base);
            // AV_NOPTS_VALUE 不能参与加法：INT64_MIN + 正数 会溢出成一个大正数。
            if (packet->pts != AV_NOPTS_VALUE) {
                packet->pts += offsetTarget;
            }
            if (packet->dts != AV_NOPTS_VALUE) {
                packet->dts += offsetTarget;
            }
            packet->stream_index = outputIndex;
            packet->pos = -1;

            // **必须在写之前取**：`av_interleaved_write_frame` 成功时会接管并清空 packet
            // （见 hydrocaplibavremuxer.cpp 同一处的注释），写完再读 pts 拿到的是 0。
            // 踩过：取值写在写之后，segmentEndNs 恒为 0，偏移永远不生效，
            // 第二段的 dts 从 0 重新开始 → 封装器报 "non monotonically increasing dts"。
            // 记的是这一包的**结束**时刻（pts + 本包时长），不是起点。
            // 记成起点的话下一段会从上一段最后一帧的 pts 开始，两段共用同一格 →
            // 封装器报 "non monotonically increasing dts: 1466667 >= 1466667"。
            // 只有拿到可信 pts 才更新段落终点。
            //
            // 没有 pts 的包必须排除在这条计算之外。注意**不是**因为 rescale 会溢出
            // （实测 av_rescale_q 对 INT64_MIN 原样返回），而是因为后面还要加上
            // packet->duration：那是一次真正的有符号加法，把 INT64_MIN 和正数相加
            // 虽然不溢出，却得到一个毫无意义的巨大负值。让它参与 std::max 会静默
            // 盖掉真实值；万一它成了 max 的结果，下一段的 offsetTarget 就整段跑偏。
            std::int64_t ptsNs = 0;
            const bool hasPts = packetPtsToNs(packet->pts, targetStream->time_base, ptsNs);
            const std::int64_t packetNs =
                ptsNs
                + (packet->duration > 0
                       ? av_rescale_q(packet->duration, targetStream->time_base,
                                      AVRational{1, 1'000'000'000})
                       : 0);
            if (hasPts) {
                segmentEndNs = std::max(segmentEndNs, packetNs);
            }

            if (av_interleaved_write_frame(out, packet) < 0) {
                if (segmentIndex != 0) {
                    avformat_close_input(&context);
                }
                return fail(HydrocapErrorCode::MuxFailed, "cannot write a joined packet");
            }
            ++writtenPackets;
            // 每 64 个包让出一次检查机会：观测到的 1080p 录制一包约 1~2 ms，
            // 64 包 ≈ 0.1 s 的响应延迟，既不会让取消感知变迟钝，也不至于每包调一次虚函数。
            if ((writtenPackets & 0x3F) == 0 && cancelled()) {
                if (segmentIndex != 0) {
                    avformat_close_input(&context);
                }
                return cancelNow();
            }
        }

        if (segmentIndex != 0) {
            avformat_close_input(&context);
        }
        // 这一段结束时刻 = 前面累计 + 本段时长；下一段从这里接着排。
        offsetNs = std::max(offsetNs, segmentEndNs);
    }

    if (av_write_trailer(out) < 0) {
        return fail(HydrocapErrorCode::MuxFailed, "cannot write the join target trailer");
    }

    av_packet_free(&packet);
    closeOutput(out);
    avformat_close_input(&first);
    return output;
}

} // namespace hydrocap::mux
