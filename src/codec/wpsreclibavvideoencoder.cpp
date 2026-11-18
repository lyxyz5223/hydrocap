// 环境变量开关（WPSREC_AV_LOG）用 getenv 读；MSVC 把 getenv 标成不安全函数，
// 这里只关掉这条噪音。必须写在任何标准库头之前才有效。
#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "codec/wpsreclibavvideoencoder.h"

#include "wpsrec/media/wpsrectimebase.h"

// 与封装模块同一套边界：FFmpeg 是纯 C 头且自身没有 extern "C"，从 C++ 包含必须自己包；
// 第三方头的警告在这里关掉，/W4 只对本工程代码生效。
#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace wpsrec::codec {
namespace {

/**
 * @brief 编码器内部使用的时间基。
 * @note 取 1/1e6（微秒）而不是 1/1e9：纳秒分母在部分编码器里会参与乘法，32 位中间量容易溢出；
 *       微秒对录制场景足够（33.3ms 的帧间隔差 0.3µs 才丢一个 tick），且毫秒级的输入能精确往返。
 *       包交出去时再换回纳秒，所以对外仍然是 WpsRecMediaTime。
 */
constexpr media::WpsRecTimebase g_encoderTimebase{1, 1'000'000};

/**
 * @brief 各编码标识的后端优先级。
 * @note 硬件优先、软件兜底。这里是"尝试顺序"，不是"可用性保证"——缺驱动或 DLL 的
 *       后端会在 open 时失败，自动落到下一个。
 * @warning 已知风险 C1：白名单只含 Windows 后端，非 Windows 平台即使有可用编码器也会报
 *          NotSupported；C2：pix_fmt 固定 yuv420p，只吃 nv12 的 h264_qsv 永远被跳过。
 *          详见 docs/06-编码模块实现.md §8。
 */
constexpr std::array<std::string_view, 6> g_h264Backends{
    "h264_nvenc", "h264_qsv", "h264_amf", "h264_mf", "libx264", "libopenh264"};
constexpr std::array<std::string_view, 5> g_hevcBackends{
    "hevc_nvenc", "hevc_qsv", "hevc_amf", "hevc_mf", "libx265"};

/**
 * @brief 规范编码标识。
 * @param[in] codecId 调用方给的名字。
 * @return 内部使用的规范名。
 */
std::string normalizeCodecId(std::string_view codecId)
{
    if (codecId.empty() || codecId == "h264" || codecId == "avc1" || codecId == "avc") {
        return "h264";
    }
    if (codecId == "hevc" || codecId == "h265" || codecId == "hvc1") {
        return "hevc";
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
    if (codecId == "h264") {
        return g_h264Backends;
    }
    if (codecId == "hevc") {
        return g_hevcBackends;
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
 * @brief 像素格式映射。
 * @param[in] format 工程内的像素格式。
 * @return libav 像素格式；不认识时 AV_PIX_FMT_NONE。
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
 * @brief 把 libav 的像素格式翻回工程枚举。
 * @param[in] format libav 像素格式。
 * @return 认识的格式返回对应枚举，其余返回空。
 * @note 参数集描述的是**编码输出**而不是输入，所以这里必须从打开后的 context 反查，
 *       而不是照着 open() 的愿望填一个常量——否则一旦后端协商出别的格式，
 *       parameters() 就会对封装器说谎（见 docs/06 §10）。
 */
std::optional<media::WpsRecPixelFormat> toPortPixelFormat(AVPixelFormat format) noexcept
{
    switch (format) {
    case AV_PIX_FMT_BGRA: return media::WpsRecPixelFormat::Bgra;
    case AV_PIX_FMT_RGBA: return media::WpsRecPixelFormat::Rgba;
    case AV_PIX_FMT_RGB24: return media::WpsRecPixelFormat::Rgb24;
    case AV_PIX_FMT_NV12: return media::WpsRecPixelFormat::Nv12;
    case AV_PIX_FMT_YUV420P: return media::WpsRecPixelFormat::Yuv420p;
    case AV_PIX_FMT_YUV444P: return media::WpsRecPixelFormat::Yuv444p;
    default: return std::nullopt;
    }
}

/**
 * @brief 计算每秒多少帧。
 * @param[in] frameRate 帧率。
 * @return 取整后的帧率，至少为 1。
 */
int framesPerSecond(const media::WpsRecVideoFormat& format) noexcept
{
    const int fps = format.frameRate.num / format.frameRate.den;
    return fps > 0 ? fps : 30;
}

/**
 * @brief 没给码率时按分辨率估一个合理值。
 * @param[in] format 视频格式。
 * @return 目标码率（kbps）。
 * @note 约 0.07 bit/像素/帧，1080p30 落在 4.3 Mbps 附近，屏幕内容足够清晰又不至于撑爆磁盘。
 */
std::uint32_t defaultBitrateKbps(const media::WpsRecVideoFormat& format) noexcept
{
    const std::int64_t pixelsPerSecond =
        static_cast<std::int64_t>(format.width) * format.height * framesPerSecond(format);
    const std::int64_t kbps = pixelsPerSecond * 7 / 100'000;
    return static_cast<std::uint32_t>(std::max<std::int64_t>(kbps, 500));
}

/**
 * @brief 按配置调整一个已分配但未打开的编码器上下文。
 * @param[in,out] context 编码器上下文。
 * @param[in]     format  输入格式。
 * @param[in]     config  调用方的编码参数。
 * @note 只设置后端肯定认识的核心字段；可选参数一律先 av_opt_find 探测再设——
 *       "预设档/CRF" 是 x264 一类的私有选项，openh264 与硬件编码器上并不存在，
 *       直接 av_opt_set 会返回 AVERROR_OPTION_NOT_FOUND 把 open 弄失败。
 */
void applySettings(AVCodecContext& context,
                   const media::WpsRecVideoFormat& format,
                   const port::WpsRecEncoderConfig& config)
{
    context.width = format.width;
    context.height = format.height;
    context.time_base = AVRational{g_encoderTimebase.num, g_encoderTimebase.den};
    context.framerate = AVRational{format.frameRate.num, format.frameRate.den};
    // 录制侧统一输出 4:2:0：解码器与播放器兼容性最好，体积也最小。
    context.pix_fmt = AV_PIX_FMT_YUV420P;
    // 让 SPS/PPS 落在 extradata 里而不是每个 IDR 前面：mp4 的 avcC 就是这么来的。
    context.flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    context.bit_rate =
        static_cast<std::int64_t>(config.bitrateKbps > 0 ? config.bitrateKbps
                                                        : defaultBitrateKbps(format))
        * 1000;

    const int fps = framesPerSecond(format);
    context.gop_size = config.zeroLatency ? std::max(1, fps / 2) : fps;
    // 录制端一律不用 B 帧，哪怕没要求低延迟：
    //   * B 帧要重排，包里 pts 不再单调，封装与分段拼接都得多一层处理；
    //   * 屏幕内容以静止/滚动为主，B 帧省下的码率有限，换来的复杂度不划算；
    //   * 预览、暂停续录都希望"喂进去就吐出来"，不想攒半秒。
    context.max_b_frames = 0;

    if (config.quality > 0) {
        // 质量模式优先用后端自己的 CRF；没有这个选项就退回 FFmpeg 的全局量化参数。
        if (av_opt_find(context.priv_data, "crf", nullptr, 0, 0) != nullptr) {
            av_opt_set_int(context.priv_data, "crf", config.quality, 0);
        } else {
            context.flags |= AV_CODEC_FLAG_QSCALE;
            context.global_quality = FF_QP2LAMBDA * config.quality;
        }
    }

    if (!config.preset.empty() && av_opt_find(context.priv_data, "preset", nullptr, 0, 0) != nullptr) {
        av_opt_set(context.priv_data, "preset", config.preset.c_str(), 0);
    }
}

/**
 * @brief 试开一个后端。
 * @param[in] backend 后端名，例如 "libopenh264"。
 * @param[in] format  输入格式。
 * @param[in] config  编码参数。
 * @param[out] error  失败时的原因。
 * @return 成功时返回已打开的上下文，失败返回 nullptr。
 * @note 探测就是"真的打开一次"：名字存在不代表能用（缺驱动、缺 DLL 都会在 open 阶段炸）。
 */
AVCodecContext* tryOpenBackend(std::string_view backend,
                               const media::WpsRecVideoFormat& format,
                               const port::WpsRecEncoderConfig& config,
                               std::string& error)
{
    const AVCodec* codec = avcodec_find_encoder_by_name(std::string(backend).c_str());
    if (codec == nullptr) {
        error = std::string(backend) + ": encoder not compiled in";
        return nullptr;
    }

    AVCodecContext* context = avcodec_alloc_context3(codec);
    if (context == nullptr) {
        error = std::string(backend) + ": cannot allocate context";
        return nullptr;
    }

    applySettings(*context, format, config);
    const int ret = avcodec_open2(context, codec, nullptr);
    if (ret < 0) {
        error = std::string(backend) + ": " + avErrorText(ret);
        avcodec_free_context(&context);
        return nullptr;
    }
    return context;
}

/**
 * @brief 探测期间的 libav 日志静默器。
 * @note 探测靠"真的打开、真的编一帧"判断可用性，失败是常态，libav 会把每次失败以
 *       AV_LOG_ERROR 打到 stderr（nvenc 驱动版本不够、AMF 缺 DLL、qsv 不收 yuv420p…）。
 *       这些噪声对使用者没有意义——失败原因已经由 WpsRecStatus 携带。因此探测期间把
 *       日志级别压到 AV_LOG_QUIET，析构时原样恢复（不改变调用方的全局设置）。
 *       排障需要看原始日志时，设环境变量 WPSREC_AV_LOG=1 即可关闭静默。
 */
class WpsRecAvLogSilencer {
public:
    WpsRecAvLogSilencer() noexcept
        : m_level(av_log_get_level())
    {
        if (std::getenv("WPSREC_AV_LOG") == nullptr) {
            av_log_set_level(AV_LOG_QUIET);
        }
    }

    ~WpsRecAvLogSilencer() { av_log_set_level(m_level); }

    WpsRecAvLogSilencer(const WpsRecAvLogSilencer&) = delete;
    WpsRecAvLogSilencer& operator=(const WpsRecAvLogSilencer&) = delete;

private:
    int m_level; /**< 进入前的日志级别，析构时恢复。 */
};

/**
 * @brief 真编一帧，确认后端不只是"能打开"。
 * @param[in]  context 已打开、参数已协商好的上下文。
 * @param[out] error   失败原因。
 * @return true 表示至少能接受一帧。
 * @note 只要求 avcodec_send_frame 成功，不强求立刻出包：延迟编码器（MediaFoundation）
 *       攒帧是合法行为，编不动才是问题。实测 hevc_mf 能 open、能协商，却在这一步返回
 *       "Generic error in an external library"——这正是"只试开不试编"漏掉的那类后端。
 */
bool smokeEncodeWorks(AVCodecContext* context, std::string& error)
{
    AVFrame* frame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();
    if (frame == nullptr || packet == nullptr) {
        av_frame_free(&frame);
        av_packet_free(&packet);
        error = "cannot allocate probe frame";
        return false;
    }

    frame->format = context->pix_fmt;
    frame->width = context->width;
    frame->height = context->height;
    if (av_frame_get_buffer(frame, 32) < 0) {
        av_frame_free(&frame);
        av_packet_free(&packet);
        error = "cannot allocate probe frame buffer";
        return false;
    }

    // 填一块全零的中性画面：只验证"编得动"，不对内容做任何要求。
    // 逐平面按色度抽样率算行数，避免把 NV12 的半高色度平面写出界。
    const AVPixFmtDescriptor* descriptor = av_pix_fmt_desc_get(context->pix_fmt);
    for (int plane = 0; plane < AV_NUM_DATA_POINTERS && frame->data[plane] != nullptr; ++plane) {
        int rows = frame->height;
        if (descriptor != nullptr && (plane == 1 || plane == 2)) {
            rows = (frame->height + (1 << descriptor->log2_chroma_h) - 1) >> descriptor->log2_chroma_h;
        }
        std::memset(frame->data[plane], 0,
                    static_cast<std::size_t>(frame->linesize[plane]) * static_cast<std::size_t>(rows));
    }

    bool ok = true;
    const int sent = avcodec_send_frame(context, frame);
    if (sent < 0) {
        error = "probe frame rejected: " + avErrorText(sent);
        ok = false;
    } else {
        // 把探测帧可能立刻产出的包丢掉：这里只关心"能不能编"。
        while (true) {
            const int ret = avcodec_receive_packet(context, packet);
            av_packet_unref(packet);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                break;
            }
            if (ret < 0) {
                error = "probe drain failed: " + avErrorText(ret);
                ok = false;
                break;
            }
        }
    }

    av_frame_free(&frame);
    av_packet_free(&packet);
    return ok;
}

/**
 * @brief 打开一个后端，并确认它真能编码。
 * @param[in]  backend 后端名。
 * @param[in]  format  输入格式。
 * @param[in]  config  编码参数。
 * @param[out] error   失败原因。
 * @return 可用时返回一台**干净**的已打开上下文，否则 nullptr。
 * @note 试编会消耗一帧并可能吐出包，所以验过之后必须重开一台：带状态的上下文会让
 *       第一个真实包带上探测帧的 pts 与关键帧标记。
 */
AVCodecContext* openVerifiedBackend(std::string_view backend,
                                    const media::WpsRecVideoFormat& format,
                                    const port::WpsRecEncoderConfig& config,
                                    std::string& error)
{
    AVCodecContext* probe = tryOpenBackend(backend, format, config, error);
    if (probe == nullptr) {
        return nullptr;
    }

    std::string smokeError;
    const bool encodable = smokeEncodeWorks(probe, smokeError);
    avcodec_free_context(&probe);
    if (!encodable) {
        error = std::string(backend) + ": " + smokeError;
        return nullptr;
    }
    return tryOpenBackend(backend, format, config, error);
}

} // namespace

bool isSupportedVideoCodec(std::string_view codecId) noexcept
{
    const std::string normalized = normalizeCodecId(codecId);
    return !backendsFor(normalized).empty();
}

std::vector<std::string> availableVideoEncoderBackends(std::string_view codecId)
{
    std::vector<std::string> usable;
    const std::string normalized = normalizeCodecId(codecId);
    const media::WpsRecVideoFormat probe{320, 240, media::WpsRecPixelFormat::Bgra, {30, 1}};
    const WpsRecAvLogSilencer silence;
    for (const std::string_view backend : backendsFor(normalized)) {
        std::string error;
        // 与 open() 用同一套判据：能打开 **且** 真能编一帧才算可用。
        AVCodecContext* context = openVerifiedBackend(backend, probe, port::WpsRecEncoderConfig{}, error);
        if (context != nullptr) {
            usable.emplace_back(backend);
            avcodec_free_context(&context);
        }
    }
    return usable;
}

WpsRecLibavVideoEncoder::WpsRecLibavVideoEncoder(std::string codecId, int streamIndex)
    : m_codecId(normalizeCodecId(codecId))
    , m_streamIndex(streamIndex)
{
}

WpsRecLibavVideoEncoder::~WpsRecLibavVideoEncoder()
{
    close();
}

WpsRecStatus WpsRecLibavVideoEncoder::open(const media::WpsRecVideoFormat& format,
                                           const port::WpsRecEncoderConfig& config)
{
    if (m_open) {
        return WpsRecStatus{WpsRecErrorCode::AlreadyExists, "encoder already open"};
    }
    if (!format.valid()) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "invalid video format"};
    }
    if (!media::isEvenDimension(format)) {
        // 4:2:0 的色度是 2x2 抽取，奇数宽高既编不进去也不该由实现偷偷裁一像素——
        // 录制尺寸是用户选的，改了就得让调用方知道。
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument,
                            "width and height must be even for 4:2:0 encoding"};
    }

    const std::span<const std::string_view> candidates = backendsFor(m_codecId);
    if (candidates.empty()) {
        return WpsRecStatus{WpsRecErrorCode::NotSupported, "unsupported video codec: " + m_codecId};
    }

    // 上下文在局部变量里试，全部成功后才交给成员：open 失败不能留下半开状态。
    AVCodecContext* context = nullptr;
    std::string chosen;
    std::string tried;
    std::string lastError;
    {
        // 只包住探测循环：真实编码阶段的日志保持原级别，不能被顺手关掉。
        const WpsRecAvLogSilencer silence;
        for (const std::string_view backend : candidates) {
            if (!tried.empty()) {
                tried.append(", ");
            }
            tried.append(backend);
            std::string error;
            // 判据是"能打开且能编一帧"，不是"能打开"——见 smokeEncodeWorks 的说明。
            context = openVerifiedBackend(backend, format, config, error);
            if (context != nullptr) {
                chosen.assign(backend);
                break;
            }
            lastError = std::move(error);
        }
    }

    if (context == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            "no usable " + m_codecId + " encoder, tried [" + tried
                                + "], last error: " + lastError};
    }

    // 参数集描述的是**编码输出**的格式，所以从协商后的上下文反查，不能照抄 open() 的愿望：
    // 一旦后端协商出别的格式（例如 qsv 收 nv12），照抄就会让 parameters() 对封装器说谎。
    const std::optional<media::WpsRecPixelFormat> encodedPixelFormat =
        toPortPixelFormat(context->pix_fmt);
    if (!encodedPixelFormat.has_value()) {
        avcodec_free_context(&context);
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            std::string(chosen) + ": negotiated an unsupported pixel format"};
    }

    AVFrame* converted = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();
    if (converted == nullptr || packet == nullptr) {
        av_frame_free(&converted);
        av_packet_free(&packet);
        avcodec_free_context(&context);
        return WpsRecStatus{WpsRecErrorCode::Internal, "cannot allocate frame or packet"};
    }

    converted->format = context->pix_fmt;
    converted->width = context->width;
    converted->height = context->height;
    const int ret = av_frame_get_buffer(converted, 32);
    if (ret < 0) {
        av_frame_free(&converted);
        av_packet_free(&packet);
        avcodec_free_context(&context);
        return makeError(WpsRecErrorCode::Internal, "cannot allocate conversion frame", ret);
    }

    m_context = context;
    m_converted = converted;
    m_packet = packet;
    m_backendName = std::move(chosen);
    m_inputFormat = format;
    m_forceKeyframe = true; // 第一帧必须是 IDR，否则容器里没有可 seek 的起点
    m_drained = false;
    m_open = true;
    m_lastPtsTicks = -1;
    // 一个帧间隔在编码时间基下占多少 tick，用于给缺失的 pts 兜底（见 emitPacket）。
    m_frameIntervalTicks =
        std::max<std::int64_t>(1, static_cast<std::int64_t>(g_encoderTimebase.den)
                                      * format.frameRate.den / format.frameRate.num);

    m_parameters = media::WpsRecCodecParameters{};
    m_parameters.kind = media::WpsRecMediaKind::Video;
    m_parameters.codecId = m_codecId;
    m_parameters.timebase = g_encoderTimebase;
    m_parameters.videoFormat = media::WpsRecVideoFormat{
        format.width, format.height, *encodedPixelFormat, format.frameRate};
    if (m_context->extradata != nullptr && m_context->extradata_size > 0) {
        const auto* bytes = reinterpret_cast<const std::byte*>(m_context->extradata);
        m_parameters.extraData.assign(bytes, bytes + m_context->extradata_size);
    }
    return WpsRecStatus{};
}

WpsRecStatus WpsRecLibavVideoEncoder::convertFrame(const media::WpsRecVideoFrame& frame)
{
    const std::span<const media::WpsRecPlaneView> planes = frame.planes();
    if (planes.size() != frame.format().planeCount()) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "plane count does not match format"};
    }

    const AVPixelFormat sourceFormat = toAvPixelFormat(frame.format().pixelFormat);
    if (sourceFormat == AV_PIX_FMT_NONE) {
        return WpsRecStatus{WpsRecErrorCode::NotSupported, "unsupported source pixel format"};
    }

    const int ret = av_frame_make_writable(m_converted);
    if (ret < 0) {
        return makeError(WpsRecErrorCode::Internal, "cannot make conversion frame writable", ret);
    }

    // 源平面直接指向调用方的只读内存：sws 只读不写，因此不需要先拷贝一份。
    const std::uint8_t* sourceData[4]{};
    int sourceStride[4]{};
    for (std::size_t i = 0; i < planes.size(); ++i) {
        sourceData[i] = planes[i].data;
        sourceStride[i] = static_cast<int>(planes[i].stride);
    }

    m_sws = sws_getCachedContext(m_sws, frame.format().width, frame.format().height, sourceFormat,
                                m_converted->width, m_converted->height, m_context->pix_fmt,
                                SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (m_sws == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::Internal, "cannot create scaling context"};
    }

    const int scaled = sws_scale(m_sws, sourceData, sourceStride, 0, frame.format().height,
                                m_converted->data, m_converted->linesize);
    if (scaled <= 0) {
        return WpsRecStatus{WpsRecErrorCode::EncodeFailed, "scaling produced no rows"};
    }

    m_converted->pts = media::toTicks(frame.pts(), g_encoderTimebase);
    if (m_forceKeyframe) {
        m_converted->pict_type = AV_PICTURE_TYPE_I;
        m_converted->flags |= AV_FRAME_FLAG_KEY;
        m_forceKeyframe = false;
    } else {
        m_converted->pict_type = AV_PICTURE_TYPE_NONE;
        m_converted->flags &= ~AV_FRAME_FLAG_KEY;
    }
    return WpsRecStatus{};
}

WpsRecStatus WpsRecLibavVideoEncoder::emitPacket(const AVPacket& packet,
                                                 port::IWpsRecPacketSink& sink)
{
    if (packet.size <= 0) {
        return WpsRecStatus{WpsRecErrorCode::EncodeFailed, "encoder produced an empty packet"};
    }

    const auto size = static_cast<std::size_t>(packet.size);
    auto buffer = media::WpsRecFrameBuffer::allocateUninitialized(size);
    if (buffer == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::Internal, "cannot allocate packet buffer"};
    }
    std::memcpy(buffer->data(), packet.data, size);

    // 编码器可能不填 pts（AV_NOPTS_VALUE）。**不能拿 0 顶替**：那会把时间轴拉回零点，
    // 封装器随后以 "non monotonically increasing dts" 报 MuxFailed，错误落在封装层，极难定位。
    // 这里按"上一包 pts + 一个帧间隔"补齐，保证单调；只有首包才退回当前输入帧的 pts。
    std::int64_t pts = packet.pts;
    if (pts == AV_NOPTS_VALUE) {
        if (m_lastPtsTicks >= 0) {
            pts = m_lastPtsTicks + m_frameIntervalTicks;
        } else {
            pts = m_converted->pts == AV_NOPTS_VALUE ? 0 : m_converted->pts;
        }
    }
    // dts 缺失时用 pts 顶替是安全的：录制端不开 B 帧，显示顺序 == 解码顺序。
    const std::int64_t dts = packet.dts == AV_NOPTS_VALUE ? pts : packet.dts;
    const media::WpsRecMediaTime duration =
        packet.duration > 0 ? media::fromTicks(packet.duration, g_encoderTimebase)
                            : media::WpsRecMediaTime::zero();

    const media::WpsRecEncodedPacket encoded{
        media::WpsRecMediaKind::Video,
        m_streamIndex,
        buffer,
        size,
        media::fromTicks(pts, g_encoderTimebase),
        media::fromTicks(dts, g_encoderTimebase),
        duration,
        (packet.flags & AV_PKT_FLAG_KEY) != 0};
    m_lastPtsTicks = pts; // 即使 sink 失败也要推进，重试时不能再用同一个 pts
    return sink.onPacket(encoded);
}

WpsRecStatus WpsRecLibavVideoEncoder::drainPackets(port::IWpsRecPacketSink& sink)
{
    while (true) {
        const int ret = avcodec_receive_packet(m_context, m_packet);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
            return WpsRecStatus{};
        }
        if (ret < 0) {
            return makeError(WpsRecErrorCode::EncodeFailed, "avcodec_receive_packet failed", ret);
        }

        const WpsRecStatus status = emitPacket(*m_packet, sink);
        av_packet_unref(m_packet);
        if (!status.ok()) {
            return status;
        }
    }
}

WpsRecStatus WpsRecLibavVideoEncoder::encode(const media::WpsRecVideoFrame& frame,
                                             port::IWpsRecPacketSink& sink)
{
    if (!m_open) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "encoder is not open"};
    }
    if (m_drained) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition,
                            "encoder was flushed; create a new encoder to keep encoding"};
    }
    if (!frame.valid()) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "invalid video frame"};
    }
    if (frame.format() != m_inputFormat) {
        // 中途换分辨率需要重开编码器；静默接受会让下游收到与流描述不符的画面。
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument,
                            "frame format does not match the format passed to open()"};
    }

    const WpsRecStatus converted = convertFrame(frame);
    if (!converted.ok()) {
        return converted;
    }

    // 先排空再送帧：上一帧可能有积压（有 B 帧时尤其明显），不清空会拿到 EAGAIN。
    WpsRecStatus status = drainPackets(sink);
    if (!status.ok()) {
        return status;
    }

    int ret = avcodec_send_frame(m_context, m_converted);
    if (ret == AVERROR(EAGAIN)) {
        status = drainPackets(sink);
        if (!status.ok()) {
            return status;
        }
        ret = avcodec_send_frame(m_context, m_converted);
    }
    if (ret < 0) {
        return makeError(WpsRecErrorCode::EncodeFailed, "avcodec_send_frame failed", ret);
    }

    status = drainPackets(sink);
    if (status.ok() && m_parameters.extraData.empty() && m_context->extradata_size > 0) {
        // 少数后端要到真正编过一帧之后才给出 SPS/PPS，这里补一次，保证会话层能拿到。
        const auto* bytes = reinterpret_cast<const std::byte*>(m_context->extradata);
        m_parameters.extraData.assign(bytes, bytes + m_context->extradata_size);
    }
    return status;
}

WpsRecStatus WpsRecLibavVideoEncoder::flush(port::IWpsRecPacketSink& sink)
{
    if (!m_open) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "encoder is not open"};
    }

    WpsRecStatus status = drainPackets(sink);
    if (!status.ok()) {
        return status;
    }

    const int ret = avcodec_send_frame(m_context, nullptr);
    if (ret < 0 && ret != AVERROR_EOF) {
        return makeError(WpsRecErrorCode::EncodeFailed, "cannot enter draining mode", ret);
    }

    status = drainPackets(sink);
    if (!status.ok()) {
        return status;
    }

    // 送 NULL 是 FFmpeg 的"输入结束"信号：只有它能逼延迟编码器（MediaFoundation 这类
    // 会攒帧的后端）把剩下的包全部吐出来。代价是编码会话到此结束——实测 h264_mf 收到
    // EOS 后 MFT 已关闭，再喂帧只会报错，avcodec_flush_buffers 也救不回来。
    // 因此这里明确：flush 之后只能 close；要续录请换一段（分段录制本来就是新编码器）。
    m_drained = true;
    return WpsRecStatus{};
}

void WpsRecLibavVideoEncoder::close() noexcept
{
    releaseNative();
    m_open = false;
    m_drained = false;
    m_forceKeyframe = false;
    m_lastPtsTicks = -1;
    m_frameIntervalTicks = 0;
    m_inputFormat = media::WpsRecVideoFormat{};
    m_parameters = media::WpsRecCodecParameters{};
    m_backendName.clear();
}

void WpsRecLibavVideoEncoder::releaseNative() noexcept
{
    if (m_sws != nullptr) {
        sws_freeContext(m_sws);
        m_sws = nullptr;
    }
    if (m_converted != nullptr) {
        av_frame_free(&m_converted);
    }
    if (m_packet != nullptr) {
        av_packet_free(&m_packet);
    }
    if (m_context != nullptr) {
        avcodec_free_context(&m_context);
    }
}

} // namespace wpsrec::codec
