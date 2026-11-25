#include "mux/wpsreclibavremuxer.h"

#include "mux/wpsreclibavutil.h"

// 与 wpsreclibavmuxer.cpp 同样的理由：FFmpeg 是纯 C 头，必须自己包 extern "C"；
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
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <string>
#include <system_error>
#include <vector>

namespace wpsrec::mux {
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

WpsRecStatus WpsRecLibavRemuxer::remux(const port::WpsRecRemuxConfig& config)
{
    if (config.source.empty() || config.target.empty()) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument,
                            "remux needs both a source and a target path"};
    }
    const char* formatName = containerFormatName(config.container);
    if (formatName == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            "unsupported remux target container: " + config.container};
    }

    std::error_code fsError;
    const bool sourceExists = std::filesystem::exists(config.source, fsError);
    if (fsError) {
        return WpsRecStatus{WpsRecErrorCode::IoError,
                            "cannot access the remux source: " + fsError.message()};
    }
    if (!sourceExists) {
        return WpsRecStatus{WpsRecErrorCode::IoError,
                            "remux source does not exist: " + config.source.string()};
    }

    // 目标必须为空。会话刚 resolve 过路径，正常调用走不到这里；但覆盖别人的成品是
    // 最坏的一种失败——用户的上一段录制直接没了。宁可报 AlreadyExists 让调用方换名字。
    const bool targetExists = std::filesystem::exists(config.target, fsError);
    if (fsError) {
        return WpsRecStatus{WpsRecErrorCode::IoError,
                            "cannot access the remux target: " + fsError.message()};
    }
    if (targetExists) {
        return WpsRecStatus{WpsRecErrorCode::AlreadyExists,
                            "remux target already exists: " + config.target.string()};
    }

    const std::string sourcePath = toUtf8Path(config.source);
    const std::string targetPath = toUtf8Path(config.target);

    AVFormatContext* input = nullptr;
    AVFormatContext* output = nullptr;
    AVPacket* packet = nullptr;
    // 只删"我们自己创建过的"目标文件：万一 exists 检查之后有别人抢先建了一个同名文件，
    // 无差别 remove 会把它删掉。
    bool targetCreated = false;

    // 所有失败走同一条出口：释放上下文、删掉自己创建的目标、源一律不动。
    // 源是崩溃恢复的唯一依据，任何情况下都不许在这里动它。
    const auto fail = [&](WpsRecErrorCode code, std::string message) {
        if (packet != nullptr) {
            av_packet_free(&packet);
        }
        closeOutput(output);
        closeInput(input);
        if (targetCreated) {
            std::error_code ignored;
            std::filesystem::remove(config.target, ignored);
        }
        return WpsRecStatus{code, std::move(message)};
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
        return fail(WpsRecErrorCode::FailedPrecondition,
                    "cannot read the stream info of the remux source: " + avErrorText(ret));
    }

    bool hasMedia = false;
    for (unsigned i = 0; i < input->nb_streams && !hasMedia; ++i) {
        hasMedia = carriesMedia(*input->streams[i]);
    }
    if (!hasMedia) {
        // 源不是音视频文件：报 FailedPrecondition 而不是 IoError——文件读得挺好，
        // 只是里面没有可搬的东西，调用方该去查"这个 .part 是不是写坏了"。
        return fail(WpsRecErrorCode::FailedPrecondition,
                    "the remux source has no audio or video stream");
    }

    ret = avformat_alloc_output_context2(&output, nullptr, formatName, targetPath.c_str());
    if (ret < 0 || output == nullptr) {
        return fail(WpsRecErrorCode::NotSupported,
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
            return fail(WpsRecErrorCode::Internal, "cannot allocate an output stream for remuxing");
        }
        ret = avcodec_parameters_copy(targetStream->codecpar, sourceStream->codecpar);
        if (ret < 0) {
            return fail(WpsRecErrorCode::Internal,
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
            return fail(WpsRecErrorCode::InvalidArgument,
                        "cannot enable faststart on the remux target: " + avErrorText(ret));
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
        return fail(WpsRecErrorCode::Internal, "cannot allocate a packet for remuxing");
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

        // 成功时它会接管并清空 packet，所以下一轮继续用同一个对象即可。
        ret = av_interleaved_write_frame(output, packet);
        if (ret < 0) {
            return fail(writeErrorCode(ret), "cannot write a remuxed packet: " + avErrorText(ret));
        }
    }

    ret = av_write_trailer(output);
    if (ret < 0) {
        return fail(writeErrorCode(ret),
                    "cannot write the remux target trailer: " + avErrorText(ret));
    }

    av_packet_free(&packet);
    closeOutput(output);
    closeInput(input);
    return WpsRecStatus{};
}

} // namespace wpsrec::mux
