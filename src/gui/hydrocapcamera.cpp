#include "gui/hydrocapcamera.h"
#include "gui/hydrocapprocessorchain.h"

#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocapframebuffer.h"
#include "hydrocap/media/hydrocapvideoframe.h"

#include "codec/hydrocaplibavscaler.h"

#include <QCamera>
#include <QCameraDevice>
#include <QCameraFormat>
#include <QByteArray>
#include <QDebug>
#include <QElapsedTimer>
#include <QMediaCaptureSession>
#include <QMediaDevices>
#include <QPainter>
#include <QPointer>
#include <QSize>
#include <QThread>
#include <QTimer>
#include <QVideoFrame>
#include <QVideoSink>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

namespace hydrocap::gui {
namespace {
/** @brief 复用的输出帧缓冲上限。3 块在 4K 下约 100 MB，给编码器留两帧在途。 */
constexpr std::size_t g_scratchLimit = 3;

/** @brief 一个待写入的 RGB 像素。 */
struct Rgb {
    int r{0};
    int g{0};
    int b{0};
};

/** @brief 从 RGB888 的 QImage 取一个像素。坐标必须已在图内。 */
Rgb sampleRgb(const QImage& image, int x, int y) noexcept
{
    const auto* row = image.constScanLine(y);
    const auto* pixel = row + x * 3;
    return Rgb{pixel[0], pixel[1], pixel[2]};
}

/** @brief 把颜色向白色混合。 */
Rgb whiten(Rgb color, double alpha) noexcept
{
    const auto mix = [alpha](int value) {
        return static_cast<int>(std::lround(value * (1.0 - alpha) + 255.0 * alpha));
    };
    return Rgb{mix(color.r), mix(color.g), mix(color.b)};
}

/** @brief BT.601 limited range 的 Y。 */
std::uint8_t luma(Rgb color) noexcept
{
    const int y = ((66 * color.r + 129 * color.g + 25 * color.b + 128) >> 8) + 16;
    return static_cast<std::uint8_t>(std::clamp(y, 0, 255));
}

/** @brief BT.601 limited range 的 U（Cb）。 */
std::uint8_t chromaU(int r, int g, int b) noexcept
{
    const int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
    return static_cast<std::uint8_t>(std::clamp(u, 0, 255));
}

/** @brief BT.601 limited range 的 V（Cr）。 */
std::uint8_t chromaV(int r, int g, int b) noexcept
{
    const int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
    return static_cast<std::uint8_t>(std::clamp(v, 0, 255));
}

/**
 * @brief 画中画矩形。
 * @note 宽高由**最终帧**的宽高与摄像头画面的宽高比共同决定，框的宽高比与画面一致，
 *       因此采样时横向、纵向缩放系数相同或接近，不会出现单方向拉伸。
 */
struct Box {
    int x{0};
    int y{0};
    int width{0};
    int height{0};
    int radius{0}; /**< 圆角半径。 */
    int border{0}; /**< 白色描边宽度。 */
};

/** @brief 按最终帧尺寸与摄像头画面尺寸算框。 */
Box computeBox(int frameWidth, int frameHeight, int imageWidth, int imageHeight,
               const HydrocapCameraOptions& options) noexcept
{
    Box box;
    if (frameWidth <= 0 || frameHeight <= 0 || imageWidth <= 0 || imageHeight <= 0) {
        return box;
    }
    const auto cropped = cameraCropRect(QSize(imageWidth, imageHeight), options.crop);
    if (cropped.isEmpty()) {
        return box;
    }
    imageWidth = cropped.width();
    imageHeight = cropped.height();

    const double scale = std::clamp(options.scale, 0.05, 0.8);
    const double marginRatio = std::clamp(options.margin, 0.0, 0.2);
    const int margin = std::max(2, static_cast<int>(std::lround(
                                      std::min(frameWidth, frameHeight) * marginRatio)));

    const int maxWidth = std::max(1, frameWidth - 2 * margin);
    const int maxHeight = std::max(1, frameHeight - 2 * margin);
    const int minimumWidth = std::min(16, maxWidth);

    if (options.hasCustomRect) {
        // 自定义位置：用户把屏幕上的画中画窗口拖到哪、放到多大，成片里就照那个相对位置摆。
        // 宽高仍按摄像头画面比例算（只认宽），否则人像会被拉扁；越界时贴边而不是报错，
        // 免得录到一半因为窗口被拖出画面就整帧没有画中画。
        int width = std::clamp(
            static_cast<int>(std::lround(frameWidth * std::clamp(options.rectWidth, 0.05, 1.0))),
            minimumWidth, frameWidth);
        int height = static_cast<int>(std::lround(
            static_cast<double>(width) * static_cast<double>(imageHeight) / imageWidth));
        if (height > frameHeight) {
            height = frameHeight;
            width = std::clamp(static_cast<int>(std::lround(
                                   static_cast<double>(height) * imageWidth / imageHeight)),
                               minimumWidth, frameWidth);
        }
        if (width < 4 || height < 4) {
            return box;
        }
        const int x = static_cast<int>(std::lround(frameWidth * options.rectX));
        const int y = static_cast<int>(std::lround(frameHeight * options.rectY));
        box.x = x;
        box.y = y;
        box.width = width;
        box.height = height;
        box.radius = std::max(0, std::min(width, height) / 10);
        box.border = std::max(1, std::min(width, height) / 96);
        return box;
    }

    int width = std::clamp(static_cast<int>(std::lround(frameWidth * scale)), minimumWidth, maxWidth);
    int height = static_cast<int>(std::lround(
        static_cast<double>(width) * static_cast<double>(imageHeight) / imageWidth));
    if (height > maxHeight) {
        height = maxHeight;
        width = std::clamp(static_cast<int>(std::lround(
                               static_cast<double>(height) * imageWidth / imageHeight)),
                           minimumWidth, maxWidth);
    }
    if (width < 4 || height < 4) {
        return box;
    }

    box.width = width;
    box.height = height;
    box.radius = std::max(0, std::min(width, height) / 10);
    box.border = std::max(1, std::min(width, height) / 96);

    switch (options.corner) {
    case HydrocapCameraCorner::BottomLeft:
        box.x = margin;
        box.y = frameHeight - margin - height;
        break;
    case HydrocapCameraCorner::TopRight:
        box.x = frameWidth - margin - width;
        box.y = margin;
        break;
    case HydrocapCameraCorner::TopLeft:
        box.x = margin;
        box.y = margin;
        break;
    case HydrocapCameraCorner::BottomRight:
    default:
        box.x = frameWidth - margin - width;
        box.y = frameHeight - margin - height;
        break;
    }
    box.x = std::clamp(box.x, 0, std::max(0, frameWidth - width));
    box.y = std::clamp(box.y, 0, std::max(0, frameHeight - height));
    return box;
}

/** @brief 判断框内坐标是否落在圆角矩形里。 */
bool insideRounded(const Box& box, int dx, int dy) noexcept
{
    const int radius = box.radius;
    if (radius <= 0) {
        return true;
    }
    int ox = 0;
    int oy = 0;
    if (dx < radius) {
        ox = radius - dx;
    } else if (dx >= box.width - radius) {
        ox = dx - (box.width - 1 - radius);
    }
    if (dy < radius) {
        oy = radius - dy;
    } else if (dy >= box.height - radius) {
        oy = dy - (box.height - 1 - radius);
    }
    if (ox == 0 || oy == 0) {
        return true;
    }
    return ox * ox + oy * oy <= radius * radius;
}

/** @brief 描边处向白色混合的强度；框内非描边返回 0。 */
double borderAlpha(const Box& box, int dx, int dy) noexcept
{
    if (dx < box.border || dy < box.border || dx >= box.width - box.border
        || dy >= box.height - box.border) {
        return 0.85;
    }
    return 0.0;
}

/** @brief 取源坐标（带镜像）。 */
void sourceCoord(const Box& box, const QImage& image, bool mirror, int dx, int dy,
                 int& sx, int& sy) noexcept
{
    sx = std::clamp(dx * image.width() / box.width, 0, image.width() - 1);
    if (mirror) {
        sx = image.width() - 1 - sx;
    }
    sy = std::clamp(dy * image.height() / box.height, 0, image.height() - 1);
}

/** @brief 是否 4:2:0 / 4:4:4 这类平面格式（画中画必须对齐到偶数像素）。 */
bool isPlanar(media::HydrocapPixelFormat format) noexcept
{
    return format == media::HydrocapPixelFormat::Nv12 || format == media::HydrocapPixelFormat::Yuv420p
        || format == media::HydrocapPixelFormat::Yuv444p;
}

/** @brief 是否 4:2:0（色度按 2×2 平均）。 */
bool is420(media::HydrocapPixelFormat format) noexcept
{
    return format == media::HydrocapPixelFormat::Nv12 || format == media::HydrocapPixelFormat::Yuv420p;
}

/**
 * @brief 重新计算画中画的"版式"部分：圆角行范围、每像素对应的摄像头像素、描边强度。
 *
 * 这三样只跟"框的位置大小 + 摄像头画面尺寸 + 是否镜像"有关，摄像头换帧、录制换帧都不影响。
 * 以前把它们和颜色换算揉在一起，等于每帧重复算 28 万次整数除法与浮点取整。
 *
 * @param[in,out] cache 写回 `left`/`right`/`sampleIndex`/`alpha`/`layoutKey`。
 * @return 版式是否可用。
 */
bool buildLayout(HydrocapCameraOverlay::PipCache& cache, const Box& box, const QImage& image,
                 bool mirror)
{
    const std::size_t pixels =
        static_cast<std::size_t>(box.width) * static_cast<std::size_t>(box.height);

    cache.left.assign(static_cast<std::size_t>(box.height), box.width);
    cache.right.assign(static_cast<std::size_t>(box.height), 0);
    for (int dy = 0; dy < box.height; ++dy) {
        int left = box.width;
        int right = 0;
        for (int dx = 0; dx < box.width; ++dx) {
            if (insideRounded(box, dx, dy)) {
                left = std::min(left, dx);
                right = std::max(right, dx + 1);
            }
        }
        cache.left[static_cast<std::size_t>(dy)] = left;
        cache.right[static_cast<std::size_t>(dy)] = right;
    }

    cache.sampleIndex.assign(pixels, 0);
    cache.alpha.assign(pixels, 0);
    cache.borderLeftEnd.assign(static_cast<std::size_t>(box.height), 0);
    cache.borderRightStart.assign(static_cast<std::size_t>(box.height), 0);
    for (int dy = 0; dy < box.height; ++dy) {
        const int left = cache.left[static_cast<std::size_t>(dy)];
        const int right = cache.right[static_cast<std::size_t>(dy)];
        const auto rowBase = static_cast<std::size_t>(dy) * static_cast<std::size_t>(box.width);
        for (int dx = left; dx < right; ++dx) {
            int sx = 0;
            int sy = 0;
            sourceCoord(box, image, mirror, dx, dy, sx, sy);
            const std::size_t index = rowBase + static_cast<std::size_t>(dx);
            cache.sampleIndex[index] = sy * image.width() + sx;
            // 描边强度存成 0..255 的定点数：浮点 alpha 每像素一次 lround 在 28 万像素上很贵，
            // 而 1/255 的量化误差在画面上看不出来。
            cache.alpha[index] = static_cast<std::uint8_t>(
                std::clamp<std::int32_t>(static_cast<std::int32_t>(std::lround(borderAlpha(box, dx, dy) * 255.0)),
                                         0, 255));
        }

        // 描边只贴着左右两条边，把"纯描边的那一段"和"内部区间"分开记下来：
        // 绘制时中间整段走 memcpy，只有这两小段需要逐像素混合。
        int leftEnd = left;
        while (leftEnd < right && cache.alpha[rowBase + static_cast<std::size_t>(leftEnd)] != 0) {
            ++leftEnd;
        }
        int rightStart = right;
        while (rightStart > leftEnd
               && cache.alpha[rowBase + static_cast<std::size_t>(rightStart - 1)] != 0) {
            --rightStart;
        }
        cache.borderLeftEnd[static_cast<std::size_t>(dy)] = leftEnd;
        cache.borderRightStart[static_cast<std::size_t>(dy)] = rightStart;
    }

    cache.imageWidth = image.width();
    cache.imageHeight = image.height();
    return true;
}

/** @brief 承接缩放输出：swscale 写的是新帧，这里只把它留住。 */
class ScaledCapture final : public port::IHydrocapVideoFrameSink
{
public:
    ScaledCapture()
        : m_frame(media::HydrocapVideoFormat{}, media::HydrocapMediaTime{0}, nullptr,
                  std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes>{}, 0)
    {
    }

    HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
    {
        m_frame = frame;
        return HydrocapStatus{};
    }

    [[nodiscard]] const media::HydrocapVideoFrame& frame() const noexcept { return m_frame; }

private:
    media::HydrocapVideoFrame m_frame;
};

/**
 * @brief 用 swscale 把摄像头画面缩放到画中画尺寸，并直接转成录制帧的像素格式。
 *
 * 这里刻意不用"逐像素 C++"的老做法：框里约 26 万像素，采样循环在 Debug（/Od）下要
 * 37~63 ms，而 `build\src\gui\hydrocap.exe` 正是 Debug 版——用户双击运行的就是它。
 * swscale 是汇编优化的，同样的换算 2~3 ms 就够，且不受编译优化级别影响。
 *
 * 源必须是 4 字节单平面（RGBA8888）：缩放器只认 bgra/rgba，摄像头帧进 memcpy 之前
 * 已经统一成 RGBA8888。输出是新分配的帧（画中画约 0.4 MB），比整帧 23.6 MB 小得多。
 *
 * @param[in,out] cache        填好缩放结果；失败时 valid 保持 false。
 * @param[in]     box          画中画在帧内的位置与尺寸（已对齐偶数）。
 * @param[in]     image        当前摄像头画面（RGBA8888，已按需要镜像）。
 * @param[in,out] scaler       缩放器；目标尺寸或格式变化时重建。
 * @param[in,out] imageBuffer  包装 QImage 内存的缓冲，跨帧复用，省一次分配。
 * @return 成功返回 true。
 */
bool buildScaled(HydrocapCameraOverlay::PipCache& cache, const Box& box,
                 const media::HydrocapVideoFormat& format, const QImage& image,
                 media::HydrocapPixelFormat sourcePixels,
                 std::unique_ptr<codec::HydrocapLibavScaler>& scaler,
                 media::HydrocapVideoFormat& scalerFormat,
                 std::shared_ptr<media::HydrocapFrameBuffer>& imageBuffer,
                 std::size_t& imageBytes, std::uint64_t serial)
{
    cache.format = format.pixelFormat;
    cache.serial = serial;
    cache.valid = false;

    // 缩放器只认 bgra/rgba/yuv420p；录制帧是 NV12 时先让它写 yuv420p，
    // 由 blitScaled() 在拷贝时把 U/V 交织成 NV12 的 UV 平面。
    const media::HydrocapPixelFormat scalerPixels = format.pixelFormat == media::HydrocapPixelFormat::Nv12
        ? media::HydrocapPixelFormat::Yuv420p
        : format.pixelFormat;
    const media::HydrocapVideoFormat target{box.width, box.height, scalerPixels, format.frameRate};
    if (scaler == nullptr || scalerFormat.width != target.width
        || scalerFormat.height != target.height || scalerFormat.pixelFormat != target.pixelFormat) {
        scaler = std::make_unique<codec::HydrocapLibavScaler>(target.width, target.height, target.pixelFormat);
        // 这里跨帧复用同一块 m_imageBuffer，内容每帧都在变，但指针不变。缩放器默认
        // "指针没变就是同一帧"，开着它就会一直返回第一帧的缩放结果——画面上就是
        // 摄像头画面冻住。采集侧补帧靠它省重算，画中画这边必须关掉。
        scaler->setSourceReuseEnabled(false);
        scalerFormat = target;
    }

    const auto needed = static_cast<std::size_t>(image.bytesPerLine())
        * static_cast<std::size_t>(image.height());
    if (imageBuffer == nullptr || imageBytes < needed) {
        imageBuffer = media::HydrocapFrameBuffer::allocateUninitialized(needed);
        if (imageBuffer == nullptr) {
            return false;
        }
        imageBytes = needed;
    }
    std::memcpy(imageBuffer->data(), image.constBits(), needed);

    const media::HydrocapVideoFormat source{image.width(), image.height(), sourcePixels, format.frameRate};
    std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    planes[0] = media::HydrocapPlaneView{imageBuffer->data(), image.bytesPerLine()};
    const media::HydrocapVideoFrame input{source, media::HydrocapMediaTime{0}, imageBuffer, planes, 1};

    ScaledCapture capture;
    const HydrocapStatus status = scaler->process(input, capture);
    const media::HydrocapVideoFrame& scaled = capture.frame();
    if (!status.ok() || !scaled.valid() || scaled.buffer() == nullptr) {
        // 只报前几次：这里是每帧都会走到的热路径，一旦失败就是每帧一条日志。
        static std::atomic<std::int64_t> reported{0};
        if (reported.fetch_add(1) < 3) {
            qWarning("[camera] 画中画缩放失败 code=%d msg=%s target=%dx%d",
                     static_cast<int>(status.code()), std::string(status.message()).c_str(),
                     target.width, target.height);
        }
        return false;
    }

    cache.scaledBuffer = scaled.buffer();
    const auto scaledPlanes = scaled.planes();
    cache.scaledPlaneCount = scaledPlanes.size();
    for (std::size_t index = 0; index < scaledPlanes.size(); ++index) {
        cache.scaledOffset[index] = scaledPlanes[index].data - scaled.buffer()->data();
        cache.scaledStride[index] = scaledPlanes[index].stride;
    }
    cache.valid = true;
    return true;
}

/**
 * @brief 把缩放结果按行拷进录制帧，只覆盖圆角矩形内的像素。
 *
 * 每行一次 memcpy；4:2:0 的色度按 2×2 单元拷贝（NV12 交织 UV，Yuv420p 分 U/V）。
 * 描边不在这里画——它只占周长那点像素，单独一遍反而更省。
 */
void blitScaled(const HydrocapCameraOverlay::PipCache& cache,
                const std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes>& planes,
                const QSize& size) noexcept
{
    if (!cache.valid || cache.scaledBuffer == nullptr || cache.scaledPlaneCount == 0) {
        return;
    }
    const auto* base = cache.scaledBuffer->data();
    const auto* source = base + cache.scaledOffset[0];
    const std::ptrdiff_t sourceStride = cache.scaledStride[0];
    const bool planar = cache.format == media::HydrocapPixelFormat::Nv12
        || cache.format == media::HydrocapPixelFormat::Yuv420p;
    const int channels = planar ? 1 : (cache.format == media::HydrocapPixelFormat::Rgb24 ? 3 : 4);

    auto* luma = const_cast<std::uint8_t*>(planes[0].data);
    for (int dy = std::max(0, -cache.y); dy < std::min(cache.height, size.height() - cache.y); ++dy) {
        const int left = std::max(cache.left[static_cast<std::size_t>(dy)], -cache.x);
        const int right = std::min(cache.right[static_cast<std::size_t>(dy)], size.width() - cache.x);
        if (right <= left) {
            continue;
        }
        auto* destination = luma + static_cast<std::ptrdiff_t>(cache.y + dy) * planes[0].stride
            + static_cast<std::ptrdiff_t>(cache.x + left) * channels;
        const auto* line = source + static_cast<std::ptrdiff_t>(dy) * sourceStride
            + static_cast<std::ptrdiff_t>(left) * channels;
        std::memcpy(destination, line, static_cast<std::size_t>(right - left) * channels);

        if (!planar || (dy & 1) != 0 || cache.scaledPlaneCount < 2) {
            continue;
        }
        const int chromaLeft = left / 2;
        const int chromaRight = (right + 1) / 2;
        if (chromaRight <= chromaLeft) {
            continue;
        }
        const int chromaRow = dy / 2;
        const int chromaY = cache.y / 2 + chromaRow;
        if (cache.format == media::HydrocapPixelFormat::Nv12) {
            auto* destinationChroma = const_cast<std::uint8_t*>(planes[1].data)
                + static_cast<std::ptrdiff_t>(chromaY) * planes[1].stride
                + static_cast<std::ptrdiff_t>(cache.x / 2 + chromaLeft) * 2;
            if (cache.scaledPlaneCount < 3) {
                const auto* sourceChroma = base + cache.scaledOffset[1]
                    + static_cast<std::ptrdiff_t>(chromaRow) * cache.scaledStride[1]
                    + static_cast<std::ptrdiff_t>(chromaLeft) * 2;
                std::memcpy(destinationChroma, sourceChroma,
                            static_cast<std::size_t>(chromaRight - chromaLeft) * 2);
                continue;
            }
            // 源是 yuv420p（U/V 分开），目标 NV12 要求 UV 交织。
            const auto* sourceU = base + cache.scaledOffset[1]
                + static_cast<std::ptrdiff_t>(chromaRow) * cache.scaledStride[1] + chromaLeft;
            const auto* sourceV = base + cache.scaledOffset[2]
                + static_cast<std::ptrdiff_t>(chromaRow) * cache.scaledStride[2] + chromaLeft;
            const int cells = chromaRight - chromaLeft;
            for (int cell = 0; cell < cells; ++cell) {
                destinationChroma[cell * 2] = sourceU[cell];
                destinationChroma[cell * 2 + 1] = sourceV[cell];
            }
            continue;
        }
        if (cache.scaledPlaneCount < 3) {
            continue;
        }
        for (int plane = 1; plane <= 2; ++plane) {
            auto* destinationChroma = const_cast<std::uint8_t*>(planes[plane].data)
                + static_cast<std::ptrdiff_t>(chromaY) * planes[plane].stride
                + (cache.x / 2 + chromaLeft);
            const auto* sourceChroma = base + cache.scaledOffset[static_cast<std::size_t>(plane)]
                + static_cast<std::ptrdiff_t>(chromaRow) * cache.scaledStride[static_cast<std::size_t>(plane)]
                + chromaLeft;
            std::memcpy(destinationChroma, sourceChroma,
                        static_cast<std::size_t>(chromaRight - chromaLeft));
        }
    }
}

/**
 * @brief 把描边那几列/几行刷成白色。
 *
 * 只碰周长上的像素（约 6000 个），所以单独一遍比塞进 blitScaled 更清楚也更省。
 * 4:2:0 只动亮度：2 像素宽的环上色度取自摄像头画面，肉眼看不出来，省掉色度对齐的麻烦。
 */
void whitenBorder(const HydrocapCameraOverlay::PipCache& cache,
                  const std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes>& planes,
                  const QSize& size) noexcept
{
    if (!cache.valid) {
        return;
    }
    const bool planar = cache.format == media::HydrocapPixelFormat::Nv12
        || cache.format == media::HydrocapPixelFormat::Yuv420p;
    const int channels = planar ? 1 : (cache.format == media::HydrocapPixelFormat::Rgb24 ? 3 : 4);
    auto* luma = const_cast<std::uint8_t*>(planes[0].data);
    for (int dy = std::max(0, -cache.y); dy < std::min(cache.height, size.height() - cache.y); ++dy) {
        const int left = std::max(cache.left[static_cast<std::size_t>(dy)], -cache.x);
        const int right = std::min(cache.right[static_cast<std::size_t>(dy)], size.width() - cache.x);
        if (right <= left) {
            continue;
        }
        auto* row = luma + static_cast<std::ptrdiff_t>(cache.y + dy) * planes[0].stride;
        const int borderLeftEnd = std::clamp(cache.borderLeftEnd[static_cast<std::size_t>(dy)], left, right);
        const int borderRightStart = std::clamp(cache.borderRightStart[static_cast<std::size_t>(dy)], left, right);
        for (int dx = left; dx < borderLeftEnd; ++dx) {
            auto* pixel = row + static_cast<std::ptrdiff_t>(cache.x + dx) * channels;
            for (int channel = 0; channel < channels; ++channel) {
                pixel[channel] = 255;
            }
        }
        for (int dx = borderRightStart; dx < right; ++dx) {
            auto* pixel = row + static_cast<std::ptrdiff_t>(cache.x + dx) * channels;
            for (int channel = 0; channel < channels; ++channel) {
                pixel[channel] = 255;
            }
        }
    }
}

} // namespace

/**
 * @brief 摄像头设备与视频帧回调，固定运行在独立采集线程。
 *
 * `QCamera` 的 `videoFrameChanged` 和 `QVideoFrame::toImage()` 都在这条线程上执行，
 * 主线程只接收已经转换好的 `QImage`。摄像头在准备阶段就开始出帧，但倒计时和界面
 * 绘制不会被逐帧 RGB 转换拖住；录制开始时已经有画面，不会出现黑屏。
 */
class HydrocapCameraDevice final : public QObject {
    Q_OBJECT

public:
    explicit HydrocapCameraDevice(QObject* parent = nullptr) noexcept : QObject(parent) {}

    ~HydrocapCameraDevice() override { stop(); }

    void start(const QString& deviceId, const HydrocapCameraOptions& options)
    {
        stop();

        const QList<QCameraDevice> devices = QMediaDevices::videoInputs();
        if (devices.isEmpty()) {
            emit failed(tr("没有可用的摄像头设备"));
            return;
        }

        QCameraDevice device;
        if (deviceId.isEmpty()) {
            device = QMediaDevices::defaultVideoInput();
        } else {
            const QByteArray wanted = deviceId.toUtf8();
            for (const QCameraDevice& candidate : devices) {
                if (candidate.id() == wanted) {
                    device = candidate;
                    break;
                }
            }
        }
        if (device.isNull()) {
            emit failed(tr("选择的摄像头当前不可用"));
            return;
        }

        m_camera = new QCamera(device, this);

        const QCameraFormat* best = nullptr;
        int bestScore = std::numeric_limits<int>::max();
        QCameraFormat chosen;
        for (const QCameraFormat& format : device.videoFormats()) {
            const QSize size = format.resolution();
            const QString key = QStringLiteral("%1:%2:%3:%4")
                .arg(size.width()).arg(size.height()).arg(format.maxFrameRate(), 0, 'f', 3)
                .arg(static_cast<int>(format.pixelFormat()));
            if (key == options.captureFormat) {
                chosen = format;
                break;
            }
            if (size.width() > 1920 || size.height() > 1080) {
                continue;
            }
            int score = std::abs(size.width() - 1280) + std::abs(size.height() - 720);
            if (format.maxFrameRate() < 24.0) {
                score += 100000;
            }
            // 画中画只占画面一角，不需要摄像头跑 60 fps。同分辨率下优先 30 fps 的格式，
            // 把 USB 带宽和逐帧 RGB 转换的 CPU 让给桌面合成与编码——否则录制时整机
            // 鼠标都会出现轻微卡顿（60 fps 录制本身已经更吃 CPU）。
            if (format.maxFrameRate() > 35.0) {
                score += 200;
            }
            if (best == nullptr || score < bestScore) {
                best = &format;
                bestScore = score;
                chosen = format;
            }
        }
        if (!chosen.isNull()) {
            m_camera->setCameraFormat(chosen);
        }

        connect(m_camera, &QCamera::errorOccurred, this,
                [this](QCamera::Error, const QString& message) { emit failed(message); });

        m_sink = new QVideoSink(this);
        connect(m_sink, &QVideoSink::videoFrameChanged, this,
                [this](const QVideoFrame& frame) { onVideoFrame(frame); });
        m_captureSession = new QMediaCaptureSession(this);
        m_captureSession->setVideoSink(m_sink);
        m_captureSession->setCamera(m_camera);
        m_convertClock.start();
        m_lastConvertMs = -1000;
        m_rateStart = 0;
        m_rateFrames = 0;
        if (qEnvironmentVariableIntValue("HYDROCAP_PROFILE_CAMERA") == 1) {
            m_frameCounts = {};
            auto* timer = new QTimer(this);
            timer->setInterval(5000);
            m_frameStatsTimer = timer;
            connect(timer, &QTimer::timeout, this, [this, name = device.description()] {
                const auto elapsedMs = m_frameStatsClock.restart();
                const auto counts = std::exchange(m_frameCounts, {});
                const auto fps = [elapsedMs](int frames) {
                    return QString::number(1000.0 * frames / elapsedMs, 'f', 1);
                };
                qInfo().nospace() << "camera-frame-stats device=" << name
                    << " interval_ms=" << elapsedMs
                    << " received=" << counts.received << " received_fps=" << fps(counts.received)
                    << " invalid=" << counts.invalid << " throttled=" << counts.throttled
                    << " converted=" << counts.converted << " converted_fps=" << fps(counts.converted)
                    << " failed=" << counts.received - counts.invalid - counts.throttled - counts.converted;
            });
            m_frameStatsClock.start();
            timer->start();
        }
        m_camera->start();
    }

    void stop()
    {
        delete m_frameStatsTimer;
        m_frameStatsTimer = nullptr;
        if (m_camera != nullptr) {
            m_camera->stop();
        }
        if (m_captureSession != nullptr) {
            m_captureSession->setCamera(nullptr);
            delete m_captureSession;
            m_captureSession = nullptr;
        }
        delete m_camera;
        m_camera = nullptr;
        delete m_sink;
        m_sink = nullptr;
    }

signals:
    void frameReady(QImage image);
    void failed(QString message);
    void frameRateMeasured(double fps);

private:
    void onVideoFrame(const QVideoFrame& frame)
    {
        const bool measure = m_frameStatsTimer != nullptr;
        if (measure) {
            ++m_frameCounts.received;
        }
        if (!frame.isValid()) {
            if (measure) {
                ++m_frameCounts.invalid;
            }
            return;
        }
        // 摄像头可能以 60 fps 出帧，但画中画/预览每秒 30 帧已经足够。这里在
        // QVideoFrame::toImage() 之前丢弃多余帧：全尺寸 RGB 转换、格式转换和镜像
        // 都是按帧计费的，减半能明显降低录制时对桌面合成和鼠标跟手感的干扰。
        const qint64 now = m_convertClock.isValid() ? m_convertClock.elapsed() : 0;
        ++m_rateFrames;
        if (now - m_rateStart >= 1000) {
            emit frameRateMeasured(1000.0 * m_rateFrames / (now - m_rateStart));
            m_rateStart = now;
            m_rateFrames = 0;
        }
        if (now - m_lastConvertMs < 30) {
            if (measure) {
                ++m_frameCounts.throttled;
            }
            return;
        }
        m_lastConvertMs = now;
        QVideoFrame copy(frame);
        if (!copy.map(QVideoFrame::ReadOnly)) {
            return;
        }
        QImage image = copy.toImage();
        copy.unmap();
        if (image.isNull()) {
            return;
        }
        if (measure) {
            ++m_frameCounts.converted;
        }
        emit frameReady(std::move(image));
    }

    QCamera* m_camera{nullptr};
    QMediaCaptureSession* m_captureSession{nullptr};
    QVideoSink* m_sink{nullptr};
    QElapsedTimer m_convertClock;
    qint64 m_lastConvertMs{-1000};
    qint64 m_rateStart{0};
    int m_rateFrames{0};
    QTimer* m_frameStatsTimer{nullptr};
    QElapsedTimer m_frameStatsClock;
    struct FrameCounts {
        int received{0};
        int invalid{0};
        int throttled{0};
        int converted{0};
    } m_frameCounts;
};

QRect cameraCropRect(const QSize& imageSize, const QRectF& crop)
{
    return QRectF(crop.x() * imageSize.width(), crop.y() * imageSize.height(),
                  crop.width() * imageSize.width(), crop.height() * imageSize.height())
        .toAlignedRect().intersected(QRect(QPoint(), imageSize));
}

HydrocapCameraRect computeCameraRect(int frameWidth, int frameHeight, int imageWidth,
                                   int imageHeight, const HydrocapCameraOptions& options) noexcept
{
    const Box box = computeBox(frameWidth, frameHeight, imageWidth, imageHeight, options);
    return HydrocapCameraRect{box.x, box.y, box.width, box.height};
}

void paintCameraPreview(QPainter& painter, const QRect& canvas, const QImage& image,
                        const HydrocapCameraOptions& options)
{
    if (image.isNull()) {
        return;
    }
    const auto pip = computeCameraRect(canvas.width(), canvas.height(), image.width(), image.height(),
                                       options);
    painter.save();
    painter.setClipRect(canvas, Qt::IntersectClip);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.drawImage(QRect(canvas.x() + pip.x, canvas.y() + pip.y, pip.width, pip.height),
                      image, cameraCropRect(image.size(), options.crop));
    painter.restore();
}

bool applyCameraPlacement(HydrocapCameraOptions& options, const QRectF& bounds,
                          const QRectF& canvas)
{
    if (!bounds.isValid() || !canvas.isValid()) {
        return false;
    }
    const auto relative = bounds.topLeft() - canvas.topLeft();
    options.hasCustomRect = true;
    options.rectX = std::clamp(relative.x() / canvas.width(), -8.0, 8.0);
    options.rectY = std::clamp(relative.y() / canvas.height(), -8.0, 8.0);
    options.rectWidth = std::clamp(bounds.width() / canvas.width(), 0.05, 1.0);
    return true;
}

HydrocapCameraOverlay::HydrocapCameraOverlay(QObject* parent)
    : QObject(parent)
{
}

HydrocapCameraOverlay::~HydrocapCameraOverlay()
{
    stop();
}

HydrocapStatus HydrocapCameraOverlay::start(const std::string& deviceId,
                                        const HydrocapCameraOptions& options)
{
    stop();
    setOptions(options);
    {
        std::lock_guard lock(m_mutex);
        m_lastError.clear();
    }

    // 设备存在性先在调用线程确认，这样 prepare 阶段能立刻把“没有摄像头”报给用户；
    // 真正的 QCamera 创建、取帧与 RGB 转换都在采集线程里做。
    const QList<QCameraDevice> devices = QMediaDevices::videoInputs();
    if (devices.isEmpty()) {
        return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable, "no camera device is available"};
    }
    if (!deviceId.empty()) {
        const QByteArray wanted = QByteArray::fromStdString(deviceId);
        bool found = false;
        for (const QCameraDevice& candidate : devices) {
            if (candidate.id() == wanted) {
                found = true;
                break;
            }
        }
        if (!found) {
            return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable,
                                "the selected camera is not available"};
        }
    }

    m_thread = new QThread(this);
    m_device = new HydrocapCameraDevice();
    m_device->moveToThread(m_thread);
    m_requestedCaptureFormat = options.captureFormat;
    connect(m_device, &HydrocapCameraDevice::frameRateMeasured, this, [this](double fps) {
        m_captureRate.store(fps, std::memory_order_relaxed);
    }, Qt::DirectConnection);
    connect(m_thread, &QThread::finished, m_device, &QObject::deleteLater);
    connect(m_device, &HydrocapCameraDevice::frameReady, this,
            [this](const QImage& image) {
                submitFrame(image);
                emit cameraFrameReady(image);
            },
            // 直连：在采集线程里只更新"最新一帧"，不往 GUI 事件队列里塞 QImage。
            // 队列连接会在界面线程忙（比如正在重绘标注）时把整帧堆在事件队列里，
            // 几秒钟就能涨到几个 GB；这里始终只保留最新一帧。
            Qt::DirectConnection);
    connect(m_device, &HydrocapCameraDevice::failed, this,
            [this](const QString& message) {
                m_running.store(false, std::memory_order_release);
                {
                    std::lock_guard lock(m_mutex);
                    m_lastError = message;
                }
                emit errorOccurred(message);
            },
            Qt::QueuedConnection);
    m_thread->start();

    const QPointer<HydrocapCameraDevice> guard(m_device);
    const QString id = QString::fromStdString(deviceId);
    m_running.store(true, std::memory_order_release);
    QMetaObject::invokeMethod(
        m_device,
        [guard, id, options] {
            if (guard != nullptr) {
                guard->start(id, options);
            }
        },
        Qt::QueuedConnection);
    return HydrocapStatus{};
}

void HydrocapCameraOverlay::stop()
{
    m_running.store(false, std::memory_order_release);
    disconnect(m_sharedFrame);
    disconnect(m_sharedError);
    m_sharedFrame = {};
    m_sharedError = {};
    m_captureSource.clear();
    if (m_thread != nullptr) {
        if (m_device != nullptr && m_thread->isRunning()) {
            QMetaObject::invokeMethod(m_device, &HydrocapCameraDevice::stop,
                                      Qt::BlockingQueuedConnection);
        }
        m_thread->quit();
        m_thread->wait(3000);
        delete m_thread;
        m_thread = nullptr;
        m_device = nullptr;
    }
    std::lock_guard lock(m_mutex);
    m_captureRate.store(0, std::memory_order_relaxed);
    m_latest = QImage{};
    m_mirroredImage = QImage{};
    m_mirroredKey = 0;
    m_cache = PipCache{};
    m_scratch.clear();
    m_serial = 0;
}

void HydrocapCameraOverlay::shareCapture(HydrocapCameraOverlay& camera)
{
    stop();
    m_captureSource = &camera;
    {
        std::lock_guard lock(m_mutex);
        m_lastError.clear();
    }
    m_running.store(true, std::memory_order_release);
    m_sharedFrame = connect(&camera, &HydrocapCameraOverlay::cameraFrameReady, this,
        [this](const QImage& image) {
            if (running()) {
                submitFrame(image);
            }
        }, Qt::DirectConnection);
    m_sharedError = connect(&camera, &HydrocapCameraOverlay::errorOccurred, this,
        [this](const QString& message) {
            m_running.store(false, std::memory_order_release);
            {
                std::lock_guard lock(m_mutex);
                m_lastError = message;
            }
            emit errorOccurred(message);
        });
}

bool HydrocapCameraOverlay::running() const noexcept
{
    return m_running.load(std::memory_order_acquire);
}

QString HydrocapCameraOverlay::lastError() const
{
    std::lock_guard lock(m_mutex);
    return m_lastError;
}

void HydrocapCameraOverlay::setOptions(const HydrocapCameraOptions& options)
{
    std::lock_guard lock(m_mutex);
    if (m_options.mirror != options.mirror || m_options.crop != options.crop) {
        m_cache.valid = false;
    }
    m_options = options;
    m_options.scale = std::clamp(m_options.scale, 0.05, 0.8);
    m_options.margin = std::clamp(m_options.margin, 0.0, 0.2);
    m_options.rectX = std::clamp(m_options.rectX, -8.0, 8.0);
    m_options.rectY = std::clamp(m_options.rectY, -8.0, 8.0);
    m_options.rectWidth = std::clamp(m_options.rectWidth, 0.05, 1.0);
}

QImage HydrocapCameraOverlay::latestImage() const
{
    std::lock_guard lock(m_mutex);
    if (!m_options.mirror || m_latest.isNull()) {
        return m_latest;
    }
    if (m_mirroredKey != m_latest.cacheKey()) {
        m_mirroredImage = m_latest.mirrored(true, false);
        m_mirroredKey = m_latest.cacheKey();
    }
    return m_mirroredImage;
}

QImage HydrocapCameraOverlay::latestPreviewImage() const
{
    std::lock_guard lock(m_mutex);
    return m_latest;
}

void HydrocapCameraOverlay::submitFrame(const QImage& image)
{
    if (image.isNull()) {
        return;
    }
    std::lock_guard lock(m_mutex);
    m_latest = image;
    ++m_serial;
}

std::string_view HydrocapCameraOverlay::name() const noexcept
{
    return "camera-pip";
}

media::HydrocapVideoFormat HydrocapCameraOverlay::outputFormat(
    const media::HydrocapVideoFormat& in) const
{
    return in;
}

HydrocapStatus HydrocapCameraOverlay::process(const media::HydrocapVideoFrame& in,
                                          port::IHydrocapVideoFrameSink& out)
{
    return processVisible(in, out, {});
}

HydrocapStatus HydrocapCameraOverlay::processVisible(const media::HydrocapVideoFrame& in,
                                             port::IHydrocapVideoFrameSink& out, const QRegion& opaqueAbove)
{
    if (!in.valid()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "camera overlay got an invalid frame"};
    }

    const media::HydrocapVideoFormat& format = in.format();
    const std::shared_ptr<const media::HydrocapFrameBuffer>& source = in.buffer();
    if (source == nullptr || source->data() == nullptr) {
        return out.onVideoFrame(in);
    }

    // 缓存与摄像头画面都靠 m_mutex 保护：onVideoFrame() 在 Qt 采集线程上写，
    // 这里在编码线程上读，stop() 在界面线程上清。持锁时间最多 1 ms 量级（缩放只在
    // 摄像头出新帧时发生），拷贝帧体本身不在锁内。
    //
    // 注意：下游处理器（通常是标注）可能很重，绝不能在持锁时调用 out.onVideoFrame()。
    // 否则采集线程写最新帧、预览线程读最新帧都会被整个标注处理过程堵住，表现就是
    // “一画标注，屏幕上的画中画就不动了”。
    std::unique_lock lock(m_mutex);
    const QImage& image = m_latest;
    if (image.isNull() || image.width() <= 0 || image.height() <= 0) {
        // 首帧还没到：原样放行。等一帧再画顶多是角落晚 33 ms 出现，比闪一下黑块好。
        lock.unlock();
        return out.onVideoFrame(in);
    }

    Box box = computeBox(format.width, format.height, image.width(), image.height(), m_options);
    if (box.width <= 0 || box.height <= 0) {
        lock.unlock();
        return out.onVideoFrame(in);
    }
    if (isPlanar(format.pixelFormat)) {
        // 4:2:0 的色度按 2×2 取样，框必须落在偶数像素上，否则色度会串到框外一格。
        box.x &= ~1;
        box.y &= ~1;
        box.width &= ~1;
        box.height &= ~1;
        if (box.width <= 0 || box.height <= 0) {
            lock.unlock();
            return out.onVideoFrame(in);
        }
    }

    if (!opaqueAbove.isEmpty()) {
        const QRect bounds = QRect(box.x, box.y, box.width, box.height)
            .intersected(QRect(0, 0, format.width, format.height));
        if (bounds.isEmpty() || (opaqueAbove.boundingRect().contains(bounds)
            && (opaqueAbove.rectCount() == 1 || QRegion(bounds).subtracted(opaqueAbove).isEmpty()))) {
            lock.unlock();
            return out.onVideoFrame(in);
        }
    }

    const bool cacheMatches = m_cache.valid && m_cache.serial == m_serial && m_cache.x == box.x
        && m_cache.y == box.y && m_cache.width == box.width && m_cache.height == box.height
        && m_cache.format == format.pixelFormat;
    if (!cacheMatches) {
        // 版式只依赖框与画面尺寸，变了才重算。
        if (!m_cache.hasLayout() || m_cache.x != box.x || m_cache.y != box.y
            || m_cache.width != box.width || m_cache.height != box.height
            || m_cache.imageWidth != image.width() || m_cache.imageHeight != image.height()) {
            if (!buildLayout(m_cache, box, image, false)) {
                lock.unlock();
                return out.onVideoFrame(in);
            }
        }
        const auto crop = cameraCropRect(image.size(), m_options.crop);
        auto packed = crop == image.rect() ? image : image.copy(crop);
        const bool bgra = packed.format() == QImage::Format_RGB32 || packed.format() == QImage::Format_ARGB32;
        const bool rgba = packed.format() == QImage::Format_RGBA8888 || packed.format() == QImage::Format_RGBX8888;
        if (!bgra && !rgba) {
            packed = packed.convertToFormat(QImage::Format_RGBA8888);
        }
        if (m_options.mirror) {
            packed = packed.mirrored(true, false);
        }
        const auto sourcePixels = bgra ? media::HydrocapPixelFormat::Bgra : media::HydrocapPixelFormat::Rgba;
        if (packed.isNull()
            || !buildScaled(m_cache, box, format, packed, sourcePixels, m_scaler, m_scalerFormat, m_imageBuffer,
                         m_imageBytes, m_serial)) {
            lock.unlock();
            return out.onVideoFrame(in);
        }
        m_cache.x = box.x;
        m_cache.y = box.y;
        m_cache.width = box.width;
        m_cache.height = box.height;
    }

    // 在处理器链独占所有权时就地混合摄像头画中画区域，避免每组图层整帧复制 4K 画面；
    // 否则从 scratch 池借出一份独立缓冲，绝不修改外部只读帧或静态缓存帧。
    const QSize frameSize(format.width, format.height);
    const auto sourcePlanes = in.planes();
    if (canMutateFrameInPlace(in)) {
        std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
        for (std::size_t i = 0; i < sourcePlanes.size(); ++i) {
            planes[i] = sourcePlanes[i];
        }
        blitScaled(m_cache, planes, frameSize);
        whitenBorder(m_cache, planes, frameSize);
        lock.unlock();
        return out.onVideoFrame(in);
    }

    std::shared_ptr<media::HydrocapFrameBuffer> buffer;
    bool pooled = false;
    for (const auto& candidate : m_scratch) {
        if (candidate != nullptr && candidate.use_count() == 1 && candidate->size() >= source->size()) {
            buffer = candidate;
            pooled = true;
            break;
        }
    }
    if (buffer == nullptr) {
        buffer = media::HydrocapFrameBuffer::allocateUninitialized(source->size());
        if (buffer == nullptr) {
            lock.unlock();
            return HydrocapStatus{HydrocapErrorCode::Internal,
                                "camera overlay could not allocate a frame"};
        }
        if (m_scratch.size() < g_scratchLimit) {
            m_scratch.push_back(buffer);
            pooled = true;
        }
    }
    std::memcpy(buffer->data(), source->data(), source->size());
    const std::uint8_t* base = source->data();
    std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
    for (std::size_t i = 0; i < sourcePlanes.size(); ++i) {
        const auto offset = static_cast<std::ptrdiff_t>(sourcePlanes[i].data - base);
        planes[i] = media::HydrocapPlaneView{buffer->data() + offset, sourcePlanes[i].stride};
    }

    blitScaled(m_cache, planes, frameSize);
    whitenBorder(m_cache, planes, frameSize);
    const media::HydrocapFrameBuffer* mutablePtr = buffer.get();
    const long expectedOwners = pooled ? 2L : 1L;
    media::HydrocapVideoFrame output(format, in.pts(), std::move(buffer), planes,
                                     in.planes().size(), in.duration());
    lock.unlock();
    const HydrocapMutableFrameScope mutableScope(mutablePtr, expectedOwners);
    return out.onVideoFrame(output);
}

std::shared_ptr<port::IHydrocapVideoProcessor> makeCameraComposition(
    std::shared_ptr<HydrocapCameraOverlay> camera, std::shared_ptr<const QRegion> opaqueAbove)
{
    class CameraComposition final : public port::IHydrocapVideoProcessor {
    public:
        CameraComposition(std::shared_ptr<HydrocapCameraOverlay> camera, std::shared_ptr<const QRegion> opaqueAbove)
            : m_camera(std::move(camera)), m_opaqueAbove(std::move(opaqueAbove)) {}
        std::string_view name() const noexcept override { return m_camera->name(); }
        media::HydrocapVideoFormat outputFormat(const media::HydrocapVideoFormat& in) const override { return in; }
        HydrocapStatus process(const media::HydrocapVideoFrame& in, port::IHydrocapVideoFrameSink& out) override
        {
            return m_camera->processVisible(in, out, *m_opaqueAbove);
        }
    private:
        std::shared_ptr<HydrocapCameraOverlay> m_camera;
        std::shared_ptr<const QRegion> m_opaqueAbove;
    };
    return std::make_shared<CameraComposition>(std::move(camera), std::move(opaqueAbove));
}

} // namespace hydrocap::gui

#include "hydrocapcamera.moc"
