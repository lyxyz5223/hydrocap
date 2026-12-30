#include "media/hydrocapmediaengine.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace hydrocap::media {
namespace {

constexpr int kAudioRate = 48000;
constexpr int kAudioChannels = 2;

std::string avError(int code, const char* action)
{
    char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, buffer, sizeof(buffer));
    return std::string(action) + "：" + (buffer[0] != '\0' ? buffer : "未知错误");
}

bool fail(std::string* error, const std::string& message)
{
    if (error != nullptr) {
        *error = message;
    }
    return false;
}

void freeCodecContext(AVCodecContext* context)
{
    if (context != nullptr) {
        avcodec_free_context(&context);
    }
}

void freeFrame(AVFrame* frame)
{
    if (frame != nullptr) {
        av_frame_free(&frame);
    }
}

void freePacket(AVPacket* packet)
{
    if (packet != nullptr) {
        av_packet_free(&packet);
    }
}

struct FilterGraphCloser {
    void operator()(AVFilterGraph* graph) const
    {
        if (graph != nullptr) {
            avfilter_graph_free(&graph);
        }
    }
};

struct FormatCloser {
    void operator()(AVFormatContext* context) const
    {
        if (context != nullptr) {
            avformat_close_input(&context);
        }
    }
};
using InputFormat = std::unique_ptr<AVFormatContext, FormatCloser>;

struct Resampler {
    SwrContext* context{nullptr};

    ~Resampler()
    {
        if (context != nullptr) {
            swr_free(&context);
        }
    }
    Resampler() = default;
    Resampler(const Resampler&) = delete;
    Resampler& operator=(const Resampler&) = delete;

    bool open(const AVChannelLayout& inLayout, AVSampleFormat inFormat, int inRate,
              const AVChannelLayout& outLayout, AVSampleFormat outFormat, int outRate,
              std::string* error)
    {
        const int result = swr_alloc_set_opts2(&context, &outLayout, outFormat, outRate,
                                               &inLayout, inFormat, inRate, 0, nullptr);
        if (result < 0) {
            return fail(error, avError(result, "无法创建音频重采样器"));
        }
        const int init = swr_init(context);
        if (init < 0) {
            return fail(error, avError(init, "无法初始化音频重采样器"));
        }
        return true;
    }
};

AVChannelLayout stereoLayout()
{
    AVChannelLayout layout{};
    av_channel_layout_default(&layout, kAudioChannels);
    return layout;
}

struct SwsContextHolder {
    SwsContext* context{nullptr};
    ~SwsContextHolder()
    {
        if (context != nullptr) {
            sws_freeContext(context);
        }
    }
    SwsContextHolder() = default;
    SwsContextHolder(const SwsContextHolder&) = delete;
    SwsContextHolder& operator=(const SwsContextHolder&) = delete;

    bool open(int inWidth, int inHeight, AVPixelFormat inFormat, int outWidth, int outHeight,
              AVPixelFormat outFormat)
    {
        context = sws_getContext(inWidth, inHeight, inFormat, outWidth, outHeight, outFormat,
                                 SWS_BICUBIC, nullptr, nullptr, nullptr);
        return context != nullptr;
    }
};

struct StreamDecoder {
    AVCodecContext* context{nullptr};
    int streamIndex{-1};

    ~StreamDecoder()
    {
        freeCodecContext(context);
    }
    StreamDecoder() = default;
    StreamDecoder(const StreamDecoder&) = delete;
    StreamDecoder& operator=(const StreamDecoder&) = delete;

    bool open(const AVFormatContext* format, int index, std::string* error)
    {
        if (index < 0 || format == nullptr) {
            return fail(error, "找不到可用的媒体流");
        }
        const AVCodecParameters* parameters = format->streams[index]->codecpar;
        if (parameters->codec_type != AVMEDIA_TYPE_VIDEO
            && parameters->codec_type != AVMEDIA_TYPE_AUDIO) {
            return fail(error, "不支持的媒体流类型");
        }
        const AVCodec* codec = avcodec_find_decoder(parameters->codec_id);
        if (codec == nullptr) {
            return fail(error, avError(AVERROR_DECODER_NOT_FOUND, "找不到解码器"));
        }
        context = avcodec_alloc_context3(codec);
        if (context == nullptr) {
            return fail(error, "无法创建解码器");
        }
        int result = avcodec_parameters_to_context(context, parameters);
        if (result < 0) {
            return fail(error, avError(result, "无法配置解码器"));
        }
        result = avcodec_open2(context, codec, nullptr);
        if (result < 0) {
            return fail(error, avError(result, "无法打开解码器"));
        }
        streamIndex = index;
        return true;
    }

    /**
     * @brief 送入一个包，返回值原样交给调用方。
     *
     * EAGAIN 表示解码器里还有没取走的输出，必须先把 receive_frame 取到
     * EAGAIN，再重送同一个包。以前把 EAGAIN 折成成功会让调用方直接丢掉
     * 一个尚未被解码器接收的包。
     */
    int send(const AVPacket* packet)
    {
        return avcodec_send_packet(context, packet);
    }
};

struct AudioSliceReader {
    InputFormat format;
    StreamDecoder decoder;
    Resampler resampler;
    AVPacket* packet{nullptr};
    AVFrame* frame{nullptr};
    AVChannelLayout inputLayout{};
    bool layoutOwned{false};
    bool silent{false};
    bool eof{false};
    bool failed{false};
    int64_t sliceStart{0};
    int64_t targetSamples{0};
    int64_t delivered{0};
    int64_t nextSourceSample{0};
    bool hasNextSourceSample{false};
    std::vector<int16_t> pending;
    size_t pendingOffset{0};
    double inputTimeBase{0.0};
    std::string error;

    ~AudioSliceReader()
    {
        if (layoutOwned) {
            av_channel_layout_uninit(&inputLayout);
        }
        freePacket(packet);
        freeFrame(frame);
    }
    AudioSliceReader() = default;
    AudioSliceReader(const AudioSliceReader&) = delete;
    AudioSliceReader& operator=(const AudioSliceReader&) = delete;

    bool open(const HydrocapAudioSlice& slice)
    {
        sliceStart = static_cast<int64_t>(std::llround(slice.startSeconds * kAudioRate));
        targetSamples = static_cast<int64_t>(std::llround(slice.durationSeconds * kAudioRate));
        if (targetSamples < 0) {
            targetSamples = 0;
        }
        if (slice.path.empty()) {
            silent = true;
            return true;
        }
        AVFormatContext* raw = nullptr;
        int result = avformat_open_input(&raw, slice.path.c_str(), nullptr, nullptr);
        if (result < 0) {
            return fail(&error, avError(result, "无法打开音频素材"));
        }
        format.reset(raw);
        result = avformat_find_stream_info(format.get(), nullptr);
        if (result < 0) {
            return fail(&error, avError(result, "无法读取音频素材信息"));
        }
        const int index = av_find_best_stream(format.get(), AVMEDIA_TYPE_AUDIO, -1, -1,
                                              nullptr, 0);
        if (!decoder.open(format.get(), index, &error)) {
            return false;
        }
        if (decoder.context->ch_layout.nb_channels <= 0
            || decoder.context->sample_rate <= 0
            || decoder.context->sample_fmt == AV_SAMPLE_FMT_NONE) {
            return fail(&error, "音频素材缺少有效的流参数");
        }
        if (slice.startSeconds > 0.05) {
            const AVRational tb = format->streams[index]->time_base;
            const int64_t timestamp = av_rescale_q(sliceStart, AVRational{1, kAudioRate}, tb);
            if (av_seek_frame(format.get(), index, timestamp, AVSEEK_FLAG_BACKWARD) >= 0) {
                avcodec_flush_buffers(decoder.context);
            }
        }
        const AVChannelLayout output = stereoLayout();
        if (!resampler.open(decoder.context->ch_layout, decoder.context->sample_fmt,
                            decoder.context->sample_rate, output, AV_SAMPLE_FMT_S16, kAudioRate,
                            &error)) {
            return false;
        }
        packet = av_packet_alloc();
        frame = av_frame_alloc();
        if (packet == nullptr || frame == nullptr) {
            return fail(&error, "内存不足");
        }
        inputTimeBase = av_q2d(format->streams[index]->time_base);
        return true;
    }

    bool convertFrame()
    {
        if (frame->nb_samples <= 0) {
            return true;
        }
        const int outCapacity = static_cast<int>(av_rescale_rnd(
            swr_get_delay(resampler.context, decoder.context->sample_rate) + frame->nb_samples,
            kAudioRate, decoder.context->sample_rate, AV_ROUND_UP));
        std::vector<int16_t> converted(static_cast<size_t>(std::max(1, outCapacity)) * kAudioChannels);
        uint8_t* output[1] = {reinterpret_cast<uint8_t*>(converted.data())};
        const int got = swr_convert(resampler.context, output, outCapacity,
                                    const_cast<const uint8_t**>(frame->extended_data),
                                    frame->nb_samples);
        if (got < 0) {
            error = avError(got, "音频重采样失败");
            return false;
        }
        if (got == 0) {
            return true;
        }
        int64_t frameStart = 0;
        if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
            frameStart = std::llround(frame->best_effort_timestamp * inputTimeBase * kAudioRate);
            nextSourceSample = frameStart + got;
            hasNextSourceSample = true;
        } else if (hasNextSourceSample) {
            frameStart = nextSourceSample;
            nextSourceSample += got;
        }
        const int64_t need = targetSamples - delivered
            - static_cast<int64_t>((pending.size() - pendingOffset) / kAudioChannels);
        if (need <= 0) {
            return true;
        }
        int64_t skip = std::max<int64_t>(0, sliceStart - frameStart);
        if (skip >= got) {
            return true;
        }
        const int64_t available = got - skip;
        const int64_t take = std::min(need, available);
        const auto* source = converted.data() + skip * kAudioChannels;
        pending.insert(pending.end(), source, source + take * kAudioChannels);
        return true;
    }

    /** @brief 取最多 maxFrames 个采样帧（每帧两声道）；返回实际帧数，0 表示本段结束。 */
    int pull(int16_t* destination, int maxFrames)
    {
        if (targetSamples <= delivered || maxFrames <= 0) {
            return 0;
        }
        const int64_t wantedTotal = std::min<int64_t>(maxFrames, targetSamples - delivered);
        int64_t produced = 0;
        if (silent) {
            std::fill(destination, destination + wantedTotal * kAudioChannels, int16_t{0});
            delivered += wantedTotal;
            return static_cast<int>(wantedTotal);
        }
        // 把解码器当前能给出的输出全部取出（进入 pending），直到 receive_frame 报
        // EAGAIN（或真正 EOF / 失败）。返回 false 表示已经记录了错误。
        // send_packet 之前必须先走到 EAGAIN：解码器只要有没取走的输出，下一次
        // send 就会返回 EAGAIN；这时包还没有被接收，不能丢掉，也不能当成冲刷成功。
        auto drainAvailable = [&]() -> bool {
            while (true) {
                const int got = avcodec_receive_frame(decoder.context, frame);
                if (got == AVERROR(EAGAIN)) {
                    return true;
                }
                if (got == AVERROR_EOF) {
                    eof = true;
                    return true;
                }
                if (got < 0) {
                    error = avError(got, "音频解码失败");
                    failed = true;
                    eof = true;
                    return false;
                }
                if (!convertFrame()) {
                    failed = true;
                    eof = true;
                    av_frame_unref(frame);
                    return false;
                }
                av_frame_unref(frame);
            }
        };
        while (produced < wantedTotal) {
            const size_t availableFrames = (pending.size() - pendingOffset) / kAudioChannels;
            if (availableFrames > 0) {
                const int64_t take = std::min<int64_t>(availableFrames, wantedTotal - produced);
                std::memcpy(destination + produced * kAudioChannels,
                            pending.data() + pendingOffset,
                            static_cast<size_t>(take) * kAudioChannels * sizeof(int16_t));
                pendingOffset += static_cast<size_t>(take) * kAudioChannels;
                produced += take;
                delivered += take;
                continue;
            }
            if (pendingOffset > 0) {
                pending.clear();
                pendingOffset = 0;
            }
            if (eof) {
                // 从末尾补静音到本段时长（与原 ffmpeg apad/atrim 一致）。
                const int64_t remaining = wantedTotal - produced;
                std::fill(destination + produced * kAudioChannels,
                          destination + (produced + remaining) * kAudioChannels, int16_t{0});
                produced += remaining;
                delivered += remaining;
                break;
            }
            // 每次 send 之前都先把已有输出取空；否则 send 的 EAGAIN 会让当前包或
            // 冲刷请求无法被接收。取到的新帧留在 pending 里由外层循环搬走。
            if (!drainAvailable()) {
                break;
            }
            if ((pending.size() - pendingOffset) / kAudioChannels > 0 || eof) {
                continue;
            }
            const int read = av_read_frame(format.get(), packet);
            if (read == AVERROR_EOF) {
                // 冲刷：解码器有延迟时会连续吐出多帧，必须取到 receive_frame 报 EOF。
                // send(nullptr) 本身也可能返回 EAGAIN（还有输出没取完），这时冲刷请求
                // 尚未被接收：不能置 eof，要先取出输出再重发冲刷。
                while (!eof) {
                    const int flushed = decoder.send(nullptr);
                    if (flushed == AVERROR(EAGAIN)) {
                        if (!drainAvailable()) {
                            break;
                        }
                        continue;
                    }
                    if (flushed == AVERROR_EOF) {
                        eof = true;
                        break;
                    }
                    if (flushed < 0) {
                        error = avError(flushed, "音频解码失败");
                        failed = true;
                        eof = true;
                        break;
                    }
                    break;
                }
                continue;
            }
            if (read < 0) {
                error = avError(read, "读取音频素材失败");
                failed = true;
                eof = true;
                break;
            }
            if (packet->stream_index != decoder.streamIndex) {
                av_packet_unref(packet);
                continue;
            }
            // 此时解码器已经处于 EAGAIN。如果仍返回 EAGAIN，保留同一个包，先取出
            // 输出再重送；只有在解码器真正接收（或报错）之后才 unref 这个包。
            while (!eof) {
                const int sent = decoder.send(packet);
                if (sent == AVERROR(EAGAIN)) {
                    if (!drainAvailable()) {
                        break;
                    }
                    continue;
                }
                if (sent < 0) {
                    error = avError(sent, "音频解码失败");
                    failed = true;
                    eof = true;
                }
                break;
            }
            av_packet_unref(packet);
        }
        return static_cast<int>(produced);
    }
};

const AVCodec* findEncoderByName(const char* name)
{
    if (name == nullptr || name[0] == '\0') {
        return nullptr;
    }
    return avcodec_find_encoder_by_name(name);
}

bool hasEncoder(const char* name)
{
    return findEncoderByName(name) != nullptr;
}

const AVCodec* pickVideoEncoder(bool webm,
                                HydrocapExportEncoder preference = HydrocapExportEncoder::Auto)
{
    if (webm) {
        const AVCodec* codec = findEncoderByName("libvpx-vp9");
        if (codec != nullptr) {
            return codec;
        }
    } else {
        if (preference == HydrocapExportEncoder::Hardware) {
            for (const char* name : {"h264_nvenc", "h264_qsv", "h264_amf", "h264_mf"}) {
                if (const AVCodec* codec = findEncoderByName(name)) {
                    return codec;
                }
            }
        }
        if (preference == HydrocapExportEncoder::Software) {
            for (const char* name : {"libx264", "libopenh264"}) {
                if (const AVCodec* codec = findEncoderByName(name)) {
                    return codec;
                }
            }
        } else {
            for (const char* name : {"libx264", "libopenh264", "h264_mf"}) {
                if (const AVCodec* codec = findEncoderByName(name)) {
                    return codec;
                }
            }
        }
    }
    return findEncoderByName("mpeg4");
}

const AVCodec* pickAudioEncoder(bool webm)
{
    if (webm) {
        if (const AVCodec* codec = findEncoderByName("libopus")) {
            return codec;
        }
    }
    return findEncoderByName("aac");
}

int64_t videoBitRate(int width, int height,
                     HydrocapExportQuality quality = HydrocapExportQuality::Medium)
{
    const double scale = quality == HydrocapExportQuality::High ? 1.6
        : quality == HydrocapExportQuality::Low                 ? 0.55
                                                                : 1.0;
    return std::clamp<int64_t>(static_cast<int64_t>(double(width) * height * 3.0 * scale),
                               400000, 35000000);
}

bool openVideoEncoder(const AVCodec* codec, int width, int height, AVRational timeBase,
                      AVRational frameRate, const AVFormatContext* format, bool webm,
                      AVCodecContext*& context, std::string* error,
                      HydrocapExportQuality quality = HydrocapExportQuality::Medium)
{
    if (codec == nullptr) {
        return fail(error, "找不到可用的视频编码器");
    }
    context = avcodec_alloc_context3(codec);
    if (context == nullptr) {
        return fail(error, "无法创建视频编码器");
    }
    context->width = width;
    context->height = height;
    const std::string name = codec->name != nullptr ? codec->name : std::string();
    context->pix_fmt = (name == "h264_qsv") ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
    context->time_base = timeBase;
    context->framerate = frameRate;
    context->max_b_frames = 0;
    context->thread_count = 0;
    AVDictionary* options = nullptr;
    const char* x264Crf = quality == HydrocapExportQuality::High ? "18"
        : quality == HydrocapExportQuality::Low                  ? "28"
                                                                 : "23";
    const char* vp9Crf = quality == HydrocapExportQuality::High ? "24"
        : quality == HydrocapExportQuality::Low                 ? "36"
                                                                : "30";
    if (name == "libx264") {
        av_dict_set(&options, "preset", "veryfast", 0);
        av_dict_set(&options, "crf", x264Crf, 0);
    } else if (name == "libvpx-vp9") {
        av_dict_set(&options, "crf", vp9Crf, 0);
        context->bit_rate = 0;
    } else if (name == "h264_nvenc" || name == "h264_qsv" || name == "h264_amf") {
        context->bit_rate = videoBitRate(width, height, quality);
    } else if (name == "h264_mf" || name == "libopenh264") {
        context->bit_rate = quality == HydrocapExportQuality::High ? 14000000
            : quality == HydrocapExportQuality::Low                ? 4000000
                                                                   : 8000000;
    } else if (name == "mpeg4") {
        context->bit_rate = videoBitRate(width, height, quality);
    } else {
        context->bit_rate = videoBitRate(width, height, quality);
    }
    if (name == "libvpx-vp9" && webm) {
        av_dict_set(&options, "b", "0", 0);
    }
    if ((format->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
        context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    int result = avcodec_open2(context, codec, &options);
    av_dict_free(&options);
    if (result < 0) {
        freeCodecContext(context);
        context = nullptr;
        return fail(error, avError(result, "无法打开视频编码器"));
    }
    return true;
}

bool openAudioEncoder(const AVCodec* codec, const AVFormatContext* format,
                      AVCodecContext*& context, std::string* error)
{
    if (codec == nullptr) {
        return fail(error, "找不到可用的音频编码器");
    }
    context = avcodec_alloc_context3(codec);
    if (context == nullptr) {
        return fail(error, "无法创建音频编码器");
    }
    context->sample_rate = kAudioRate;
    context->sample_fmt = codec->sample_fmts != nullptr ? codec->sample_fmts[0]
                                                        : AV_SAMPLE_FMT_S16;
    context->bit_rate = 128000;
    AVChannelLayout stereo = stereoLayout();
    av_channel_layout_copy(&context->ch_layout, &stereo);
    av_channel_layout_uninit(&stereo);
    context->time_base = AVRational{1, kAudioRate};
    if ((format->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
        context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    const int result = avcodec_open2(context, codec, nullptr);
    if (result < 0) {
        return fail(error, avError(result, "无法打开音频编码器"));
    }
    return true;
}

bool writePacket(AVFormatContext* format, AVPacket* packet, AVStream* stream,
                 AVCodecContext* encoder, std::string* error)
{
    packet->stream_index = stream->index;
    // 部分编码器（如 libopenh264）只给 pts 不给 duration。MOV/MP4 封装器
    // 用 duration 计算音轨/视频轨的时长，最后一帧拿到 0 会把轨道时长记短
    // （0.9s 而不是 1.0s），回读时该帧还会被编辑列表标记为丢弃。
    // 缺省时按编码器自己的帧长补上。
    if (packet->duration <= 0) {
        if (encoder->codec_type == AVMEDIA_TYPE_VIDEO) {
            if (encoder->framerate.num > 0 && encoder->framerate.den > 0) {
                packet->duration = av_rescale_q(1, av_inv_q(encoder->framerate),
                                                encoder->time_base);
            }
        } else if (encoder->codec_type == AVMEDIA_TYPE_AUDIO && encoder->frame_size > 0) {
            packet->duration = encoder->frame_size;
        }
    }
    av_packet_rescale_ts(packet, encoder->time_base, stream->time_base);
    // rescale 到封装器的较粗时基后，一个短时长可能被取整成 0；再兜底一次，
    // 确保交给封装器的每个包都有正的 duration，轨道末尾才不会丢时长/被标丢弃。
    if (packet->duration <= 0) {
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            // 先信编码器的帧率，其次用调用方写在输出流上的帧率。
            AVRational rate = encoder->framerate;
            if (rate.num <= 0 || rate.den <= 0) {
                rate = stream->avg_frame_rate;
            }
            if (rate.num <= 0 || rate.den <= 0) {
                rate = stream->r_frame_rate;
            }
            if (rate.num > 0 && rate.den > 0) {
                packet->duration = av_rescale_q_rnd(1, av_inv_q(rate), stream->time_base,
                                                    AV_ROUND_UP);
            }
        } else if (stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO
                   && encoder->sample_rate > 0) {
            packet->duration =
                av_rescale_q_rnd(encoder->frame_size > 0 ? encoder->frame_size : 1,
                                 AVRational{1, encoder->sample_rate}, stream->time_base,
                                 AV_ROUND_UP);
        }
        if (packet->duration <= 0) {
            packet->duration = 1;
        }
    }
    const int result = av_interleaved_write_frame(format, packet);
    av_packet_unref(packet);
    if (result < 0) {
        return fail(error, avError(result, "写入媒体包失败"));
    }
    return true;
}

bool drainEncoder(AVFormatContext* format, AVCodecContext* encoder, AVStream* stream,
                  AVPacket* packet, std::string* error)
{
    while (true) {
        const int result = avcodec_receive_packet(encoder, packet);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
            return true;
        }
        if (result < 0) {
            return fail(error, avError(result, "编码失败"));
        }
        if (!writePacket(format, packet, stream, encoder, error)) {
            return false;
        }
    }
}

} // namespace

bool HydrocapMediaEngine::probe(const std::string& path, HydrocapMediaProbe& result,
                              std::string* error)
{
    result = {};
    AVFormatContext* raw = nullptr;
    int code = avformat_open_input(&raw, path.c_str(), nullptr, nullptr);
    if (code < 0) {
        return fail(error, avError(code, "无法打开媒体文件"));
    }
    InputFormat format(raw);
    code = avformat_find_stream_info(format.get(), nullptr);
    if (code < 0) {
        return fail(error, avError(code, "无法读取媒体信息"));
    }
    if (format->duration != AV_NOPTS_VALUE && format->duration > 0) {
        result.durationSeconds = format->duration / double(AV_TIME_BASE);
    }
    const int video = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (video >= 0) {
        const AVStream* stream = format->streams[video];
        result.hasVideo = true;
        result.width = stream->codecpar->width;
        result.height = stream->codecpar->height;
        if (result.durationSeconds <= 0 && stream->duration != AV_NOPTS_VALUE) {
            result.durationSeconds = stream->duration * av_q2d(stream->time_base);
        }
        AVRational rate = stream->avg_frame_rate;
        if (rate.num <= 0 || rate.den <= 0) {
            rate = stream->r_frame_rate;
        }
        if (rate.num > 0 && rate.den > 0) {
            const double fps = av_q2d(rate);
            if (std::isfinite(fps) && fps > 0.1 && fps < 240.0) {
                result.fps = std::max(1, int(std::lround(fps)));
            }
        }
    }
    const int audio = av_find_best_stream(format.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    result.hasAudio = audio >= 0;
    return true;
}

bool HydrocapMediaEngine::thumbnail(const std::string& path, int width, int height,
                                  HydrocapBgraFrame& frame, std::string* error)
{
    frame = {};
    if (width <= 0 || height <= 0) {
        return fail(error, "缩略图尺寸无效");
    }
    AVFormatContext* raw = nullptr;
    int code = avformat_open_input(&raw, path.c_str(), nullptr, nullptr);
    if (code < 0) {
        return fail(error, avError(code, "无法打开素材"));
    }
    InputFormat format(raw);
    code = avformat_find_stream_info(format.get(), nullptr);
    if (code < 0) {
        return fail(error, avError(code, "无法读取素材信息"));
    }
    const int index = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    StreamDecoder decoder;
    if (!decoder.open(format.get(), index, error)) {
        return false;
    }
    AVPacket* packet = av_packet_alloc();
    AVFrame* decoded = av_frame_alloc();
    if (packet == nullptr || decoded == nullptr) {
        freePacket(packet);
        freeFrame(decoded);
        return fail(error, "内存不足");
    }
    bool gotFrame = false;
    while (!gotFrame) {
        const int read = av_read_frame(format.get(), packet);
        if (read < 0) {
            break;
        }
        if (packet->stream_index == decoder.streamIndex) {
            const int sent = decoder.send(packet);
            av_packet_unref(packet);
            if (sent < 0) {
                break;
            }
            while (!gotFrame) {
                const int got = avcodec_receive_frame(decoder.context, decoded);
                if (got == AVERROR(EAGAIN) || got == AVERROR_EOF) {
                    break;
                }
                if (got < 0) {
                    break;
                }
                gotFrame = true;
            }
        } else {
            av_packet_unref(packet);
        }
    }
    if (!gotFrame) {
        freePacket(packet);
        freeFrame(decoded);
        return fail(error, "素材中没有可解码的视频帧");
    }
    const int inWidth = decoded->width;
    const int inHeight = decoded->height;
    const double scale = std::max(double(width) / inWidth, double(height) / inHeight);
    const int scaledWidth = std::max(width, int(std::ceil(inWidth * scale)));
    const int scaledHeight = std::max(height, int(std::ceil(inHeight * scale)));
    HydrocapBgraFrame scaled;
    scaled.width = scaledWidth;
    scaled.height = scaledHeight;
    scaled.pixels.resize(static_cast<size_t>(scaledWidth) * scaledHeight * 4);
    SwsContextHolder sws;
    if (!sws.open(inWidth, inHeight, AVPixelFormat(decoded->format), scaledWidth, scaledHeight,
                  AV_PIX_FMT_BGRA)) {
        freePacket(packet);
        freeFrame(decoded);
        return fail(error, "无法创建缩放器");
    }
    uint8_t* destination[4] = {scaled.pixels.data(), nullptr, nullptr, nullptr};
    int lines[4] = {scaledWidth * 4, 0, 0, 0};
    sws_scale(sws.context, decoded->data, decoded->linesize, 0, inHeight, destination, lines);
    frame.width = width;
    frame.height = height;
    frame.pixels.resize(static_cast<size_t>(width) * height * 4);
    const int offsetX = (scaledWidth - width) / 2;
    const int offsetY = (scaledHeight - height) / 2;
    for (int y = 0; y < height; ++y) {
        std::memcpy(frame.pixels.data() + static_cast<size_t>(y) * width * 4,
                    scaled.pixels.data()
                        + (static_cast<size_t>(y + offsetY) * scaledWidth + offsetX) * 4,
                    static_cast<size_t>(width) * 4);
    }
    freePacket(packet);
    freeFrame(decoded);
    return true;
}

// ─────────────────────────── 导出会话 ───────────────────────────

struct HydrocapMediaExportSession::Impl {
    AVFormatContext* format{nullptr};
    AVCodecContext* videoEncoder{nullptr};
    AVCodecContext* audioEncoder{nullptr};
    AVStream* videoStream{nullptr};
    AVStream* audioStream{nullptr};
    AVFrame* videoFrame{nullptr};
    AVFrame* audioFrame{nullptr};
    AVPacket* packet{nullptr};
    SwsContextHolder sws;
    Resampler audioResampler;
    std::string outputPath;
    std::vector<HydrocapAudioSlice> slices;
    std::unique_ptr<AudioSliceReader> sliceReader;
    bool sliceOpen{false};
    size_t sliceIndex{0};
    std::vector<int16_t> pcm;
    size_t pcmOffset{0};
    int width{0};
    int height{0};
    int fps{30};
    int64_t frameIndex{0};
    int64_t audioSamplesEncoded{0};
    bool headerWritten{false};
    bool finished{false};

    ~Impl()
    {
        teardown();
    }

    void teardown()
    {
        freeCodecContext(videoEncoder);
        videoEncoder = nullptr;
        freeCodecContext(audioEncoder);
        audioEncoder = nullptr;
        freeFrame(videoFrame);
        videoFrame = nullptr;
        freeFrame(audioFrame);
        audioFrame = nullptr;
        freePacket(packet);
        packet = nullptr;
        if (format != nullptr) {
            if (format->pb != nullptr) {
                avio_closep(&format->pb);
            }
            avformat_free_context(format);
            format = nullptr;
        }
        videoStream = nullptr;
        audioStream = nullptr;
        headerWritten = false;
    }

    bool open(const std::string& path, HydrocapExportFormat formatKind, int w, int h, int frameRate,
              const std::vector<HydrocapAudioSlice>& audioSlices,
              const HydrocapExportOptions& exportOptions, std::string* error)
    {
        outputPath = path;
        width = w;
        height = h;
        fps = std::max(1, frameRate);
        slices = audioSlices;
        if (width <= 0 || height <= 0) {
            return fail(error, "导出尺寸无效");
        }
        const char* formatName = formatKind == HydrocapExportFormat::WebM ? "webm"
            : formatKind == HydrocapExportFormat::Mkv ? "matroska" : "mp4";
        const bool webm = formatKind == HydrocapExportFormat::WebM;
        int result = avformat_alloc_output_context2(&format, nullptr, formatName, path.c_str());
        if (result < 0 || format == nullptr) {
            return fail(error, avError(result, "无法创建输出容器"));
        }
        const AVCodec* audioCodec = pickAudioEncoder(webm);
        bool videoOpened = false;
        if (!webm && exportOptions.encoder == HydrocapExportEncoder::Hardware) {
            for (const char* name : {"h264_nvenc", "h264_qsv", "h264_amf", "h264_mf"}) {
                const AVCodec* hwCodec = findEncoderByName(name);
                if (hwCodec != nullptr
                    && openVideoEncoder(hwCodec, width, height, AVRational{1, fps},
                                        AVRational{fps, 1}, format, false, videoEncoder, error,
                                        exportOptions.quality)) {
                    videoOpened = true;
                    break;
                }
            }
            if (!videoOpened) {
                for (const char* name : {"libx264", "libopenh264", "mpeg4"}) {
                    const AVCodec* swCodec = findEncoderByName(name);
                    if (swCodec != nullptr
                        && openVideoEncoder(swCodec, width, height, AVRational{1, fps},
                                            AVRational{fps, 1}, format, false, videoEncoder, error,
                                            exportOptions.quality)) {
                        videoOpened = true;
                        break;
                    }
                }
            }
        } else {
            const AVCodec* videoCodec = pickVideoEncoder(webm, exportOptions.encoder);
            videoOpened = openVideoEncoder(videoCodec, width, height, AVRational{1, fps},
                                           AVRational{fps, 1}, format, webm, videoEncoder, error,
                                           exportOptions.quality);
        }
        if (!videoOpened) {
            return false;
        }
        if (!openAudioEncoder(audioCodec, format, audioEncoder, error)) {
            return false;
        }
        videoStream = avformat_new_stream(format, nullptr);
        audioStream = avformat_new_stream(format, nullptr);
        if (videoStream == nullptr || audioStream == nullptr) {
            return fail(error, "无法创建输出流");
        }
        videoStream->time_base = videoEncoder->time_base;
        // writePacket 的帧长兜底：极端情况下编码器帧率不可用时还能拿调用方给的帧率。
        videoStream->avg_frame_rate = AVRational{fps, 1};
        videoStream->r_frame_rate = AVRational{fps, 1};
        audioStream->time_base = audioEncoder->time_base;
        result = avcodec_parameters_from_context(videoStream->codecpar, videoEncoder);
        if (result < 0) {
            return fail(error, avError(result, "无法写入视频流参数"));
        }
        result = avcodec_parameters_from_context(audioStream->codecpar, audioEncoder);
        if (result < 0) {
            return fail(error, avError(result, "无法写入音频流参数"));
        }
        if (!sws.open(width, height, AV_PIX_FMT_BGRA, width, height, videoEncoder->pix_fmt)) {
            return fail(error, "无法创建视频转换器");
        }
        const AVChannelLayout stereo = stereoLayout();
        if (!audioResampler.open(stereo, AV_SAMPLE_FMT_S16, kAudioRate, audioEncoder->ch_layout,
                                 audioEncoder->sample_fmt, audioEncoder->sample_rate, error)) {
            return false;
        }
        result = avio_open(&format->pb, path.c_str(), AVIO_FLAG_WRITE);
        if (result < 0) {
            return fail(error, avError(result, "无法创建输出文件"));
        }
        AVDictionary* options = nullptr;
        if (!webm && formatKind == HydrocapExportFormat::Mp4) {
            av_dict_set(&options, "movflags", "+faststart", 0);
        }
        result = avformat_write_header(format, &options);
        av_dict_free(&options);
        if (result < 0) {
            return fail(error, avError(result, "无法写入输出文件头"));
        }
        headerWritten = true;
        videoFrame = av_frame_alloc();
        audioFrame = av_frame_alloc();
        packet = av_packet_alloc();
        if (videoFrame == nullptr || audioFrame == nullptr || packet == nullptr) {
            return fail(error, "内存不足");
        }
        videoFrame->format = videoEncoder->pix_fmt;
        videoFrame->width = width;
        videoFrame->height = height;
        result = av_frame_get_buffer(videoFrame, 0);
        if (result < 0) {
            return fail(error, avError(result, "无法分配视频帧"));
        }
        return true;
    }

    bool encodeVideo(const HydrocapBgraFrame& frame, std::string* error)
    {
        if (frame.width != width || frame.height != height
            || frame.pixels.size() < static_cast<size_t>(width) * height * 4) {
            return fail(error, "视频帧尺寸与导出设置不一致");
        }
        const int result = av_frame_make_writable(videoFrame);
        if (result < 0) {
            return fail(error, avError(result, "无法写入视频帧"));
        }
        const uint8_t* source[4] = {frame.pixels.data(), nullptr, nullptr, nullptr};
        int sourceLines[4] = {width * 4, 0, 0, 0};
        sws.context = sws_getCachedContext(sws.context, width, height, AV_PIX_FMT_BGRA,
                                           width, height, videoEncoder->pix_fmt, SWS_BICUBIC,
                                           nullptr, nullptr, nullptr);
        if (sws.context == nullptr) {
            return fail(error, "无法转换视频帧");
        }
        sws_scale(sws.context, source, sourceLines, 0, height, videoFrame->data,
                  videoFrame->linesize);
        videoFrame->pts = frameIndex;
        videoFrame->duration = 1;
        const int sent = avcodec_send_frame(videoEncoder, videoFrame);
        if (sent < 0) {
            return fail(error, avError(sent, "视频编码失败"));
        }
        return drainEncoder(format, videoEncoder, videoStream, packet, error);
    }

    bool fillPcm(size_t needSamples)
    {
        while ((pcm.size() - pcmOffset) / kAudioChannels < needSamples) {
            if (!sliceOpen) {
                if (sliceIndex >= slices.size()) {
                    const size_t missing = needSamples - (pcm.size() - pcmOffset) / kAudioChannels;
                    pcm.insert(pcm.end(), missing * kAudioChannels, int16_t{0});
                    break;
                }
                sliceReader = std::make_unique<AudioSliceReader>();
                if (!sliceReader->open(slices[sliceIndex])) {
                    return false;
                }
                sliceOpen = true;
            }
            constexpr int kChunk = 2048;
            std::vector<int16_t> chunk(static_cast<size_t>(kChunk) * kAudioChannels);
            const int produced = sliceReader->pull(chunk.data(), kChunk);
            if (produced > 0) {
                pcm.insert(pcm.end(), chunk.begin(),
                           chunk.begin() + static_cast<ptrdiff_t>(produced) * kAudioChannels);
            }
            if (produced < kChunk) {
                if (sliceReader->failed) {
                    return false;
                }
                sliceOpen = false;
                ++sliceIndex;
            }
            if (pcmOffset > 8192) {
                pcm.erase(pcm.begin(), pcm.begin() + static_cast<ptrdiff_t>(pcmOffset));
                pcmOffset = 0;
            }
        }
        if (pcmOffset > 8192) {
            pcm.erase(pcm.begin(), pcm.begin() + static_cast<ptrdiff_t>(pcmOffset));
            pcmOffset = 0;
        }
        return true;
    }

    bool encodeAudioFrame(int sampleCount, std::string* error)
    {
        if (!fillPcm(static_cast<size_t>(sampleCount))) {
            return fail(error, sliceReader != nullptr && !sliceReader->error.empty()
                                   ? sliceReader->error : std::string("读取音频素材失败"));
        }
        const int result = av_frame_make_writable(audioFrame);
        (void)result;
        av_frame_unref(audioFrame);
        audioFrame->format = audioEncoder->sample_fmt;
        audioFrame->sample_rate = audioEncoder->sample_rate;
        audioFrame->nb_samples = sampleCount;
        av_channel_layout_copy(&audioFrame->ch_layout, &audioEncoder->ch_layout);
        const int allocated = av_frame_get_buffer(audioFrame, 0);
        if (allocated < 0) {
            return fail(error, avError(allocated, "无法分配音频帧"));
        }
        const auto* input = reinterpret_cast<const uint8_t*>(pcm.data() + pcmOffset);
        const int converted = swr_convert(audioResampler.context, audioFrame->extended_data,
                                          sampleCount, &input, sampleCount);
        if (converted < 0) {
            return fail(error, avError(converted, "音频转换失败"));
        }
        pcmOffset += static_cast<size_t>(sampleCount) * kAudioChannels;
        audioFrame->pts = audioSamplesEncoded;
        audioFrame->duration = sampleCount;
        const int sent = avcodec_send_frame(audioEncoder, audioFrame);
        if (sent < 0) {
            return fail(error, avError(sent, "音频编码失败"));
        }
        audioSamplesEncoded += sampleCount;
        return drainEncoder(format, audioEncoder, audioStream, packet, error);
    }

    bool fillAudioTo(int64_t targetSamples, std::string* error)
    {
        int frameSize = audioEncoder->frame_size;
        if (frameSize <= 0) {
            frameSize = 1024;
        }
        while (audioSamplesEncoded < targetSamples) {
            if (!encodeAudioFrame(frameSize, error)) {
                return false;
            }
        }
        return true;
    }
};

HydrocapMediaExportSession::HydrocapMediaExportSession()
    : m_impl(new Impl())
{
}

HydrocapMediaExportSession::~HydrocapMediaExportSession()
{
    delete m_impl;
}

bool HydrocapMediaExportSession::open(const std::string& output, HydrocapExportFormat format,
                                    int width, int height, int fps,
                                    const std::vector<HydrocapAudioSlice>& audioSlices,
                                    std::string* error)
{
    return open(output, format, width, height, fps, audioSlices, HydrocapExportOptions{}, error);
}

bool HydrocapMediaExportSession::open(const std::string& output, HydrocapExportFormat format,
                                    int width, int height, int fps,
                                    const std::vector<HydrocapAudioSlice>& audioSlices,
                                    const HydrocapExportOptions& options, std::string* error)
{
    return m_impl->open(output, format, width, height, fps, audioSlices, options, error);
}

bool HydrocapMediaExportSession::writeFrame(const HydrocapBgraFrame& frame, std::string* error)
{
    if (m_impl->finished || m_impl->format == nullptr) {
        return fail(error, "导出会话未打开");
    }
    if (!m_impl->encodeVideo(frame, error)) {
        return false;
    }
    ++m_impl->frameIndex;
    const int64_t audioTarget = static_cast<int64_t>(
        std::llround(m_impl->frameIndex * double(kAudioRate) / m_impl->fps));
    if (!m_impl->fillAudioTo(audioTarget, error)) {
        return false;
    }
    return true;
}

bool HydrocapMediaExportSession::finish(std::string* error)
{
    if (m_impl->finished || m_impl->format == nullptr) {
        return fail(error, "导出会话未打开");
    }
    if (m_impl->frameIndex > 0) {
        const int64_t audioTarget = static_cast<int64_t>(
            std::llround(m_impl->frameIndex * double(kAudioRate) / m_impl->fps));
        if (!m_impl->fillAudioTo(audioTarget, error)) {
            return false;
        }
    }
    avcodec_send_frame(m_impl->videoEncoder, nullptr);
    if (!drainEncoder(m_impl->format, m_impl->videoEncoder, m_impl->videoStream, m_impl->packet,
                      error)) {
        return false;
    }
    avcodec_send_frame(m_impl->audioEncoder, nullptr);
    if (!drainEncoder(m_impl->format, m_impl->audioEncoder, m_impl->audioStream, m_impl->packet,
                      error)) {
        return false;
    }
    const int result = av_write_trailer(m_impl->format);
    if (result < 0) {
        return fail(error, avError(result, "无法写入输出文件尾"));
    }
    // 关闭文件句柄，否则 Windows 上调用方无法立刻重命名/移动输出文件。
    m_impl->teardown();
    m_impl->finished = true;
    return true;
}

void HydrocapMediaExportSession::abort()
{
    if (m_impl == nullptr) {
        return;
    }
    m_impl->teardown();
    if (!m_impl->outputPath.empty()) {
        std::remove(m_impl->outputPath.c_str());
    }
    m_impl->finished = true;
}

// ─────────────────────────── 解码器 ───────────────────────────

struct HydrocapMediaDecoder::Impl {
    InputFormat format;
    StreamDecoder decoder;
    SwsContextHolder sws;
    AVPacket* packet{nullptr};
    AVFrame* frame{nullptr};
    HydrocapBgraFrame current;
    HydrocapBgraFrame lookahead;
    bool haveCurrent{false};
    bool haveLookahead{false};
    bool eof{false};
    double currentSeconds{0.0};
    double lookaheadSeconds{0.0};
    double nextSourceSeconds{0.0};
    bool hasNextSourceSeconds{false};
    double lastFrameEndSeconds{0.0};
    double lastFrameStartSeconds{0.0};
    bool hasLastFrameStartSeconds{false};
    double startSeconds{0.0};
    int outputWidth{0};
    int outputHeight{0};
    int fps{30};
    int64_t outputIndex{0};
    int64_t decodedCount{0};
    double inputTimeBase{0.0};
    double inputFps{30.0};

    ~Impl()
    {
        close();
    }

    void close()
    {
        freePacket(packet);
        freeFrame(frame);
        packet = nullptr;
        frame = nullptr;
        format.reset();
        // 这两个持有人只在析构里释放"非空指针"，这里把指针置空等于把它们漏掉：
        // sws_getContext 每开一次解码器就申请一次，close() 后再 open() 还会再申请一份。
        freeCodecContext(decoder.context);
        decoder.context = nullptr;
        decoder.streamIndex = -1;
        if (sws.context != nullptr) {
            sws_freeContext(sws.context);
            sws.context = nullptr;
        }
        current = HydrocapBgraFrame();
        lookahead = HydrocapBgraFrame();
        currentSeconds = 0.0;
        lookaheadSeconds = 0.0;
        nextSourceSeconds = 0.0;
        hasNextSourceSeconds = false;
        lastFrameEndSeconds = 0.0;
        lastFrameStartSeconds = 0.0;
        hasLastFrameStartSeconds = false;
        haveCurrent = false;
        haveLookahead = false;
        eof = false;
        outputIndex = 0;
        decodedCount = 0;
        inputFps = 30.0;
    }

    /**
     * @brief 末帧在源里什么时候消失，以容器记录的轨道时长为最可靠的依据。
     *
     * 可变帧率（或最后一帧特别长）的素材里，最后一帧的时长既不等于
     * 1/inputFps，也不等于前面帧的间隔。MP4/MOV 把每帧时长记在样本表里，
     * 解复用后就是 stream->duration，用它来定末帧终点；拿不到时退回按帧率
     * 估算的 lastFrameEndSeconds。
     */
    void useContainerEndForLastFrame()
    {
        if (!hasLastFrameStartSeconds || format == nullptr || decoder.streamIndex < 0) {
            return;
        }
        const AVStream* stream = format->streams[decoder.streamIndex];
        double end = 0.0;
        if (stream->duration != AV_NOPTS_VALUE && stream->duration > 0) {
            const double streamStart = stream->start_time != AV_NOPTS_VALUE
                                           ? stream->start_time * av_q2d(stream->time_base)
                                           : 0.0;
            end = streamStart + stream->duration * av_q2d(stream->time_base);
        }
        if (!(end > lastFrameStartSeconds + 1e-9)
            && format->duration != AV_NOPTS_VALUE && format->duration > 0) {
            end = format->duration / double(AV_TIME_BASE);
        }
        if (end > lastFrameStartSeconds + 1e-9) {
            lastFrameEndSeconds = end;
        }
    }

    /** @brief 解出下一帧放入 current/lookahead；error 非空表示解码失败（而不是正常结束）。 */
    bool decodeNext(std::string& error)
    {
        if (eof) {
            return false;
        }
        while (true) {
            int got = avcodec_receive_frame(decoder.context, frame);
            if (got == 0) {
                break;
            }
            if (got == AVERROR_EOF) {
                useContainerEndForLastFrame();
                eof = true;
                return false;
            }
            if (got != AVERROR(EAGAIN)) {
                error = avError(got, "视频解码失败");
                eof = true;
                return false;
            }
            const int read = av_read_frame(format.get(), packet);
            if (read == AVERROR_EOF) {
                avcodec_send_packet(decoder.context, nullptr);
                continue;
            }
            if (read < 0) {
                error = avError(read, "读取视频素材失败");
                eof = true;
                return false;
            }
            if (packet->stream_index == decoder.streamIndex) {
                const int sent = decoder.send(packet);
                av_packet_unref(packet);
                if (sent < 0) {
                    error = avError(sent, "视频解码失败");
                    eof = true;
                    return false;
                }
            } else {
                av_packet_unref(packet);
            }
        }
        double ts = 0.0;
        if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
            ts = frame->best_effort_timestamp * inputTimeBase;
            nextSourceSeconds = ts;
            hasNextSourceSeconds = true;
        } else if (hasNextSourceSeconds) {
            ts = nextSourceSeconds;
        } else {
            ts = decodedCount / inputFps;
        }
        nextSourceSeconds = ts + 1.0 / inputFps;
        hasNextSourceSeconds = true;
        lastFrameStartSeconds = ts;
        hasLastFrameStartSeconds = true;
        lastFrameEndSeconds = nextSourceSeconds;
        ++decodedCount;
        HydrocapBgraFrame convertedFrame;
        convertedFrame.width = outputWidth;
        convertedFrame.height = outputHeight;
        convertedFrame.pixels.resize(static_cast<size_t>(outputWidth) * outputHeight * 4);
        if (sws.context == nullptr) {
            sws.context = sws_getContext(frame->width, frame->height, AVPixelFormat(frame->format),
                                         outputWidth, outputHeight, AV_PIX_FMT_BGRA,
                                         SWS_BICUBIC, nullptr, nullptr, nullptr);
            if (sws.context == nullptr) {
                av_frame_unref(frame);
                error = "无法创建视频缩放器";
                eof = true;
                return false;
            }
        }
        uint8_t* destination[4] = {convertedFrame.pixels.data(), nullptr, nullptr, nullptr};
        int lines[4] = {outputWidth * 4, 0, 0, 0};
        sws_scale(sws.context, frame->data, frame->linesize, 0, frame->height, destination, lines);
        av_frame_unref(frame);
        if (!haveCurrent) {
            current = std::move(convertedFrame);
            currentSeconds = ts;
            haveCurrent = true;
        } else {
            lookahead = std::move(convertedFrame);
            lookaheadSeconds = ts;
            haveLookahead = true;
        }
        return true;
    }

    bool open(const std::string& path, int width, int height, int outputFps, double start,
              std::string* error)
    {
        // 同一个对象再次 open 时先把上一次的开关全部收干净，否则 format/解码器/
        // 缩放器/AVPacket/AVFrame 都会被新的一份直接覆盖。
        close();
        outputWidth = width;
        outputHeight = height;
        fps = std::max(1, outputFps);
        startSeconds = std::max(0.0, start);
        AVFormatContext* raw = nullptr;
        int code = avformat_open_input(&raw, path.c_str(), nullptr, nullptr);
        if (code < 0) {
            return fail(error, avError(code, "无法打开视频素材"));
        }
        format.reset(raw);
        code = avformat_find_stream_info(format.get(), nullptr);
        if (code < 0) {
            return fail(error, avError(code, "无法读取视频素材信息"));
        }
        const int index = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (!decoder.open(format.get(), index, error)) {
            return false;
        }
        const AVStream* stream = format->streams[index];
        inputTimeBase = av_q2d(stream->time_base);
        AVRational rate = stream->avg_frame_rate;
        if (rate.num <= 0 || rate.den <= 0) {
            rate = stream->r_frame_rate;
        }
        if (rate.num > 0 && rate.den > 0) {
            const double value = av_q2d(rate);
            if (std::isfinite(value) && value > 0.1 && value < 240.0) {
                inputFps = value;
            }
        }
        if (startSeconds > 0.05) {
            const int64_t timestamp = static_cast<int64_t>(startSeconds / inputTimeBase);
            if (av_seek_frame(format.get(), index, timestamp, AVSEEK_FLAG_BACKWARD) >= 0) {
                avcodec_flush_buffers(decoder.context);
            }
        }
        packet = av_packet_alloc();
        frame = av_frame_alloc();
        if (packet == nullptr || frame == nullptr) {
            return fail(error, "内存不足");
        }
        return true;
    }
};

HydrocapMediaDecoder::HydrocapMediaDecoder()
    : m_impl(new Impl())
{
}

HydrocapMediaDecoder::~HydrocapMediaDecoder()
{
    delete m_impl;
}

bool HydrocapMediaDecoder::open(const std::string& path, int width, int height, int fps,
                              double startSeconds, std::string* error)
{
    return m_impl->open(path, width, height, fps, startSeconds, error);
}

HydrocapMediaDecoder::ReadResult HydrocapMediaDecoder::read(HydrocapBgraFrame& frame, std::string* error)
{
    if (m_impl == nullptr || m_impl->decoder.context == nullptr) {
        // 还没 open 或已 close：没有可给的帧，不能拿空上下文去调 avcodec_receive_frame。
        return ReadResult::End;
    }
    Impl& impl = *m_impl;
    const double target = impl.startSeconds + impl.outputIndex / double(impl.fps);
    while (true) {
        if (!impl.haveLookahead) {
            // 原因写进本地串：调用方可以不关心 error，但解码失败仍必须是 Error，
            // 不能因为 error==nullptr 就把"坏了"当成"放完了"。
            std::string message;
            const bool ok = impl.decodeNext(message);
            if (!ok) {
                if (!message.empty()) {
                    if (error != nullptr) {
                        *error = message;
                    }
                    return ReadResult::Error;
                }
                // 源素材已经解不出新帧。current 仍是最后一个有效帧：只要目标时刻还落在
                // 它自己的显示时段内（输出帧率高于素材帧率时需要这样保持），就继续给帧；
                // 时段过去后返回 End——否则只要出过一帧，read() 就永远返回 Frame，
                // ReadResult::End 实际不可达，最后一帧会被无限重复。
                if (impl.haveCurrent && target >= impl.lastFrameEndSeconds - 1e-6) {
                    return ReadResult::End;
                }
                break;
            }
        }
        if (impl.haveLookahead && impl.lookaheadSeconds <= target + 1e-6) {
            impl.current = std::move(impl.lookahead);
            impl.currentSeconds = impl.lookaheadSeconds;
            impl.haveCurrent = true;
            impl.haveLookahead = false;
            continue;
        }
        if (!impl.haveCurrent && impl.haveLookahead) {
            impl.current = std::move(impl.lookahead);
            impl.currentSeconds = impl.lookaheadSeconds;
            impl.haveCurrent = true;
            impl.haveLookahead = false;
        }
        break;
    }
    if (!impl.haveCurrent) {
        return ReadResult::End;
    }
    frame.width = impl.current.width;
    frame.height = impl.current.height;
    frame.pixels = impl.current.pixels;
    ++impl.outputIndex;
    return ReadResult::Frame;
}

void HydrocapMediaDecoder::close()
{
    if (m_impl != nullptr) {
        m_impl->close();
    }
}

namespace {

struct OutputFormatCloser {
    void operator()(AVFormatContext* context) const
    {
        if (context != nullptr) {
            if (context->pb != nullptr) {
                avio_closep(&context->pb);
            }
            avformat_free_context(context);
        }
    }
};
using OutputFormat = std::unique_ptr<AVFormatContext, OutputFormatCloser>;

struct AudioFifo {
    std::vector<int16_t> samples;
    size_t offset{0};
    int64_t sent{0};

    int framesAvailable() const
    {
        return static_cast<int>((samples.size() - offset) / kAudioChannels);
    }

    void append(const std::vector<int16_t>& source, int frames)
    {
        samples.insert(samples.end(), source.begin(),
                       source.begin() + static_cast<ptrdiff_t>(frames) * kAudioChannels);
    }

    const int16_t* head() const
    {
        return samples.data() + offset;
    }

    void consume(int frames)
    {
        offset += static_cast<size_t>(frames) * kAudioChannels;
        sent += frames;
        if (offset > 16384) {
            samples.erase(samples.begin(), samples.begin() + static_cast<ptrdiff_t>(offset));
            offset = 0;
        }
    }
};

bool encodeAudioFromFifo(AVFormatContext* format, AVCodecContext* encoder, AVStream* stream,
                         SwrContext* swr, AudioFifo& fifo, AVFrame* frame, AVPacket* packet,
                         int sampleCount, bool padSilence, std::string* error)
{
    if (fifo.framesAvailable() < sampleCount) {
        if (!padSilence) {
            return true;
        }
        const int missing = sampleCount - fifo.framesAvailable();
        fifo.samples.insert(fifo.samples.end(), static_cast<size_t>(missing) * kAudioChannels,
                            int16_t{0});
    }
    av_frame_unref(frame);
    frame->format = encoder->sample_fmt;
    frame->sample_rate = encoder->sample_rate;
    frame->nb_samples = sampleCount;
    av_channel_layout_copy(&frame->ch_layout, &encoder->ch_layout);
    const int allocated = av_frame_get_buffer(frame, 0);
    if (allocated < 0) {
        return fail(error, avError(allocated, "无法分配音频帧"));
    }
    const auto* source = reinterpret_cast<const uint8_t*>(fifo.head());
    const int converted = swr_convert(swr, frame->extended_data, sampleCount, &source,
                                      sampleCount);
    if (converted < 0) {
        return fail(error, avError(converted, "音频转换失败"));
    }
    frame->pts = fifo.sent;
    frame->duration = sampleCount;
    const int sent = avcodec_send_frame(encoder, frame);
    if (sent < 0) {
        return fail(error, avError(sent, "音频编码失败"));
    }
    fifo.consume(sampleCount);
    return drainEncoder(format, encoder, stream, packet, error);
}

bool chooseScaling(int sourceWidth, int sourceHeight, int maxWidth, int maxHeight,
                   int& targetWidth, int& targetHeight)
{
    if (sourceWidth <= 0 || sourceHeight <= 0) {
        return false;
    }
    const double scale = std::min(1.0, std::min(double(maxWidth) / sourceWidth,
                                                double(maxHeight) / sourceHeight));
    targetWidth = std::max(2, int(std::lround(sourceWidth * scale)) & ~1);
    targetHeight = std::max(2, int(std::lround(sourceHeight * scale)) & ~1);
    return true;
}

} // namespace

bool HydrocapMediaEngine::makePreviewProxy(const std::string& input, const std::string& output,
                                         const std::function<bool()>& cancelled,
                                         std::string* error)
{
    AVFormatContext* raw = nullptr;
    int code = avformat_open_input(&raw, input.c_str(), nullptr, nullptr);
    if (code < 0) {
        return fail(error, avError(code, "无法打开视频素材"));
    }
    InputFormat format(raw);
    code = avformat_find_stream_info(format.get(), nullptr);
    if (code < 0) {
        return fail(error, avError(code, "无法读取视频素材信息"));
    }
    const int videoIndex = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1,
                                               nullptr, 0);
    if (videoIndex < 0) {
        return fail(error, "素材中没有视频流");
    }
    const int audioIndex = av_find_best_stream(format.get(), AVMEDIA_TYPE_AUDIO, -1, -1,
                                               nullptr, 0);
    StreamDecoder videoDecoder;
    if (!videoDecoder.open(format.get(), videoIndex, error)) {
        return false;
    }
    StreamDecoder audioDecoder;
    if (audioIndex >= 0 && !audioDecoder.open(format.get(), audioIndex, error)) {
        return false;
    }
    const AVStream* sourceVideo = format->streams[videoIndex];
    int width = 0;
    int height = 0;
    if (!chooseScaling(sourceVideo->codecpar->width, sourceVideo->codecpar->height, 1280, 720,
                       width, height)) {
        return fail(error, "视频流分辨率无效");
    }
    AVRational rate = sourceVideo->avg_frame_rate;
    if (rate.num <= 0 || rate.den <= 0) {
        rate = sourceVideo->r_frame_rate;
    }
    double fpsValue = (rate.num > 0 && rate.den > 0) ? av_q2d(rate) : 30.0;
    if (!std::isfinite(fpsValue) || fpsValue <= 0.1 || fpsValue > 240.0) {
        fpsValue = 30.0;
    }
    const int fps = std::max(1, int(std::lround(fpsValue)));

    AVFormatContext* outRaw = nullptr;
    code = avformat_alloc_output_context2(&outRaw, nullptr, nullptr, output.c_str());
    if (code < 0 || outRaw == nullptr) {
        return fail(error, avError(code, "无法创建预览输出文件"));
    }
    OutputFormat out(outRaw);
    auto abortOutput = [&](const std::string& message) {
        out.reset();
        std::remove(output.c_str());
        return fail(error, message);
    };
    const AVCodec* videoCodec = findEncoderByName("mpeg4");
    if (videoCodec == nullptr) {
        videoCodec = pickVideoEncoder(false);
    }
    AVCodecContext* videoEncoder = nullptr;
    if (!openVideoEncoder(videoCodec, width, height, AVRational{1, fps}, AVRational{fps, 1},
                          out.get(), false, videoEncoder, error)) {
        return abortOutput(error != nullptr ? *error : std::string("无法打开视频编码器"));
    }
    std::unique_ptr<AVCodecContext, decltype(&freeCodecContext)> vencHolder(videoEncoder,
                                                                            freeCodecContext);
    AVCodecContext* audioEncoder = nullptr;
    std::unique_ptr<AVCodecContext, decltype(&freeCodecContext)> aencHolder(nullptr,
                                                                            freeCodecContext);
    if (audioIndex >= 0) {
        const AVCodec* audioCodec = findEncoderByName("aac");
        if (!openAudioEncoder(audioCodec, out.get(), audioEncoder, error)) {
            return abortOutput(error != nullptr ? *error : std::string("无法打开音频编码器"));
        }
        aencHolder.reset(audioEncoder);
    }
    AVStream* videoStream = avformat_new_stream(out.get(), nullptr);
    if (videoStream == nullptr) {
        return abortOutput("无法创建视频流");
    }
    videoStream->time_base = videoEncoder->time_base;
    videoStream->avg_frame_rate = AVRational{fps, 1};
    videoStream->r_frame_rate = AVRational{fps, 1};
    code = avcodec_parameters_from_context(videoStream->codecpar, videoEncoder);
    if (code < 0) {
        return abortOutput(avError(code, "无法写入视频流参数"));
    }
    AVStream* audioStream = nullptr;
    if (audioIndex >= 0) {
        audioStream = avformat_new_stream(out.get(), nullptr);
        if (audioStream == nullptr) {
            return abortOutput("无法创建音频流");
        }
        audioStream->time_base = audioEncoder->time_base;
        code = avcodec_parameters_from_context(audioStream->codecpar, audioEncoder);
        if (code < 0) {
            return abortOutput(avError(code, "无法写入音频流参数"));
        }
    }
    code = avio_open(&out->pb, output.c_str(), AVIO_FLAG_WRITE);
    if (code < 0) {
        return abortOutput(avError(code, "无法创建预览输出文件"));
    }
    AVDictionary* headerOptions = nullptr;
    const std::string suffix = output.size() > 4 ? output.substr(output.size() - 4) : std::string();
    if (suffix == ".mp4" || suffix == ".mov") {
        av_dict_set(&headerOptions, "movflags", "+faststart", 0);
    }
    code = avformat_write_header(out.get(), &headerOptions);
    av_dict_free(&headerOptions);
    if (code < 0) {
        return abortOutput(avError(code, "无法写入预览文件头"));
    }

    SwsContextHolder sws;
    if (!sws.open(videoDecoder.context->width, videoDecoder.context->height,
                  videoDecoder.context->pix_fmt, width, height, AV_PIX_FMT_YUV420P)) {
        return abortOutput("无法创建视频转换器");
    }
    AVFrame* videoFrame = av_frame_alloc();
    AVFrame* sourceFrame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();
    std::unique_ptr<AVFrame, decltype(&freeFrame)> videoFrameHolder(videoFrame, freeFrame);
    std::unique_ptr<AVFrame, decltype(&freeFrame)> sourceFrameHolder(sourceFrame, freeFrame);
    std::unique_ptr<AVPacket, decltype(&freePacket)> packetHolder(packet, freePacket);
    AVFrame* audioFrame = av_frame_alloc();
    std::unique_ptr<AVFrame, decltype(&freeFrame)> audioFrameHolder(audioFrame, freeFrame);
    if (videoFrame == nullptr || sourceFrame == nullptr || packet == nullptr
        || audioFrame == nullptr) {
        return abortOutput("内存不足");
    }
    videoFrame->format = AV_PIX_FMT_YUV420P;
    videoFrame->width = width;
    videoFrame->height = height;
    code = av_frame_get_buffer(videoFrame, 0);
    if (code < 0) {
        return abortOutput(avError(code, "无法分配视频帧"));
    }
    const double videoTimeBase = av_q2d(sourceVideo->time_base);
    int64_t lastVideoPts = -1;
    int64_t videoFallback = 0;
    auto sendDecodedVideo = [&](AVFrame* decoded, int64_t& lastPts) -> bool {
        double seconds = 0.0;
        if (decoded->best_effort_timestamp != AV_NOPTS_VALUE) {
            seconds = decoded->best_effort_timestamp * videoTimeBase;
        } else {
            seconds = videoFallback / fps;
        }
        ++videoFallback;
        int64_t pts = std::llround(std::max(0.0, seconds) * fps);
        if (pts <= lastPts) {
            pts = lastPts + 1;
        }
        lastPts = pts;
        const int writable = av_frame_make_writable(videoFrame);
        if (writable < 0) {
            return fail(error, avError(writable, "无法写入视频帧"));
        }
        sws_scale(sws.context, decoded->data, decoded->linesize, 0, decoded->height,
                  videoFrame->data, videoFrame->linesize);
        videoFrame->pts = pts;
        videoFrame->duration = 1;
        const int sent = avcodec_send_frame(videoEncoder, videoFrame);
        if (sent < 0) {
            return fail(error, avError(sent, "视频编码失败"));
        }
        return drainEncoder(out.get(), videoEncoder, videoStream, packet, error);
    };

    Resampler decodeResampler;
    Resampler encodeResampler;
    AudioFifo fifo;
    if (audioIndex >= 0) {
        const AVChannelLayout stereo = stereoLayout();
        if (!decodeResampler.open(audioDecoder.context->ch_layout,
                                  audioDecoder.context->sample_fmt,
                                  audioDecoder.context->sample_rate, stereo, AV_SAMPLE_FMT_S16,
                                  kAudioRate, error)) {
            return abortOutput(error != nullptr ? *error : std::string("无法创建音频重采样器"));
        }
        if (!encodeResampler.open(stereo, AV_SAMPLE_FMT_S16, kAudioRate, audioEncoder->ch_layout,
                                  audioEncoder->sample_fmt, audioEncoder->sample_rate, error)) {
            return abortOutput(error != nullptr ? *error : std::string("无法创建音频重采样器"));
        }
    }
    auto feedAudioFrame = [&](AVFrame* decoded) -> bool {
        const int capacity = static_cast<int>(av_rescale_rnd(
            swr_get_delay(decodeResampler.context, audioDecoder.context->sample_rate)
                + decoded->nb_samples,
            kAudioRate, audioDecoder.context->sample_rate, AV_ROUND_UP));
        std::vector<int16_t> converted(static_cast<size_t>(std::max(1, capacity))
                                       * kAudioChannels);
        uint8_t* outputBuffers[1] = {reinterpret_cast<uint8_t*>(converted.data())};
        const int got = swr_convert(decodeResampler.context, outputBuffers, capacity,
                                    const_cast<const uint8_t**>(decoded->extended_data),
                                    decoded->nb_samples);
        if (got < 0) {
            return fail(error, avError(got, "音频重采样失败"));
        }
        fifo.append(converted, got);
        int frameSize = audioEncoder->frame_size;
        if (frameSize <= 0) {
            frameSize = 1024;
        }
        while (fifo.framesAvailable() >= frameSize) {
            if (!encodeAudioFromFifo(out.get(), audioEncoder, audioStream,
                                     encodeResampler.context, fifo, audioFrame, packet,
                                     frameSize, false, error)) {
                return false;
            }
        }
        return true;
    };
    auto flushAudio = [&]() -> bool {
        if (audioIndex < 0) {
            return true;
        }
        int frameSize = audioEncoder->frame_size;
        if (frameSize <= 0) {
            frameSize = 1024;
        }
        if (fifo.framesAvailable() > 0) {
            if (!encodeAudioFromFifo(out.get(), audioEncoder, audioStream,
                                     encodeResampler.context, fifo, audioFrame, packet,
                                     frameSize, true, error)) {
                return false;
            }
        }
        avcodec_send_frame(audioEncoder, nullptr);
        return drainEncoder(out.get(), audioEncoder, audioStream, packet, error);
    };

    bool failed = false;
    std::string failure;
    while (!failed) {
        if (cancelled && cancelled()) {
            failure = "已取消";
            failed = true;
            break;
        }
        const int read = av_read_frame(format.get(), packet);
        if (read == AVERROR_EOF) {
            break;
        }
        if (read < 0) {
            failure = avError(read, "读取视频素材失败");
            failed = true;
            break;
        }
        if (packet->stream_index == videoIndex) {
            if (videoDecoder.send(packet) < 0) {
                av_packet_unref(packet);
                failure = "视频解码失败";
                failed = true;
                break;
            }
            av_packet_unref(packet);
            while (!failed) {
                const int got = avcodec_receive_frame(videoDecoder.context, sourceFrame);
                if (got == AVERROR(EAGAIN) || got == AVERROR_EOF) {
                    break;
                }
                if (got < 0) {
                    failure = avError(got, "视频解码失败");
                    failed = true;
                    break;
                }
                if (!sendDecodedVideo(sourceFrame, lastVideoPts)) {
                    failure = error != nullptr ? *error : std::string("视频编码失败");
                    failed = true;
                }
                av_frame_unref(sourceFrame);
                if (failed) {
                    break;
                }
            }
        } else if (audioIndex >= 0 && packet->stream_index == audioIndex) {
            if (audioDecoder.send(packet) < 0) {
                av_packet_unref(packet);
                failure = "音频解码失败";
                failed = true;
                break;
            }
            av_packet_unref(packet);
            while (!failed) {
                const int got = avcodec_receive_frame(audioDecoder.context, sourceFrame);
                if (got == AVERROR(EAGAIN) || got == AVERROR_EOF) {
                    break;
                }
                if (got < 0) {
                    failure = avError(got, "音频解码失败");
                    failed = true;
                    break;
                }
                if (!feedAudioFrame(sourceFrame)) {
                    failure = error != nullptr ? *error : std::string("音频处理失败");
                    failed = true;
                }
                av_frame_unref(sourceFrame);
                if (failed) {
                    break;
                }
            }
        } else {
            av_packet_unref(packet);
        }
    }
    if (!failed) {
        videoDecoder.send(nullptr);
        while (!failed) {
            const int got = avcodec_receive_frame(videoDecoder.context, sourceFrame);
            if (got == AVERROR_EOF || got == AVERROR(EAGAIN)) {
                break;
            }
            if (got < 0) {
                failure = avError(got, "视频解码失败");
                failed = true;
                break;
            }
            if (!sendDecodedVideo(sourceFrame, lastVideoPts)) {
                failure = error != nullptr ? *error : std::string("视频编码失败");
                failed = true;
            }
            av_frame_unref(sourceFrame);
        }
    }
    if (!failed && audioIndex >= 0) {
        audioDecoder.send(nullptr);
        while (!failed) {
            const int got = avcodec_receive_frame(audioDecoder.context, sourceFrame);
            if (got == AVERROR_EOF || got == AVERROR(EAGAIN)) {
                break;
            }
            if (got < 0) {
                failure = avError(got, "音频解码失败");
                failed = true;
                break;
            }
            if (!feedAudioFrame(sourceFrame)) {
                failure = error != nullptr ? *error : std::string("音频处理失败");
                failed = true;
            }
            av_frame_unref(sourceFrame);
        }
    }
    if (!failed) {
        avcodec_send_frame(videoEncoder, nullptr);
        if (!drainEncoder(out.get(), videoEncoder, videoStream, packet, error)) {
            failure = error != nullptr ? *error : std::string("视频编码失败");
            failed = true;
        }
    }
    if (!failed && !flushAudio()) {
        failure = error != nullptr ? *error : std::string("音频编码失败");
        failed = true;
    }
    if (!failed) {
        code = av_write_trailer(out.get());
        if (code < 0) {
            failure = avError(code, "无法写入预览文件尾");
            failed = true;
        }
    }
    if (failed) {
        return abortOutput(failure);
    }
    return true;
}

bool HydrocapMediaEngine::burnSubtitles(const std::string& input, const std::string& srtPath,
                                      const std::string& style, const std::string& output,
                                      const std::function<bool()>& cancelled,
                                      std::string* error)
{
    if (!std::ifstream(srtPath).good()) {
        return fail(error, "找不到字幕文件");
    }
    AVFormatContext* raw = nullptr;
    int code = avformat_open_input(&raw, input.c_str(), nullptr, nullptr);
    if (code < 0) {
        return fail(error, avError(code, "无法打开视频素材"));
    }
    InputFormat format(raw);
    code = avformat_find_stream_info(format.get(), nullptr);
    if (code < 0) {
        return fail(error, avError(code, "无法读取视频素材信息"));
    }
    const int videoIndex = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1,
                                               nullptr, 0);
    if (videoIndex < 0) {
        return fail(error, "素材中没有视频流");
    }
    const int audioIndex = av_find_best_stream(format.get(), AVMEDIA_TYPE_AUDIO, -1, -1,
                                               nullptr, 0);
    StreamDecoder videoDecoder;
    if (!videoDecoder.open(format.get(), videoIndex, error)) {
        return false;
    }
    StreamDecoder audioDecoder;
    if (audioIndex >= 0 && !audioDecoder.open(format.get(), audioIndex, error)) {
        return false;
    }
    const AVStream* sourceVideo = format->streams[videoIndex];
    const int width = sourceVideo->codecpar->width;
    const int height = sourceVideo->codecpar->height;
    if (width <= 0 || height <= 0) {
        return fail(error, "视频流分辨率无效");
    }
    AVRational rate = sourceVideo->avg_frame_rate;
    if (rate.num <= 0 || rate.den <= 0) {
        rate = sourceVideo->r_frame_rate;
    }
    if (rate.num <= 0 || rate.den <= 0) {
        rate = AVRational{30, 1};
    }

    AVFormatContext* outRaw = nullptr;
    code = avformat_alloc_output_context2(&outRaw, nullptr, nullptr, output.c_str());
    if (code < 0 || outRaw == nullptr) {
        return fail(error, avError(code, "无法创建字幕输出文件"));
    }
    OutputFormat out(outRaw);
    auto abortOutput = [&](const std::string& message) {
        out.reset();
        std::remove(output.c_str());
        return fail(error, message);
    };
    AVCodecContext* videoEncoder = nullptr;
    if (!openVideoEncoder(pickVideoEncoder(false), width, height, sourceVideo->time_base, rate,
                          out.get(), false, videoEncoder, error)) {
        return abortOutput(error != nullptr ? *error : std::string("无法打开视频编码器"));
    }
    std::unique_ptr<AVCodecContext, decltype(&freeCodecContext)> vencHolder(videoEncoder,
                                                                            freeCodecContext);
    AVCodecContext* audioEncoder = nullptr;
    std::unique_ptr<AVCodecContext, decltype(&freeCodecContext)> aencHolder(nullptr,
                                                                            freeCodecContext);
    if (audioIndex >= 0) {
        if (!openAudioEncoder(pickAudioEncoder(false), out.get(), audioEncoder, error)) {
            return abortOutput(error != nullptr ? *error : std::string("无法打开音频编码器"));
        }
        aencHolder.reset(audioEncoder);
    }
    AVStream* videoStream = avformat_new_stream(out.get(), nullptr);
    if (videoStream == nullptr) {
        return abortOutput("无法创建视频流");
    }
    videoStream->time_base = videoEncoder->time_base;
    videoStream->avg_frame_rate = rate;
    videoStream->r_frame_rate = rate;
    code = avcodec_parameters_from_context(videoStream->codecpar, videoEncoder);
    if (code < 0) {
        return abortOutput(avError(code, "无法写入视频流参数"));
    }
    AVStream* audioStream = nullptr;
    if (audioIndex >= 0) {
        audioStream = avformat_new_stream(out.get(), nullptr);
        if (audioStream == nullptr) {
            return abortOutput("无法创建音频流");
        }
        audioStream->time_base = audioEncoder->time_base;
        code = avcodec_parameters_from_context(audioStream->codecpar, audioEncoder);
        if (code < 0) {
            return abortOutput(avError(code, "无法写入音频流参数"));
        }
    }
    code = avio_open(&out->pb, output.c_str(), AVIO_FLAG_WRITE);
    if (code < 0) {
        return abortOutput(avError(code, "无法创建字幕输出文件"));
    }
    AVDictionary* headerOptions = nullptr;
    const std::string suffix = output.size() > 4 ? output.substr(output.size() - 4) : std::string();
    if (suffix == ".mp4" || suffix == ".mov") {
        av_dict_set(&headerOptions, "movflags", "+faststart", 0);
    }
    code = avformat_write_header(out.get(), &headerOptions);
    av_dict_free(&headerOptions);
    if (code < 0) {
        return abortOutput(avError(code, "无法写入字幕文件头"));
    }

    // 视频滤镜：源帧缓冲 → subtitles（libass）→ 帧缓冲。
    AVFilterGraph* rawGraph = avfilter_graph_alloc();
    if (rawGraph == nullptr) {
        return abortOutput("内存不足");
    }
    std::unique_ptr<AVFilterGraph, FilterGraphCloser> graph(rawGraph);
    AVFilterContext* videoSource = nullptr;
    AVFilterContext* subtitles = nullptr;
    AVFilterContext* videoSink = nullptr;
    AVRational sar = sourceVideo->sample_aspect_ratio;
    if (sar.num <= 0 || sar.den <= 0) {
        sar = AVRational{1, 1};
    }
    char sourceArgs[256] = {};
    std::snprintf(sourceArgs, sizeof(sourceArgs),
                  "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d", width,
                  height, int(videoDecoder.context->pix_fmt), sourceVideo->time_base.num,
                  sourceVideo->time_base.den, sar.num, sar.den);
    code = avfilter_graph_create_filter(&videoSource, avfilter_get_by_name("buffer"), "video_in",
                                        sourceArgs, nullptr, graph.get());
    if (code < 0) {
        return abortOutput(avError(code, "无法创建字幕滤镜输入"));
    }
    const AVFilter* subtitlesFilter = avfilter_get_by_name("subtitles");
    if (subtitlesFilter == nullptr) {
        return abortOutput("当前 FFmpeg 动态库缺少字幕滤镜（libass）");
    }
    subtitles = avfilter_graph_alloc_filter(graph.get(), subtitlesFilter, "subs");
    if (subtitles == nullptr) {
        return abortOutput("无法创建字幕滤镜");
    }
    code = av_opt_set(subtitles->priv, "filename", srtPath.c_str(), AV_OPT_SEARCH_CHILDREN);
    if (code >= 0 && !style.empty()) {
        code = av_opt_set(subtitles->priv, "force_style", style.c_str(), AV_OPT_SEARCH_CHILDREN);
    }
    if (code >= 0) {
        code = avfilter_init_str(subtitles, nullptr);
    }
    if (code < 0) {
        return abortOutput(avError(code, "无法创建字幕滤镜"));
    }
    code = avfilter_graph_create_filter(&videoSink, avfilter_get_by_name("buffersink"),
                                        "video_out", nullptr, nullptr, graph.get());
    if (code < 0) {
        return abortOutput(avError(code, "无法创建字幕滤镜输出"));
    }
    if (avfilter_link(videoSource, 0, subtitles, 0) < 0
        || avfilter_link(subtitles, 0, videoSink, 0) < 0) {
        return abortOutput("无法连接字幕滤镜");
    }
    code = avfilter_graph_config(graph.get(), nullptr);
    if (code < 0) {
        return abortOutput(avError(code, "无法初始化字幕滤镜"));
    }

    AVFrame* sourceFrame = av_frame_alloc();
    AVFrame* filteredFrame = av_frame_alloc();
    AVFrame* encodeFrame = av_frame_alloc();
    AVFrame* audioFrame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();
    std::unique_ptr<AVFrame, decltype(&freeFrame)> sourceFrameHolder(sourceFrame, freeFrame);
    std::unique_ptr<AVFrame, decltype(&freeFrame)> filteredFrameHolder(filteredFrame, freeFrame);
    std::unique_ptr<AVFrame, decltype(&freeFrame)> encodeFrameHolder(encodeFrame, freeFrame);
    std::unique_ptr<AVFrame, decltype(&freeFrame)> audioFrameHolder(audioFrame, freeFrame);
    std::unique_ptr<AVPacket, decltype(&freePacket)> packetHolder(packet, freePacket);
    if (sourceFrame == nullptr || filteredFrame == nullptr || encodeFrame == nullptr
        || audioFrame == nullptr || packet == nullptr) {
        return abortOutput("内存不足");
    }
    encodeFrame->format = AV_PIX_FMT_YUV420P;
    encodeFrame->width = width;
    encodeFrame->height = height;
    code = av_frame_get_buffer(encodeFrame, 0);
    if (code < 0) {
        return abortOutput(avError(code, "无法分配视频帧"));
    }
    SwsContextHolder sws;
    bool swsReady = false;
    int64_t fallbackPts = 0;
    auto encodeFilteredFrame = [&]() -> bool {
        if (!swsReady) {
            if (!sws.open(filteredFrame->width, filteredFrame->height,
                          static_cast<AVPixelFormat>(filteredFrame->format), width, height,
                          AV_PIX_FMT_YUV420P)) {
                return fail(error, "无法创建视频转换器");
            }
            swsReady = true;
        }
        const int writable = av_frame_make_writable(encodeFrame);
        if (writable < 0) {
            return fail(error, avError(writable, "无法写入视频帧"));
        }
        sws_scale(sws.context, filteredFrame->data, filteredFrame->linesize, 0,
                  filteredFrame->height, encodeFrame->data, encodeFrame->linesize);
        if (filteredFrame->pts != AV_NOPTS_VALUE) {
            encodeFrame->pts = av_rescale_q(filteredFrame->pts,
                                            av_buffersink_get_time_base(videoSink),
                                            videoEncoder->time_base);
        } else {
            encodeFrame->pts = fallbackPts;
        }
        fallbackPts = encodeFrame->pts + 1;
        if (filteredFrame->duration > 0) {
            encodeFrame->duration = av_rescale_q(filteredFrame->duration,
                                                 av_buffersink_get_time_base(videoSink),
                                                 videoEncoder->time_base);
        }
        const int sent = avcodec_send_frame(videoEncoder, encodeFrame);
        if (sent < 0) {
            return fail(error, avError(sent, "视频编码失败"));
        }
        return drainEncoder(out.get(), videoEncoder, videoStream, packet, error);
    };
    auto drainFiltered = [&]() -> bool {
        while (true) {
            const int got = av_buffersink_get_frame(videoSink, filteredFrame);
            if (got == AVERROR(EAGAIN) || got == AVERROR_EOF) {
                return true;
            }
            if (got < 0) {
                return fail(error, avError(got, "读取字幕滤镜结果失败"));
            }
            const bool ok = encodeFilteredFrame();
            av_frame_unref(filteredFrame);
            if (!ok) {
                return false;
            }
        }
    };

    Resampler decodeResampler;
    Resampler encodeResampler;
    AudioFifo fifo;
    if (audioIndex >= 0) {
        const AVChannelLayout stereo = stereoLayout();
        if (!decodeResampler.open(audioDecoder.context->ch_layout,
                                  audioDecoder.context->sample_fmt,
                                  audioDecoder.context->sample_rate, stereo, AV_SAMPLE_FMT_S16,
                                  kAudioRate, error)) {
            return abortOutput(error != nullptr ? *error : std::string("无法创建音频重采样器"));
        }
        if (!encodeResampler.open(stereo, AV_SAMPLE_FMT_S16, kAudioRate, audioEncoder->ch_layout,
                                  audioEncoder->sample_fmt, audioEncoder->sample_rate, error)) {
            return abortOutput(error != nullptr ? *error : std::string("无法创建音频重采样器"));
        }
    }
    auto feedAudio = [&](AVFrame* decoded) -> bool {
        const int capacity = static_cast<int>(av_rescale_rnd(
            swr_get_delay(decodeResampler.context, audioDecoder.context->sample_rate)
                + decoded->nb_samples,
            kAudioRate, audioDecoder.context->sample_rate, AV_ROUND_UP));
        std::vector<int16_t> converted(static_cast<size_t>(std::max(1, capacity))
                                       * kAudioChannels);
        uint8_t* outputBuffers[1] = {reinterpret_cast<uint8_t*>(converted.data())};
        const int got = swr_convert(decodeResampler.context, outputBuffers, capacity,
                                    const_cast<const uint8_t**>(decoded->extended_data),
                                    decoded->nb_samples);
        if (got < 0) {
            return fail(error, avError(got, "音频重采样失败"));
        }
        fifo.append(converted, got);
        int frameSize = audioEncoder->frame_size;
        if (frameSize <= 0) {
            frameSize = 1024;
        }
        while (fifo.framesAvailable() >= frameSize) {
            if (!encodeAudioFromFifo(out.get(), audioEncoder, audioStream,
                                     encodeResampler.context, fifo, audioFrame, packet,
                                     frameSize, false, error)) {
                return false;
            }
        }
        return true;
    };
    auto flushAudio = [&]() -> bool {
        if (audioIndex < 0) {
            return true;
        }
        int frameSize = audioEncoder->frame_size;
        if (frameSize <= 0) {
            frameSize = 1024;
        }
        if (fifo.framesAvailable() > 0) {
            if (!encodeAudioFromFifo(out.get(), audioEncoder, audioStream,
                                     encodeResampler.context, fifo, audioFrame, packet,
                                     frameSize, true, error)) {
                return false;
            }
        }
        avcodec_send_frame(audioEncoder, nullptr);
        return drainEncoder(out.get(), audioEncoder, audioStream, packet, error);
    };

    std::string failure;
    bool failed = false;
    while (!failed) {
        if (cancelled && cancelled()) {
            failure = "已取消";
            failed = true;
            break;
        }
        const int read = av_read_frame(format.get(), packet);
        if (read == AVERROR_EOF) {
            break;
        }
        if (read < 0) {
            failure = avError(read, "读取视频素材失败");
            failed = true;
            break;
        }
        if (packet->stream_index == videoIndex) {
            if (videoDecoder.send(packet) < 0) {
                av_packet_unref(packet);
                failure = "视频解码失败";
                failed = true;
                break;
            }
            av_packet_unref(packet);
            while (!failed) {
                const int got = avcodec_receive_frame(videoDecoder.context, sourceFrame);
                if (got == AVERROR(EAGAIN) || got == AVERROR_EOF) {
                    break;
                }
                if (got < 0) {
                    failure = avError(got, "视频解码失败");
                    failed = true;
                    break;
                }
                const int added = av_buffersrc_add_frame_flags(videoSource, sourceFrame,
                                                               AV_BUFFERSRC_FLAG_KEEP_REF);
                if (added < 0) {
                    failure = avError(added, "字幕滤镜处理失败");
                    failed = true;
                    av_frame_unref(sourceFrame);
                    break;
                }
                av_frame_unref(sourceFrame);
                if (!drainFiltered()) {
                    failure = error != nullptr ? *error : std::string("视频编码失败");
                    failed = true;
                    break;
                }
            }
        } else if (audioIndex >= 0 && packet->stream_index == audioIndex) {
            if (audioDecoder.send(packet) < 0) {
                av_packet_unref(packet);
                failure = "音频解码失败";
                failed = true;
                break;
            }
            av_packet_unref(packet);
            while (!failed) {
                const int got = avcodec_receive_frame(audioDecoder.context, sourceFrame);
                if (got == AVERROR(EAGAIN) || got == AVERROR_EOF) {
                    break;
                }
                if (got < 0) {
                    failure = avError(got, "音频解码失败");
                    failed = true;
                    break;
                }
                if (!feedAudio(sourceFrame)) {
                    failure = error != nullptr ? *error : std::string("音频处理失败");
                    failed = true;
                }
                av_frame_unref(sourceFrame);
                if (failed) {
                    break;
                }
            }
        } else {
            av_packet_unref(packet);
        }
    }
    if (!failed) {
        videoDecoder.send(nullptr);
        while (!failed) {
            const int got = avcodec_receive_frame(videoDecoder.context, sourceFrame);
            if (got == AVERROR_EOF || got == AVERROR(EAGAIN)) {
                break;
            }
            if (got < 0) {
                failure = avError(got, "视频解码失败");
                failed = true;
                break;
            }
            const int added = av_buffersrc_add_frame_flags(videoSource, sourceFrame,
                                                           AV_BUFFERSRC_FLAG_KEEP_REF);
            av_frame_unref(sourceFrame);
            if (added < 0) {
                failure = avError(added, "字幕滤镜处理失败");
                failed = true;
                break;
            }
            if (!drainFiltered()) {
                failure = error != nullptr ? *error : std::string("视频编码失败");
                failed = true;
                break;
            }
        }
    }
    if (!failed && audioIndex >= 0) {
        audioDecoder.send(nullptr);
        while (!failed) {
            const int got = avcodec_receive_frame(audioDecoder.context, sourceFrame);
            if (got == AVERROR_EOF || got == AVERROR(EAGAIN)) {
                break;
            }
            if (got < 0) {
                failure = avError(got, "音频解码失败");
                failed = true;
                break;
            }
            if (!feedAudio(sourceFrame)) {
                failure = error != nullptr ? *error : std::string("音频处理失败");
                failed = true;
            }
            av_frame_unref(sourceFrame);
        }
    }
    if (!failed) {
        av_buffersrc_add_frame_flags(videoSource, nullptr, 0);
        if (!drainFiltered()) {
            failure = error != nullptr ? *error : std::string("视频编码失败");
            failed = true;
        }
    }
    if (!failed) {
        avcodec_send_frame(videoEncoder, nullptr);
        if (!drainEncoder(out.get(), videoEncoder, videoStream, packet, error)) {
            failure = error != nullptr ? *error : std::string("视频编码失败");
            failed = true;
        }
    }
    if (!failed && !flushAudio()) {
        failure = error != nullptr ? *error : std::string("音频编码失败");
        failed = true;
    }
    if (!failed) {
        code = av_write_trailer(out.get());
        if (code < 0) {
            failure = avError(code, "无法写入字幕文件尾");
            failed = true;
        }
    }
    if (failed) {
        return abortOutput(failure);
    }
    return true;
}

bool HydrocapMediaEngine::transcribe(const std::string& input, const std::string& modelPath,
                                   const std::string& language, const std::string& outputSrt,
                                   const std::function<bool()>& cancelled,
                                   std::string* error)
{
    if (!std::ifstream(modelPath).good()) {
        return fail(error, "找不到语音识别模型文件");
    }
    std::remove(outputSrt.c_str());
    AVFormatContext* raw = nullptr;
    int code = avformat_open_input(&raw, input.c_str(), nullptr, nullptr);
    if (code < 0) {
        return fail(error, avError(code, "无法打开素材"));
    }
    InputFormat format(raw);
    code = avformat_find_stream_info(format.get(), nullptr);
    if (code < 0) {
        return fail(error, avError(code, "无法读取音频素材信息"));
    }
    const int audioIndex = av_find_best_stream(format.get(), AVMEDIA_TYPE_AUDIO, -1, -1,
                                               nullptr, 0);
    if (audioIndex < 0) {
        return fail(error, "素材中没有音频流");
    }
    StreamDecoder decoder;
    if (!decoder.open(format.get(), audioIndex, error)) {
        return false;
    }
    constexpr int kWhisperRate = 16000;
    AVChannelLayout mono{};
    av_channel_layout_default(&mono, 1);
    Resampler resampler;
    if (!resampler.open(decoder.context->ch_layout, decoder.context->sample_fmt,
                        decoder.context->sample_rate, mono, AV_SAMPLE_FMT_S16, kWhisperRate,
                        error)) {
        av_channel_layout_uninit(&mono);
        return false;
    }
    AVFilterGraph* rawGraph = avfilter_graph_alloc();
    if (rawGraph == nullptr) {
        av_channel_layout_uninit(&mono);
        return fail(error, "内存不足");
    }
    std::unique_ptr<AVFilterGraph, FilterGraphCloser> graph(rawGraph);
    AVFilterContext* audioSource = nullptr;
    AVFilterContext* whisper = nullptr;
    AVFilterContext* audioSink = nullptr;
    const AVFilter* whisperFilter = avfilter_get_by_name("whisper");
    if (whisperFilter == nullptr) {
        av_channel_layout_uninit(&mono);
        return fail(error, "当前 FFmpeg 没有启用 whisper 滤镜");
    }
    code = avfilter_graph_create_filter(&audioSource, avfilter_get_by_name("abuffer"),
                                        "audio_in",
                                        "time_base=1/16000:sample_rate=16000:sample_fmt=s16:"
                                        "channel_layout=mono",
                                        nullptr, graph.get());
    if (code < 0) {
        av_channel_layout_uninit(&mono);
        return fail(error, avError(code, "无法创建语音识别输入"));
    }
    AVDictionary* options = nullptr;
    av_dict_set(&options, "model", modelPath.c_str(), 0);
    av_dict_set(&options, "destination", outputSrt.c_str(), 0);
    av_dict_set(&options, "format", "srt", 0);
    if (!language.empty() && language != "auto") {
        av_dict_set(&options, "language", language.c_str(), 0);
    }
    code = avfilter_graph_create_filter(&whisper, whisperFilter, "whisper", nullptr, &options,
                                        graph.get());
    av_dict_free(&options);
    if (code < 0) {
        av_channel_layout_uninit(&mono);
        return fail(error, avError(code, "无法创建语音识别滤镜"));
    }
    code = avfilter_graph_create_filter(&audioSink, avfilter_get_by_name("abuffersink"),
                                        "audio_out", nullptr, nullptr, graph.get());
    if (code < 0) {
        av_channel_layout_uninit(&mono);
        return fail(error, avError(code, "无法创建语音识别输出"));
    }
    if (avfilter_link(audioSource, 0, whisper, 0) < 0
        || avfilter_link(whisper, 0, audioSink, 0) < 0) {
        av_channel_layout_uninit(&mono);
        return fail(error, "无法连接语音识别滤镜");
    }
    code = avfilter_graph_config(graph.get(), nullptr);
    av_channel_layout_uninit(&mono);
    if (code < 0) {
        return fail(error, avError(code, "无法初始化语音识别滤镜"));
    }

    AVFrame* decoded = av_frame_alloc();
    AVFrame* converted = av_frame_alloc();
    AVFrame* sinkFrame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();
    std::unique_ptr<AVFrame, decltype(&freeFrame)> decodedHolder(decoded, freeFrame);
    std::unique_ptr<AVFrame, decltype(&freeFrame)> convertedHolder(converted, freeFrame);
    std::unique_ptr<AVFrame, decltype(&freeFrame)> sinkHolder(sinkFrame, freeFrame);
    std::unique_ptr<AVPacket, decltype(&freePacket)> packetHolder(packet, freePacket);
    if (decoded == nullptr || converted == nullptr || sinkFrame == nullptr || packet == nullptr) {
        return fail(error, "内存不足");
    }
    int64_t nextPts = 0;
    auto drainSink = [&]() -> bool {
        while (true) {
            const int got = av_buffersink_get_frame(audioSink, sinkFrame);
            if (got == AVERROR(EAGAIN)) {
                return true;
            }
            if (got == AVERROR_EOF) {
                av_frame_unref(sinkFrame);
                return true;
            }
            if (got < 0) {
                return fail(error, avError(got, "语音识别失败"));
            }
            av_frame_unref(sinkFrame);
        }
    };
    auto feedDecodedFrame = [&]() -> bool {
        if (decoded->nb_samples <= 0) {
            return true;
        }
        const int capacity = static_cast<int>(av_rescale_rnd(
            swr_get_delay(resampler.context, decoder.context->sample_rate) + decoded->nb_samples,
            kWhisperRate, decoder.context->sample_rate, AV_ROUND_UP));
        av_frame_unref(converted);
        converted->format = AV_SAMPLE_FMT_S16;
        converted->sample_rate = kWhisperRate;
        converted->nb_samples = std::max(1, capacity);
        AVChannelLayout monoLayout{};
        av_channel_layout_default(&monoLayout, 1);
        av_channel_layout_copy(&converted->ch_layout, &monoLayout);
        av_channel_layout_uninit(&monoLayout);
        if (av_frame_get_buffer(converted, 0) < 0) {
            return fail(error, "内存不足");
        }
        const int got = swr_convert(resampler.context, converted->extended_data, capacity,
                                    const_cast<const uint8_t**>(decoded->extended_data),
                                    decoded->nb_samples);
        if (got < 0) {
            return fail(error, avError(got, "音频重采样失败"));
        }
        if (got == 0) {
            return true;
        }
        converted->nb_samples = got;
        converted->pts = nextPts;
        nextPts += got;
        const int added = av_buffersrc_add_frame_flags(audioSource, converted,
                                                       AV_BUFFERSRC_FLAG_KEEP_REF);
        if (added < 0) {
            return fail(error, avError(added, "语音识别输入失败"));
        }
        return drainSink();
    };
    auto pumpDecoder = [&]() -> bool {
        while (true) {
            const int got = avcodec_receive_frame(decoder.context, decoded);
            if (got == AVERROR(EAGAIN) || got == AVERROR_EOF) {
                return true;
            }
            if (got < 0) {
                return fail(error, avError(got, "音频解码失败"));
            }
            const bool ok = feedDecodedFrame();
            av_frame_unref(decoded);
            if (!ok) {
                return false;
            }
        }
    };

    bool failed = false;
    std::string failure;
    while (!failed) {
        if (cancelled && cancelled()) {
            failure = "已取消";
            failed = true;
            break;
        }
        const int read = av_read_frame(format.get(), packet);
        if (read == AVERROR_EOF) {
            break;
        }
        if (read < 0) {
            failure = avError(read, "读取音频素材失败");
            failed = true;
            break;
        }
        if (packet->stream_index == decoder.streamIndex) {
            if (decoder.send(packet) < 0) {
                av_packet_unref(packet);
                failure = "音频解码失败";
                failed = true;
                break;
            }
            av_packet_unref(packet);
            if (!pumpDecoder()) {
                failure = error != nullptr ? *error : std::string("语音识别失败");
                failed = true;
            }
        } else {
            av_packet_unref(packet);
        }
    }
    if (!failed) {
        decoder.send(nullptr);
        if (!pumpDecoder()) {
            failure = error != nullptr ? *error : std::string("语音识别失败");
            failed = true;
        }
    }
    if (!failed) {
        av_buffersrc_add_frame_flags(audioSource, nullptr, 0);
        if (!drainSink()) {
            failure = error != nullptr ? *error : std::string("语音识别失败");
            failed = true;
        }
    }
    graph.reset();
    if (failed) {
        std::remove(outputSrt.c_str());
        return fail(error, failure);
    }
    if (!std::ifstream(outputSrt).good()) {
        return fail(error, "语音识别没有生成字幕文件");
    }
    return true;
}

bool HydrocapMediaEngine::synthesizeVoiceover(const std::string& input, const std::string& wavPath,
                                            const std::string& output, double originalVolume,
                                            const std::function<bool()>& cancelled,
                                            std::string* error)
{
    AVFormatContext* rawInput = nullptr;
    int code = avformat_open_input(&rawInput, input.c_str(), nullptr, nullptr);
    if (code < 0) {
        return fail(error, avError(code, "无法打开视频素材"));
    }
    InputFormat format(rawInput);
    code = avformat_find_stream_info(format.get(), nullptr);
    if (code < 0) {
        return fail(error, avError(code, "无法读取视频素材信息"));
    }
    const int videoIndex = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1,
                                               nullptr, 0);
    if (videoIndex < 0) {
        return fail(error, "素材中没有视频流");
    }
    const int audioIndex = av_find_best_stream(format.get(), AVMEDIA_TYPE_AUDIO, -1, -1,
                                               nullptr, 0);
    AVFormatContext* rawWav = nullptr;
    code = avformat_open_input(&rawWav, wavPath.c_str(), nullptr, nullptr);
    if (code < 0) {
        return fail(error, avError(code, "无法打开配音音频"));
    }
    InputFormat wavFormat(rawWav);
    code = avformat_find_stream_info(wavFormat.get(), nullptr);
    if (code < 0) {
        return fail(error, avError(code, "无法读取配音音频信息"));
    }
    const int wavIndex = av_find_best_stream(wavFormat.get(), AVMEDIA_TYPE_AUDIO, -1, -1,
                                             nullptr, 0);
    if (wavIndex < 0) {
        return fail(error, "配音音频中没有音频流");
    }
    const AVStream* sourceVideo = format->streams[videoIndex];
    double videoDuration = 0.0;
    if (format->duration != AV_NOPTS_VALUE && format->duration > 0) {
        videoDuration = format->duration / double(AV_TIME_BASE);
    } else if (sourceVideo->duration != AV_NOPTS_VALUE) {
        videoDuration = sourceVideo->duration * av_q2d(sourceVideo->time_base);
    }
    double primaryDuration = 0.0;
    if (audioIndex >= 0) {
        const AVStream* sourceAudio = format->streams[audioIndex];
        if (format->duration != AV_NOPTS_VALUE && format->duration > 0) {
            primaryDuration = format->duration / double(AV_TIME_BASE);
        } else if (sourceAudio->duration != AV_NOPTS_VALUE) {
            primaryDuration = sourceAudio->duration * av_q2d(sourceAudio->time_base);
        }
    }
    double wavDuration = 0.0;
    if (wavFormat->duration != AV_NOPTS_VALUE && wavFormat->duration > 0) {
        wavDuration = wavFormat->duration / double(AV_TIME_BASE);
    } else {
        const AVStream* wavStream = wavFormat->streams[wavIndex];
        if (wavStream->duration != AV_NOPTS_VALUE) {
            wavDuration = wavStream->duration * av_q2d(wavStream->time_base);
        }
    }
    if (wavDuration <= 0.0) {
        return fail(error, "无法确定配音音频的时长");
    }
    double totalSeconds = 0.0;
    if (audioIndex >= 0) {
        const double primary = primaryDuration > 0.0 ? primaryDuration : videoDuration;
        totalSeconds = (videoDuration > 0.0 && primary > 0.0) ? std::min(videoDuration, primary)
                                                              : (primary > 0.0 ? primary
                                                                               : videoDuration);
    } else {
        totalSeconds = videoDuration > 0.0 ? std::min(videoDuration, wavDuration) : wavDuration;
    }
    if (totalSeconds <= 0.0) {
        return fail(error, "无法确定配音输出时长");
    }
    const int64_t totalSamples = static_cast<int64_t>(std::llround(totalSeconds * kAudioRate));
    if (totalSamples <= 0) {
        return fail(error, "配音输出时长无效");
    }
    const int64_t wavSamples = static_cast<int64_t>(std::llround(wavDuration * kAudioRate));

    AudioSliceReader originalReader;
    if (audioIndex >= 0) {
        HydrocapAudioSlice slice;
        slice.path = input;
        slice.startSeconds = 0.0;
        slice.durationSeconds = totalSeconds;
        if (!originalReader.open(slice)) {
            return fail(error, originalReader.error);
        }
    }
    AudioSliceReader voiceReader;
    {
        HydrocapAudioSlice slice;
        slice.path = wavPath;
        slice.startSeconds = 0.0;
        slice.durationSeconds = totalSeconds;
        if (!voiceReader.open(slice)) {
            return fail(error, voiceReader.error);
        }
    }

    AVFormatContext* outRaw = nullptr;
    code = avformat_alloc_output_context2(&outRaw, nullptr, nullptr, output.c_str());
    if (code < 0 || outRaw == nullptr) {
        return fail(error, avError(code, "无法创建配音输出文件"));
    }
    OutputFormat out(outRaw);
    auto abortOutput = [&](const std::string& message) {
        out.reset();
        std::remove(output.c_str());
        return fail(error, message);
    };
    AVStream* videoStream = avformat_new_stream(out.get(), nullptr);
    if (videoStream == nullptr) {
        return abortOutput("无法创建视频流");
    }
    code = avcodec_parameters_copy(videoStream->codecpar, sourceVideo->codecpar);
    if (code < 0) {
        return abortOutput(avError(code, "无法复制视频流参数"));
    }
    videoStream->codecpar->codec_tag = 0;
    videoStream->time_base = sourceVideo->time_base;
    videoStream->avg_frame_rate = sourceVideo->avg_frame_rate;
    videoStream->r_frame_rate = sourceVideo->r_frame_rate;
    videoStream->sample_aspect_ratio = sourceVideo->sample_aspect_ratio;
    const std::string suffix = output.size() > 5 ? output.substr(output.size() - 5) : output;
    const bool webm = suffix.size() >= 5 && suffix.substr(suffix.size() - 5) == ".webm";
    const std::string tail = output.size() > 4 ? output.substr(output.size() - 4)
                                               : std::string();
    const bool needsFaststart = tail == ".mp4" || tail == ".mov" || tail == ".m4v";
    AVCodecContext* audioEncoder = nullptr;
    if (!openAudioEncoder(pickAudioEncoder(webm), out.get(), audioEncoder, error)) {
        return abortOutput(error != nullptr ? *error : std::string("无法打开音频编码器"));
    }
    std::unique_ptr<AVCodecContext, decltype(&freeCodecContext)> aencHolder(audioEncoder,
                                                                            freeCodecContext);
    AVStream* audioStream = avformat_new_stream(out.get(), nullptr);
    if (audioStream == nullptr) {
        return abortOutput("无法创建音频流");
    }
    audioStream->time_base = audioEncoder->time_base;
    code = avcodec_parameters_from_context(audioStream->codecpar, audioEncoder);
    if (code < 0) {
        return abortOutput(avError(code, "无法写入音频流参数"));
    }
    code = avio_open(&out->pb, output.c_str(), AVIO_FLAG_WRITE);
    if (code < 0) {
        return abortOutput(avError(code, "无法创建配音输出文件"));
    }
    AVDictionary* headerOptions = nullptr;
    if (needsFaststart) {
        av_dict_set(&headerOptions, "movflags", "+faststart", 0);
    }
    code = avformat_write_header(out.get(), &headerOptions);
    av_dict_free(&headerOptions);
    if (code < 0) {
        return abortOutput(avError(code, "无法写入配音文件头"));
    }

    AVChannelLayout stereo = stereoLayout();
    AVSampleFormat audioFormat = audioEncoder->sample_fmt;
    Resampler encodeResampler;
    if (!encodeResampler.open(stereo, AV_SAMPLE_FMT_S16, kAudioRate, audioEncoder->ch_layout,
                              audioFormat, audioEncoder->sample_rate, error)) {
        av_channel_layout_uninit(&stereo);
        return abortOutput(error != nullptr ? *error : std::string("无法创建音频重采样器"));
    }
    av_channel_layout_uninit(&stereo);
    AudioFifo fifo;
    AVFrame* audioFrame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();
    std::unique_ptr<AVFrame, decltype(&freeFrame)> audioFrameHolder(audioFrame, freeFrame);
    std::unique_ptr<AVPacket, decltype(&freePacket)> packetHolder(packet, freePacket);
    if (audioFrame == nullptr || packet == nullptr) {
        return abortOutput("内存不足");
    }
    int frameSize = audioEncoder->frame_size;
    if (frameSize <= 0) {
        frameSize = 1024;
    }
    const bool hasOriginalAudio = audioIndex >= 0;
    const double volume = std::clamp(originalVolume, 0.0, 1.0);
    int64_t generated = 0;
    auto provideAudio = [&](int64_t targetSamples) -> bool {
        targetSamples = std::min(targetSamples, totalSamples);
        while (generated < targetSamples) {
            const int count = static_cast<int>(std::min<int64_t>(2048,
                                                                 std::min(targetSamples - generated,
                                                                          totalSamples - generated)));
            std::vector<int16_t> original(static_cast<size_t>(count) * kAudioChannels, 0);
            std::vector<int16_t> voice(static_cast<size_t>(count) * kAudioChannels, 0);
            if (hasOriginalAudio) {
                originalReader.pull(original.data(), count);
                if (originalReader.failed) {
                    return fail(error, originalReader.error.empty()
                                           ? std::string("读取原始音频失败")
                                           : originalReader.error);
                }
            }
            voiceReader.pull(voice.data(), count);
            if (voiceReader.failed) {
                return fail(error, voiceReader.error.empty() ? std::string("读取配音音频失败")
                                                              : voiceReader.error);
            }
            std::vector<int16_t> mixed(static_cast<size_t>(count) * kAudioChannels);
            for (int i = 0; i < count; ++i) {
                const bool voiceActive = generated + i < wavSamples;
                for (int channel = 0; channel < kAudioChannels; ++channel) {
                    const size_t index = static_cast<size_t>(i) * kAudioChannels + channel;
                    double sum = 0.0;
                    int active = 0;
                    if (hasOriginalAudio) {
                        sum += original[index] * volume;
                        ++active;
                    }
                    if (voiceActive) {
                        sum += voice[index];
                        ++active;
                    }
                    mixed[index] = active > 0
                                       ? static_cast<int16_t>(std::clamp(
                                             std::llround(sum / active), -32768LL, 32767LL))
                                       : int16_t{0};
                }
            }
            fifo.append(mixed, count);
            generated += count;
            while (fifo.framesAvailable() >= frameSize) {
                if (!encodeAudioFromFifo(out.get(), audioEncoder, audioStream,
                                         encodeResampler.context, fifo, audioFrame, packet,
                                         frameSize, false, error)) {
                    return false;
                }
            }
        }
        return true;
    };

    bool failed = false;
    std::string failure;
    while (!failed) {
        if (cancelled && cancelled()) {
            failure = "已取消";
            failed = true;
            break;
        }
        const int read = av_read_frame(format.get(), packet);
        if (read == AVERROR_EOF) {
            break;
        }
        if (read < 0) {
            failure = avError(read, "读取视频素材失败");
            failed = true;
            break;
        }
        if (packet->stream_index == videoIndex) {
            const AVRational timeBase = sourceVideo->time_base;
            const int64_t stamp = packet->pts != AV_NOPTS_VALUE ? packet->pts
                                   : (packet->dts != AV_NOPTS_VALUE ? packet->dts : 0);
            const double seconds = stamp * av_q2d(timeBase);
            if (!provideAudio(static_cast<int64_t>(std::llround(seconds * kAudioRate)))) {
                av_packet_unref(packet);
                failure = error != nullptr ? *error : std::string("音频混音失败");
                failed = true;
                break;
            }
            packet->stream_index = videoStream->index;
            av_packet_rescale_ts(packet, timeBase, videoStream->time_base);
            const int written = av_interleaved_write_frame(out.get(), packet);
            if (written < 0) {
                failure = avError(written, "写入视频包失败");
                failed = true;
                break;
            }
        } else {
            av_packet_unref(packet);
        }
    }
    if (!failed) {
        if (!provideAudio(totalSamples)) {
            failure = error != nullptr ? *error : std::string("音频混音失败");
            failed = true;
        }
    }
    if (!failed && fifo.framesAvailable() > 0) {
        if (!encodeAudioFromFifo(out.get(), audioEncoder, audioStream, encodeResampler.context,
                                 fifo, audioFrame, packet, frameSize, true, error)) {
            failure = error != nullptr ? *error : std::string("音频编码失败");
            failed = true;
        }
    }
    if (!failed) {
        avcodec_send_frame(audioEncoder, nullptr);
        if (!drainEncoder(out.get(), audioEncoder, audioStream, packet, error)) {
            failure = error != nullptr ? *error : std::string("音频编码失败");
            failed = true;
        }
    }
    if (!failed) {
        code = av_write_trailer(out.get());
        if (code < 0) {
            failure = avError(code, "无法写入配音文件尾");
            failed = true;
        }
    }
    if (failed) {
        return abortOutput(failure);
    }
    return true;
}

} // namespace hydrocap::media
