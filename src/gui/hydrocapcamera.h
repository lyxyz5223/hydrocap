#pragma once

/**
 * @file hydrocapcamera.h
 * @brief 摄像头画中画：把摄像头画面等比叠进录制帧的右下角（可换角）。
 *
 * 设计要点：
 *   * 采集用 Qt Multimedia，合成实现 `IHydrocapVideoProcessor`，这样会话层不需要认识 Qt；
 *   * 画中画矩形按**最终帧**的宽高实时计算，且框的宽高比永远等于摄像头画面的宽高比，
 *     所以区域/窗口录制改变尺寸时画面只会跟着缩放，不会被拉伸；
 *   * 没有摄像头帧时原样放行输入帧，不复制、不改内容；
 *   * `process()` 可能在采集线程上执行，摄像头帧用互斥量保护，参数拷贝后再合成。
 */

#include "hydrocap/port/ihydrocapmediaprocessor.h"

#include <QImage>
#include <QRegion>
#include <QObject>
#include <QPointer>
#include <QRectF>
#include <QString>

#include <cstdint>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

class QPainter;
class QThread;

namespace hydrocap::codec {
class HydrocapLibavScaler;
} // namespace hydrocap::codec

namespace hydrocap::gui {

class HydrocapCameraDevice;

/** @brief 画中画位置。 */
enum class HydrocapCameraCorner : int {
    BottomRight = 0, /**< 右下（默认）。 */
    BottomLeft,      /**< 左下。 */
    TopRight,        /**< 右上。 */
    TopLeft,         /**< 左上。 */
};

/** @brief 画中画的运行参数。 */
struct HydrocapCameraOptions {
    HydrocapCameraCorner corner{HydrocapCameraCorner::BottomRight};
    double scale{0.22};  /**< 宽占最终画面的比例，0.05 ~ 0.8。 */
    double margin{0.02}; /**< 边距占短边的比例，0 ~ 0.2。 */
    bool mirror{true};   /**< 是否左右镜像（自拍习惯）。 */

    /**
     * @brief 是否按自定义位置摆放（录制时拖动/缩放屏幕上的画中画窗口后置位）。
     *
     * 置位时用 `rectX`/`rectY`/`rectWidth` 这三个归一化量（相对最终帧的 0~1 坐标），
     * `corner`/`scale`/`margin` 都不再参与计算。没置位时仍按角落 + 比例摆放，这样
     * 没碰过画中画窗口的用户拿到的还是原来的版式。
     */
    bool hasCustomRect{false};
    double rectX{0.0};     /**< 左边距 / 帧宽，0 ~ 1。 */
    double rectY{0.0};     /**< 上边距 / 帧高，0 ~ 1。 */
    double rectWidth{0.3}; /**< 宽 / 帧宽，0.05 ~ 1.0；高度按摄像头画面比例算。 */
    QRectF crop{0, 0, 1, 1};
    QString captureFormat;

    bool operator==(const HydrocapCameraOptions&) const noexcept = default;
};

/** @brief 画中画在最终帧里的像素矩形。 */
struct HydrocapCameraRect {
    int x{0};
    int y{0};
    int width{0};
    int height{0};
};

QRect cameraCropRect(const QSize& imageSize, const QRectF& crop);

/**
 * @brief 按最终帧尺寸与摄像头画面尺寸计算画中画矩形。
 *
 * 单独暴露出来是为了能脱离真实摄像头做单测：这个函数的唯一不变量就是
 * `width / height == imageWidth / imageHeight`（四舍五入到整像素），
 * 区域/窗口录制改变成片尺寸时，画面只会等比缩放，不会被拉长或压扁。
 *
 * @param[in] frameWidth  最终帧宽（像素）。
 * @param[in] frameHeight 最终帧高（像素）。
 * @param[in] imageWidth  摄像头画面宽。
 * @param[in] imageHeight 摄像头画面高。
 * @param[in] options     位置/大小/边距。
 * @return 矩形；参数非法导致放不下时宽高为 0。
 */
[[nodiscard]] HydrocapCameraRect computeCameraRect(int frameWidth, int frameHeight,
                                                 int imageWidth, int imageHeight,
                                                 const HydrocapCameraOptions& options) noexcept;
void paintCameraPreview(QPainter& painter, const QRect& canvas, const QImage& image,
                        const HydrocapCameraOptions& options);
bool applyCameraPlacement(HydrocapCameraOptions& options, const QRectF& bounds,
                          const QRectF& canvas);

/**
 * @brief 摄像头采集 + 画中画合成器。
 */
class HydrocapCameraOverlay final : public QObject, public port::IHydrocapVideoProcessor {
    Q_OBJECT

public:
    explicit HydrocapCameraOverlay(QObject* parent = nullptr);
    ~HydrocapCameraOverlay() override;

    HydrocapCameraOverlay(const HydrocapCameraOverlay&) = delete;
    HydrocapCameraOverlay& operator=(const HydrocapCameraOverlay&) = delete;

    /**
     * @brief 打开摄像头。
     * @param[in] deviceId 设备 id，空表示系统默认摄像头。
     * @param[in] options  画中画参数。
     * @return 成功返回 Ok；没有可用摄像头时返回 DeviceUnavailable。
     * @note 打开是异步的；返回 Ok 只代表设备存在且已发起 start。首帧到达前 `process()`
     *       会原样放行，不会产出黑块。
     */
    HydrocapStatus start(const std::string& deviceId, const HydrocapCameraOptions& options);

    /** @brief 关闭摄像头并丢弃最后一帧，幂等。 */
    void stop();
    void shareCapture(HydrocapCameraOverlay& camera);

    /** @brief 摄像头是否处于打开状态。 */
    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] const HydrocapCameraOverlay* captureSource() const noexcept
    {
        return m_captureSource.data();
    }

    /** @brief 最近一次摄像头错误（没有则为空）。 */
    [[nodiscard]] QString lastError() const;

    /** @brief 运行期更新画中画参数（设置改变时不需要重开摄像头）。 */
    void setOptions(const HydrocapCameraOptions& options);

    /**
     * @brief 注入一帧摄像头画面。
     *
     * 正常路径由采集线程调用；测试或外部静帧源也可以用它更新画中画，不需要真的
     * 打开摄像头。镜像会按当前参数应用，格式统一转换为 RGBA8888。
     */
    void submitFrame(const QImage& image);

    /**
     * @brief 最近一帧摄像头画面（RGBA8888，已镜像），没有则为空图。
     *
     * 屏幕上的画中画预览窗口靠它取画面：预览只是"看一眼"的辅助，失败或滞后都不该
     * 影响录制那条路径，所以这里是持锁拷贝一份，而不是把内部的 `m_latest` 引用出去。
     */
    [[nodiscard]] QImage latestImage() const;
    [[nodiscard]] QImage latestPreviewImage() const;
    [[nodiscard]] QString requestedCaptureFormat() const { return m_requestedCaptureFormat; }
    [[nodiscard]] double captureRate() const noexcept { return m_captureRate.load(std::memory_order_relaxed); }

    /**
     * @brief 画中画区域的预换算结果。
     *
     * 摄像头画面到录制帧的逐像素换算（缩放采样、圆角、白描边、RGB→YUV）与录制帧率无关，
     * 只跟"摄像头来了新帧"和"框的位置/大小"有关。放在这里按摄像头帧率算一次，录制帧
     * 只需要按行整块拷贝——1080p 录制里这一步从每帧十几毫秒降到零点几毫秒。
     *
     * 公开是为了让 `.cpp` 里的构建/拷贝助手能直接用它，外部没有别的地方会碰它。
     */
    struct PipCache {
        int x{0};
        int y{0};
        int width{0};
        int height{0};
        int channels{0}; /**< 0 表示 4:2:0 平面，否则是打包格式的每像素字节数。 */
        media::HydrocapPixelFormat format{media::HydrocapPixelFormat::Bgra};
        bool mirror{false};
        std::uint64_t serial{0}; /**< 对应哪一帧摄像头画面。 */
        std::vector<std::uint8_t> packed;   /**< BGRA/RGBA/RGB24 整块。 */
        std::vector<std::uint8_t> luma;     /**< Y 平面。 */
        std::vector<std::uint8_t> chromaUv; /**< 交织的 U/V，尺寸 cw*ch*2。 */
        std::vector<int> left;              /**< 每行圆角内起点（含）。 */
        std::vector<int> right;             /**< 每行圆角内终点（不含）。 */
        std::vector<std::int32_t> sampleIndex; /**< 每像素对应的摄像头像素下标（sy*w+sx）。 */
        std::vector<std::uint8_t> alpha;       /**< 每像素的白描边强度，0..255 定点。 */
        std::vector<int> borderLeftEnd;        /**< 每行左侧纯描边段的终点。 */
        std::vector<int> borderRightStart;     /**< 每行右侧纯描边段的起点。 */
        std::shared_ptr<const media::HydrocapFrameBuffer> scaledBuffer; /**< swscale 缩放结果。 */
        std::size_t scaledPlaneCount{0};                                   /**< 缩放结果的平面数。 */
        std::array<std::ptrdiff_t, media::g_maxVideoPlanes> scaledOffset{}; /**< 各平面相对缓冲起点。 */
        std::array<std::ptrdiff_t, media::g_maxVideoPlanes> scaledStride{}; /**< 各平面行跨度。 */
        int imageWidth{0};                     /**< 版式对应的摄像头画面宽度。 */
        int imageHeight{0};                    /**< 版式对应的摄像头画面高度。 */
        bool valid{false};

        /** @brief 版式是否算过（圆角行范围已有内容）。 */
        [[nodiscard]] bool hasLayout() const noexcept { return !left.empty(); }
    };

    std::string_view name() const noexcept override;
    HydrocapStatus process(const media::HydrocapVideoFrame& in,
                         port::IHydrocapVideoFrameSink& out) override;
    HydrocapStatus processVisible(const media::HydrocapVideoFrame& in,
                                  port::IHydrocapVideoFrameSink& out, const QRegion& opaqueAbove);
    media::HydrocapVideoFormat outputFormat(const media::HydrocapVideoFormat& in) const override;

signals:
    /** @brief 摄像头运行期出错，参数是给用户看的短句。 */
    void errorOccurred(const QString& message);
    void cameraFrameReady(const QImage& image);

private:
    QMetaObject::Connection m_sharedFrame;
    QMetaObject::Connection m_sharedError;
    QPointer<HydrocapCameraOverlay> m_captureSource;
    QThread* m_thread{nullptr};
    HydrocapCameraDevice* m_device{nullptr};
    std::atomic<bool> m_running{false};
    std::atomic<double> m_captureRate{0};
    QString m_requestedCaptureFormat;

    mutable std::mutex m_mutex;
    QImage m_latest;        /**< 最近一帧摄像头画面，保留原始方向和像素格式。 */
    mutable QImage m_mirroredImage;
    mutable qint64 m_mirroredKey{0};
    HydrocapCameraOptions m_options{};
    QString m_lastError;
    std::uint64_t m_serial{0}; /**< 摄像头每来一帧 +1，用来判断缓存是否还新鲜。 */
    PipCache m_cache;
    std::unique_ptr<codec::HydrocapLibavScaler> m_scaler; /**< 把画中画缩放到目标格式，swscale 实现。 */
    media::HydrocapVideoFormat m_scalerFormat;            /**< 当前缩放器的目标尺寸与格式。 */
    std::shared_ptr<media::HydrocapFrameBuffer> m_imageBuffer; /**< 包装 QImage 内存，跨帧复用。 */
    std::size_t m_imageBytes{0};                             /**< 上面那块缓冲的容量。 */

    /**
     * @brief 帧体搬运用的复用缓冲。
     *
     * 每帧新建一个 4K 帧（8~24 MB）最大的开销不是拷贝本身，而是刚分配的内存第一次被写到
     * 时按页触发缺页中断；60 fps 下这条路径要分配 60 次，白扔掉的 CPU 比拷贝多得多。
     * 这里保留几块用完的缓冲反复用，取的时候只认引用计数为 1 的（还有别人拿着就说明
     * 下游或截图快照正在读它，不能覆盖）。
     */
    std::vector<std::shared_ptr<media::HydrocapFrameBuffer>> m_scratch;
};

std::shared_ptr<port::IHydrocapVideoProcessor> makeCameraComposition(
    std::shared_ptr<HydrocapCameraOverlay> camera, std::shared_ptr<const QRegion> opaqueAbove);

} // namespace hydrocap::gui
