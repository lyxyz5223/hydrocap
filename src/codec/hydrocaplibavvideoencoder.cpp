// 环境变量开关（HYDROCAP_AV_LOG）用 getenv 读；MSVC 把 getenv 标成不安全函数，
// 这里只关掉这条噪音。必须写在任何标准库头之前才有效。
#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "codec/hydrocaplibavvideoencoder.h"

#include "codec/hydrocappackettiming.h"
#include "logging/hydrocaplog.h"

#include "hydrocap/media/hydrocaptimebase.h"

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
#include <libavutil/imgutils.h>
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
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace hydrocap::codec {
namespace {

/**
 * @brief 编码器内部使用的时间基。
 * @note 取 1/1e6（微秒）而不是 1/1e9：纳秒分母在部分编码器里会参与乘法，32 位中间量容易溢出；
 *       微秒对录制场景足够（33.3ms 的帧间隔差 0.3µs 才丢一个 tick），且毫秒级的输入能精确往返。
 *       包交出去时再换回纳秒，所以对外仍然是 HydrocapMediaTime。
 */
constexpr media::HydrocapTimebase g_encoderTimebase{1, 1'000'000};

/**
 * @brief 各编码标识的后端优先级。
 * @note 硬件优先、软件兜底。这里是"尝试顺序"，不是"可用性保证"——缺驱动或 DLL 的
 *       后端会在 open 时失败，自动落到下一个；全部失败后再以 `avcodec_find_encoder(codecId)`
 *       做通用兜底，确保非 Windows 或自定义 FFmpeg 构建也能找到注册编码器（docs/06 §9 C1）。
 */
constexpr std::array<std::string_view, 6> g_h264Backends{
    "h264_nvenc", "h264_qsv", "h264_amf", "h264_mf", "libx264", "libopenh264"};
constexpr std::array<std::string_view, 5> g_hevcBackends{
    "hevc_nvenc", "hevc_qsv", "hevc_amf", "hevc_mf", "libx265"};

/**
 * @brief "启动快"的候选顺序：软件后端在前。
 * @note 30fps 的普通录屏用 openh264 就够（实测 3072x1920@30 也有 29.3 fps），
 *       而 qsv/mf 的初始化实测 1.2 s 起、还要走两次 open（探测 + 重开）——用户点下
 *       "开始"后干等两三秒，是比编码吞吐更直接的体验问题。软件后端几十毫秒就能开。
 *       60fps 或更高像素率仍走硬件优先（见 preferFastStartBackend）。
 */
constexpr std::array<std::string_view, 6> g_h264FastStartBackends{
    "libx264", "libopenh264", "h264_qsv", "h264_nvenc", "h264_amf", "h264_mf"};
constexpr std::array<std::string_view, 5> g_hevcFastStartBackends{
    "libx265", "hevc_qsv", "hevc_nvenc", "hevc_amf", "hevc_mf"};

/**
 * @brief 显式 `software` / `hardware` 偏好各自的候选。
 * @note 两类**不互相兜底**：用户点明了软件/硬件时，跨类回落等于把选择悄悄改掉。
 *       一个都没有时报 NotSupported，并列出试过的后端与偏好。
 */
constexpr std::array<std::string_view, 2> g_h264SoftwareBackends{"libx264", "libopenh264"};
constexpr std::array<std::string_view, 1> g_hevcSoftwareBackends{"libx265"};
constexpr std::array<std::string_view, 4> g_h264HardwareBackends{
    "h264_nvenc", "h264_qsv", "h264_amf", "h264_mf"};
constexpr std::array<std::string_view, 4> g_hevcHardwareBackends{
    "hevc_nvenc", "hevc_qsv", "hevc_amf", "hevc_mf"};

/**
 * @brief 规范编码标识（无堆分配视图版本，供 noexcept 探测路径使用）。
 */
std::string_view normalizeCodecIdView(std::string_view codecId) noexcept
{
    if (codecId.empty() || codecId == "h264" || codecId == "avc1" || codecId == "avc") {
        return "h264";
    }
    if (codecId == "hevc" || codecId == "h265" || codecId == "hvc1") {
        return "hevc";
    }
    return codecId;
}

/**
 * @brief 规范编码标识。
 * @param[in] codecId 调用方给的名字。
 * @return 内部使用的规范名。
 */
std::string normalizeCodecId(std::string_view codecId)
{
    return std::string(normalizeCodecIdView(codecId));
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
 * @brief 取"启动快"的候选列表（软件后端在前）。
 * @param[in] codecId 规范化的编码标识。
 * @return 候选后端视图；不认识时为空。
 */
std::span<const std::string_view> fastStartBackendsFor(std::string_view codecId) noexcept
{
    if (codecId == "h264") {
        return g_h264FastStartBackends;
    }
    if (codecId == "hevc") {
        return g_hevcFastStartBackends;
    }
    return {};
}

/**
 * @brief 取纯软件候选列表。
 * @param[in] codecId 规范化的编码标识。
 * @return 候选后端视图；不认识时为空。
 */
std::span<const std::string_view> softwareBackendsFor(std::string_view codecId) noexcept
{
    if (codecId == "h264") {
        return g_h264SoftwareBackends;
    }
    if (codecId == "hevc") {
        return g_hevcSoftwareBackends;
    }
    return {};
}

/**
 * @brief 取纯硬件候选列表。
 * @param[in] codecId 规范化的编码标识。
 * @return 候选后端视图；不认识时为空。
 */
std::span<const std::string_view> hardwareBackendsFor(std::string_view codecId) noexcept
{
    if (codecId == "h264") {
        return g_h264HardwareBackends;
    }
    if (codecId == "hevc") {
        return g_hevcHardwareBackends;
    }
    return {};
}

/**
 * @brief 把规范编码标识映射到 FFmpeg 的 AVCodecID。
 * @param[in] codecId 规范化后的编码名。
 * @return 对应的 AVCodecID；不认识时返回 AV_CODEC_ID_NONE。
 */
AVCodecID avCodecIdFor(std::string_view codecId) noexcept
{
    if (codecId == "h264") {
        return AV_CODEC_ID_H264;
    }
    if (codecId == "hevc") {
        return AV_CODEC_ID_HEVC;
    }
    return AV_CODEC_ID_NONE;
}

/**
 * @brief 判断一个 AVCodec 是否属于硬件（或混合）编码器。
 * @param[in] codec FFmpeg 编码器描述。
 * @return true 表示硬件/混合编码器。
 */
bool isHardwareCodec(const AVCodec* codec) noexcept
{
    if (codec == nullptr) {
        return false;
    }
    if ((codec->capabilities & (AV_CODEC_CAP_HARDWARE | AV_CODEC_CAP_HYBRID)) != 0) {
        return true;
    }
    return avcodec_get_hw_config(codec, 0) != nullptr;
}

/**
 * @brief 判断编码器是否接受 4:2:0（YUV420P / NV12）或动态格式列表。
 */
bool supportsCommon420(const AVCodec* codec) noexcept
{
    if (codec == nullptr) {
        return false;
    }
    const AVPixelFormat* supported = nullptr;
    int count = 0;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    const void* raw = nullptr;
    if (avcodec_get_supported_config(nullptr, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0, &raw, &count) >= 0
        && raw != nullptr && count > 0) {
        supported = static_cast<const AVPixelFormat*>(raw);
    }
#else
    if (codec->pix_fmts != nullptr) {
        supported = codec->pix_fmts;
        while (supported[count] != AV_PIX_FMT_NONE) {
            ++count;
        }
    }
#endif
    if (supported == nullptr || count <= 0) {
        return true;
    }
    for (int i = 0; i < count; ++i) {
        if (supported[i] == AV_PIX_FMT_NV12 || supported[i] == AV_PIX_FMT_YUV420P) {
            return true;
        }
    }
    return false;
}

/**
 * @brief 在白名单之后按需追加 FFmpeg 通用兜底后端（去重，并扫描注册表覆盖非 Windows 硬件/软件后端）。
 * @param[in,out] candidates        已有的候选列表。
 * @param[in]     normalizedCodecId 规范化后的编码标识。
 * @param[in]     preference        调用方偏好。
 */
void appendGenericFallback(std::vector<std::string_view>& candidates,
                           std::string_view normalizedCodecId,
                           port::HydrocapEncoderPreference preference)
{
    const auto pushUnique = [&](std::string_view name) {
        if (!name.empty()
            && std::find(candidates.begin(), candidates.end(), name) == candidates.end()) {
            candidates.push_back(name);
        }
    };
    pushUnique(genericVideoEncoderFallback(normalizedCodecId, preference));

    const AVCodecID avId = avCodecIdFor(normalizedCodecId);
    if (avId == AV_CODEC_ID_NONE) {
        return;
    }
    void* opaque = nullptr;
    while (const AVCodec* codec = av_codec_iterate(&opaque)) {
        if (av_codec_is_encoder(codec) == 0 || codec->id != avId || codec->name == nullptr
            || codec->name[0] == '\0') {
            continue;
        }
        const bool hardware = isHardwareCodec(codec);
        if (preference == port::HydrocapEncoderPreference::Software && hardware) {
            continue;
        }
        if (preference == port::HydrocapEncoderPreference::Hardware && !hardware) {
            continue;
        }
        if (!supportsCommon420(codec)) {
            continue;
        }
        pushUnique(codec->name);
    }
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
 * @brief 像素格式映射。
 * @param[in] format 工程内的像素格式。
 * @return libav 像素格式；不认识时 AV_PIX_FMT_NONE。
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
 * @brief 把 libav 的像素格式翻回工程枚举。
 * @param[in] format libav 像素格式。
 * @return 认识的格式返回对应枚举，其余返回空。
 * @note 参数集描述的是**编码输出**而不是输入，所以这里必须从打开后的 context 反查，
 *       而不是照着 open() 的愿望填一个常量——否则一旦后端协商出别的格式，
 *       parameters() 就会对封装器说谎（见 docs/06 §10）。
 */
std::optional<media::HydrocapPixelFormat> toPortPixelFormat(AVPixelFormat format) noexcept
{
    switch (format) {
    case AV_PIX_FMT_BGRA: return media::HydrocapPixelFormat::Bgra;
    case AV_PIX_FMT_RGBA: return media::HydrocapPixelFormat::Rgba;
    case AV_PIX_FMT_RGB24: return media::HydrocapPixelFormat::Rgb24;
    case AV_PIX_FMT_NV12: return media::HydrocapPixelFormat::Nv12;
    case AV_PIX_FMT_YUV420P: return media::HydrocapPixelFormat::Yuv420p;
    case AV_PIX_FMT_YUV444P: return media::HydrocapPixelFormat::Yuv444p;
    default: return std::nullopt;
    }
}

/**
 * @brief 计算每秒多少帧。
 * @param[in] frameRate 帧率。
 * @return 取整后的帧率，至少为 1。
 */
int framesPerSecond(const media::HydrocapVideoFormat& format) noexcept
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
std::uint32_t defaultBitrateKbps(const media::HydrocapVideoFormat& format) noexcept
{
    const std::int64_t pixelsPerSecond =
        static_cast<std::int64_t>(format.width) * format.height * framesPerSecond(format);
    const std::int64_t kbps = pixelsPerSecond * 7 / 100'000;
    return static_cast<std::uint32_t>(std::max<std::int64_t>(kbps, 500));
}

/**
 * @brief 某个后端愿意接收的帧格式。
 * @param[in] backend 后端名。
 * @param[in] codec   FFmpeg 编码器描述（可选，用于从编码器声明的像素格式列表做通用协商）。
 * @return 该后端打开的像素格式。
 * @note 两种 4:2:0 布局在编码质量上没有差别，选哪个只看后端收不收：
 *       qsv 只认 nv12/qsv 表面，给 yuv420p 会直接被 open 拒绝；非 Windows / 通用兜底编码器
 *       （如 videotoolbox / vaapi）也可能只接受 nv12。若编码器声明了像素格式列表且首选不在其中，
 *       自动在 NV12 / YUV420P 间协商一个编码器支持的格式。
 */
AVPixelFormat preferredInputFormat(std::string_view backend, const AVCodec* codec = nullptr) noexcept
{
    const AVPixelFormat desired =
        (backend == "h264_qsv" || backend == "hevc_qsv") ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
    if (codec == nullptr) {
        return desired;
    }
    const AVPixelFormat* supported = nullptr;
    int count = 0;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    const void* raw = nullptr;
    if (avcodec_get_supported_config(nullptr, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0, &raw, &count) >= 0
        && raw != nullptr && count > 0) {
        supported = static_cast<const AVPixelFormat*>(raw);
    }
#else
    if (codec->pix_fmts != nullptr) {
        supported = codec->pix_fmts;
        while (supported[count] != AV_PIX_FMT_NONE) {
            ++count;
        }
    }
#endif
    if (supported == nullptr || count <= 0) {
        return desired;
    }
    bool hasNv12 = false;
    bool hasYuv420p = false;
    for (int i = 0; i < count; ++i) {
        if (supported[i] == desired) {
            return desired;
        }
        if (supported[i] == AV_PIX_FMT_NV12) {
            hasNv12 = true;
        } else if (supported[i] == AV_PIX_FMT_YUV420P) {
            hasYuv420p = true;
        }
    }
    if (hasNv12) {
        return AV_PIX_FMT_NV12;
    }
    if (hasYuv420p) {
        return AV_PIX_FMT_YUV420P;
    }
    return desired;
}

/**
 * @brief 软件后端额外开到几条编码线程。
 * @param[in] backend 后端名。
 * @param[in] format  输入格式。
 * @return 要设进 thread_count 的值；0 表示不干预。
 * @note libopenh264 虽然能接受 thread_count，但**根本不用**：它的 capabilities 是
 *       0x108002（只有 DR1 + DELAY，没有 AV_CODEC_CAP_FRAME_THREADS 0x1000、
 *       也没有 AV_CODEC_CAP_SLICE_THREADS 0x2000），open 之后 active_thread_type
 *       恒为 0。一次进程只测一个值的做法下（必须这样测，见下）：
 *         1 线程 21.11 ms / 2 线程 22.00 / 4 线程 21.31 / 6 线程 22.17 / 12 线程 23.82
 *       设得越多只是越慢，所以 openh264 直接不设，让它保持默认。
 *
 *       libx264 / libx265 是真正支持帧级线程的（capabilities 含 0x1000），设了有用；
 *       硬件后端一律不碰——qsv/nvenc/amf 的并行由驱动决定，改 thread_count 可能被
 *       理解成"要几条编码会话"，轻则报错重则掉驱动。
 *
 *       ⚠️ 测量方法上的坑：同一个进程里，**第 1 个编码器实例比后面每一个都快约 70%**
 *       （实测 23.50 ms → 39.91/41.63/39.92/40.32...，且与是否重建帧缓冲无关，
 *       轮间休息 5 秒也无法恢复）。所以在单进程里连续比较多个配置，后面测的全是
 *       被拖慢的值。比较任何编码器参数都必须"一次进程只测一个值"。
 */
int softwareEncoderThreads(std::string_view backend, const media::HydrocapVideoFormat& format) noexcept
{
    // libopenh264 收了 thread_count 也不会用，设了纯属误导；
    // 其它后端（含硬件）一律不干预。
    if (backend != "libx264" && backend != "libx265") {
        return 0;
    }
    // 小画面一帧本来就几毫秒，线程同步开销占比反而更高，不值得开。
    const std::int64_t pixels = static_cast<std::int64_t>(format.width) * format.height;
    if (pixels < 1'000'000) {
        return 0;
    }
    const unsigned hw = std::thread::hardware_concurrency();
    const int half = static_cast<int>(hw == 0U ? 4U : hw / 2U);
    return std::clamp(half, 2, 6);
}

/**
 * @brief 允许用 HYDROCAP_ENCODER_THREADS 环境变量强制指定编码线程数。
 * @return 环境变量给出的值；未设置或非法时返回 0。
 * @note 只为现场调参保留：不同机器上"几条线程最合适"差别很大（核数、内存带宽、
 *       是否与硬件编码共用 GPU 都会影响），出问题时要能不改代码就试一个值。
 */
int softwareEncoderThreadsOverride() noexcept
{
    const char* const raw = std::getenv("HYDROCAP_ENCODER_THREADS");
    if (raw == nullptr || *raw == '\0') {
        return 0;
    }
    const int value = std::atoi(raw);
    return value > 0 ? std::min(value, 16) : 0;
}

/**
 * @brief 按配置调整一个已分配但未打开的编码器上下文。
 * @param[in,out] context 编码器上下文。
 * @param[in]     format  输入格式。
 * @param[in]     config  调用方的编码参数。
 * @param[in]     pixFmt  该后端接受的像素格式。
 * @param[in]     backend 后端名（决定要不要开编码线程，见 softwareEncoderThreads）。
 * @note 只设置后端肯定认识的核心字段；可选参数一律先 av_opt_find 探测再设——
 *       "预设档/CRF" 是 x264 一类的私有选项，openh264 与硬件编码器上并不存在，
 *       直接 av_opt_set 会返回 AVERROR_OPTION_NOT_FOUND 把 open 弄失败。
 */
void applySettings(AVCodecContext& context,
                   const media::HydrocapVideoFormat& format,
                   const port::HydrocapEncoderConfig& config,
                   AVPixelFormat pixFmt,
                   std::string_view backend)
{
    context.width = format.width;
    context.height = format.height;
    context.time_base = AVRational{g_encoderTimebase.num, g_encoderTimebase.den};
    context.framerate = AVRational{format.frameRate.num, format.frameRate.den};
    // 录制侧统一输出 4:2:0：解码器与播放器兼容性最好，体积也最小。
    // 具体是 nv12 还是三平面 yuv420p 由后端决定，见 preferredInputFormat。
    context.pix_fmt = pixFmt;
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

    // 软件后端默认是单线程（见 softwareEncoderThreads 的说明），大画面必须显式开线程，
    // 否则编码本身就吃掉整个帧预算。硬件后端返回 0，这里就整段跳过。
    const int encoderThreads = softwareEncoderThreadsOverride() > 0
                                   ? softwareEncoderThreadsOverride()
                                   : softwareEncoderThreads(backend, format);
    if (encoderThreads > 0) {
        context.thread_count = encoderThreads;
        // 用默认的 thread_type（frame+slice 都允许），让后端自己挑它能做的那种。
    }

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
                               const media::HydrocapVideoFormat& format,
                               const port::HydrocapEncoderConfig& config,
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

    applySettings(*context, format, config, preferredInputFormat(backend, codec), backend);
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
 *       这些噪声对使用者没有意义——失败原因已经由 HydrocapStatus 携带。因此探测期间把
 *       日志级别压到 AV_LOG_QUIET，析构时原样恢复（不改变调用方的全局设置）。
 *       排障需要看原始日志时，设环境变量 HYDROCAP_AV_LOG=1 即可关闭静默。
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
    // 必须给一个具体的 pts：av_frame_alloc 留下的是 AV_NOPTS_VALUE，而 h264_mf 会把
    // "帧没有时间戳"当成错误往回抛（实测 send_frame 返回 -542398533，报成
    // "Generic error in an external library"），于是能打开、参数也协商得好好的后端
    // 被误判成不可用。探测只插一帧，随便给个 0 即可。
    frame->pts = 0;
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
 * @note 试编会消耗一帧并可能吐出包，所以验过之后**必须重开一台**：带状态的上下文会让
 *       第一个真实包带上探测帧的 dts（实测 qsv 上 flush 也清不掉，封装器直接报
 *       "non monotonically increasing dts"）。
 */
AVCodecContext* openVerifiedBackend(std::string_view backend,
                                    const media::HydrocapVideoFormat& format,
                                    const port::HydrocapEncoderConfig& config,
                                    std::string& error)
{
    const bool trace = std::getenv("HYDROCAP_PROFILE") != nullptr;
    const auto millisSince = [](std::chrono::steady_clock::time_point from) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - from)
            .count();
    };

    const auto openBegan = std::chrono::steady_clock::now();
    AVCodecContext* probe = tryOpenBackend(backend, format, config, error);
    const auto openMs = millisSince(openBegan);
    if (probe == nullptr) {
        return nullptr;
    }

    std::string smokeError;
    const auto smokeBegan = std::chrono::steady_clock::now();
    const bool encodable = smokeEncodeWorks(probe, smokeError);
    const auto smokeMs = millisSince(smokeBegan);
    avcodec_free_context(&probe);
    if (!encodable) {
        error = std::string(backend) + ": " + smokeError;
        return nullptr;
    }

    const auto reopenBegan = std::chrono::steady_clock::now();
    AVCodecContext* context = tryOpenBackend(backend, format, config, error);
    if (trace) {
        logging::log(logging::Level::Trace, "startup",
                     "{}：首次 open {} ms / 试编 {} ms / 重开 {} ms",
                     backend, openMs, smokeMs, millisSince(reopenBegan));
    }
    return context;
}

} // namespace

bool isSupportedVideoCodec(std::string_view codecId) noexcept
{
    const std::string normalized = normalizeCodecId(codecId);
    return !backendsFor(normalized).empty();
}

bool preferFastStartBackend(const media::HydrocapVideoFormat& format) noexcept
{
    if (format.frameRate.num <= 0 || format.frameRate.den <= 0) {
        return true; // 帧率未知：宁可先试快的软件后端
    }
    const double fps = static_cast<double>(format.frameRate.num)
        / static_cast<double>(format.frameRate.den);
    if (fps > 30.5) {
        // 60fps 档的约束是**每帧预算**，不是平均吞吐：软件后端在 320x180 / 640x360 /
        // 1280x720 实测都只有 53.5~53.9 fps（分辨率几乎不影响，说明是每帧固定开销
        // 加上软件编码时间超过了 16.7 ms）；同一批目标下 qsv 是 58.8~58.9 fps。
        // 30fps 档的预算有 33.3 ms，软件与 qsv 实际帧率相同（3072x1920@30：29.3 vs
        // 29.5），换编码器买不到帧率，只赚启动时间——所以 60fps 才值得先付硬件初始化。
        return false;
    }
    if (format.width <= 0 || format.height <= 0) {
        return true;
    }
    // 这里只保护**未实测的更大分辨率**（如 3840x2160@30）：软件后端在 3072x1920@30
    // 实测 29.3 fps，与 qsv 的 29.5 在噪声内；上限不是"30fps 要硬件"的判据，也不代表
    // qsv 能保证精确 30——30fps 下的 29.x 是采集/节拍管线的上限，编码器不是瓶颈。
    constexpr double kSoftwarePixelRateLimit =
        3072.0 * 1920.0 * 30.0 * 1.1;
    const double pixelRate = static_cast<double>(format.width) * static_cast<double>(format.height)
        * fps;
    return pixelRate <= kSoftwarePixelRateLimit;
}

std::vector<std::string_view> videoEncoderBackendOrder(
    std::string_view codecId, port::HydrocapEncoderPreference preference,
    const media::HydrocapVideoFormat& format)
{
    const std::string normalized = normalizeCodecId(codecId);
    std::span<const std::string_view> candidates;
    switch (preference) {
    case port::HydrocapEncoderPreference::Software:
        candidates = softwareBackendsFor(normalized);
        break;
    case port::HydrocapEncoderPreference::Hardware:
        candidates = hardwareBackendsFor(normalized);
        break;
    case port::HydrocapEncoderPreference::Auto:
        candidates = preferFastStartBackend(format) ? fastStartBackendsFor(normalized)
                                                    : backendsFor(normalized);
        break;
    }
    return std::vector<std::string_view>{candidates.begin(), candidates.end()};
}

std::string_view genericVideoEncoderFallback(std::string_view codecId,
                                             port::HydrocapEncoderPreference preference) noexcept
{
    const std::string_view normalized = normalizeCodecIdView(codecId);
    const AVCodecID avId = avCodecIdFor(normalized);
    if (avId == AV_CODEC_ID_NONE) {
        return {};
    }
    const AVCodec* codec = avcodec_find_encoder(avId);
    if (codec == nullptr || codec->name == nullptr || codec->name[0] == '\0') {
        return {};
    }
    const bool hardware = isHardwareCodec(codec);
    if (preference == port::HydrocapEncoderPreference::Software && hardware) {
        return {};
    }
    if (preference == port::HydrocapEncoderPreference::Hardware && !hardware) {
        return {};
    }
    return codec->name;
}

std::vector<std::string> availableVideoEncoderBackends(std::string_view codecId)
{
    std::vector<std::string> usable;
    const std::string normalized = normalizeCodecId(codecId);
    const media::HydrocapVideoFormat probe{320, 240, media::HydrocapPixelFormat::Bgra, {30, 1}};
    std::vector<std::string_view> candidates =
        videoEncoderBackendOrder(normalized, port::HydrocapEncoderPreference::Auto, probe);
    appendGenericFallback(candidates, normalized, port::HydrocapEncoderPreference::Auto);
    const HydrocapAvLogSilencer silence;
    for (const std::string_view backend : candidates) {
        std::string error;
        // 与 open() 用同一套判据：能打开 **且** 真能编一帧才算可用。
        AVCodecContext* context = openVerifiedBackend(backend, probe, port::HydrocapEncoderConfig{}, error);
        if (context != nullptr) {
            usable.emplace_back(backend);
            avcodec_free_context(&context);
        }
    }
    return usable;
}

HydrocapLibavVideoEncoder::HydrocapLibavVideoEncoder(std::string codecId, int streamIndex)
    : m_codecId(normalizeCodecId(codecId))
    , m_streamIndex(streamIndex)
{
}

HydrocapLibavVideoEncoder::~HydrocapLibavVideoEncoder()
{
    close();
}

HydrocapStatus HydrocapLibavVideoEncoder::open(const media::HydrocapVideoFormat& format,
                                           const port::HydrocapEncoderConfig& config)
{
    if (m_open) {
        return HydrocapStatus{HydrocapErrorCode::AlreadyExists, "encoder already open"};
    }
    if (!format.valid()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid video format"};
    }
    if (!media::isEvenDimension(format)) {
        // 4:2:0 的色度是 2x2 抽取，奇数宽高既编不进去也不该由实现偷偷裁一像素——
        // 录制尺寸是用户选的，改了就得让调用方知道。
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                            "width and height must be even for 4:2:0 encoding"};
    }

    // 候选顺序由 `config.preference` 决定：
    //   * Auto     —— 30fps 以内的普通录屏软件优先（打开只要几十毫秒），60fps 或
    //                 更大像素率才硬件优先（qsv/mf 的初始化实测 1.2 s 起）；
    //   * Software —— 只试软件后端，打不开就报 NotSupported，不偷偷换硬件；
    //   * Hardware —— 只试硬件后端，打不开就报 NotSupported，不偷偷换软件。
    // `HYDROCAP_VIDEO_BACKEND` 可以固定一个后端（诊断/绕开坏驱动），优先级最高；
    // 它只替换候选列表，不绕过"能打开且能编一帧"的校验。
    const bool traceBackends = std::getenv("HYDROCAP_PROFILE") != nullptr;
    const port::HydrocapEncoderPreference preference = config.preference;
    std::vector<std::string_view> candidates =
        videoEncoderBackendOrder(m_codecId, preference, format);
    const char* forcedBackend = std::getenv("HYDROCAP_VIDEO_BACKEND");
    if (forcedBackend != nullptr && forcedBackend[0] != '\0') {
        candidates.assign(1, forcedBackend);
    } else {
        appendGenericFallback(candidates, m_codecId, preference);
    }
    if (candidates.empty()) {
        return HydrocapStatus{HydrocapErrorCode::NotSupported, "unsupported video codec: " + m_codecId};
    }
    if (traceBackends) {
        const double fps = format.frameRate.num > 0 && format.frameRate.den > 0
            ? static_cast<double>(format.frameRate.num) / static_cast<double>(format.frameRate.den)
            : 0.0;
        logging::log(logging::Level::Trace, "startup", "目标 {}x{}@{:.1f}：{}",
                     format.width, format.height, fps,
                     forcedBackend != nullptr && forcedBackend[0] != '\0'
                         ? "使用 HYDROCAP_VIDEO_BACKEND 指定的后端"
                         : (preference == port::HydrocapEncoderPreference::Software
                                ? "指定软件后端"
                                : (preference == port::HydrocapEncoderPreference::Hardware
                                       ? "指定硬件后端"
                                       : (preferFastStartBackend(format)
                                              ? "自动：优先软件后端（快速启动）"
                                              : "自动：优先硬件后端"))));
    }

    // 上下文在局部变量里试，全部成功后才交给成员：open 失败不能留下半开状态。
    AVCodecContext* context = nullptr;
    std::string chosen;
    std::string tried;
    std::string lastError;
    {
        // 只包住探测循环：真实编码阶段的日志保持原级别，不能被顺手关掉。
        const HydrocapAvLogSilencer silence;
        for (const std::string_view backend : candidates) {
            if (!tried.empty()) {
                tried.append(", ");
            }
            tried.append(backend);
            std::string error;
            const auto started = std::chrono::steady_clock::now();
            // 判据是"能打开且能编一帧"，不是"能打开"——见 smokeEncodeWorks 的说明。
            context = openVerifiedBackend(backend, format, config, error);
            if (traceBackends) {
                const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now() - started)
                                           .count();
                logging::log(logging::Level::Trace, "startup", "视频后端 {}：{} ms {}",
                             backend, elapsedMs, context != nullptr ? "（选中）" : "失败");
            }
            if (context != nullptr) {
                chosen.assign(backend);
                break;
            }
            lastError = std::move(error);
        }
    }

    if (context == nullptr) {
        // 把偏好写进错误：显式选了 software/hardware 却一个都打不开时，用户要能看出
        // 不是"本机没有任何 H.264 编码器"，而是"这一类里没有可用的"。
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            "no usable " + m_codecId + " encoder (preference="
                                + port::encoderPreferenceName(preference) + "), tried [" + tried
                                + "], last error: " + lastError};
    }

    // 参数集描述的是**编码输出**的格式，所以从协商后的上下文反查，不能照抄 open() 的愿望：
    // 一旦后端协商出别的格式（例如 qsv 收 nv12），照抄就会让 parameters() 对封装器说谎。
    const std::optional<media::HydrocapPixelFormat> encodedPixelFormat =
        toPortPixelFormat(context->pix_fmt);
    if (!encodedPixelFormat.has_value()) {
        avcodec_free_context(&context);
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            std::string(chosen) + ": negotiated an unsupported pixel format"};
    }

    // 两块转换缓冲，轮转使用。见头文件里 m_convertFrames 的说明：
    // 单缓冲与编码器持引用冲突，会造成随机条纹。
    AVFrame* convertFrames[2]{nullptr, nullptr};
    AVPacket* packet = av_packet_alloc();
    auto cleanup = [&]() {
        for (AVFrame*& f : convertFrames) {
            av_frame_free(&f);
        }
        av_packet_free(&packet);
        avcodec_free_context(&context);
    };
    if (packet == nullptr) {
        cleanup();
        return HydrocapStatus{HydrocapErrorCode::Internal, "cannot allocate packet"};
    }
    for (AVFrame*& f : convertFrames) {
        f = av_frame_alloc();
        if (f == nullptr) {
            cleanup();
            return HydrocapStatus{HydrocapErrorCode::Internal, "cannot allocate conversion frame"};
        }
        f->format = context->pix_fmt;
        f->width = context->width;
        f->height = context->height;
        const int allocRet = av_frame_get_buffer(f, 32);
        if (allocRet < 0) {
            const HydrocapStatus status =
                makeError(HydrocapErrorCode::Internal, "cannot allocate conversion frame", allocRet);
            cleanup();
            return status;
        }
    }

    m_context = context;
    m_convertFrames[0] = convertFrames[0];
    m_convertFrames[1] = convertFrames[1];
    m_convertCursor = 0;
    m_packet = packet;
    m_backendName = std::move(chosen);
    m_inputFormat = format;
    m_forceKeyframe = true; // 第一帧必须是 IDR，否则容器里没有可 seek 的起点
    m_drained = false;
    m_open = true;
    m_lastPtsTicks = -1;
    // 一个帧间隔在编码时间基下占多少 tick，用于给缺失的 pts 兜底（见 emitPacket）。
    // `1e6 * den / num` 是整数除法：帧率超过 240 时结果为 0，被 max 夹成 1 —— 缺 pts 的
    // 包每包只前进 1 ms，时间轴会被拉快好几倍。GUI 与 CLI 目前只开放到 60 fps，
    // 所以这条边界只记在案，不额外扩宽（真到那一步要先复核封装与分段拼接的时间轴）。
    m_frameIntervalTicks =
        std::max<std::int64_t>(1, static_cast<std::int64_t>(g_encoderTimebase.den)
                                      * format.frameRate.den / format.frameRate.num);

    m_parameters = media::HydrocapCodecParameters{};
    m_parameters.kind = media::HydrocapMediaKind::Video;
    m_parameters.codecId = m_codecId;
    m_parameters.timebase = g_encoderTimebase;
    m_parameters.videoFormat = media::HydrocapVideoFormat{
        format.width, format.height, *encodedPixelFormat, format.frameRate};
    if (m_context->extradata != nullptr && m_context->extradata_size > 0) {
        const auto* bytes = reinterpret_cast<const std::byte*>(m_context->extradata);
        m_parameters.extraData.assign(bytes, bytes + m_context->extradata_size);
    }
    // 排障探针：编码器**协商后**的真实输入尺寸与像素格式。请求尺寸与协商尺寸不一致时
    // （后端把宽高对齐到自己的宏块/stride 边界），每帧都要在编码器内部多做一次拉伸或
    // 拷贝，这部分耗时不会出现在 convertFrame 里，只能靠这里看出来。仅 HYDROCAP_PROFILE=1。
    if (traceBackends) {
        logging::log(logging::Level::Trace, "encoder", "{} 请求 {}x{} -> 协商 {}x{} {} | 转换缓冲 linesize {}",
                     m_backendName, format.width, format.height, m_context->width,
                     m_context->height, av_get_pix_fmt_name(m_context->pix_fmt),
                     m_convertFrames[0] != nullptr ? m_convertFrames[0]->linesize[0] : 0);
    }
    return HydrocapStatus{};
}

HydrocapStatus HydrocapLibavVideoEncoder::convertFrame(const media::HydrocapVideoFrame& frame)
{
    // 排障探针开关提到最前面：复用分支（下面）也要记耗时，不能等走到转换才定义。
    const bool profiling = std::getenv("HYDROCAP_PROFILE") != nullptr;
    const std::span<const media::HydrocapPlaneView> planes = frame.planes();
    if (planes.size() != frame.format().planeCount()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "plane count does not match format"};
    }

    const AVPixelFormat sourceFormat = toAvPixelFormat(frame.format().pixelFormat);
    if (sourceFormat == AV_PIX_FMT_NONE) {
        return HydrocapStatus{HydrocapErrorCode::NotSupported, "unsupported source pixel format"};
    }

    // 写这一轮该用的那块（两块轮转，见头文件里 m_convertFrames 的说明）。
    AVFrame* const target = m_convertFrames[m_convertCursor];
    if (target == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "encoder is not open"};
    }

    // ---- 这一帧的像素与上一帧是不是同一份 ----
    //
    // 会话层补帧（hydrocaprecordingsession.cpp 的 padVideoCadence）会把**同一个**缓冲区
    // 换个 pts 再喂一次；抓屏后端跟不上帧率时这种"重复帧"实测占掉四成以上。对它们再做
    // 一遍 BGRA->NV12 是纯粹的浪费：3072x1728 单线程 sws 要 13.5 ms，而 60fps 的整份预算
    // 只有 16.7 ms。
    //
    // 判据只认**指针同一**，不做 memcmp：
    //   * 指针同一 => 内容必然相同（下面这段持有强引用，见头文件里的说明）；
    //   * 指针不同时内容仍可能相同（静止桌面换了一块缓冲），但那种情况必须 memcmp 才知道，
    //     而 3072x1728 的 BGRA 光比较就要 2.2 ms —— 拿 2.2 ms 去赌 13.5 ms，在画面真正
    //     静止时划算、在只是"这一帧恰好没变"时白花。抓屏改走 GPU 转换后（0.5 ms CPU）
    //     这个赌注更没有意义，所以这里不引入 memcmp。
    const bool sameSource =
        m_lastConvertIndex >= 0 && m_lastSourceBuffer != nullptr
        && m_lastSourceBuffer.get() == frame.buffer().get()
        && m_lastSourceFormat == frame.format() && m_lastSourcePlaneCount == planes.size()
        && std::equal(planes.begin(), planes.end(), m_lastSourcePlane.begin(),
                      [](const media::HydrocapPlaneView& view, const std::uint8_t* data) {
                          return view.data == data;
                      })
        && std::equal(planes.begin(), planes.end(), m_lastSourceStride.begin(),
                      [](const media::HydrocapPlaneView& view, std::ptrdiff_t stride) {
                          return view.stride == stride;
                      });

    if (sameSource) {
        // 上一份转换结果还在 m_convertFrames[m_lastConvertIndex] 里，把它搬到本轮这块，
        // 而不是重新转换。必须搬、不能直接把旧那块送进编码器：pts 要换成这一帧的，
        // 而修改一个已经交给编码器的 AVFrame 的字段是未定义行为。
        //
        // 下标相同说明上一帧已转换但没能送进编码器（send 失败），结果就在本轮这块里，
        // 连搬都不用搬——`memcpy(dst, dst, n)` 本身也是未定义行为。
        bool reuseReady = true;
        if (m_lastConvertIndex != m_convertCursor) {
            const auto copyStart = std::chrono::steady_clock::now();
            // 目标这一块可能还被编码器 held 着；make_writable 失败说明它真被别人占了，
            // 那就老老实实重转一遍（重转会自己再 make_writable 一次，仍失败就报错）。
            reuseReady = av_frame_make_writable(target) >= 0;
            if (reuseReady) {
                av_image_copy(target->data, target->linesize,
                              m_convertFrames[m_lastConvertIndex]->data,
                              m_convertFrames[m_lastConvertIndex]->linesize, m_context->pix_fmt,
                              target->width, target->height);
                if (profiling) {
                    m_reuseNs += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now() - copyStart)
                                     .count();
                }
            }
        }
        if (reuseReady) {
            if (profiling) {
                ++m_reuseCount;
            }
            m_lastConvertIndex = m_convertCursor;
            target->pts = media::toTicks(frame.pts(), g_encoderTimebase);
            if (m_forceKeyframe) {
                target->pict_type = AV_PICTURE_TYPE_I;
                target->flags |= AV_FRAME_FLAG_KEY;
                m_forceKeyframe = false;
            } else {
                target->pict_type = AV_PICTURE_TYPE_NONE;
                target->flags &= ~AV_FRAME_FLAG_KEY;
            }
            return HydrocapStatus{};
        }
    }

    const int ret = av_frame_make_writable(target);
    if (ret < 0) {
        return makeError(HydrocapErrorCode::Internal, "cannot make conversion frame writable", ret);
    }

    // 源平面直接指向调用方的只读内存：sws 只读不写，因此不需要先拷贝一份。
    const std::uint8_t* sourceData[4]{};
    int sourceStride[4]{};
    for (std::size_t i = 0; i < planes.size(); ++i) {
        sourceData[i] = planes[i].data;
        sourceStride[i] = static_cast<int>(planes[i].stride);
    }

    // 源已经是编码器要的格式和尺寸：直接按平面搬一次，跳过 sws。
    // 这是"缩放器直接输出 YUV420P"之后的常态；走 sws 只是把同一份像素再转一遍，
    // 白白多一次全画面的读写（720p 约 1~2 ms）。
    const bool sameLayout =
        sourceFormat == m_context->pix_fmt && frame.format().width == target->width
        && frame.format().height == target->height;
    // 排障探针：首帧把输入布局和实际走的路径打出来。
    //   sameLayout=true  —— 按平面直接搬，没有 sws；
    //   sameLayout=false —— 每帧都要过一次 sws_getCachedContext + sws_scale。
    // linesize 与 width 不等说明调用方的平面带 stride 填充，读回时按整行拷贝，带宽更高。
    // 仅 HYDROCAP_PROFILE=1，且只打一次。
    if (!m_layoutTraced && profiling) {
        m_layoutTraced = true;
        logging::log(logging::Level::Trace, "encoder",
                     "首帧输入 {}x{} {} linesize[0]={} / 编码器 {}x{} {} | {}",
                     frame.format().width, frame.format().height,
                     av_get_pix_fmt_name(sourceFormat),
                     planes.empty() ? 0 : static_cast<int>(planes[0].stride), target->width,
                     target->height, av_get_pix_fmt_name(m_context->pix_fmt),
                     sameLayout ? "同布局直接搬（不缩放）" : "走 sws 缩放");
    }
    // 排障探针：把转换这一步单独计时。同一段 sws 在 3072 与 3088 上实测差 4 倍，
    // 只有把它从"编码耗时"里拆出来才能判断差异在转换还是在 avcodec 内部。
    // 两条路径分别累计：转换（sws）与直搬（av_image_copy）的耗时性质完全不同。
    if (sameLayout) {
        const auto copyStart = std::chrono::steady_clock::now();
        av_image_copy(target->data, target->linesize, sourceData, sourceStride,
                      m_context->pix_fmt, target->width, target->height);
        if (profiling) {
            m_copyNs += std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - copyStart)
                            .count();
            ++m_copyCount;
        }
    } else {
        // 第一选择：尺寸不变、只换像素格式（硬件编码器要 NV12，采集层给 BGRA）。
        // 这是 3072x1920 录制的真实形态，单线程 sws 要 16.3 ms，正好吃掉 60fps 的全部预算；
        // 切成水平带并行能降到 5 ms 左右，且结果与单线程逐字节相同（见 hydrocapbandscaler.h）。
        // 缩放（宽高变了）不能这么切：子上下文的垂直相位会重启，接缝处与整幅结果不一致。
        const bool bandable =
            frame.format().width == target->width && frame.format().height == target->height
            && HydrocapBandScaler::supports(frame.format().width, frame.format().height,
                                          target->height);
        // 分带是否已经把目标帧写好了。没写成（不可切、或建不出上下文/运行失败）就走下面的单线程。
        bool banded = false;
        if (bandable) {
            const auto bandStart = std::chrono::steady_clock::now();
            // 带数：留一半核给采集线程与编码器自身。实测 8 带后收益饱和（约 4.9 ms），
            // 再多只是跟别人抢内存带宽。
            const unsigned hw = std::thread::hardware_concurrency();
            const int threads = std::clamp(static_cast<int>(hw == 0U ? 4U : hw / 2U), 2, 8);
            banded = m_bandScaler.configure(frame.format().width, frame.format().height,
                                            static_cast<int>(sourceFormat),
                                            static_cast<int>(m_context->pix_fmt), threads)
                     && m_bandScaler.run(sourceData, sourceStride, target->data,
                                         target->linesize);
            if (banded && profiling) {
                m_bandNs += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - bandStart)
                                .count();
                ++m_bandCount;
            }
            // 配置或运行失败（罕见：显存/内存不足导致建不出上下文）就退回单线程，不报错。
        }

        if (!banded) {
            const auto swsStart = std::chrono::steady_clock::now();
            m_sws = sws_getCachedContext(m_sws, frame.format().width, frame.format().height,
                                         sourceFormat, target->width, target->height,
                                         m_context->pix_fmt, SWS_BILINEAR, nullptr, nullptr,
                                         nullptr);
            const auto contextReady = std::chrono::steady_clock::now();
            if (m_sws == nullptr) {
                return HydrocapStatus{HydrocapErrorCode::Internal, "cannot create scaling context"};
            }

            const int scaled = sws_scale(m_sws, sourceData, sourceStride, 0,
                                         frame.format().height, target->data, target->linesize);
            if (profiling) {
                const auto finished = std::chrono::steady_clock::now();
                // 重建（sws_getCachedContext 非命中）与真正转换分开记：前者偶发、后者每帧都有。
                m_swsBuildNs += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    contextReady - swsStart)
                                    .count();
                m_swsScaleNs += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    finished - contextReady)
                                    .count();
                ++m_swsCount;
            }
            if (scaled <= 0) {
                return HydrocapStatus{HydrocapErrorCode::EncodeFailed, "scaling produced no rows"};
            }
        }
    }

    target->pts = media::toTicks(frame.pts(), g_encoderTimebase);
    if (m_forceKeyframe) {
        target->pict_type = AV_PICTURE_TYPE_I;
        target->flags |= AV_FRAME_FLAG_KEY;
        m_forceKeyframe = false;
    } else {
        target->pict_type = AV_PICTURE_TYPE_NONE;
        target->flags &= ~AV_FRAME_FLAG_KEY;
    }

    // 记下这一帧的身份，供下一帧判断"是不是同一份像素"（见函数开头）。
    // 持有 shared_ptr 是判据成立的前提：它让抓屏的缓冲池永远无法把同一块内存
    // 在后续帧里重新发出来（池的复用条件是 use_count()==1，见 hydrocapwgcgrabber 的
    // acquireBuffer）。少了这一句，静止桌面上的帧会被认成"内容变了"而重转一遍，
    // 代价只是慢；但反过来的误判（把新内容当成旧内容）会让画面卡在旧帧上，所以
    // 宁可偏向"认不出来"。
    m_lastSourceBuffer = frame.buffer();
    m_lastSourceFormat = frame.format();
    m_lastSourcePlaneCount = planes.size();
    for (std::size_t i = 0; i < planes.size(); ++i) {
        m_lastSourcePlane[i] = planes[i].data;
        m_lastSourceStride[i] = planes[i].stride;
    }
    m_lastConvertIndex = m_convertCursor;
    return HydrocapStatus{};
}

HydrocapStatus HydrocapLibavVideoEncoder::emitPacket(const AVPacket& packet,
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

    // 编码器可能不填 pts（AV_NOPTS_VALUE）。**不能拿 0 顶替**：那会把时间轴拉回零点，
    // 封装器随后以 "non monotonically increasing dts" 报 MuxFailed，错误落在封装层，极难定位。
    // 补法集中在 resolvePacketPts（见 hydrocappackettiming.h）：上一包加一个帧间隔，
    // 只有首包才退回当前输入帧的 pts。策略单独成纯函数，tests/codec 才能逐分支钉住。
    const std::optional<std::int64_t> packetPts = packet.pts == AV_NOPTS_VALUE
        ? std::nullopt
        : std::optional<std::int64_t>{packet.pts};
    const std::optional<std::int64_t> lastPts = m_lastPtsTicks >= 0
        ? std::optional<std::int64_t>{m_lastPtsTicks}
        : std::nullopt;
    // 输入帧理论上总有 pts，但转换帧是复用的；若上游某天给了缺口，这里宁可 nullopt 也不传垃圾值。
    const std::optional<std::int64_t> framePts =
        m_convertFrames[m_convertCursor]->pts == AV_NOPTS_VALUE
        ? std::nullopt
        : std::optional<std::int64_t>{m_convertFrames[m_convertCursor]->pts};
    const std::int64_t pts = resolvePacketPts(packetPts, lastPts, m_frameIntervalTicks, framePts);
    // dts 缺失时用 pts 顶替是安全的：录制端不开 B 帧，显示顺序 == 解码顺序。
    const std::int64_t dts = packet.dts == AV_NOPTS_VALUE ? pts : packet.dts;
    const media::HydrocapMediaTime duration =
        packet.duration > 0 ? media::fromTicks(packet.duration, g_encoderTimebase)
                            : media::HydrocapMediaTime::zero();

    const media::HydrocapEncodedPacket encoded{
        media::HydrocapMediaKind::Video,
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

HydrocapStatus HydrocapLibavVideoEncoder::drainPackets(port::IHydrocapPacketSink& sink)
{
    const bool profiling = std::getenv("HYDROCAP_PROFILE") != nullptr;
    const auto drainStart = std::chrono::steady_clock::now();
    while (true) {
        const int ret = avcodec_receive_packet(m_context, m_packet);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
            if (profiling) {
                m_drainNs += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - drainStart)
                                 .count();
            }
            return HydrocapStatus{};
        }
        if (ret < 0) {
            return makeError(HydrocapErrorCode::EncodeFailed, "avcodec_receive_packet failed", ret);
        }
        if (profiling) {
            ++m_drainPacketCount;
        }

        const HydrocapStatus status = emitPacket(*m_packet, sink);
        av_packet_unref(m_packet);
        if (!status.ok()) {
            return status;
        }
    }
}

HydrocapStatus HydrocapLibavVideoEncoder::encode(const media::HydrocapVideoFrame& frame,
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
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid video frame"};
    }
    if (frame.format() != m_inputFormat) {
        // 中途换分辨率需要重开编码器；静默接受会让下游收到与流描述不符的画面。
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                            "frame format does not match the format passed to open()"};
    }

    const HydrocapStatus prepared = convertFrame(frame);
    if (!prepared.ok()) {
        return prepared;
    }

    // 先排空再送帧：上一帧可能有积压（有 B 帧时尤其明显），不清空会拿到 EAGAIN。
    HydrocapStatus status = drainPackets(sink);
    if (!status.ok()) {
        return status;
    }

    // 送出本轮写好的那块。送出成功后才轮转：失败时这块仍归我们，下一帧可以重写它。
    AVFrame* const converted = m_convertFrames[m_convertCursor];
    const auto sendStart = std::chrono::steady_clock::now();
    int ret = avcodec_send_frame(m_context, converted);
    if (ret == AVERROR(EAGAIN)) {
        status = drainPackets(sink);
        if (!status.ok()) {
            return status;
        }
        ret = avcodec_send_frame(m_context, converted);
    }
    m_sendNs += std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - sendStart)
                    .count();
    ++m_sendCount;
    if (ret < 0) {
        return makeError(HydrocapErrorCode::EncodeFailed, "avcodec_send_frame failed", ret);
    }

    // 先让 drain 把这一帧产生的包取走，再轮转缓冲区。emitPacket() 在编码器没填 pts 时会
    // 回退到 m_convertFrames[m_convertCursor]->pts；如果提前轮转，首包会拿到**下一帧**的
    // 输入时间戳，时间轴整体错一格。drain 失败也要轮转：这块已经交给编码器，不能重写。
    status = drainPackets(sink);
    m_convertCursor ^= 1;
    if (status.ok() && m_parameters.extraData.empty() && m_context->extradata_size > 0) {
        // 少数后端要到真正编过一帧之后才给出 SPS/PPS，这里补一次，保证会话层能拿到。
        const auto* bytes = reinterpret_cast<const std::byte*>(m_context->extradata);
        m_parameters.extraData.assign(bytes, bytes + m_context->extradata_size);
    }
    return status;
}

HydrocapStatus HydrocapLibavVideoEncoder::flush(port::IHydrocapPacketSink& sink)
{
    if (!m_open) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "encoder is not open"};
    }

    HydrocapStatus status = drainPackets(sink);
    if (!status.ok()) {
        return status;
    }

    if (std::getenv("HYDROCAP_PROFILE") != nullptr && m_sendCount > 0) {
        const std::int64_t packets = m_drainPacketCount;
        logging::log(logging::Level::Trace, "encoder",
                     "send 汇总：{} 帧 平均 {:.2f} ms | 队列({}x{}) 平均 {:.2f} ms | "
                     "取包 {} 个 / 平均出包延迟 {:.2f} ms",
                     m_sendCount,
                     static_cast<double>(m_sendNs) / 1.0e6 / static_cast<double>(m_sendCount), m_context->width,
                     m_context->height, static_cast<double>(m_drainNs) / 1.0e6 / static_cast<double>(m_sendCount),
                     packets,
                     packets > 0 ? static_cast<double>(m_drainNs) / 1.0e6 / static_cast<double>(packets) : 0.0);
        // 转换步骤的分项：sws 重建、sws 转换、直搬各占多少。三者的优化手段完全不同，
        // 不拆开就分不清"编码慢"到底是转换慢、还是 avcodec 内部慢。
        if (m_swsCount > 0) {
            logging::log(logging::Level::Trace, "encoder",
                         "转换汇总(sws)：{} 帧 | 重建 累计 {:.1f} ms（平均 {:.2f} ms）| "
                         "转换 平均 {:.2f} ms",
                         m_swsCount, static_cast<double>(m_swsBuildNs) / 1.0e6,
                         static_cast<double>(m_swsBuildNs) / 1.0e6 / static_cast<double>(m_swsCount),
                         static_cast<double>(m_swsScaleNs) / 1.0e6 / static_cast<double>(m_swsCount));
        }
        if (m_copyCount > 0) {
            logging::log(logging::Level::Trace, "encoder", "转换汇总(直搬)：{} 帧 | 平均 {:.2f} ms", m_copyCount,
                         static_cast<double>(m_copyNs) / 1.0e6 / static_cast<double>(m_copyCount));
        }
        // 分带并行单独报：它是 converting 走 sws 那条路的替代品，两者互斥。
        // 若这里为 0 而 sws 有值，说明分带没接管（尺寸在变或分带建不出来）。
        if (m_bandCount > 0) {
            logging::log(logging::Level::Trace, "encoder", "转换汇总(分带)：{} 帧 | 平均 {:.2f} ms | {} 带",
                         m_bandCount,
                         static_cast<double>(m_bandNs) / 1.0e6 / static_cast<double>(m_bandCount),
                         m_bandScaler.bandCount());
        }
        // 复用上一份转换结果的帧：省掉的那次转换就是这一栏的能量。
        // 录屏时重复帧很多（静止画面、补帧），这一项越大，总 CPU 越低。
        if (m_reuseCount > 0) {
            logging::log(logging::Level::Trace, "encoder", "转换汇总(复用)：{} 帧 | 搬运 平均 {:.2f} ms",
                         m_reuseCount,
                         static_cast<double>(m_reuseNs) / 1.0e6 / static_cast<double>(m_reuseCount));
        }
    }

    const int ret = avcodec_send_frame(m_context, nullptr);
    if (ret < 0 && ret != AVERROR_EOF) {
        return makeError(HydrocapErrorCode::EncodeFailed, "cannot enter draining mode", ret);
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
    return HydrocapStatus{};
}

void HydrocapLibavVideoEncoder::close() noexcept
{
    releaseNative();
    m_open = false;
    m_drained = false;
    m_forceKeyframe = false;
    m_lastPtsTicks = -1;
    m_frameIntervalTicks = 0;
    m_inputFormat = media::HydrocapVideoFormat{};
    m_parameters = media::HydrocapCodecParameters{};
    m_backendName.clear();
    // 复用的身份记录必须一起清：编码器重开之后 m_convertFrames 是新的一块，
    // 旧的 m_lastConvertIndex 指向的内存已经释放，留着它就会读到野指针。
    m_lastSourceBuffer.reset();
    m_lastSourcePlaneCount = 0;
    m_lastSourceFormat = media::HydrocapVideoFormat{};
    m_lastSourcePlane.fill(nullptr);
    m_lastSourceStride.fill(0);
    m_lastConvertIndex = -1;
}

void HydrocapLibavVideoEncoder::releaseNative() noexcept
{
    if (m_sws != nullptr) {
        sws_freeContext(m_sws);
        m_sws = nullptr;
    }
    for (AVFrame*& frame : m_convertFrames) {
        if (frame != nullptr) {
            av_frame_free(&frame);
        }
    }
    if (m_packet != nullptr) {
        av_packet_free(&m_packet);
    }
    if (m_context != nullptr) {
        avcodec_free_context(&m_context);
    }
}

} // namespace hydrocap::codec
