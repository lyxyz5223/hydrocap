// 环境变量开关（HYDROCAP_AV_LOG）用 getenv 读；MSVC 把 getenv 标成不安全函数，
// 这里只关掉这条噪音。必须写在任何标准库头之前才有效。
#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "codec/hydrocaplibavaudioencoder.h"

#include "hydrocap/media/hydrocaptimebase.h"

// 与视频实现同一套边界：FFmpeg 是纯 C 头且自身没有 extern "C"，从 C++ 包含必须自己包；
// 第三方头的警告在这里关掉，/W4 只对本工程代码生效。
#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hydrocap::codec {
namespace {

/**
 * @brief 音频包对内使用的时间刻度。
 * @note 与视频实现一致取微秒。包时间戳由本实现按包序号推导，因此这里只是对外换算系数。
 */
constexpr media::HydrocapTimebase g_packetTimebase{1, 1'000'000};

/**
 * @brief 各编码标识的后端优先级。
 * @note 原生 aac 在前：它的输出跨机器一致、不依赖系统 MFT；aac_mf 只作兜底。
 *       两者都编译进来了，但是否真能打开由 open() 实测决定。
 */
constexpr std::array<std::string_view, 2> g_aacBackends{"aac", "aac_mf"};

/**
 * @brief MP3 后端。
 * @note 只有 libmp3lame：系统 MFT 里没有 MP3 编码器。avi 容器需要它
 *       （AVI 装不了 AAC），构建没带 lame 时 open() 会报出来。
 */
constexpr std::array<std::string_view, 1> g_mp3Backends{"libmp3lame"};

/**
 * @brief PCM 后端。
 * @note 只给 wav 用。pcm_s16le 没有"硬件/软件"之分，也无损、无质量档可言。
 */
constexpr std::array<std::string_view, 1> g_pcmBackends{"pcm_s16le"};

/** @brief 未指定码率时的默认值（kbps）。docs/01 FR-B3-5 的默认口径就是 128 kbps。 */
constexpr std::uint32_t g_defaultBitrateKbps = 128;

/**
 * @brief 规范编码标识。
 * @param[in] codecId 调用方给的名字。
 * @return 内部使用的规范名。
 */
std::string normalizeCodecId(std::string_view codecId)
{
    if (codecId.empty() || codecId == "aac" || codecId == "mp4a" || codecId == "aac_lc") {
        return "aac";
    }
    if (codecId == "mp3" || codecId == "libmp3lame") {
        return "mp3";
    }
    if (codecId == "pcm" || codecId == "pcm_s16le" || codecId == "wav") {
        return "pcm_s16le";
    }
    return std::string(codecId);
}

/**
 * @brief 取某个编码标识的候选后端列表。
 * @param[in] codecId 规范化的编码标识。
 * @return 候选后端视图；不认识时为空。
 */
std::span<const std::string_view> backendsFor(std::string_view codecId) noexcept
{
    if (codecId == "aac") {
        return g_aacBackends;
    }
    if (codecId == "mp3") {
        return g_mp3Backends;
    }
    if (codecId == "pcm_s16le") {
        return g_pcmBackends;
    }
    return {};
}

/**
 * @brief 取 libav 的错误描述。
 * @param[in] code libav 返回值。
 * @return 人类可读文本。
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
 * @brief 拼一条带原始错误文本的状态。
 * @param[in] code   错误分类。
 * @param[in] what   正在做什么。
 * @param[in] avCode libav 返回值，<0 时附上原文。
 * @return 状态对象。
 */
HydrocapStatus makeError(HydrocapErrorCode code, std::string_view what, int avCode)
{
    std::string message(what);
    if (avCode < 0) {
        message.append(" (");
        message.append(avErrorText(avCode));
        message.append(")");
    }
    return HydrocapStatus{code, std::move(message)};
}

/**
 * @brief 工程采样格式 → libav 采样格式（交错）。
 * @param[in] format 工程枚举。
 * @return libav 格式；不认识时 AV_SAMPLE_FMT_NONE。
 * @note S24 没有对应的 libav 格式：AVSampleFormat 只有 s16/s32/flt/dbl 这些容器宽度，
 *       没有 24 位打包。调用方真拿 s24 进来时由 open() 明确拒绝，而不是硬塞成 s32
 *       （那会让每个样本前面多一个字节，解出来全是噪声）。
 */
AVSampleFormat toAvSampleFormat(media::HydrocapSampleFormat format) noexcept
{
    switch (format) {
    case media::HydrocapSampleFormat::U8: return AV_SAMPLE_FMT_U8;
    case media::HydrocapSampleFormat::S16: return AV_SAMPLE_FMT_S16;
    case media::HydrocapSampleFormat::S24: return AV_SAMPLE_FMT_NONE;
    case media::HydrocapSampleFormat::S32: return AV_SAMPLE_FMT_S32;
    case media::HydrocapSampleFormat::F32: return AV_SAMPLE_FMT_FLT;
    case media::HydrocapSampleFormat::F64: return AV_SAMPLE_FMT_DBL;
    }
    return AV_SAMPLE_FMT_NONE;
}

/**
 * @brief libav 采样格式 → 工程枚举（平面/打包都映射到同一种数值类型）。
 * @param[in] format libav 格式。
 * @return 工程枚举；不认识时返回空。
 * @note 工程接口不区分平面与交错——HydrocapAudioFormat 明确约定交错。编码器输出 fltp 时
 *       这里填 F32，表示"每样本 32 位浮点"，封装器只用它决定 codecpar->format 的数值宽度。
 */
std::optional<media::HydrocapSampleFormat> toPortSampleFormat(AVSampleFormat format) noexcept
{
    switch (format) {
    case AV_SAMPLE_FMT_U8:
    case AV_SAMPLE_FMT_U8P: return media::HydrocapSampleFormat::U8;
    case AV_SAMPLE_FMT_S16:
    case AV_SAMPLE_FMT_S16P: return media::HydrocapSampleFormat::S16;
    case AV_SAMPLE_FMT_S32:
    case AV_SAMPLE_FMT_S32P: return media::HydrocapSampleFormat::S32;
    case AV_SAMPLE_FMT_FLT:
    case AV_SAMPLE_FMT_FLTP: return media::HydrocapSampleFormat::F32;
    case AV_SAMPLE_FMT_DBL:
    case AV_SAMPLE_FMT_DBLP: return media::HydrocapSampleFormat::F64;
    default: return std::nullopt;
    }
}

/**
 * @brief 通道数 → 工程声道布局。
 * @param[in] channels 通道数。
 * @return 对应布局；不认识的通道数按立体声处理（本实现只输出 1 或 2）。
 */
media::HydrocapChannelLayout layoutForChannels(std::uint16_t channels) noexcept
{
    switch (channels) {
    case 1: return media::HydrocapChannelLayout::Mono;
    case 6: return media::HydrocapChannelLayout::Surround51;
    case 8: return media::HydrocapChannelLayout::Surround71;
    default: return media::HydrocapChannelLayout::Stereo;
    }
}

/**
 * @brief 查询编码器声明的采样格式列表。
 * @param[in]  codec 候选编码器。
 * @param[out] count 列表长度（不含终止符）。
 * @return 列表首地址；后端不限定（全支持）或查询失败时返回 nullptr。
 * @note 不用 AVCodec::sample_fmts：那个字段在 FFmpeg 8 已弃用，编译会报 C4996。
 */
const AVSampleFormat* supportedSampleFormats(const AVCodec& codec, int& count) noexcept
{
    const void* configs = nullptr;
    count = 0;
    if (avcodec_get_supported_config(nullptr, &codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0, &configs,
                                     &count)
        < 0) {
        return nullptr;
    }
    return static_cast<const AVSampleFormat*>(configs);
}

/**
 * @brief 查询编码器声明的采样率列表。
 * @param[in]  codec 候选编码器。
 * @param[out] count 列表长度（不含终止符）。
 * @return 列表首地址；后端不限定或查询失败时返回 nullptr。
 */
const int* supportedSampleRates(const AVCodec& codec, int& count) noexcept
{
    const void* configs = nullptr;
    count = 0;
    if (avcodec_get_supported_config(nullptr, &codec, AV_CODEC_CONFIG_SAMPLE_RATE, 0, &configs,
                                     &count)
        < 0) {
        return nullptr;
    }
    return static_cast<const int*>(configs);
}

/**
 * @brief 在编码器声明的采样率里挑一个。
 * @param[in] codec     候选编码器。
 * @param[in] requested 输入采样率。
 * @return 可用的采样率。
 * @note 优先保持输入采样率；后端不收录时落到 48k，再落到 44.1k，最后退到它自己列出的
 *       第一个。之所以要换而不是直接失败，是因为设备给什么采样率由驱动决定，
 *       需求 FR-B3-5 明确要求"自动重采样、不失败"。
 */
int negotiateSampleRate(const AVCodec& codec, int requested) noexcept
{
    int count = 0;
    const int* rates = supportedSampleRates(codec, count);
    if (rates == nullptr || count <= 0) {
        return requested; // 没声明就是照单全收，交给 avcodec_open2 判断
    }

    for (int i = 0; i < count; ++i) {
        if (rates[i] == requested) {
            return requested;
        }
    }
    for (const int preferred : {48000, 44100}) {
        for (int i = 0; i < count; ++i) {
            if (rates[i] == preferred) {
                return preferred;
            }
        }
    }
    return rates[0];
}

/**
 * @brief 探测期间的 libav 日志静默器。
 * @note 与视频实现同一做法：探测失败是常态（缺驱动、缺 MFT），原因已经由 HydrocapStatus
 *       携带，不必把 FFmpeg 的 AV_LOG_ERROR 刷到 stderr。排障时设 HYDROCAP_AV_LOG=1 关闭静默。
 */
class HydrocapAvLogSilencer {
public:
    HydrocapAvLogSilencer() noexcept
        : m_level(av_log_get_level())
    {
        if (std::getenv("HYDROCAP_AV_LOG") == nullptr) {
            av_log_set_level(AV_LOG_QUIET);
        }
    }

    ~HydrocapAvLogSilencer() { av_log_set_level(m_level); }

    HydrocapAvLogSilencer(const HydrocapAvLogSilencer&) = delete;
    HydrocapAvLogSilencer& operator=(const HydrocapAvLogSilencer&) = delete;

private:
    int m_level; /**< 进入前的日志级别，析构时恢复。 */
};

/**
 * @brief 试开一个音频后端，并读出协商结果。
 * @param[in]  backend     后端名，例如 "aac"。
 * @param[in]  format      输入格式。
 * @param[in]  config      编码参数。
 * @param[out] outputFormat 协商后的编码输出格式。
 * @param[out] error       失败原因。
 * @return 成功时返回已打开的上下文，失败返回 nullptr。
 */
AVCodecContext* openAudioBackend(std::string_view backend,
                                 const media::HydrocapAudioFormat& format,
                                 const port::HydrocapEncoderConfig& config,
                                 media::HydrocapAudioFormat& outputFormat,
                                 AVSampleFormat& outputSampleFormat,
                                 std::string& error)
{
    const AVCodec* codec = avcodec_find_encoder_by_name(std::string(backend).c_str());
    if (codec == nullptr) {
        error = std::string(backend) + ": encoder not compiled in";
        return nullptr;
    }

    // 采样格式由后端声明，不靠猜：原生 aac 只收 fltp，aac_mf 只收 s16。
    int formatCount = 0;
    const AVSampleFormat* formats = supportedSampleFormats(*codec, formatCount);
    const AVSampleFormat sampleFormat =
        (formats != nullptr && formatCount > 0) ? formats[0] : AV_SAMPLE_FMT_NONE;
    if (sampleFormat == AV_SAMPLE_FMT_NONE) {
        error = std::string(backend) + ": does not declare a sample format";
        return nullptr;
    }
    const std::optional<media::HydrocapSampleFormat> portSampleFormat =
        toPortSampleFormat(sampleFormat);
    if (!portSampleFormat.has_value()) {
        error = std::string(backend) + ": unsupported sample format";
        return nullptr;
    }

    // 多声道缩混成立体声：录制场景的默认口径（docs/01 FR-B3-5），也让 MP4 的兼容性最好。
    const std::uint16_t channels = format.channels > 2 ? 2 : format.channels;
    const int sampleRate = negotiateSampleRate(*codec, format.sampleRate);

    AVCodecContext* context = avcodec_alloc_context3(codec);
    if (context == nullptr) {
        error = std::string(backend) + ": cannot allocate context";
        return nullptr;
    }

    context->sample_rate = sampleRate;
    av_channel_layout_default(&context->ch_layout, channels);
    context->sample_fmt = sampleFormat;
    // 音频编码器的时间基惯例是 1/采样率，AVFrame 的 pts 就是采样序号。
    context->time_base = AVRational{1, sampleRate};
    // 无损编码（pcm_s16le）的码率由采样参数算出来，是定值：给它赋 bit_rate 会被忽略，
    // 有些构建还会在 open 时报错。只在有损编码上设置。
    if (codec->id != AV_CODEC_ID_PCM_S16LE) {
        context->bit_rate = static_cast<std::int64_t>(
                                config.bitrateKbps > 0 ? config.bitrateKbps : g_defaultBitrateKbps)
            * 1000;
    }
    // 让 AudioSpecificConfig 落在 extradata 里，而不是塞进第一个包的 side data：
    // mp4 的 esds 就是按这份配置写的。
    context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    const int ret = avcodec_open2(context, codec, nullptr);
    if (ret < 0) {
        error = std::string(backend) + ": " + avErrorText(ret);
        avcodec_free_context(&context);
        return nullptr;
    }

    // PCM 没有固有的编码帧长：一个样本就是一个"帧"，编码器因此声明 frame_size = 0。
    // 本实现靠 FIFO 攒满整帧再送，需要一个确定的数字。1024 是 wav 生态的惯例值，
    // 对无损编码来说帧长只影响包的粒度、不影响音质。
    //
    // 只对 PCM 这么做：像 aac_mf 那样真正"每帧长度都可能不同"的实现，攒满固定长度
    // 会切出它不接受的分片，那种情况仍由下面的拒绝兜住。
    if (codec->id == AV_CODEC_ID_PCM_S16LE && context->frame_size <= 0) {
        context->frame_size = 1024;
    }

    if (context->frame_size <= 0) {
        // 本实现靠 FIFO 攒满整帧再送；声明可变帧长的后端（aac_mf 就在这个名单里）
        // 与这套切分逻辑对不上，宁可如实拒绝也不假装支持。
        error = std::string(backend)
            + ": declares a variable frame size, which this implementation does not support yet";
        avcodec_free_context(&context);
        return nullptr;
    }

    if (context->ch_layout.nb_channels != channels || context->sample_rate != sampleRate) {
        // 后端悄悄改了协商结果就不能继续：下面的重采样器是按我们选的参数建的。
        error = std::string(backend) + ": opened with an unexpected sample rate or channel count";
        avcodec_free_context(&context);
        return nullptr;
    }

    // 参数集描述的是**编码输出**，所以采样格式从打开后的上下文反查，而不是照抄声明值。
    const std::optional<media::HydrocapSampleFormat> negotiatedFormat =
        toPortSampleFormat(context->sample_fmt);
    if (!negotiatedFormat.has_value()) {
        error = std::string(backend) + ": negotiated an unsupported sample format";
        avcodec_free_context(&context);
        return nullptr;
    }

    outputFormat = media::HydrocapAudioFormat{
        context->sample_rate,
        static_cast<std::uint16_t>(channels),
        *negotiatedFormat,
        layoutForChannels(channels)};
    outputSampleFormat = context->sample_fmt;
    return context;
}

} // namespace

bool isSupportedAudioCodec(std::string_view codecId) noexcept
{
    const std::string normalized = normalizeCodecId(codecId);
    return !backendsFor(normalized).empty();
}

std::vector<std::string> availableAudioEncoderBackends(std::string_view codecId)
{
    std::vector<std::string> usable;
    const std::string normalized = normalizeCodecId(codecId);
    const media::HydrocapAudioFormat probe{48000, 2, media::HydrocapSampleFormat::S16,
                                         media::HydrocapChannelLayout::Stereo};
    const HydrocapAvLogSilencer silence;
    for (const std::string_view backend : backendsFor(normalized)) {
        std::string error;
        media::HydrocapAudioFormat negotiated;
        AVSampleFormat negotiatedSampleFormat = AV_SAMPLE_FMT_NONE;
        AVCodecContext* context =
            openAudioBackend(backend, probe, port::HydrocapEncoderConfig{}, negotiated,
                             negotiatedSampleFormat, error);
        if (context != nullptr) {
            usable.emplace_back(backend);
            avcodec_free_context(&context);
        }
    }
    return usable;
}

HydrocapLibavAudioEncoder::HydrocapLibavAudioEncoder(std::string codecId, int streamIndex)
    : m_codecId(normalizeCodecId(codecId))
    , m_streamIndex(streamIndex)
{
}

HydrocapLibavAudioEncoder::~HydrocapLibavAudioEncoder()
{
    close();
}

HydrocapStatus HydrocapLibavAudioEncoder::open(const media::HydrocapAudioFormat& format,
                                           const port::HydrocapEncoderConfig& config)
{
    if (m_open) {
        return HydrocapStatus{HydrocapErrorCode::AlreadyExists, "encoder already open"};
    }
    if (!format.valid()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid audio format"};
    }
    if (toAvSampleFormat(format.sampleFormat) == AV_SAMPLE_FMT_NONE) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "unsupported input sample format"};
    }

    const std::span<const std::string_view> candidates = backendsFor(m_codecId);
    if (candidates.empty()) {
        return HydrocapStatus{HydrocapErrorCode::NotSupported, "unsupported audio codec: " + m_codecId};
    }

    // 上下文在局部变量里试，全部成功后才交给成员：open 失败不能留下半开状态。
    AVCodecContext* context = nullptr;
    media::HydrocapAudioFormat outputFormat;
    AVSampleFormat outputSampleFormat = AV_SAMPLE_FMT_NONE;
    std::string chosen;
    std::string tried;
    std::string lastError;
    {
        const HydrocapAvLogSilencer silence;
        for (const std::string_view backend : candidates) {
            if (!tried.empty()) {
                tried.append(", ");
            }
            tried.append(backend);
            std::string error;
            context = openAudioBackend(backend, format, config, outputFormat, outputSampleFormat,
                                       error);
            if (context != nullptr) {
                chosen.assign(backend);
                break;
            }
            lastError = std::move(error);
        }
    }

    if (context == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            "no usable " + m_codecId + " encoder, tried [" + tried
                                + "], last error: " + lastError};
    }

    const auto channels = static_cast<int>(outputFormat.channels);
    const int frameSize = context->frame_size;

    // 重采样器：输入交错 PCM → 后端要的采样格式/采样率/声道数。
    SwrContext* swr = nullptr;
    AVChannelLayout inLayout{};
    AVChannelLayout outLayout{};
    av_channel_layout_default(&inLayout, format.channels);
    av_channel_layout_default(&outLayout, channels);
    int ret = swr_alloc_set_opts2(&swr, &outLayout, outputSampleFormat, outputFormat.sampleRate,
                                  &inLayout, toAvSampleFormat(format.sampleFormat),
                                  format.sampleRate, 0, nullptr);
    av_channel_layout_uninit(&inLayout);
    av_channel_layout_uninit(&outLayout);
    if (ret < 0 || swr == nullptr) {
        avcodec_free_context(&context);
        return makeError(HydrocapErrorCode::Internal, "cannot create resampler", ret);
    }
    ret = swr_init(swr);
    if (ret < 0) {
        swr_free(&swr);
        avcodec_free_context(&context);
        return makeError(HydrocapErrorCode::Internal, "cannot initialise resampler", ret);
    }

    // FIFO 的样本格式必须与编码器输入一致；容量先给两帧，写入时它自己会扩。
    AVAudioFifo* fifo = av_audio_fifo_alloc(outputSampleFormat, channels, frameSize * 2);
    if (fifo == nullptr) {
        swr_free(&swr);
        avcodec_free_context(&context);
        return HydrocapStatus{HydrocapErrorCode::Internal, "cannot allocate audio fifo"};
    }

    AVFrame* frame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();
    if (frame == nullptr || packet == nullptr) {
        av_frame_free(&frame);
        av_packet_free(&packet);
        av_audio_fifo_free(fifo);
        swr_free(&swr);
        avcodec_free_context(&context);
        return HydrocapStatus{HydrocapErrorCode::Internal, "cannot allocate frame or packet"};
    }

    frame->format = outputSampleFormat;
    frame->sample_rate = outputFormat.sampleRate;
    av_channel_layout_default(&frame->ch_layout, channels);
    frame->nb_samples = frameSize;
    ret = av_frame_get_buffer(frame, 0);
    if (ret < 0) {
        av_frame_free(&frame);
        av_packet_free(&packet);
        av_audio_fifo_free(fifo);
        swr_free(&swr);
        avcodec_free_context(&context);
        return makeError(HydrocapErrorCode::Internal, "cannot allocate audio frame", ret);
    }

    m_context = context;
    m_swr = swr;
    m_fifo = fifo;
    m_frame = frame;
    m_packet = packet;
    m_backendName = std::move(chosen);
    m_inputFormat = format;
    m_outputFormat = outputFormat;
    m_frameSize = frameSize;
    m_outputSampleFormat = static_cast<int>(outputSampleFormat);
    m_basePtsNs = 0;
    m_packetCount = 0;
    m_sentSamples = 0;
    // "换零点"的判据是"偏离超过一个编码帧"，所以这个阈值只能在 frame_size 定下来之后算。
    m_jumpThresholdNs = outputFormat.sampleRate > 0
        ? av_rescale(frameSize, 1'000'000'000, outputFormat.sampleRate)
        : 0;
    m_nextInputPtsNs = 0;
    m_hasBasePts = false;
    m_drained = false;
    m_open = true;

    m_parameters = media::HydrocapCodecParameters{};
    m_parameters.kind = media::HydrocapMediaKind::Audio;
    m_parameters.codecId = m_codecId;
    m_parameters.timebase = g_packetTimebase;
    m_parameters.audioFormat = outputFormat;
    if (m_context->extradata != nullptr && m_context->extradata_size > 0) {
        const auto* bytes = reinterpret_cast<const std::byte*>(m_context->extradata);
        m_parameters.extraData.assign(bytes, bytes + m_context->extradata_size);
    }
    return HydrocapStatus{};
}

void HydrocapLibavAudioEncoder::noteInputPts(const media::HydrocapAudioFrame& frame) noexcept
{
    const std::int64_t pts = frame.pts().count();
    const std::int64_t durationNs = m_inputFormat.sampleRate > 0
        ? av_rescale(frame.frameCount(), 1'000'000'000, m_inputFormat.sampleRate)
        : 0;

    if (!m_hasBasePts) {
        // 第一段进来时把时间轴原点固定下来。不能用 0 当"还没设过"的哨兵——
        // 真实录制里首帧 pts 很可能就是 0，那样每段都会重设。
        m_basePtsNs = pts;
        m_hasBasePts = true;
        m_nextInputPtsNs = pts + durationNs;
        return;
    }

    const std::int64_t delta = pts - m_nextInputPtsNs;
    m_nextInputPtsNs = pts + durationNs;
    if (delta <= m_jumpThresholdNs && delta >= -m_jumpThresholdNs) {
        return; // 连续输入：时间轴本来就在该在的位置上，什么都不用做
    }

    // 走到这里说明源换了零点：暂停恢复时会话把帧平移到 anchor，或设备重开重新计数。
    // 包时间轴必须跟着跳，否则输出仍按"累计采样数"排——会话平移出去的那一段白做，
    // 恢复点上音频落回原处，与视频错开。
    //
    // 阈值取"一个编码帧"而不是"一个采样"：输出最小粒度就是一帧，比这更小的错位根本
    // 体现不出来，按它 rebase 只会让时间戳跟着输入抖动，反而可能造出非单调 pts。
    //
    // FIFO 里还没编的残留（暂停前不足一帧的那点）时间上仍在新段之前，先把它扣掉，
    // 让"下一个包"正好落在新段的首块上；否则每次恢复都会多出一块（最多 21.3 ms）偏移。
    const std::int64_t pendingNs = m_outputFormat.sampleRate > 0
        ? av_rescale(av_audio_fifo_size(m_fifo), 1'000'000'000, m_outputFormat.sampleRate)
        : 0;
    const std::int64_t relativeNs = m_outputFormat.sampleRate > 0
        ? av_rescale(m_packetCount * static_cast<std::int64_t>(m_frameSize), 1'000'000'000,
                     m_outputFormat.sampleRate)
        : 0;
    const std::int64_t rebased = pts - pendingNs - relativeNs;

    // 只往前接。输入往回跳（源换了零点却没跟着平移）时保持原时间轴：宁可错开也不倒退，
    // 封装器遇到 dts 不单调会直接让整场录制失败。
    if (rebased > m_basePtsNs) {
        m_basePtsNs = rebased;
    }
}

HydrocapStatus HydrocapLibavAudioEncoder::pushToFifo(const media::HydrocapAudioFrame& frame)
{
    const int inSamples = static_cast<int>(frame.frameCount());
    if (inSamples <= 0) {
        return HydrocapStatus{}; // 空段没有数据，接受但什么也不做
    }

    noteInputPts(frame);

    // 采样格式直接用打开时协商出的 AVSampleFormat，不绕工程枚举来回转：
    // 工程枚举没有"平面/交错"这一维，FLTP → F32 → FLT 会把两平面的数据写成一平面。
    const AVSampleFormat outFormat = static_cast<AVSampleFormat>(m_outputSampleFormat);
    const int maxOutSamples = static_cast<int>(av_rescale_rnd(
        swr_get_delay(m_swr, m_inputFormat.sampleRate) + inSamples, m_outputFormat.sampleRate,
        m_inputFormat.sampleRate, AV_ROUND_UP));
    if (maxOutSamples <= 0) {
        return HydrocapStatus{HydrocapErrorCode::Internal, "resampler produced an empty buffer size"};
    }

    if (maxOutSamples > m_swrCapacity) {
        if (m_swrBuffer != nullptr) {
            av_freep(&m_swrBuffer[0]);
            av_freep(&m_swrBuffer);
        }
        const int allocated = av_samples_alloc_array_and_samples(
            &m_swrBuffer, nullptr, static_cast<int>(m_outputFormat.channels), maxOutSamples,
            outFormat, 0);
        if (allocated < 0) {
            m_swrCapacity = 0;
            return makeError(HydrocapErrorCode::Internal, "cannot allocate resample buffer", allocated);
        }
        m_swrCapacity = maxOutSamples;
    }

    const std::uint8_t* source[1] = {frame.data()};
    const int converted = swr_convert(m_swr, m_swrBuffer, m_swrCapacity, source, inSamples);
    if (converted < 0) {
        return makeError(HydrocapErrorCode::EncodeFailed, "swr_convert failed", converted);
    }
    if (converted == 0) {
        return HydrocapStatus{}; // 全部滞留在重采样器里，等下一段
    }

    const int written = av_audio_fifo_write(m_fifo, reinterpret_cast<void**>(m_swrBuffer),
                                            converted);
    if (written < 0) {
        return makeError(HydrocapErrorCode::Internal, "cannot write the resampled audio to fifo",
                         written);
    }
    if (written < converted) {
        return HydrocapStatus{HydrocapErrorCode::Internal,
                            "audio fifo accepted fewer samples than the resampler produced"};
    }
    return HydrocapStatus{};
}

HydrocapStatus HydrocapLibavAudioEncoder::encodeOneFrame(port::IHydrocapPacketSink& sink)
{
    const int ret = av_frame_make_writable(m_frame);
    if (ret < 0) {
        return makeError(HydrocapErrorCode::Internal, "cannot make audio frame writable", ret);
    }

    const int read = av_audio_fifo_read(m_fifo, reinterpret_cast<void**>(m_frame->data),
                                        m_frameSize);
    if (read != m_frameSize) {
        return HydrocapStatus{HydrocapErrorCode::Internal,
                            "audio fifo returned fewer samples than one frame"};
    }

    m_frame->nb_samples = m_frameSize;
    // AVFrame 的 pts 单位是 1/采样率（见 open 里的 time_base），所以直接用采样序号。
    m_frame->pts = m_sentSamples;
    m_sentSamples += m_frameSize;
    return sendFrame(sink);
}

HydrocapStatus HydrocapLibavAudioEncoder::sendFrame(port::IHydrocapPacketSink& sink)
{
    // 先排空再送帧：上一次可能还压着包没取，不收就会拿到 EAGAIN。
    HydrocapStatus status = drainPackets(sink);
    if (!status.ok()) {
        return status;
    }

    int ret = avcodec_send_frame(m_context, m_frame);
    if (ret == AVERROR(EAGAIN)) {
        status = drainPackets(sink);
        if (!status.ok()) {
            return status;
        }
        ret = avcodec_send_frame(m_context, m_frame);
    }
    if (ret < 0) {
        return makeError(HydrocapErrorCode::EncodeFailed, "avcodec_send_frame failed", ret);
    }

    status = drainPackets(sink);
    if (status.ok() && m_parameters.extraData.empty() && m_context->extradata_size > 0) {
        // 少数后端要到真正编过一帧之后才给出 AudioSpecificConfig，这里补一次。
        const auto* bytes = reinterpret_cast<const std::byte*>(m_context->extradata);
        m_parameters.extraData.assign(bytes, bytes + m_context->extradata_size);
    }
    return status;
}

media::HydrocapMediaTime HydrocapLibavAudioEncoder::ptsForPacket(std::int64_t index) const noexcept
{
    if (m_outputFormat.sampleRate <= 0 || m_frameSize <= 0) {
        return media::HydrocapMediaTime{m_basePtsNs};
    }
    // 第 index 个包的起点 = 原点 + index 帧的采样数换算成纳秒。
    // 用整数一次算完（而不是逐包累加每帧时长），避免 1024/48000 这种除不尽的比值累积漂移。
    const std::int64_t samples = index * static_cast<std::int64_t>(m_frameSize);
    const std::int64_t offsetNs = av_rescale(samples, 1'000'000'000, m_outputFormat.sampleRate);
    return media::HydrocapMediaTime{m_basePtsNs + offsetNs};
}

HydrocapStatus HydrocapLibavAudioEncoder::emitPacket(const AVPacket& packet,
                                                 port::IHydrocapPacketSink& sink)
{
    if (packet.size <= 0) {
        return HydrocapStatus{HydrocapErrorCode::EncodeFailed, "encoder produced an empty packet"};
    }

    const auto size = static_cast<std::size_t>(packet.size);
    auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(size);
    if (buffer == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::Internal, "cannot allocate packet buffer"};
    }
    std::memcpy(buffer->data(), packet.data, size);

    // 时间戳一律由本实现推导，不读 packet.pts：AAC 后端给的是编码器内部的帧序号
    // （从 0 起），直接采用会把音频时间轴拉回零点，封装层随后就会报 dts 不单调。
    const media::HydrocapMediaTime pts = ptsForPacket(m_packetCount);
    const media::HydrocapMediaTime duration = media::HydrocapMediaTime{
        av_rescale(m_frameSize, 1'000'000'000, m_outputFormat.sampleRate)};
    ++m_packetCount;

    const media::HydrocapEncodedPacket encoded{
        media::HydrocapMediaKind::Audio,
        m_streamIndex,
        buffer,
        size,
        pts,
        pts,
        duration,
        true}; // AAC 每包都能独立解码，没有"非关键帧"的概念
    return sink.onPacket(encoded);
}

HydrocapStatus HydrocapLibavAudioEncoder::drainPackets(port::IHydrocapPacketSink& sink)
{
    while (true) {
        const int ret = avcodec_receive_packet(m_context, m_packet);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
            return HydrocapStatus{};
        }
        if (ret < 0) {
            return makeError(HydrocapErrorCode::EncodeFailed, "avcodec_receive_packet failed", ret);
        }

        const HydrocapStatus status = emitPacket(*m_packet, sink);
        av_packet_unref(m_packet);
        if (!status.ok()) {
            return status;
        }
    }
}

HydrocapStatus HydrocapLibavAudioEncoder::encode(const media::HydrocapAudioFrame& frame,
                                             port::IHydrocapPacketSink& sink)
{
    if (!m_open) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "encoder is not open"};
    }
    if (m_drained) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                            "encoder was flushed; create a new encoder to keep encoding"};
    }
    if (!frame.valid()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid audio frame"};
    }
    if (frame.format() != m_inputFormat) {
        // 中途换采样率/声道需要重开编码器；静默接受会让下游收到与流描述不符的音频。
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                            "frame format does not match the format passed to open()"};
    }

    HydrocapStatus status = pushToFifo(frame);
    if (!status.ok()) {
        return status;
    }

    while (av_audio_fifo_size(m_fifo) >= m_frameSize) {
        status = encodeOneFrame(sink);
        if (!status.ok()) {
            return status;
        }
    }
    return HydrocapStatus{};
}

HydrocapStatus HydrocapLibavAudioEncoder::flush(port::IHydrocapPacketSink& sink)
{
    if (!m_open) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "encoder is not open"};
    }
    if (m_drained) {
        return HydrocapStatus{}; // 可重复调用：第二次起不再产出包
    }

    // 先把 FIFO 里够一整帧的送完（正常流程不会剩下，防御性保留）。
    HydrocapStatus status = HydrocapStatus{};
    while (av_audio_fifo_size(m_fifo) >= m_frameSize) {
        status = encodeOneFrame(sink);
        if (!status.ok()) {
            return status;
        }
    }

    const int remaining = av_audio_fifo_size(m_fifo);
    if (remaining > 0) {
        // AAC 不接受半帧，残留只能补零凑满。代价是产物最多长出一帧（48k 下 21ms），
        // 换回来的是"最后这点声音不丢"——收尾丢数据比多 21ms 静音更难解释。
        const int ret = av_frame_make_writable(m_frame);
        if (ret < 0) {
            return makeError(HydrocapErrorCode::Internal, "cannot make audio frame writable", ret);
        }
        const int channels = static_cast<int>(m_outputFormat.channels);
        av_samples_set_silence(m_frame->data, 0, m_frameSize, channels,
                               static_cast<AVSampleFormat>(m_outputSampleFormat));
        const int read = av_audio_fifo_read(m_fifo, reinterpret_cast<void**>(m_frame->data),
                                            remaining);
        if (read != remaining) {
            return HydrocapStatus{HydrocapErrorCode::Internal,
                                "audio fifo returned fewer samples than expected"};
        }

        m_frame->nb_samples = m_frameSize;
        m_frame->pts = m_sentSamples;
        m_sentSamples += m_frameSize;
        status = sendFrame(sink);
        if (!status.ok()) {
            return status;
        }
    }

    // 送 NULL 是 FFmpeg 的"输入结束"信号，逼编码器把内部残余吐出来。
    const int ret = avcodec_send_frame(m_context, nullptr);
    if (ret < 0 && ret != AVERROR_EOF) {
        return makeError(HydrocapErrorCode::EncodeFailed, "cannot enter draining mode", ret);
    }
    status = drainPackets(sink);
    if (!status.ok()) {
        return status;
    }

    // 与视频实现一致：flush 结束本次编码会话，之后只能 close。
    m_drained = true;
    return HydrocapStatus{};
}

void HydrocapLibavAudioEncoder::close() noexcept
{
    releaseNative();
    m_open = false;
    m_drained = false;
    m_inputFormat = media::HydrocapAudioFormat{};
    m_outputFormat = media::HydrocapAudioFormat{};
    m_parameters = media::HydrocapCodecParameters{};
    m_backendName.clear();
    m_frameSize = 0;
    m_outputSampleFormat = 0;
    m_basePtsNs = 0;
    m_packetCount = 0;
    m_sentSamples = 0;
    m_nextInputPtsNs = 0;
    m_jumpThresholdNs = 0;
    m_hasBasePts = false;
}

void HydrocapLibavAudioEncoder::releaseNative() noexcept
{
    if (m_swrBuffer != nullptr) {
        av_freep(&m_swrBuffer[0]);
        av_freep(&m_swrBuffer);
        m_swrCapacity = 0;
    }
    if (m_frame != nullptr) {
        av_frame_free(&m_frame);
    }
    if (m_packet != nullptr) {
        av_packet_free(&m_packet);
    }
    if (m_fifo != nullptr) {
        av_audio_fifo_free(m_fifo);
        m_fifo = nullptr;
    }
    if (m_swr != nullptr) {
        swr_free(&m_swr);
    }
    if (m_context != nullptr) {
        avcodec_free_context(&m_context);
    }
}

} // namespace hydrocap::codec
