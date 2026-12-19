#include "gui/hydrocapframegrabber.h"

#include "runtime/hydrocapruntime.h"

#include "hydrocap/port/ihydrocapframesink.h"
#include "hydrocap/port/ihydrocapmediasource.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

namespace hydrocap::gui {
namespace {

/**
 * @brief 只收第一帧的出口。
 * @note `onVideoFrame` 在采集线程上被调用，契约要求不得阻塞——所以这里只把帧拷一份
 *       （`HydrocapVideoFrame` 自带 shared_ptr，拷贝是引用计数）就唤醒等待方，转换成
 *       QImage 的活留给调用线程。
 */
class FirstFrameSink final : public port::IHydrocapVideoFrameSink {
public:
    HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
    {
        if (!frame.valid()) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "采集端交来一个无效帧"};
        }
        {
            std::lock_guard lock(m_mutex);
            if (!m_frame.has_value()) {
                m_frame = frame;
            }
        }
        m_cv.notify_all();
        return HydrocapStatus{};
    }

    /**
     * @brief 等第一帧。
     * @param[in] timeoutMs 上限。
     * @return 抓到的帧；超时或未抓到返回空。
     */
    [[nodiscard]] std::optional<media::HydrocapVideoFrame> wait(int timeoutMs)
    {
        std::unique_lock lock(m_mutex);
        m_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                      [this] { return m_frame.has_value(); });
        return m_frame;
    }

private:
    std::mutex m_mutex;                            /**< 保护 m_frame。 */
    std::condition_variable m_cv;                  /**< 首帧到达通知。 */
    std::optional<media::HydrocapVideoFrame> m_frame; /**< 首帧，只记一次。 */
};

/** @brief 把 BT.601 limited range 的 YUV 分量夹到 0..255。 */
std::uint8_t clampByte(int value)
{
    return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
}

/**
 * @brief 把 NV12 / I420 转成 RGB888。
 * @note 录制设置了缩放时，屏幕上取样到的已经是 YUV420P；截图不能再走"打包格式直拷"。
 */
QImage yuv420ToImage(const media::HydrocapVideoFrame& frame)
{
    const media::HydrocapVideoFormat& format = frame.format();
    const auto planes = frame.planes();
    const int width = format.width;
    const int height = format.height;
    if (width <= 0 || height <= 0 || planes.size() < 2) {
        return {};
    }

    const bool nv12 = format.pixelFormat == media::HydrocapPixelFormat::Nv12;
    const std::uint8_t* yPlane = planes[0].data;
    const std::uint8_t* uPlane = planes[1].data;
    const std::uint8_t* vPlane = nv12 ? nullptr : planes[2].data;
    if (yPlane == nullptr || uPlane == nullptr || (!nv12 && vPlane == nullptr)) {
        return {};
    }
    if (planes[0].stride < width || planes[1].stride < (nv12 ? width : (width + 1) / 2)
        || (!nv12 && planes[2].stride < (width + 1) / 2)) {
        return {};
    }

    QImage image(width, height, QImage::Format_RGB888);
    if (image.isNull()) {
        return {};
    }
    for (int row = 0; row < height; ++row) {
        auto* dst = image.scanLine(row);
        const std::uint8_t* yRow = yPlane + static_cast<std::ptrdiff_t>(row) * planes[0].stride;
        const int chromaRow = row / 2;
        const std::uint8_t* uRow = uPlane + static_cast<std::ptrdiff_t>(chromaRow) * planes[1].stride;
        const std::uint8_t* vRow = nv12
            ? uRow
            : vPlane + static_cast<std::ptrdiff_t>(chromaRow) * planes[2].stride;
        for (int col = 0; col < width; ++col) {
            const int c = static_cast<int>(yRow[col]) - 16;
            const int u = static_cast<int>(nv12 ? uRow[(col / 2) * 2] : uRow[col / 2]) - 128;
            const int v = static_cast<int>(nv12 ? vRow[(col / 2) * 2 + 1] : vRow[col / 2]) - 128;
            dst[col * 3 + 0] = clampByte((298 * c + 409 * v + 128) >> 8);
            dst[col * 3 + 1] = clampByte((298 * c - 100 * u - 208 * v + 128) >> 8);
            dst[col * 3 + 2] = clampByte((298 * c + 516 * u + 128) >> 8);
        }
    }
    return image;
}

/**
 * @brief 把一帧拷成 QImage。
 * @param[in] frame 采集帧。
 * @return 图像；像素格式不认识时为空。
 * @note 打包格式逐行直拷；YUV420 需要做色彩空间转换。不认识的格式返回空，让调用方报
 *       "不支持"，而不是画出一张花屏。
 */
QImage toImage(const media::HydrocapVideoFrame& frame, const QSize& displaySize)
{
    const media::HydrocapVideoFormat& format = frame.format();
    const auto planes = frame.planes();
    if (planes.empty() || planes.front().data == nullptr) {
        return {};
    }

    if (format.pixelFormat == media::HydrocapPixelFormat::Nv12
        || format.pixelFormat == media::HydrocapPixelFormat::Yuv420p) {
        const QImage image = yuv420ToImage(frame);
        return displaySize.isEmpty()
            ? image : image.scaled(displaySize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }

    QImage::Format imageFormat = QImage::Format_Invalid;
    switch (format.pixelFormat) {
    case media::HydrocapPixelFormat::Bgra: imageFormat = QImage::Format_ARGB32; break;
    case media::HydrocapPixelFormat::Rgba: imageFormat = QImage::Format_RGBA8888; break;
    case media::HydrocapPixelFormat::Rgb24: imageFormat = QImage::Format_RGB888; break;
    default: return {};
    }

    const int width = format.width;
    const int height = format.height;
    if (width <= 0 || height <= 0) {
        return {};
    }

    const int rowBytes = width * (imageFormat == QImage::Format_RGB888 ? 3 : 4);
    const std::ptrdiff_t stride = planes.front().stride;
    if (stride < rowBytes) {
        return {};
    }
    if (!displaySize.isEmpty()) {
        // 缩放发生在源帧仍有所有权时，只分配显示图像所需的内存。
        const QImage view(planes.front().data, width, height, stride, imageFormat);
        const QSize fitted = view.size().scaled(displaySize, Qt::KeepAspectRatio);
        return fitted == view.size() ? view.copy()
                                     : view.scaled(fitted, Qt::IgnoreAspectRatio,
                                                   Qt::SmoothTransformation);
    }

    QImage image(width, height, imageFormat);
    if (image.isNull()) {
        return {};
    }
    for (int row = 0; row < height; ++row) {
        std::memcpy(image.scanLine(row), planes.front().data + static_cast<std::ptrdiff_t>(row) * stride,
                    static_cast<std::size_t>(rowBytes));
    }
    return image;
}

} // namespace

HydrocapGrabbedFrame grabSingleFrame(runtime::HydrocapRuntime& runtime,
                                   const config::HydrocapVideoTrackConfig& video,
                                   int timeoutMs)
{
    if (runtime.sources == nullptr) {
        return {QImage{}, QStringLiteral("采集后端没有装配（sources 为空）")};
    }

    auto created = runtime.sources->createVideoSource(video);
    if (!created.ok()) {
        const std::string_view message = created.status().message();
        return {QImage{},
                QString::fromUtf8(message.data(), static_cast<int>(message.size()))};
    }
    auto source = std::move(created).value();

    FirstFrameSink sink;
    const HydrocapStatus started = source->start(sink);
    if (!started.ok()) {
        const std::string_view message = started.message();
        return {QImage{},
                QString::fromUtf8(message.data(), static_cast<int>(message.size()))};
    }

    const std::optional<media::HydrocapVideoFrame> frame = sink.wait(timeoutMs);

    // 先 stop 再转换：stop() 返回后采集线程不会再碰 sink，帧里的 shared_ptr 仍然有效
    // （帧自己持着内存），所以转换放在停之后是安全的，也不会拖慢采集线程。
    (void)source->stop();

    if (!frame.has_value()) {
        const auto error = source->lastError();
        if (!error.ok()) {
            const auto message = error.message();
            return {{}, QString::fromUtf8(message.data(), static_cast<qsizetype>(message.size()))};
        }
        return {QImage{}, QStringLiteral("等了 %1 ms 没有收到画面").arg(timeoutMs)};
    }

    return frameToImage(*frame);
}

HydrocapGrabbedFrame grabScreenshotFrame(runtime::HydrocapRuntime& runtime,
                                       config::HydrocapVideoTrackConfig video)
{
    if (runtime.sources == nullptr) {
        return {{}, QCoreApplication::translate("HydrocapMainWindow", "当前无法使用截图功能")};
    }
    if (video.captureBackend == config::HydrocapCaptureBackend::Dxgi) {
        return grabSingleFrame(runtime, video);
    }
    video.captureBackend = config::HydrocapCaptureBackend::Auto;
    auto grabbed = grabSingleFrame(runtime, video);
    if (grabbed.error.isEmpty()) {
        return grabbed;
    }
    video.captureBackend = config::HydrocapCaptureBackend::Gdi;
    return grabSingleFrame(runtime, video);
}

HydrocapGrabbedFrame frameToImage(const media::HydrocapVideoFrame& frame)
{
    return frameToImage(frame, QSize());
}

HydrocapGrabbedFrame frameToImage(const media::HydrocapVideoFrame& frame, const QSize& displaySize)
{
    const QImage image = toImage(frame, displaySize);
    if (image.isNull()) {
        return {QImage{}, QStringLiteral("采集端返回的像素格式暂不支持预览（%1）")
                             .arg(QString::fromUtf8(
                                 media::toString(frame.format().pixelFormat).data()))};
    }
    return {image, QString{}};
}

QString saveFrameAsPng(const QImage& image, const QString& filePath)
{
    if (image.isNull()) {
        return QStringLiteral("没有可保存的画面");
    }
    if (filePath.isEmpty()) {
        return QStringLiteral("保存路径为空");
    }
    if (!image.save(filePath, "PNG")) {
        return QStringLiteral("写入失败：%1").arg(QDir::toNativeSeparators(filePath));
    }
    return {};
}

QString defaultScreenshotPath(const QString& directory)
{
    const QString base = directory.isEmpty() ? QDir::currentPath() : directory;
    const QString name =
        QStringLiteral("hydrocap_shot_%1.png").arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")));
    return QDir(base).filePath(name);
}

} // namespace hydrocap::gui
