#include "mux/wpsreclibavmuxer.h"

#include "wpsrec/media/wpsrectimebase.h"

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
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
#include <libavutil/samplefmt.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>

namespace wpsrec::mux {
namespace {

/**
 * @brief 把宽字符路径转成 FFmpeg 要求的 UTF-8。
 * @param[in] path 文件路径。
 * @return UTF-8 编码的路径字符串。
 * @note Windows 上 avio 走 win32 文件 API 并按 UTF-8 解码，直接传 ANSI 会中文乱码。
 */
std::string toUtf8Path(const std::filesystem::path& path)
{
    const std::u8string utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
}

/**
 * @brief 取 libav 的错误描述。
 * @param[in] code AVERROR 返回值。
 * @return 人类可读的错误文本。
 */
std::string avErrorText(int code)
{
    char buffer[AV_ERROR_MAX_STRING_SIZE]{};
    if (av_strerror(code, buffer, sizeof(buffer)) < 0) {
        return "unknown libav error";
    }
    return buffer;
}

/**
 * @brief 拼一条带 libav 原始错误的 WpsRecStatus。
 * @param[in] code  本工程的错误分类。
 * @param[in] what  正在做什么。
 * @param[in] avCode libav 的返回值，可为 0 表示没有额外信息。
 * @return 带上 "（错误文本）" 后缀的状态。
 * @note 保留原始错误文本是有意为之：容器写失败时"磁盘满"和"编解码参数缺失"都会返回负值，
 *       没有原文就只能靠猜。
 */
WpsRecStatus makeError(WpsRecErrorCode code, std::string_view what, int avCode)
{
    std::string message(what);
    if (avCode < 0) {
        message.append(" (");
        message.append(avErrorText(avCode));
        message.append(")");
    }
    return WpsRecStatus{code, std::move(message)};
}

/**
 * @brief 打开阶段的错误码映射。
 * @param[in] avCode libav 的返回值。
 * @return 权限类错误单独区分，其余归为 IoError。
 */
WpsRecErrorCode openErrorCode(int avCode) noexcept
{
    switch (avCode) {
    case AVERROR(EACCES): return WpsRecErrorCode::PermissionDenied;
    default: return WpsRecErrorCode::IoError;
    }
}

/**
 * @brief 写包/写尾阶段的错误码映射。
 * @param[in] avCode libav 的返回值。
 * @return 磁盘满与管道断开算 IoError，其余算 MuxFailed。
 */
WpsRecErrorCode writeErrorCode(int avCode) noexcept
{
    switch (avCode) {
    case AVERROR(EACCES): return WpsRecErrorCode::PermissionDenied;
    case AVERROR(ENOSPC):
    case AVERROR(EPIPE): return WpsRecErrorCode::IoError;
    default: return WpsRecErrorCode::MuxFailed;
    }
}

/**
 * @brief 容器名到 libavformat 的格式名。
 * @param[in] container 配置里的容器名。
 * @return 格式名；不支持时返回 nullptr。
 */
const char* containerFormatName(std::string_view container) noexcept
{
    if (container.empty() || container == "mp4" || container == "mov") {
        return "mp4";
    }
    if (container == "mkv" || container == "matroska") {
        return "matroska";
    }
    return nullptr;
}

/**
 * @brief 像素格式映射。
 * @param[in] format 本工程的像素格式。
 * @return libav 的像素格式。
 */
AVPixelFormat toAvPixelFormat(media::WpsRecPixelFormat format) noexcept
{
    switch (format) {
    case media::WpsRecPixelFormat::Bgra: return AV_PIX_FMT_BGRA;
    case media::WpsRecPixelFormat::Rgba: return AV_PIX_FMT_RGBA;
    case media::WpsRecPixelFormat::Rgb24: return AV_PIX_FMT_RGB24;
    case media::WpsRecPixelFormat::Nv12: return AV_PIX_FMT_NV12;
    case media::WpsRecPixelFormat::Yuv420p: return AV_PIX_FMT_YUV420P;
    case media::WpsRecPixelFormat::Yuv444p: return AV_PIX_FMT_YUV444P;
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
AVSampleFormat toAvSampleFormat(media::WpsRecSampleFormat format) noexcept
{
    switch (format) {
    case media::WpsRecSampleFormat::U8: return AV_SAMPLE_FMT_U8;
    case media::WpsRecSampleFormat::S16: return AV_SAMPLE_FMT_S16;
    case media::WpsRecSampleFormat::S24: return AV_SAMPLE_FMT_S32;
    case media::WpsRecSampleFormat::S32: return AV_SAMPLE_FMT_S32;
    case media::WpsRecSampleFormat::F32: return AV_SAMPLE_FMT_FLT;
    case media::WpsRecSampleFormat::F64: return AV_SAMPLE_FMT_DBL;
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
media::WpsRecTimebase timebaseOf(const AVStream& stream) noexcept
{
    return media::WpsRecTimebase{stream.time_base.num, stream.time_base.den};
}

} // namespace

bool isSupportedContainer(std::string_view container) noexcept
{
    return containerFormatName(container) != nullptr;
}

WpsRecLibavMuxer::~WpsRecLibavMuxer()
{
    closeNative();
}

WpsRecStatus WpsRecLibavMuxer::open(const port::WpsRecMuxerConfig& config)
{
    if (m_state != State::Closed) {
        return WpsRecStatus{WpsRecErrorCode::AlreadyExists, "muxer already open"};
    }
    if (config.path.empty()) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "output path is empty"};
    }

    const char* formatName = containerFormatName(config.container);
    if (formatName == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            "unsupported container: " + config.container};
    }

    const std::string path = toUtf8Path(config.path);
    AVFormatContext* context = nullptr;
    int ret = avformat_alloc_output_context2(&context, nullptr, formatName, path.c_str());
    if (ret < 0 || context == nullptr) {
        return makeError(WpsRecErrorCode::NotSupported,
                         "cannot create output context for " + std::string(formatName), ret);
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
                return makeError(WpsRecErrorCode::InvalidArgument, "cannot set movflags", ret);
            }
        }
    }

    ret = avio_open(&context->pb, path.c_str(), AVIO_FLAG_WRITE);
    if (ret < 0) {
        avformat_free_context(context);
        return makeError(openErrorCode(ret), "cannot open output file " + path, ret);
    }

    m_context = context;
    m_path = config.path;
    m_trailerWritten = false; // 复用同一个对象开新文件时，上一次的收尾结论必须清掉
    // 注入标志同理：设了却没能走到 finalize（比如 writeHeader 先失败）时，
    // 标志会留到下一次，让一个健康的录制莫名失败一回。清在 open() 才是"每次打开都干净"。
    m_failTrailerForTest = false;
    m_state = State::Opened;
    return WpsRecStatus{};
}

WpsRecResult<int> WpsRecLibavMuxer::addStream(const media::WpsRecCodecParameters& parameters)
{
    if (m_state == State::Closed) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "muxer is not open"};
    }
    if (m_state != State::Opened) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition,
                            "streams must be added before writeHeader()"};
    }
    if (!parameters.valid()) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "invalid codec parameters"};
    }

    // 用 codec 描述符而不是编码器来识别：产物只需要 codec_id 与类型，录制机器上没装
    // 对应编码器也照样能封装（例如只解码播放）。
    const AVCodecDescriptor* descriptor = avcodec_descriptor_get_by_name(parameters.codecId.c_str());
    if (descriptor == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            "unknown codec: " + parameters.codecId};
    }

    const AVMediaType expected = parameters.kind == media::WpsRecMediaKind::Video
                                     ? AVMEDIA_TYPE_VIDEO
                                     : AVMEDIA_TYPE_AUDIO;
    if (descriptor->type != expected) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument,
                            "codec " + parameters.codecId + " does not match media kind"};
    }

    AVStream* stream = avformat_new_stream(m_context, nullptr);
    if (stream == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::Internal, "avformat_new_stream failed"};
    }

    AVCodecParameters* codecpar = stream->codecpar;
    codecpar->codec_type = descriptor->type;
    codecpar->codec_id = descriptor->id;
    codecpar->codec_tag = 0;
    stream->time_base = AVRational{parameters.timebase.num, parameters.timebase.den};

    if (expected == AVMEDIA_TYPE_VIDEO) {
        const media::WpsRecVideoFormat& format = parameters.videoFormat;
        codecpar->width = format.width;
        codecpar->height = format.height;
        codecpar->format = static_cast<int>(toAvPixelFormat(format.pixelFormat));
        stream->avg_frame_rate = AVRational{format.frameRate.num, format.frameRate.den};
    } else {
        const media::WpsRecAudioFormat& format = parameters.audioFormat;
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
            return WpsRecStatus{WpsRecErrorCode::Internal, "cannot allocate extradata"};
        }
        std::memcpy(codecpar->extradata, parameters.extraData.data(), parameters.extraData.size());
        codecpar->extradata_size = size;
    }

    m_streams.push_back(stream);
    return static_cast<int>(m_streams.size()) - 1;
}

WpsRecStatus WpsRecLibavMuxer::writeHeader()
{
    if (m_state == State::Closed) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "muxer is not open"};
    }
    if (m_state != State::Opened) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "header already written"};
    }
    if (m_streams.empty()) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "no stream added"};
    }

    AVDictionary* options = nullptr;
    const int ret = avformat_write_header(m_context, &options);
    av_dict_free(&options);
    if (ret < 0) {
        return makeError(writeErrorCode(ret), "avformat_write_header failed", ret);
    }

    m_state = State::HeaderWritten;
    return WpsRecStatus{};
}

WpsRecStatus WpsRecLibavMuxer::writePacket(const media::WpsRecEncodedPacket& packet)
{
    if (m_state == State::Closed) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "muxer is not open"};
    }
    if (m_state == State::Opened) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "header not written"};
    }
    if (m_state == State::Finished) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "muxer already finalized"};
    }

    const int streamIndex = packet.streamIndex();
    if (streamIndex < 0 || static_cast<std::size_t>(streamIndex) >= m_streams.size()) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "stream index out of range"};
    }
    if (!packet.valid()) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "invalid packet"};
    }

    const media::WpsRecTimebase timebase = timebaseOf(*m_streams[static_cast<std::size_t>(streamIndex)]);
    if (!timebase.valid()) {
        return WpsRecStatus{WpsRecErrorCode::Internal, "stream timebase is invalid"};
    }

    const std::span<const std::uint8_t> bytes = packet.bytes();
    if (bytes.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "packet is too large"};
    }

    AVPacket* avPacket = av_packet_alloc();
    if (avPacket == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::Internal, "cannot allocate AVPacket"};
    }

    int ret = av_new_packet(avPacket, static_cast<int>(bytes.size()));
    if (ret < 0) {
        av_packet_free(&avPacket);
        return makeError(WpsRecErrorCode::Internal, "cannot allocate packet buffer", ret);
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
    return WpsRecStatus{};
}

WpsRecStatus WpsRecLibavMuxer::finalize()
{
    if (m_state == State::Closed) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "muxer is not open"};
    }
    if (m_state == State::Opened) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "header not written"};
    }
    if (m_state == State::Finished) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "muxer already finalized"};
    }

#ifdef WPSREC_TEST_HOOKS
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
    return WpsRecStatus{};
}

void WpsRecLibavMuxer::abort() noexcept
{
    // 删不删只看"trailer 写成功过没有"，**不看当前状态**。
    // 曾经写成 `if (m_state == State::Closed) return;` + `discard = m_state != Finished`：
    // finalize() 失败时状态已经是 Closed，abort() 直接早返回，那个 discard 判断永远轮不到，
    // 于是写坏的 mp4（没有 moov、既不能播也不能续写）被留在磁盘上——
    // 而会话层的注释与文档都在说"半成品已删除"。判据挂在状态上就会重演这件事。
    const bool discard = !m_trailerWritten && !m_path.empty();
    closeNative();
    m_state = State::Closed;

    if (discard) {
        std::error_code error;
        std::filesystem::remove(m_path, error);
        // 清掉路径兼做幂等：第二次 abort() 不必再算一次判据，也不会重复删。
        m_path.clear();
    }
}

void WpsRecLibavMuxer::closeNative() noexcept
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

} // namespace wpsrec::mux
