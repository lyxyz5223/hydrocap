#include "codec/hydrocaplibavscaler.h"

#include "hydrocap/media/hydrocapframebuffer.h"
#include "hydrocap/media/hydrocapvideoframe.h"

// 与编码/封装模块同一套边界：FFmpeg 是纯 C 头，必须自己包 extern "C"；
// 第三方头的警告一律关掉，/W4 是给我们自己的代码用的。
#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libswscale/swscale.h>
#include <libavutil/pixfmt.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>

namespace hydrocap::codec {
namespace {

/** @brief 缩放内部分段计时，仅 `HYDROCAP_PROFILE` 存在时启用。 */
bool scalerProfileEnabled() noexcept
{
    static const bool enabled = std::getenv("HYDROCAP_PROFILE") != nullptr;
    return enabled;
}

std::atomic<std::int64_t> g_allocNs{0};
std::atomic<std::int64_t> g_swsNs{0};
std::atomic<std::int64_t> g_scaleCalls{0};
std::atomic<std::int64_t> g_ctxCalls{0};
// 排障探针：把"重建上下文"与"真正转换"彻底分开。上面 g_ctxCalls 只数 >200 μs 的慢重建，
// 数不出"每次都重建但都不慢"这种情况；g_ctxNs 把每次调用都计入，两者一减就知道真相。
std::atomic<std::int64_t> g_ctxNs{0};
// 源尺寸：sws 的开销由**源**像素量决定，目标尺寸只是输出。若源恒为整屏，
// 那么所有目标尺寸的转换耗时都会接近——这正好能解释"像素涨 6 倍耗时只涨 1.3 倍"。
std::atomic<int> g_srcW{0};
std::atomic<int> g_srcH{0};
std::atomic<int> g_dstW{0};
std::atomic<int> g_dstH{0};
// "与上一帧内容相同、直接复用结果"的帧数。它不进 g_scaleCalls：那些帧根本没调 sws，
// 混进去会把"平均转换耗时"算低，反而看不出真实单帧成本。
std::atomic<std::int64_t> g_reuseCount{0};

struct ScalerProfileFlusher {
    ~ScalerProfileFlusher()
    {
        if (!scalerProfileEnabled()) {
            return;
        }
        const auto calls = g_scaleCalls.load();
        std::fprintf(stderr,
                     "[profile-scaler] 调用 %lld 次 | 分配平均 %.2f ms | sws_scale 平均 %.2f ms | "
                     "慢重建（>200 μs） %lld 次\n",
                     static_cast<long long>(calls),
                     calls > 0 ? g_allocNs.load() / 1.0e6 / calls : 0.0,
                     calls > 0 ? g_swsNs.load() / 1.0e6 / calls : 0.0,
                     static_cast<long long>(g_ctxCalls.load()));
        // 分项：sws_getCachedContext 与 sws_scale 各占多少；以及源→目标的真实尺寸。
        // sws 的耗时由**源**像素量决定，目标只决定写多少——这是"像素涨 6 倍、耗时只涨
        // 1.3 倍"的唯一合理解释，必须把源尺寸打出来才能验证。
        std::fprintf(stderr,
                     "[profile-scaler] 分项：重建 累计 %.1f ms（平均 %.3f ms，每次都计）| "
                     "转换 平均 %.2f ms | 源 %dx%d -> 目标 %dx%d\n",
                     g_ctxNs.load() / 1.0e6,
                     calls > 0 ? g_ctxNs.load() / 1.0e6 / static_cast<double>(calls) : 0.0,
                     calls > 0 ? g_swsNs.load() / 1.0e6 / static_cast<double>(calls) : 0.0,
                     g_srcW.load(), g_srcH.load(), g_dstW.load(), g_dstH.load());
        const auto reused = g_reuseCount.load();
        if (reused > 0) {
            std::fprintf(stderr, "[profile-scaler] 复用上一帧结果 %lld 帧（未调用 sws）\n",
                         static_cast<long long>(reused));
        }
    }
};

[[maybe_unused]] const ScalerProfileFlusher g_scalerProfileFlusher;

/**
 * @brief 像素格式映射。
 * @param[in] format 工程内的像素格式。
 * @return libav 像素格式；不认识时 AV_PIX_FMT_NONE。
 * @note 与 hydrocaplibavvideoencoder.cpp 里那份同源。刻意不抽公共头：那边是"输入到编码器"、
 *       这边是"输入到缩放器"，两处只共用同一张映射表，一旦抽出去就要给 codec 层加一个
 *       半公共的内部头，代价大于收益。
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

} // namespace

HydrocapLibavScaler::HydrocapLibavScaler(std::int32_t targetWidth, std::int32_t targetHeight,
                                     std::optional<media::HydrocapPixelFormat> targetPixelFormat)
    : m_targetWidth(targetWidth)
    , m_targetHeight(targetHeight)
    , m_targetPixelFormat(targetPixelFormat)
{
}

HydrocapLibavScaler::~HydrocapLibavScaler()
{
    if (m_sws != nullptr) {
        sws_freeContext(m_sws);
        m_sws = nullptr;
    }
}

media::HydrocapVideoFormat HydrocapLibavScaler::outputFormat(
    const media::HydrocapVideoFormat& in) const
{
    media::HydrocapVideoFormat out = in;
    out.width = m_targetWidth;
    out.height = m_targetHeight;
    if (m_targetPixelFormat.has_value()) {
        out.pixelFormat = *m_targetPixelFormat;
    }
    return out;
}

HydrocapStatus HydrocapLibavScaler::process(const media::HydrocapVideoFrame& in,
                                        port::IHydrocapVideoFrameSink& out)
{
    if (!in.valid()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid video frame"};
    }
    if (m_targetWidth <= 0 || m_targetHeight <= 0) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "target size must be positive"};
    }

    const media::HydrocapVideoFormat& sourceFormat = in.format();
    const std::span<const media::HydrocapPlaneView> planes = in.planes();
    if (planes.empty() || planes[0].data == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "frame has no pixel data"};
    }

    // 本实现只处理**单平面、每像素 4 字节**的格式（Bgra / Rgba）。
    //
    // 早先只判了"toAvPixelFormat 认得"，而它映射了 6 种：Nv12/Yuv420P 是多平面、
    // Rgb24 是 3 字节，这三种走后面的代码都会出错——多平面缺色度目标平面，
    // Rgb24 的输出 stride 按 4 字节算、下游按 3 字节读，整幅画面错位。
    // 判据必须在这里显式挡住，而不是靠"采集层永远给 BGRA"这种外部约定：
    // 这个处理器注册在工厂里，工厂不校验格式，谁都能造。
    switch (sourceFormat.pixelFormat) {
    case media::HydrocapPixelFormat::Bgra:
    case media::HydrocapPixelFormat::Rgba:
        break;
    default:
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            "the scaler only handles 4-byte single-plane formats "
                            "(bgra/rgba), got "
                                + std::string(media::toString(sourceFormat.pixelFormat))};
    }
    const AVPixelFormat avSource = toAvPixelFormat(sourceFormat.pixelFormat);
    if (avSource == AV_PIX_FMT_NONE) {
        return HydrocapStatus{HydrocapErrorCode::NotSupported, "unsupported source pixel format"};
    }

    // 目标像素格式：显式指定就转成它，没指定就跟随输入（只做几何变换）。
    const media::HydrocapPixelFormat targetFormat =
        m_targetPixelFormat.value_or(sourceFormat.pixelFormat);
    const AVPixelFormat avTarget = toAvPixelFormat(targetFormat);
    if (avTarget == AV_PIX_FMT_NONE) {
        return HydrocapStatus{HydrocapErrorCode::NotSupported, "unsupported target pixel format"};
    }

    // 尺寸与像素格式都没变就直接透传：不复制、不分配，这条路径在"区域录制且没填目标尺寸"
    // 之外也不会被调用（会话层只在需要缩放时才插处理器），留着是为了让处理器自己也能当
    // "恒等变换"用，免得调用方为了"可能不用缩"写两套接线。
    if (sourceFormat.pixelFormat == targetFormat && sourceFormat.width == m_targetWidth
        && sourceFormat.height == m_targetHeight) {
        return out.onVideoFrame(in);
    }

    // 这一帧的内容与上一帧**完全相同**时直接复用上一份缩放结果：
    // 会话层补帧（同一个 buffer 换个 pts 再送一遍）与抓屏后端复用同一块缓冲
    // 都会走到这里。缩放一帧 3072x1728 → 1920x1080 要 13.5 ms，而"再交出去一份
    // 已有的结果"是零成本。
    //
    // 输出可以直接共用：`HydrocapVideoFrame` 持有的是 `shared_ptr<const HydrocapFrameBuffer>`，
    // 下游只读，多个帧指向同一块内存是安全的。
    const bool sameSource = m_sourceReuse &&
        m_lastOutput != nullptr && m_lastSourceBuffer != nullptr
        && m_lastSourceBuffer.get() == in.buffer().get() && m_lastSourceFormat == sourceFormat
        && m_lastSourcePlaneCount == planes.size()
        && std::equal(planes.begin(), planes.end(), m_lastSourcePlane.begin(),
                      [](const media::HydrocapPlaneView& view, const std::uint8_t* data) {
                          return view.data == data;
                      })
        && std::equal(planes.begin(), planes.end(), m_lastSourceStride.begin(),
                      [](const media::HydrocapPlaneView& view, std::ptrdiff_t stride) {
                          return view.stride == stride;
                      });
    if (sameSource) {
        if (scalerProfileEnabled()) {
            g_reuseCount.fetch_add(1);
        }
        media::HydrocapVideoFormat reuseFormat = sourceFormat;
        reuseFormat.width = m_targetWidth;
        reuseFormat.height = m_targetHeight;
        reuseFormat.pixelFormat = targetFormat;

        std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> reusePlanes{};
        // 平面视图直接用上一份结果的，stride 与偏移都已在里面。
        for (std::size_t i = 0; i < m_lastOutputPlaneCount; ++i) {
            reusePlanes[i] = m_lastOutputPlanes[i];
        }
        const media::HydrocapVideoFrame reused(reuseFormat, in.pts(), m_lastOutput, reusePlanes,
                                             m_lastOutputPlaneCount, in.duration());
        return out.onVideoFrame(reused);
    }

    // 目标布局。只支持两类：
    //   * 4 字节单平面（BGRA / RGBA）—— 与输入同族，纯几何缩放；
    //   * YUV420P 三平面 —— 编码器要的格式，缩放与 RGB→YUV 一次做完。
    // 早先只判了"toAvPixelFormat 认得"，而它映射了 6 种：Nv12/Yuv420P 是多平面、
    // Rgb24 是 3 字节，按单平面算都会出错（缺色度平面 / stride 与像素宽度不符）。
    struct Layout {
        std::size_t planeCount{0};
        std::size_t totalBytes{0};
        std::array<std::size_t, 3> offset{};
        std::array<int, 3> stride{};
    };
    Layout layout;
    if (targetFormat == media::HydrocapPixelFormat::Bgra
        || targetFormat == media::HydrocapPixelFormat::Rgba) {
        const std::size_t rowBytes = static_cast<std::size_t>(m_targetWidth) * 4U;
        layout.planeCount = 1;
        layout.stride[0] = static_cast<int>(rowBytes);
        layout.totalBytes = rowBytes * static_cast<std::size_t>(m_targetHeight);
    } else if (targetFormat == media::HydrocapPixelFormat::Yuv420p) {
        // 4:2:0 的色度是 2x2 抽取，奇数宽高没有对应的合法布局。
        if (m_targetWidth % 2 != 0 || m_targetHeight % 2 != 0) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                                "yuv420p target requires even dimensions"};
        }
        const std::size_t lumaBytes = static_cast<std::size_t>(m_targetWidth)
                                    * static_cast<std::size_t>(m_targetHeight);
        const std::size_t chromaStride = static_cast<std::size_t>(m_targetWidth) / 2U;
        const std::size_t chromaBytes = chromaStride * (static_cast<std::size_t>(m_targetHeight) / 2U);
        layout.planeCount = 3;
        layout.stride[0] = m_targetWidth;
        layout.stride[1] = static_cast<int>(chromaStride);
        layout.stride[2] = static_cast<int>(chromaStride);
        layout.offset[0] = 0;
        layout.offset[1] = lumaBytes;
        layout.offset[2] = lumaBytes + chromaBytes;
        layout.totalBytes = lumaBytes + chromaBytes * 2U;
    } else {
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            "the scaler cannot write "
                                + std::string(media::toString(targetFormat))
                                + " targets (bgra/rgba/yuv420p only)"};
    }

    // 输入格式变了（用户在录制中改了区域、换了窗口）就重建上下文：sws_getCachedContext
    // 自己会比对参数，直接交给它即可。
    //
    // 滤镜选 SWS_FAST_BILINEAR 而不是 SWS_BILINEAR：两者都是双线性，区别在于后者在
    // 缩放比不是整数时走通用的"带滤波系数表"路径，而前者对 2 的幂附近的比例走专门优化。
    // 实测（3072x1728 → 1920x1080，100 帧平均）SWS_BILINEAR 12.51 ms、SWS_FAST_BILINEAR
    // 7.58 ms，省 39%；画质差异肉眼看不出（都是双线性核，只是采样点算法不同）。
    // 试过给 sws 设 threads=4/8/16：耗时几乎不变甚至更差——瓶颈是每像素的读+格式转换+
    // 写，受内存带宽约束，加线程只是抢带宽。这条路不要再试。
    const bool profiling = scalerProfileEnabled();
    const auto ctxStart = std::chrono::steady_clock::now();
    m_sws = sws_getCachedContext(m_sws, sourceFormat.width, sourceFormat.height, avSource,
                                 m_targetWidth, m_targetHeight, avTarget, SWS_FAST_BILINEAR,
                                 nullptr, nullptr, nullptr);
    if (profiling) {
        // 只统计超过 200 μs 的重建：sws_getCachedContext 参数没变时是复用，耗时接近 0；
        // 这里计的是"真正重建上下文"的慢路径，标签也照这个口径写。
        const auto ctxElapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - ctxStart);
        g_ctxNs.fetch_add(ctxElapsed.count());
        g_ctxCalls.fetch_add(
            std::chrono::duration_cast<std::chrono::microseconds>(ctxElapsed).count() > 200 ? 1 : 0);
        // 源尺寸每次覆盖写：稳态下所有帧的源都一样，最后写入的就是实际值。
        g_srcW.store(sourceFormat.width);
        g_srcH.store(sourceFormat.height);
        g_dstW.store(m_targetWidth);
        g_dstH.store(m_targetHeight);
    }
    if (m_sws == nullptr) {
        return HydrocapStatus{HydrocapErrorCode::Internal, "cannot create the scaling context"};
    }

    // 目标平面紧凑排列，不留对齐填充：HydrocapVideoFrame 的平面视图自带 stride，
    // 下游（编码器）按它读，不需要对齐。
    const std::size_t totalBytes = layout.totalBytes;

    std::shared_ptr<media::HydrocapFrameBuffer> buffer;
    const auto allocStart = std::chrono::steady_clock::now();
    try {
        // 整块都会被 sws 写满，不需要清零：4K 下一帧 33 MB，清零是白搬一遍。
        buffer = media::HydrocapFrameBuffer::allocateUninitialized(totalBytes);
    } catch (...) {
        return HydrocapStatus{HydrocapErrorCode::Internal, "cannot allocate the scaled frame"};
    }
    if (profiling) {
        g_allocNs.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - allocStart)
                                .count());
    }

    const std::uint8_t* sourceData[4]{};
    int sourceStride[4]{};
    for (std::size_t i = 0; i < planes.size() && i < 4; ++i) {
        sourceData[i] = planes[i].data;
        sourceStride[i] = static_cast<int>(planes[i].stride);
    }

    std::uint8_t* targetData[4]{};
    int targetStride[4]{};
    for (std::size_t i = 0; i < layout.planeCount; ++i) {
        targetData[i] = buffer->data() + layout.offset[i];
        targetStride[i] = layout.stride[i];
    }

    const auto swsStart = std::chrono::steady_clock::now();
    const int scaled = sws_scale(m_sws, sourceData, sourceStride, 0, sourceFormat.height,
                                 targetData, targetStride);
    if (profiling) {
        g_swsNs.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now() - swsStart)
                              .count());
        g_scaleCalls.fetch_add(1);
    }
    if (scaled <= 0) {
        return HydrocapStatus{HydrocapErrorCode::Internal, "scaling produced no rows"};
    }

    media::HydrocapVideoFormat outFormat = sourceFormat;
    outFormat.width = m_targetWidth;
    outFormat.height = m_targetHeight;
    outFormat.pixelFormat = targetFormat;

    std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> outPlanes{};
    for (std::size_t i = 0; i < layout.planeCount; ++i) {
        outPlanes[i] = media::HydrocapPlaneView{buffer->data() + layout.offset[i],
                                              static_cast<std::ptrdiff_t>(layout.stride[i])};
    }

    // 记住这一帧的身份与结果：下一帧如果还是同一份内容，直接把 buffer 再交出去，
    // 不必再跑一次 sws。这也是"采集层补帧"最常见的形态。
    m_lastSourceBuffer = in.buffer();
    m_lastSourceFormat = sourceFormat;
    m_lastSourcePlaneCount = planes.size();
    for (std::size_t i = 0; i < planes.size() && i < media::g_maxVideoPlanes; ++i) {
        m_lastSourcePlane[i] = planes[i].data;
        m_lastSourceStride[i] = planes[i].stride;
    }
    m_lastOutput = buffer;
    m_lastOutputPlaneCount = layout.planeCount;
    for (std::size_t i = 0; i < layout.planeCount; ++i) {
        m_lastOutputPlanes[i] = outPlanes[i];
    }

    // 时长原样带过去：缩放宽高不改"这一帧占多久"，改了反而会让编码器与封装器对时长各算一套。
    const media::HydrocapVideoFrame scaledFrame(outFormat, in.pts(), buffer, outPlanes,
                                              layout.planeCount, in.duration());
    return out.onVideoFrame(scaledFrame);
}

} // namespace hydrocap::codec
