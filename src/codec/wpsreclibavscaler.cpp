#include "codec/wpsreclibavscaler.h"

#include "wpsrec/media/wpsrecframebuffer.h"
#include "wpsrec/media/wpsrecvideoframe.h"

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

#include <array>
#include <cstdint>
#include <string>
#include <utility>

namespace wpsrec::codec {
namespace {

/**
 * @brief 像素格式映射。
 * @param[in] format 工程内的像素格式。
 * @return libav 像素格式；不认识时 AV_PIX_FMT_NONE。
 * @note 与 wpsreclibavvideoencoder.cpp 里那份同源。刻意不抽公共头：那边是"输入到编码器"、
 *       这边是"输入到缩放器"，两处只共用同一张映射表，一旦抽出去就要给 codec 层加一个
 *       半公共的内部头，代价大于收益。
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

} // namespace

WpsRecLibavScaler::WpsRecLibavScaler(std::int32_t targetWidth, std::int32_t targetHeight)
    : m_targetWidth(targetWidth)
    , m_targetHeight(targetHeight)
{
}

WpsRecLibavScaler::~WpsRecLibavScaler()
{
    if (m_sws != nullptr) {
        sws_freeContext(m_sws);
        m_sws = nullptr;
    }
}

media::WpsRecVideoFormat WpsRecLibavScaler::outputFormat(
    const media::WpsRecVideoFormat& in) const
{
    media::WpsRecVideoFormat out = in;
    out.width = m_targetWidth;
    out.height = m_targetHeight;
    return out;
}

WpsRecStatus WpsRecLibavScaler::process(const media::WpsRecVideoFrame& in,
                                        port::IWpsRecVideoFrameSink& out)
{
    if (!in.valid()) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "invalid video frame"};
    }
    if (m_targetWidth <= 0 || m_targetHeight <= 0) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "target size must be positive"};
    }

    const media::WpsRecVideoFormat& sourceFormat = in.format();
    const std::span<const media::WpsRecPlaneView> planes = in.planes();
    if (planes.empty() || planes[0].data == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "frame has no pixel data"};
    }

    // 本实现只处理**单平面、每像素 4 字节**的格式（Bgra / Rgba）。
    //
    // 早先只判了"toAvPixelFormat 认得"，而它映射了 6 种：Nv12/Yuv420P 是多平面、
    // Rgb24 是 3 字节，这三种走后面的代码都会出错——多平面缺色度目标平面，
    // Rgb24 的输出 stride 按 4 字节算、下游按 3 字节读，整幅画面错位。
    // 判据必须在这里显式挡住，而不是靠"采集层永远给 BGRA"这种外部约定：
    // 这个处理器注册在工厂里，工厂不校验格式，谁都能造。
    switch (sourceFormat.pixelFormat) {
    case media::WpsRecPixelFormat::Bgra:
    case media::WpsRecPixelFormat::Rgba:
        break;
    default:
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            "the scaler only handles 4-byte single-plane formats "
                            "(bgra/rgba), got "
                                + std::string(media::toString(sourceFormat.pixelFormat))};
    }
    const AVPixelFormat avSource = toAvPixelFormat(sourceFormat.pixelFormat);
    if (avSource == AV_PIX_FMT_NONE) {
        return WpsRecStatus{WpsRecErrorCode::NotSupported, "unsupported source pixel format"};
    }

    // 尺寸没变就直接透传：不复制、不分配，这条路径在"区域录制且没填目标尺寸"之外
    // 也不会被调用（会话层只在需要缩放时才插处理器），留着是为了让处理器自己也能当
    // "恒等变换"用，免得调用方为了"可能不用缩"写两套接线。
    if (sourceFormat.width == m_targetWidth && sourceFormat.height == m_targetHeight) {
        return out.onVideoFrame(in);
    }

    // 输入格式变了（用户在录制中改了区域、换了窗口）就重建上下文：sws_getCachedContext
    // 自己会比对参数，直接交给它即可。
    m_sws = sws_getCachedContext(m_sws, sourceFormat.width, sourceFormat.height, avSource,
                                 m_targetWidth, m_targetHeight, avSource, SWS_BILINEAR,
                                 nullptr, nullptr, nullptr);
    if (m_sws == nullptr) {
        return WpsRecStatus{WpsRecErrorCode::Internal, "cannot create the scaling context"};
    }

    // 目标是紧凑排列的 BGRA。行跨度按"每像素 4 字节"算，不留对齐填充：
    // WpsRecVideoFrame 的平面视图自带 stride，下游（编码器）按它读，不需要对齐。
    const std::size_t bytesPerPixel = 4;
    const std::size_t rowBytes = static_cast<std::size_t>(m_targetWidth) * bytesPerPixel;
    const std::size_t totalBytes = rowBytes * static_cast<std::size_t>(m_targetHeight);

    std::shared_ptr<media::WpsRecFrameBuffer> buffer;
    try {
        // 整块都会被 sws 写满，不需要清零：4K 下一帧 33 MB，清零是白搬一遍。
        buffer = media::WpsRecFrameBuffer::allocateUninitialized(totalBytes);
    } catch (...) {
        return WpsRecStatus{WpsRecErrorCode::Internal, "cannot allocate the scaled frame"};
    }

    const std::uint8_t* sourceData[4]{};
    int sourceStride[4]{};
    for (std::size_t i = 0; i < planes.size() && i < 4; ++i) {
        sourceData[i] = planes[i].data;
        sourceStride[i] = static_cast<int>(planes[i].stride);
    }

    std::uint8_t* targetData[4]{buffer->data(), nullptr, nullptr, nullptr};
    int targetStride[4]{static_cast<int>(rowBytes), 0, 0, 0};

    const int scaled = sws_scale(m_sws, sourceData, sourceStride, 0, sourceFormat.height,
                                 targetData, targetStride);
    if (scaled <= 0) {
        return WpsRecStatus{WpsRecErrorCode::Internal, "scaling produced no rows"};
    }

    media::WpsRecVideoFormat outFormat = sourceFormat;
    outFormat.width = m_targetWidth;
    outFormat.height = m_targetHeight;

    std::array<media::WpsRecPlaneView, media::g_maxVideoPlanes> outPlanes{};
    outPlanes[0] = media::WpsRecPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(rowBytes)};

    // 时长原样带过去：缩放宽高不改"这一帧占多久"，改了反而会让编码器与封装器对时长各算一套。
    const media::WpsRecVideoFrame scaledFrame(outFormat, in.pts(), buffer, outPlanes, 1,
                                              in.duration());
    return out.onVideoFrame(scaledFrame);
}

} // namespace wpsrec::codec
