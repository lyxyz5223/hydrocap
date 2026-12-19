#include "mux/hydrocaplibavremuxer.h"

#include "mux/hydrocaplibavutil.h"

// 与 hydrocaplibavmuxer.cpp 同样的理由：FFmpeg 是纯 C 头，必须自己包 extern "C"；
// 第三方头的警告一律关掉，/W4 是给我们自己的代码用的。
#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/opt.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <cstring>
#include <string>
#include <system_error>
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
 * @param[in] stream 输入流。
 * @return true 表示视频或音频。
 * @note 字幕、数据、附件一律不搬。本工程的产物只有音视频，而 matroska 里可能出现
 *       写入器自己塞的 tag/attachment——原样搬到 mp4 会变成一条打不开的轨。
 */
bool carriesMedia(const AVStream& stream) noexcept
{
    const AVMediaType type = stream.codecpar->codec_type;
    return type == AVMEDIA_TYPE_VIDEO || type == AVMEDIA_TYPE_AUDIO;
}

/**
 * @brief 关闭输入上下文，幂等。
 * @param[in,out] context 输入上下文，关闭后被置空。
 */
void closeInput(AVFormatContext*& context) noexcept
{
    if (context != nullptr) {
        avformat_close_input(&context);
    }
}

/**
 * @brief 把 AVCC 形态的 H.264 extradata 改写成 annexb。
 * @param[in,out] parameters 目标流的编码参数，成功后 extradata 被替换。
 * @return 成功返回空状态。
 *
 * @note 为什么必须单独做：`h264_mp4toannexb` 只处理**包负载**，不动 extradata。
 *       而 AVI 的解码端要靠 extradata 拿 SPS/PPS，它若还是 AVCC 结构
 *       （`[1][profile][compat][level][0xFF][0xE1][len][SPS]...[1][len][PPS]`），
 *       解码器会把它当 annexb 起始码解析，于是报 `Invalid NAL unit size` /
 *       `missing picture`。实测：只加 filter 不转 extradata，文件写得出来、
 *       ffprobe 也能读，但解不出画面。
 *
 * @note 必须在 `avformat_write_header` **之前**做：头部写的就是这一份。
 * @note 转成 annexb 就是给每个 NAL 前面加 `00 00 00 01`，AVCC 的长度前缀丢掉。
 */
HydrocapStatus convertAvccExtradataToAnnexb(AVCodecParameters& parameters)
{
    const std::uint8_t* data = parameters.extradata;
    const int size = parameters.extradata_size;
    // 不是 AVCC 形态（空、或本就是起始码开头）就不用动。
    if (data == nullptr || size < 7 || data[0] != 1) {
        return {};
    }

    std::vector<std::uint8_t> out;
    out.reserve(static_cast<std::size_t>(size) + 32);

    const auto appendStartCode = [&out]() {
        out.push_back(0);
        out.push_back(0);
        out.push_back(0);
        out.push_back(1);
    };

    // SPS 个数在 data[5] 的低 5 位。
    const int spsCount = data[5] & 0x1F;
    std::size_t offset = 6;
    const auto appendNal = [&](std::size_t& cursor) -> bool {
        if (cursor + 2 > static_cast<std::size_t>(size)) {
            return false;
        }
        const int nalSize = (data[cursor] << 8) | data[cursor + 1];
        cursor += 2;
        if (nalSize <= 0
            || cursor + static_cast<std::size_t>(nalSize) > static_cast<std::size_t>(size)) {
            return false;
        }
        appendStartCode();
        out.insert(out.end(), data + cursor, data + cursor + nalSize);
        cursor += static_cast<std::size_t>(nalSize);
        return true;
    };
    for (int i = 0; i < spsCount; ++i) {
        if (!appendNal(offset)) {
            return HydrocapStatus{HydrocapErrorCode::MuxFailed, "truncated AVCC extradata (SPS)"};
        }
    }
    if (offset >= static_cast<std::size_t>(size)) {
        return HydrocapStatus{HydrocapErrorCode::MuxFailed, "truncated AVCC extradata (PPS count)"};
    }
    const int ppsCount = data[offset++];
    for (int i = 0; i < ppsCount; ++i) {
        if (!appendNal(offset)) {
            return HydrocapStatus{HydrocapErrorCode::MuxFailed, "truncated AVCC extradata (PPS)"};
        }
    }
    if (out.empty()) {
        return HydrocapStatus{HydrocapErrorCode::MuxFailed, "AVCC extradata contained no SPS/PPS"};
    }

    // avcodec_parameters_copy 给的 extradata 是 av_malloc 出来的，替换时也要用 av_malloc。
    auto* replacement =
        static_cast<std::uint8_t*>(av_malloc(out.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if (replacement == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::Internal, "cannot allocate annexb extradata"};
    }
    std::memcpy(replacement, out.data(), out.size());
    std::memset(replacement + out.size(), 0, AV_INPUT_BUFFER_PADDING_SIZE);

    av_freep(&parameters.extradata);
    parameters.extradata = replacement;
    parameters.extradata_size = static_cast<int>(out.size());
    return {};
}

/**
 * @brief 关闭输出上下文，幂等。
 * @param[in,out] context 输出上下文，关闭后被置空。
 * @note 输出上下文不能用 avformat_close_input：那个只认输入。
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

} // namespace

HydrocapStatus HydrocapLibavRemuxer::remux(const port::HydrocapRemuxConfig& config)
{
    if (config.source.empty() || config.target.empty()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                            "remux needs both a source and a target path"};
    }
    const char* formatName = containerFormatName(config.container);
    if (formatName == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            "unsupported remux target container: " + config.container};
    }

    std::error_code fsError;
    const bool sourceExists = std::filesystem::exists(config.source, fsError);
    if (fsError) {
        return HydrocapStatus{HydrocapErrorCode::IoError,
                            "cannot access the remux source: " + fsError.message()};
    }
    if (!sourceExists) {
        return HydrocapStatus{HydrocapErrorCode::IoError,
                            "remux source does not exist: " + config.source.string()};
    }

    // 目标必须为空。会话刚 resolve 过路径，正常调用走不到这里；但覆盖别人的成品是
    // 最坏的一种失败——用户的上一段录制直接没了。宁可报 AlreadyExists 让调用方换名字。
    const bool targetExists = std::filesystem::exists(config.target, fsError);
    if (fsError) {
        return HydrocapStatus{HydrocapErrorCode::IoError,
                            "cannot access the remux target: " + fsError.message()};
    }
    if (targetExists) {
        return HydrocapStatus{HydrocapErrorCode::AlreadyExists,
                            "remux target already exists: " + config.target.string()};
    }

    const std::string sourcePath = toUtf8Path(config.source);
    const std::string targetPath = toUtf8Path(config.target);

    AVFormatContext* input = nullptr;
    AVFormatContext* output = nullptr;
    AVPacket* packet = nullptr;
    /** @brief bsf 输出的包，全流程复用一个对象（见写包循环里的说明）。 */
    AVPacket* filtered = nullptr;
    // 只删"我们自己创建过的"目标文件：万一 exists 检查之后有别人抢先建了一个同名文件，
    // 无差别 remove 会把它删掉。
    bool targetCreated = false;
    // AVI 的 annexb 转换器：每路相关视频流各一个（bsf 有状态，不能跨流共用）。
    // 声明放在 fail 之前：中途失败时也要逐个释放，否则 bsf 内部缓冲随异常路径泄漏。
    std::vector<AVBSFContext*> annexbFilters;

    // 所有失败走同一条出口：释放上下文、删掉自己创建的目标、源一律不动。
    // 源是崩溃恢复的唯一依据，任何情况下都不许在这里动它。
    const auto fail = [&](HydrocapErrorCode code, std::string message) {
        if (packet != nullptr) {
            av_packet_free(&packet);
        }
        if (filtered != nullptr) {
            av_packet_free(&filtered);
        }
        for (AVBSFContext*& filter : annexbFilters) {
            if (filter != nullptr) {
                av_bsf_free(&filter);
            }
        }
        annexbFilters.clear();
        closeOutput(output);
        closeInput(input);
        if (targetCreated) {
            std::error_code ignored;
            std::filesystem::remove(config.target, ignored);
        }
        return HydrocapStatus{code, std::move(message)};
    };

    int ret = avformat_open_input(&input, sourcePath.c_str(), nullptr, nullptr);
    if (ret < 0) {
        return fail(openErrorCode(ret), "cannot open the remux source " + config.source.string()
                                            + ": " + avErrorText(ret));
    }

    // 不调 find_stream_info 也能拿到 codecpar，但拿不到某些容器里延迟出现的
    // extradata 与 avg_frame_rate；目标流描述就不完整（H.264 没有 avcC 直接不播）。
    ret = avformat_find_stream_info(input, nullptr);
    if (ret < 0) {
        return fail(HydrocapErrorCode::FailedPrecondition,
                    "cannot read the stream info of the remux source: " + avErrorText(ret));
    }

    bool hasMedia = false;
    for (unsigned i = 0; i < input->nb_streams && !hasMedia; ++i) {
        hasMedia = carriesMedia(*input->streams[i]);
    }
    if (!hasMedia) {
        // 源不是音视频文件：报 FailedPrecondition 而不是 IoError——文件读得挺好，
        // 只是里面没有可搬的东西，调用方该去查"这个 .part 是不是写坏了"。
        return fail(HydrocapErrorCode::FailedPrecondition,
                    "the remux source has no audio or video stream");
    }

    ret = avformat_alloc_output_context2(&output, nullptr, formatName, targetPath.c_str());
    if (ret < 0 || output == nullptr) {
        return fail(HydrocapErrorCode::NotSupported,
                    "cannot create the remux target context for " + std::string(formatName));
    }

    // 输入流索引 -> 输出流索引；-1 表示这一路不搬。
    // 必须建映射而不是假定下标相同：跳过的字幕轨会让后面的音频整体错位一格，
    // 表现是"画面在动、声音进了错误的轨"。
    std::vector<int> mapping(input->nb_streams, -1);
    for (unsigned i = 0; i < input->nb_streams; ++i) {
        const AVStream* sourceStream = input->streams[i];
        if (!carriesMedia(*sourceStream)) {
            continue;
        }
        AVStream* targetStream = avformat_new_stream(output, nullptr);
        if (targetStream == nullptr) {
            return fail(HydrocapErrorCode::Internal, "cannot allocate an output stream for remuxing");
        }
        ret = avcodec_parameters_copy(targetStream->codecpar, sourceStream->codecpar);
        if (ret < 0) {
            return fail(HydrocapErrorCode::Internal,
                        "cannot copy the codec parameters: " + avErrorText(ret));
        }
        // 让目标容器自己挑 tag。源是 matroska 时 codec_tag 常为 0，也可能是容器的私有值
        // （"V_MPEG4/ISO/AVC" 这种），原样带给 mp4 会被拒绝或写成一个认不出的四字码。
        targetStream->codecpar->codec_tag = 0;
        // write_header 之前只是占位：matroska 会改成 1/1000，mp4 会按 timescale 定。
        targetStream->time_base = sourceStream->time_base;
        targetStream->avg_frame_rate = sourceStream->avg_frame_rate;
        mapping[i] = static_cast<int>(targetStream->index);
    }

    // faststart 只对 mp4 家族有意义。用能力探测而不是按容器名判断：mkv 的私有选项里
    // 没有 movflags，直接设会得到 AVERROR_OPTION_NOT_FOUND，看起来像参数写错了。
    if (config.fastStart && av_opt_find(output->priv_data, "movflags", nullptr, 0, 0) != nullptr) {
        ret = av_opt_set(output->priv_data, "movflags", "faststart", 0);
        if (ret < 0) {
            return fail(HydrocapErrorCode::InvalidArgument,
                        "cannot enable faststart on the remux target: " + avErrorText(ret));
        }
    }

    // ── AVI 里的 H.264 必须转成 annexb ───────────────────────────────────────
    //
    // **只有 AVI 需要，FLV 不需要**，这是实测出来的（FFmpeg 8.0）：
    //   * mp4 → avi 纯流拷贝：不加 bsf 也成功，包是 4 字节长度前缀、能正常解码。
    //     因为 mp4 的流里带着 `codec_tag = 'avc1'`，avi muxer 认得 AVCC。
    //   * mkv → avi 纯流拷贝：**必须**加 bsf，否则 avi muxer 报
    //     `h264 bitstream malformed, no startcode found` 并拒绝写包（产物只有 5KB）。
    //     mkv 里没有那个 codec_tag，avi muxer 就按 annexb 去解析长度前缀的包。
    //   本工程的产物路径正是"录制期写 mkv 分段 → 收尾 remux 成目标容器"，
    //   所以 avi 这一路真的会硬失败，bsf 是必需的，不是可选的兼容措施。
    //
    // FLV 不需要：libavformat/flvenc.c 以 `extradata[0] != 1` 为条件，会把 annexb 包
    // 逐帧转回 AVCC。我们先转成 annexb、它再转回去，等于每帧白付两次解析。
    // 实测 mp4→flv 与 mkv→flv 不加 bsf 都成功且能解码。
    //
    // extradata 也要一起转，且必须在 write_header 之前——见下面 convertAvccExtradataToAnnexb。
    // 但 bsf 的 par_in 要用**转换前**的 AVCC：filter 在 init 时看 extradata 判断要不要
    // 转包负载，看到已是 annexb 就透传，包里的长度前缀永远转不掉。所以先存一份原始值。
    std::vector<std::vector<std::uint8_t>> avccExtradata(output->nb_streams);
    {
        const std::string_view targetFormat{formatName};
        if (targetFormat == "avi") {
            annexbFilters.assign(output->nb_streams, nullptr);
            for (unsigned i = 0; i < output->nb_streams; ++i) {
                AVCodecParameters* parameters = output->streams[i]->codecpar;
                if (parameters->codec_type != AVMEDIA_TYPE_VIDEO
                    || parameters->codec_id != AV_CODEC_ID_H264) {
                    continue;
                }
                if (parameters->extradata != nullptr && parameters->extradata_size > 0) {
                    avccExtradata[i].assign(parameters->extradata,
                                            parameters->extradata + parameters->extradata_size);
                }
                const HydrocapStatus converted = convertAvccExtradataToAnnexb(*parameters);
                if (!converted.ok()) {
                    return fail(converted.code(), std::string{converted.message()});
                }
            }
        }
    }

    ret = avio_open(&output->pb, targetPath.c_str(), AVIO_FLAG_WRITE);
    if (ret < 0) {
        return fail(openErrorCode(ret), "cannot open the remux target " + config.target.string()
                                            + ": " + avErrorText(ret));
    }
    targetCreated = true;

    ret = avformat_write_header(output, nullptr);
    if (ret < 0) {
        return fail(writeErrorCode(ret), "cannot write the remux target header: " + avErrorText(ret));
    }

    packet = av_packet_alloc();
    if (packet == nullptr) {
        return fail(HydrocapErrorCode::Internal, "cannot allocate a packet for remuxing");
    }

    // AVI 的 annexb 转换器：每路相关视频流各一个（bsf 有状态，不能跨流共用）。
    for (unsigned i = 0; i < annexbFilters.size(); ++i) {
        if (output->streams[i]->codecpar->codec_id != AV_CODEC_ID_H264) {
            continue;
        }
        const AVBitStreamFilter* bitstreamFilter = av_bsf_get_by_name("h264_mp4toannexb");
        if (bitstreamFilter == nullptr) {
            return fail(HydrocapErrorCode::NotSupported,
                        "this FFmpeg build lacks the h264_mp4toannexb filter, "
                        "which is required to write H.264 into avi");
        }
        AVBSFContext* context = nullptr;
        if (av_bsf_alloc(bitstreamFilter, &context) < 0) {
            return fail(HydrocapErrorCode::Internal, "cannot allocate the h264_mp4toannexb filter");
        }
        if (avcodec_parameters_copy(context->par_in, output->streams[i]->codecpar) < 0) {
            av_bsf_free(&context);
            return fail(HydrocapErrorCode::Internal, "cannot copy codec parameters for the filter");
        }
        // par_in 换回转换前的 AVCC extradata，让 filter 明白要转包负载。
        if (!avccExtradata[i].empty()) {
            const std::vector<std::uint8_t>& original = avccExtradata[i];
            auto* restored = static_cast<std::uint8_t*>(
                av_malloc(original.size() + AV_INPUT_BUFFER_PADDING_SIZE));
            if (restored == nullptr) {
                av_bsf_free(&context);
                return fail(HydrocapErrorCode::Internal, "cannot allocate the original extradata");
            }
            std::memcpy(restored, original.data(), original.size());
            std::memset(restored + original.size(), 0, AV_INPUT_BUFFER_PADDING_SIZE);
            av_freep(&context->par_in->extradata);
            context->par_in->extradata = restored;
            context->par_in->extradata_size = static_cast<int>(original.size());
        }
        if (av_bsf_init(context) < 0) {
            av_bsf_free(&context);
            return fail(HydrocapErrorCode::Internal,
                        "cannot initialise the h264_mp4toannexb filter");
        }
        annexbFilters[i] = context;
    }

    while (true) {
        ret = av_read_frame(input, packet);
        if (ret == AVERROR_EOF) {
            break;
        }
        if (ret < 0) {
            return fail(openErrorCode(ret), "cannot read a packet from the remux source: " + avErrorText(ret));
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
        const AVStream* targetStream = output->streams[static_cast<unsigned>(outputIndex)];
        // 换算必须在 write_header 之后做：两侧的时间基都要用容器最终定下的那个。
        // matroska 会把输入侧的 1/1'000'000 压到 1/1000，这就是 D2 里那笔精度代价
        // 唯一发生的位置（见 docs/02 D2 的代价第 2 条）。
        av_packet_rescale_ts(packet, sourceStream->time_base, targetStream->time_base);
        packet->stream_index = outputIndex;
        // 源文件里的字节偏移对目标容器没有意义；留着会让某些封装器写出错误的索引。
        packet->pos = -1;

        // AVI 的 H.264 要先过 annexb 转换。放在 rescale 之后：filter 不改时间戳与
        // 时间基，先后顺序不影响时间轴；放在前面的话，输出的包带着源流时间基，
        // 上一行的换算就成了错的。
        AVBSFContext* bsf = static_cast<std::size_t>(outputIndex) < annexbFilters.size()
            ? annexbFilters[static_cast<std::size_t>(outputIndex)]
            : nullptr;
        if (bsf != nullptr) {
            if (filtered == nullptr) {
                filtered = av_packet_alloc();
                if (filtered == nullptr) {
                    return fail(HydrocapErrorCode::Internal, "cannot allocate a filtered packet");
                }
            }
            if (av_bsf_send_packet(bsf, packet) < 0) {
                return fail(HydrocapErrorCode::MuxFailed,
                            "cannot feed a packet into the h264_mp4toannexb filter");
            }
            // 一个输入包通常产出一个输出包；用循环是为了兼容会缓冲的 filter。
            // filtered 复用同一个对象（unref 后接着用），不每帧 alloc/free。
            for (;;) {
                const int receive = av_bsf_receive_packet(bsf, filtered);
                if (receive == AVERROR(EAGAIN) || receive == AVERROR_EOF) {
                    break;
                }
                if (receive < 0) {
                    return fail(HydrocapErrorCode::MuxFailed,
                                "cannot read a packet from the h264_mp4toannexb filter");
                }
                filtered->stream_index = outputIndex;
                const int written = av_interleaved_write_frame(output, filtered);
                av_packet_unref(filtered);
                if (written < 0) {
                    return fail(writeErrorCode(written),
                                "cannot write a remuxed packet: " + avErrorText(written));
                }
            }
            continue;
        }

        // 成功时它会接管并清空 packet，所以下一轮继续用同一个对象即可。
        ret = av_interleaved_write_frame(output, packet);
        if (ret < 0) {
            return fail(writeErrorCode(ret), "cannot write a remuxed packet: " + avErrorText(ret));
        }
    }

    // bsf 收尾：送空包（EOF）把 filter 内部可能压着的包取出来写完。
    // h264_mp4toannexb 是一进一出、不缓冲的，实测不 flush 也不丢包；但上面的循环
    // 声称兼容缓冲型 filter，那就必须真的走到 EOF，否则换 filter 会静默丢尾包。
    for (AVBSFContext*& filter : annexbFilters) {
        if (filter == nullptr) {
            continue;
        }
        if (filtered == nullptr) {
            filtered = av_packet_alloc();
        }
        if (filtered == nullptr) {
            return fail(HydrocapErrorCode::Internal, "cannot allocate a filtered packet");
        }
        (void)av_bsf_send_packet(filter, nullptr);
        for (;;) {
            const int receive = av_bsf_receive_packet(filter, filtered);
            if (receive == AVERROR(EAGAIN) || receive == AVERROR_EOF) {
                break;
            }
            if (receive < 0) {
                return fail(HydrocapErrorCode::MuxFailed, "cannot drain the annexb filter");
            }
            const int written = av_interleaved_write_frame(output, filtered);
            av_packet_unref(filtered);
            if (written < 0) {
                return fail(writeErrorCode(written),
                            "cannot write a flushed packet: " + avErrorText(written));
            }
        }
    }

    ret = av_write_trailer(output);
    if (ret < 0) {
        return fail(writeErrorCode(ret),
                    "cannot write the remux target trailer: " + avErrorText(ret));
    }

    av_packet_free(&packet);
    if (filtered != nullptr) {
        av_packet_free(&filtered);
    }
    for (AVBSFContext*& filter : annexbFilters) {
        if (filter != nullptr) {
            av_bsf_free(&filter);
        }
    }
    closeOutput(output);
    closeInput(input);
    return HydrocapStatus{};
}

} // namespace hydrocap::mux
