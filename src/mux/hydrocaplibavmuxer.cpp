#include "mux/hydrocaplibavmuxer.h"

#include "mux/hydrocaplibavutil.h"
#include "hydrocap/media/hydrocaptimebase.h"

// FFmpeg 的头是纯 C 头、且没有自带 extern "C" 包裹，从 C++ 里包含必须自己包一层，
// 否则 avformat_write_header 这类符号会被按 C++ 规则改名，链接期才报错。
//
// 顺带把第三方头的警告关掉：/W4 是给我们自己的代码用的，libavutil 里的 C4244
// 不是我们能修的，留在输出里只会淹没真正的警告。
#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/codec_desc.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
#include <libavutil/samplefmt.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <chrono>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>

namespace hydrocap::mux {
namespace {

// 路径、错误文本、错误码与容器名这几样在封装与重封装之间共用一份，
// 定义见 hydrocaplibavutil.h。在这里 using 进来，下面的调用点不必逐个改名。
using detail::avErrorText;
using detail::containerFormatName;
using detail::makeError;
using detail::openErrorCode;
using detail::toUtf8Path;
using detail::writeErrorCode;

// 每 500 ms 把 AVIO 缓冲落盘一次。不是每包 flush：磁盘满不是硬实时，用户只需要
// "录制过程中就知道"，而不是拖到 av_write_trailer；500 ms 的代价是每秒两次 flush，
// 60 fps 下也不会成为热点。AVIO 默认缓冲 32 KiB，短录制可能整段都填不满，
// 那才是之前"点停止才报空间不足"的来源。
constexpr std::chrono::milliseconds kAvioFlushInterval{500};

/**
 * @brief 像素格式映射。
 * @param[in] format 本工程的像素格式。
 * @return libav 的像素格式。
 */
AVPixelFormat toAvPixelFormat(media::HydrocapPixelFormat format) noexcept
{
    switch (format) {
    case media::HydrocapPixelFormat::Bgra: return AV_PIX_FMT_BGRA;
    case media::HydrocapPixelFormat::Rgba: return AV_PIX_FMT_RGBA;
    case media::HydrocapPixelFormat::Rgb24: return AV_PIX_FMT_RGB24;
    case media::HydrocapPixelFormat::Nv12: return AV_PIX_FMT_NV12;
    case media::HydrocapPixelFormat::Yuv420p: return AV_PIX_FMT_YUV420P;
    case media::HydrocapPixelFormat::Yuv444p: return AV_PIX_FMT_YUV444P;
    }
    return AV_PIX_FMT_NONE;
}

/**
 * @brief 样本格式映射。
 * @param[in] format 本工程的样本格式。
 * @return libav 的样本格式。
 * @note s24 没有对应的打包枚举（libavutil 只有 32 位容器 + 平面/交错之分），
 *       这里落到 S32；封装器只把它写进流描述，实际编码由编码器负责。
 */
AVSampleFormat toAvSampleFormat(media::HydrocapSampleFormat format) noexcept
{
    switch (format) {
    case media::HydrocapSampleFormat::U8: return AV_SAMPLE_FMT_U8;
    case media::HydrocapSampleFormat::S16: return AV_SAMPLE_FMT_S16;
    case media::HydrocapSampleFormat::S24: return AV_SAMPLE_FMT_S32;
    case media::HydrocapSampleFormat::S32: return AV_SAMPLE_FMT_S32;
    case media::HydrocapSampleFormat::F32: return AV_SAMPLE_FMT_FLT;
    case media::HydrocapSampleFormat::F64: return AV_SAMPLE_FMT_DBL;
    }
    return AV_SAMPLE_FMT_NONE;
}

/**
 * @brief 取某条流当前的时间基。
 * @param[in] stream libavformat 的流对象。
 * @return 包装成工程内类型的时间基。
 * @note 必须在 writeHeader 之后读取：matroska 会把时间基改成 1/1000，写包前就缓存会在
 *       这类容器上整体错位。
 */
media::HydrocapTimebase timebaseOf(const AVStream& stream) noexcept
{
    return media::HydrocapTimebase{stream.time_base.num, stream.time_base.den};
}

} // namespace

bool isSupportedContainer(std::string_view container) noexcept
{
    return containerFormatName(container) != nullptr;
}

HydrocapLibavMuxer::~HydrocapLibavMuxer()
{
    closeNative();
}

HydrocapStatus HydrocapLibavMuxer::open(const port::HydrocapMuxerConfig& config)
{
    // 默认日志级别是 INFO：matroska 每次因时间戳开新 cluster 都会打一行
    // "Starting new cluster due to timestamp"，长时间录制会把控制台刷满。
    // 全局只调一次，保留 warning/error，方便真正的封装失败仍能看到原因。
    static std::once_flag logLevelOnce;
    std::call_once(logLevelOnce, [] { av_log_set_level(AV_LOG_WARNING); });

    if (m_state != State::Closed) {
        return HydrocapStatus{HydrocapErrorCode::AlreadyExists, "muxer already open"};
    }
    if (config.path.empty()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "output path is empty"};
    }

    const char* formatName = containerFormatName(config.container);
    if (formatName == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            "unsupported container: " + config.container};
    }

    const std::string path = toUtf8Path(config.path);
    AVFormatContext* context = nullptr;
    int ret = avformat_alloc_output_context2(&context, nullptr, formatName, path.c_str());
    if (ret < 0 || context == nullptr) {
        return makeError(HydrocapErrorCode::NotSupported,
                         "cannot create output context for " + std::string(formatName), ret);
    }

    // av_interleaved_write_frame 默认最多攒 10 秒再落盘（max_interleave_delta），
    // 目的是让两路包按时间戳排好序再写。代价是：这 10 秒里进程被杀，文件是 0 字节——
    // 实测录 1.5 秒强杀，`.part` 一个字节都没有，整段报废。
    // 压到 100 ms：录制场景的两路都是连续的（音频每 10 ms 一块、视频每 33 ms 一帧），
    // 100 ms 足够把交错的先后关系排对，同时让"强杀最多丢 100 ms"成为可承诺的数字。
    context->max_interleave_delta = 100'000;

    // 默认写盘失败的报错可能被 AVIO 的 32 KiB 缓冲推迟：录制时长不够填满缓冲时，
    // av_interleaved_write_frame 一直返回成功，直到 finalize() 的 av_write_trailer
    // 才把 ENOSPC 吐出来——用户看到的是"停止时才报空间不足"，其实录制早就写不进去了。
    // 不用 AVFMT_FLAG_FLUSH_PACKETS（那会每包都 flush），改为 writePacket() 里每
    // kAvioFlushInterval 主动 avio_flush 一次：500 ms 内一定把错误暴露给会话层。

    // matroska 默认把包攒到一个簇（约 5 秒）才写出。进程在攒的过程中被杀，那几秒的数据
    // 全部留在用户态内存里——"MKV 任意时刻可播"只对**已经写出的簇**成立，这件事
    // 决定 D2 的"永不报废"到底覆盖到哪一秒。压到 1 秒：最坏丢 1 秒，代价是每秒多一个
    // 簇头（几十字节）。按容器判断而不是按 keepOnAbort：普通 mkv 输出同样吃这个亏。
    if (std::string_view{formatName} == "matroska") {
        // 失败不致命：设不上就退回库的默认值，录制仍然成立，只是强杀时的丢失窗口变大。
        av_opt_set(context->priv_data, "cluster_time_limit", "1000", 0);
    }

    // 排布选项只能通过私有选项设：faststart 要在收尾时回填 moov，fragmented 要求空 moov
    // 起步、按关键帧切分片。两者互斥，分片 MP4 本身就没有"moov 前置"的概念。
    std::string movFlags;
    if (config.fragmented) {
        movFlags = "frag_keyframe+empty_moov+default_base_moof";
    } else if (config.fastStart) {
        movFlags = "faststart";
    }
    if (!movFlags.empty()) {
        // movflags 是 mp4/mov 家族的私有选项。mkv 的私有选项里没有它，
        // 直接 av_opt_set 会返回 AVERROR_OPTION_NOT_FOUND —— 那不是调用方的错，
        // 因为"分片/快启动"对 matroska 本来就没有意义，所以这里按能力探测后忽略。
        if (av_opt_find(context->priv_data, "movflags", nullptr, 0, 0) == nullptr) {
            movFlags.clear();
        } else {
            ret = av_opt_set(context->priv_data, "movflags", movFlags.c_str(), 0);
            if (ret < 0) {
                avformat_free_context(context);
                return makeError(HydrocapErrorCode::InvalidArgument, "cannot set movflags", ret);
            }
        }
    }

    ret = avio_open(&context->pb, path.c_str(), AVIO_FLAG_WRITE);
    if (ret < 0) {
        avformat_free_context(context);
        return makeError(openErrorCode(ret), "cannot open output file " + path, ret);
    }

    m_context = context;
    m_lastAvioFlush = std::chrono::steady_clock::now();
    m_path = config.path;
    m_trailerWritten = false; // 复用同一个对象开新文件时，上一次的收尾结论必须清掉
    m_keepOnAbort = config.keepOnAbort;
    // 注入标志同理：设了却没能走到 finalize（比如 writeHeader 先失败）时，
    // 标志会留到下一次，让一个健康的录制莫名失败一回。清在 open() 才是"每次打开都干净"。
    m_failTrailerForTest = false;
    m_state = State::Opened;
    return HydrocapStatus{};
}

HydrocapResult<int> HydrocapLibavMuxer::addStream(const media::HydrocapCodecParameters& parameters)
{
    if (m_state == State::Closed) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "muxer is not open"};
    }
    if (m_state != State::Opened) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                            "streams must be added before writeHeader()"};
    }
    if (!parameters.valid()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid codec parameters"};
    }

    // 用 codec 描述符而不是编码器来识别：产物只需要 codec_id 与类型，录制机器上没装
    // 对应编码器也照样能封装（例如只解码播放）。
    const AVCodecDescriptor* descriptor = avcodec_descriptor_get_by_name(parameters.codecId.c_str());
    if (descriptor == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            "unknown codec: " + parameters.codecId};
    }

    const AVMediaType expected = parameters.kind == media::HydrocapMediaKind::Video
                                     ? AVMEDIA_TYPE_VIDEO
                                     : AVMEDIA_TYPE_AUDIO;
    if (descriptor->type != expected) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                            "codec " + parameters.codecId + " does not match media kind"};
    }

    AVStream* stream = avformat_new_stream(m_context, nullptr);
    if (stream == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::Internal, "avformat_new_stream failed"};
    }

    AVCodecParameters* codecpar = stream->codecpar;
    codecpar->codec_type = descriptor->type;
    codecpar->codec_id = descriptor->id;
    codecpar->codec_tag = 0;
    stream->time_base = AVRational{parameters.timebase.num, parameters.timebase.den};

    if (expected == AVMEDIA_TYPE_VIDEO) {
        const media::HydrocapVideoFormat& format = parameters.videoFormat;
        codecpar->width = format.width;
        codecpar->height = format.height;
        codecpar->format = static_cast<int>(toAvPixelFormat(format.pixelFormat));
        stream->avg_frame_rate = AVRational{format.frameRate.num, format.frameRate.den};
    } else {
        const media::HydrocapAudioFormat& format = parameters.audioFormat;
        codecpar->sample_rate = format.sampleRate;
        codecpar->format = static_cast<int>(toAvSampleFormat(format.sampleFormat));
        // 封装只关心声道数；布局是混音决策，接口里那一层枚举不参与建流。
        av_channel_layout_default(&codecpar->ch_layout, format.channels);
        // AAC 的一帧固定 1024 个采样。这不是必须的（不填也能写出音轨），但不填时
        // movenc 会警告 "codec frame size is not set"，分片切点也会少一个依据。
        if (descriptor->id == AV_CODEC_ID_AAC) {
            codecpar->frame_size = 1024;
        }
    }

    if (!parameters.extraData.empty()) {
        const auto size = static_cast<int>(parameters.extraData.size());
        // av_mallocz 多分配 padding 是 FFmpeg 的硬要求：解析器会按 32 字节对齐读越界几个字节。
        codecpar->extradata =
            static_cast<std::uint8_t*>(av_mallocz(static_cast<std::size_t>(size)
                                                  + AV_INPUT_BUFFER_PADDING_SIZE));
        if (codecpar->extradata == nullptr) {
            return HydrocapStatus{HydrocapErrorCode::Internal, "cannot allocate extradata"};
        }
        std::memcpy(codecpar->extradata, parameters.extraData.data(), parameters.extraData.size());
        codecpar->extradata_size = size;
    }

    m_streams.push_back(stream);
    return static_cast<int>(m_streams.size()) - 1;
}

HydrocapStatus HydrocapLibavMuxer::writeHeader()
{
    if (m_state == State::Closed) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "muxer is not open"};
    }
    if (m_state != State::Opened) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "header already written"};
    }
    if (m_streams.empty()) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "no stream added"};
    }

    AVDictionary* options = nullptr;
    const int ret = avformat_write_header(m_context, &options);
    av_dict_free(&options);
    if (ret < 0) {
        return makeError(writeErrorCode(ret), "avformat_write_header failed", ret);
    }

    m_state = State::HeaderWritten;
    return HydrocapStatus{};
}

HydrocapStatus HydrocapLibavMuxer::writePacket(const media::HydrocapEncodedPacket& packet)
{
    if (m_state == State::Closed) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "muxer is not open"};
    }
    if (m_state == State::Opened) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "header not written"};
    }
    if (m_state == State::Finished) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "muxer already finalized"};
    }

    const int streamIndex = packet.streamIndex();
    if (streamIndex < 0 || static_cast<std::size_t>(streamIndex) >= m_streams.size()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "stream index out of range"};
    }
    if (!packet.valid()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid packet"};
    }

    const media::HydrocapTimebase timebase = timebaseOf(*m_streams[static_cast<std::size_t>(streamIndex)]);
    if (!timebase.valid()) {
        return HydrocapStatus{HydrocapErrorCode::Internal, "stream timebase is invalid"};
    }

    const std::span<const std::uint8_t> bytes = packet.bytes();
    if (bytes.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "packet is too large"};
    }

    AVPacket* avPacket = av_packet_alloc();
    if (avPacket == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::Internal, "cannot allocate AVPacket"};
    }

    int ret = av_new_packet(avPacket, static_cast<int>(bytes.size()));
    if (ret < 0) {
        av_packet_free(&avPacket);
        return makeError(HydrocapErrorCode::Internal, "cannot allocate packet buffer", ret);
    }

    // 编码器的帧缓冲可能被复用，封装器必须自己持有一份。
    std::memcpy(avPacket->data, bytes.data(), bytes.size());
    avPacket->stream_index = streamIndex;
    avPacket->pts = media::toTicks(packet.pts(), timebase);
    avPacket->dts = media::toTicks(packet.dts(), timebase);
    avPacket->duration = media::toTicks(packet.duration(), timebase);
    if (packet.keyframe()) {
        avPacket->flags |= AV_PKT_FLAG_KEY;
    }

    ret = av_interleaved_write_frame(m_context, avPacket);
    av_packet_free(&avPacket);
    if (ret < 0) {
        return makeError(writeErrorCode(ret), "av_interleaved_write_frame failed", ret);
    }

    const auto now = std::chrono::steady_clock::now();
    if (now - m_lastAvioFlush >= kAvioFlushInterval) {
        m_lastAvioFlush = now;
        if (m_context->pb != nullptr) {
            avio_flush(m_context->pb);
            // avio_flush 没有返回值，错误落在 AVIOContext::error 上。这一步是
            // "录制过程中报磁盘满"的关键：没有它，错误会留到 av_write_trailer。
            if (m_context->pb->error < 0) {
                const int flushError = m_context->pb->error;
                return makeError(writeErrorCode(flushError), "avio_flush failed", flushError);
            }
        }
    }
    return HydrocapStatus{};
}

HydrocapStatus HydrocapLibavMuxer::finalize()
{
    if (m_state == State::Closed) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "muxer is not open"};
    }
    if (m_state == State::Opened) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "header not written"};
    }
    if (m_state == State::Finished) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "muxer already finalized"};
    }

#ifdef HYDROCAP_TEST_HOOKS
    // 注入走的是同一条失败路径：不写 trailer，于是文件"有头、有包、没有 moov"，
    // 和真实失败留下的产物一模一样。
    int ret = m_failTrailerForTest ? AVERROR(EIO) : av_write_trailer(m_context);
    m_failTrailerForTest = false;
#else
    const int ret = av_write_trailer(m_context);
#endif
    closeNative();
    if (ret < 0) {
        // 这里**不能**靠 m_state 表达"文件已经坏了"：上下文已经释放，状态只能往 Closed 走，
        // 而 Closed 在历史上代表"没东西可删"。删除判据因此换成独立的 m_trailerWritten。
        m_state = State::Closed;
        return makeError(writeErrorCode(ret), "av_write_trailer failed", ret);
    }

    m_trailerWritten = true;
    m_state = State::Finished;
    return HydrocapStatus{};
}

void HydrocapLibavMuxer::abort() noexcept
{
    // 删不删只看"trailer 写成功过没有"，**不看当前状态**。
    // 曾经写成 `if (m_state == State::Closed) return;` + `discard = m_state != Finished`：
    // finalize() 失败时状态已经是 Closed，abort() 直接早返回，那个 discard 判断永远轮不到，
    // 于是写坏的 mp4（没有 moov、既不能播也不能续写）被留在磁盘上——
    // 而会话层的注释与文档都在说"半成品已删除"。判据挂在状态上就会重演这件事。
    //
    // keepOnAbort 是第二条通路：写 `.part`（MKV）时，没写完 trailer 的文件仍然能播到
    // 最后一个簇，里面是用户已经录到的东西，不能当垃圾删。0 字节的文件不属于"有内容"，
    // 照样删除——那是 open 之后立刻失败的残留，留着没有任何价值。
    bool keep = false;
    if (m_keepOnAbort && !m_path.empty()) {
        std::error_code error;
        const auto size = std::filesystem::file_size(m_path, error);
        keep = !error && size > 0;
    }
    const bool discard = !m_trailerWritten && !keep && !m_path.empty();
    closeNative();
    m_state = State::Closed;

    if (discard) {
        std::error_code error;
        std::filesystem::remove(m_path, error);
    }
    // 清掉路径兼做幂等：第二次 abort() 不必再算一次判据，也不会重复删。
    // 保留文件的那条路也要清，否则第二次调用会再次去查一个已经不该管的文件。
    m_path.clear();
}

#ifdef HYDROCAP_TEST_HOOKS
std::chrono::milliseconds HydrocapLibavMuxer::periodicFlushIntervalForTest() const noexcept
{
    return kAvioFlushInterval;
}
#endif

void HydrocapLibavMuxer::closeNative() noexcept
{
    if (m_context != nullptr) {
        if (m_context->pb != nullptr) {
            avio_closep(&m_context->pb);
        }
        avformat_free_context(m_context);
        m_context = nullptr;
    }
    m_streams.clear();
}

} // namespace hydrocap::mux
