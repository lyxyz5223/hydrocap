#pragma once

/**
 * @file hydrocapscreengrabber.h
 * @brief 抓屏后端抽象（内部接口，不对外发布）。
 *
 * 为什么要把"抓一帧像素"单独抽出来：
 *   * 采集源（HydrocapDesktopVideoSource）只负责节奏、时间戳与停止语义，这些逻辑可以
 *     用假后端在无屏幕、无 GPU 的环境里测；
 *   * 换后端（GDI → DXGI → WGC）不需要改采集源、不需要改会话层，也不影响任何公共头；
 *   * 公共头里因此可以完全不出现 windows.h / ID3D11Texture2D 这类平台类型。
 *
 * 线程契约：prepare()/grab()/release() 只在采集线程上串行调用，实现无需自带锁。
 */

#include "capture/hydrocapclickhighlight.h"
#include "hydrocap/config/hydrocaprecordingconfig.h"
#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocapframebuffer.h"
#include "hydrocap/media/hydrocapvideoformat.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#ifdef _WIN32
struct ID3D11Device;
struct ID3D11ShaderResourceView;
#endif

namespace hydrocap::capture {

/**
 * @brief 抓屏区域：虚拟桌面坐标下的一块矩形。
 * @note 虚拟桌面坐标以主屏左上角为原点，主屏左侧的副屏因此是负坐标（与 Win32 一致）。
 */
struct HydrocapGrabRegion {
    std::int32_t x{0};          /**< 左上角 X，可为负。 */
    std::int32_t y{0};          /**< 左上角 Y，可为负。 */
    std::int32_t width{0};      /**< 宽（像素），必须大于 0。 */
    std::int32_t height{0};     /**< 高（像素），必须大于 0。 */
    bool drawCursor{true};      /**< 是否把鼠标指针合成进画面。 */

    /**
     * @brief 点击高亮样式。
     * @note 挂在区域上而不是单开一个参数：端口的 `grab()` 只有区域与输出两个参数，
     *       再多一个就要改接口签名与全部实现；而"画在哪儿、画成什么样"本来就是一帧的属性。
     *       `valid()` 不看它——高亮开着与区域能不能用是两件事。
     */
    HydrocapClickHighlightStyle clickHighlight{};

    /** @brief 额外点击高亮样式（多实例点击高亮），逐个叠加，不合并热点表。 */
    std::vector<HydrocapClickHighlightStyle> extraClickHighlights;
    std::vector<config::HydrocapCursorConfig> cursorEffects;

    /**
     * @brief 点击热点表，可为空。
     * @note 只有后端支持时才用得上（见 `HydrocapScreenGrabber::drawsClickHighlight()`）。
     *       生命周期由调用方保证覆盖 `grab()`。
     */
    const HydrocapClickHotspot* clickHotspot{nullptr};

    /**
     * @brief 输出目标宽；0 表示与区域宽相同（不缩放）。
     * @note 给**支持在抓取阶段缩放**的后端用（目前是 DDA 的 GPU 缩放路径）。
     *       不支持的实现必须忽略它并原样输出区域尺寸——采集源会把两者是否相等
     *       当作"要不要在编码侧再缩一次"的依据，所以忽略是安全的，报错反而不对。
     */
    std::int32_t targetWidth{0};

    /** @brief 输出目标高；0 表示与区域高相同。见 targetWidth 的说明。 */
    std::int32_t targetHeight{0};

    /**
     * @brief 输出目标的像素格式；默认 BGRA（= 不要求后端做颜色转换）。
     *
     * 为什么值得把颜色转换放进抓取阶段：
     *   BGRA 一帧 1080p 是 8.3 MB，NV12 只有 3.1 MB。桌面的原始尺寸更大
     *   （3072x1728 的 BGRA 一帧 21 MB），60 fps 下光是 CPU 侧逐行拷贝就是
     *   1.3 GB/s，而真正的转换（BGRA → YUV 矩阵 + 2x2 色度抽取）在单线程 sws 上
     *   实测 12.8 ms/帧——两个成本叠加把 16.7 ms 的帧预算吃光了。
     *   GPU 后端本来就已经把整帧拿在显存里，用 ID3D11VideoProcessor 顺手做掉
     *   转换与缩放，CPU 只剩一次更小的读回。
     *
     * 不支持的后端必须**忽略**这个字段并原样返回 BGRA（见 `HydrocapGrabResult::pixelFormat`），
     * 采集源会按实际返回的格式装配帧，所以忽略是安全的。
     */
    media::HydrocapPixelFormat targetPixelFormat{media::HydrocapPixelFormat::Bgra};
    std::optional<config::HydrocapCanvasPlacement> captureCanvasPlacement;

    /**
     * @brief 判断区域是否可用。
     * @return true 表示宽高均为正。
     */
    [[nodiscard]] constexpr bool valid() const noexcept { return width > 0 && height > 0; }

    /**
     * @brief 取真正的输出尺寸。
     * @param[out] outWidth  输出宽。
     * @param[out] outHeight 输出高。
     * @note 目标为 0 时退回区域尺寸。做成函数是为了让"0 表示跟随区域"这条规则
     *       只有一个实现，不至于各处各写一遍三元表达式。
     */
    constexpr void resolvedOutputSize(std::int32_t& outWidth,
                                      std::int32_t& outHeight) const noexcept
    {
        outWidth = targetWidth > 0 ? targetWidth : width;
        outHeight = targetHeight > 0 ? targetHeight : height;
    }

    /**
     * @brief 是否至少有一路点击高亮处于启用状态。
     * @note 主高亮或任何额外高亮开启都要走"留有干净画面再叠画"的路径，
     *       否则额外高亮只会在动画期间被反复重绘，静止时丢失。
     */
    [[nodiscard]] bool hasClickHighlight() const noexcept
    {
        if (clickHighlight.enabled) {
            return true;
        }
        for (const HydrocapClickHighlightStyle& style : extraClickHighlights) {
            if (style.enabled) {
                return true;
            }
        }
        return false;
    }
};

/**
 * @brief 一帧抓屏结果：像素缓冲 + 行跨度 + 实际交付的格式。
 * @note 每次 grab 都产出新的 HydrocapFrameBuffer，因为帧发布后必须不可变；
 *       需要减少分配时在这里换成帧池，采集源与下游都不必改。
 *
 * 为什么把 `pixelFormat` 与 `stride2` 放在结果里而不是让调用方凭 region 猜：
 *   后端可以不支持 `region.targetPixelFormat` 而退回 BGRA（契约允许忽略），
 *   调得动不代表一定照办。读结果的人必须按**实际**返回的格式装配平面，
 *   否则 NV12 会被当成 BGRA 读，画面花掉而没有任何一处报错。
 */
struct HydrocapGrabResult {
    std::shared_ptr<media::HydrocapFrameBuffer> buffer; /**< 像素数据，自持有。 */
    std::ptrdiff_t stride{0};                         /**< 第一个平面的每行字节数。 */

    /** @brief 实际交付的像素格式；未显式填写时按 BGRA 解释（既有后端的行为）。 */
    media::HydrocapPixelFormat pixelFormat{media::HydrocapPixelFormat::Bgra};

    /**
     * @brief 第二平面的每行字节数；只有 2 平面格式（当前仅 NV12）用得上。
     * @note BGRA/RGBA 与 yuv420p 都是"单块缓冲 + 每平面一个 stride 规律"，
     *       而 NV12 的两块色度交织在同一行里，UV 平面的 stride 与 Y 相同，
     *       用 `media::HydrocapVideoFormat` 的固定规律推不出来（yuv420p 的色度是
     *       W/2，NV12 是 W）。所以这里显式给一个字段，而不是在调用方写特例。
     */
    std::ptrdiff_t stride2{0};
    bool captureCanvasPlaced{false};
#ifdef _WIN32
    // Optional output for an explicitly attached GPU preview consumer.
    std::shared_ptr<ID3D11ShaderResourceView> previewView;
#endif
};

/**
 * @brief 抓屏后端。
 */
class HydrocapScreenGrabber {
public:
    virtual ~HydrocapScreenGrabber() = default;
#ifdef _WIN32
    virtual bool setPreviewDevice(ID3D11Device*) { return false; }
#endif

    HydrocapScreenGrabber(const HydrocapScreenGrabber&) = delete;
    HydrocapScreenGrabber& operator=(const HydrocapScreenGrabber&) = delete;

    /**
     * @brief 后端标识，用于日志与 sourceId 回填。
     * @return 例如 "gdi"、"ddi"、"wgc"。
     */
    [[nodiscard]] virtual std::string_view backendId() const noexcept = 0;

    /**
     * @brief 是否为 GPU 抓屏路径。
     * @return true 表示 DDA / WGC 之类；GDI 为 false。
     */
    [[nodiscard]] virtual bool accelerated() const noexcept { return false; }

    /**
     * @brief 后端是否会把点击高亮画进帧里。
     * @return 默认 false；需要后端的 `grab()` 自己描圈时才覆盖成 true。
     * @note 采集源据此决定要不要给区域挂热点表，以及有没有点击钩子可用。
     */
    [[nodiscard]] virtual bool drawsClickHighlight() const noexcept { return false; }

    /**
     * @brief 后端能否在抓取阶段直接交付指定像素格式。
     * @param[in] format 想让它直接给出的格式。
     * @return true 表示可以照办；默认 false（= 只会给 BGRA）。
     *
     * @note 为什么需要这个查询：像素格式必须在**打开编码器之前**定下来，而那时
     *       还没有任何一帧可抓（见 `port::IHydrocapVideoSource::prepare()` 的说明）。
     *       靠"先抓一帧看看返回什么"来定格式是行不通的——编码器已经按旧格式开了。
     *       所以能力要能事前问出来，采集源据此填 `HydrocapGrabRegion::targetPixelFormat`。
     *
     * @note 这只是"能力"，不是"承诺"：真正交付什么仍以
     *       `HydrocapGrabResult::pixelFormat` 为准（例如光圈开着时本后端会退回 BGRA，
     *       因为点击圆圈是按 BGRA 逐像素混合画上去的）。
     */
    [[nodiscard]] virtual bool supportsPixelFormat(media::HydrocapPixelFormat format) const noexcept
    {
        static_cast<void>(format);
        return false;
    }

    /**
     * @brief 准备抓屏资源（设备、位图、GPU 上下文）。
     * @param[in] region 目标区域，尺寸变化时需要重建内部资源。
     * @return 成功返回 Ok；区域非法返回 InvalidArgument；设备不可用返回
     *         DeviceUnavailable / PermissionDenied。
     * @post 成功后可以连续调用 grab()。
     */
    virtual HydrocapStatus prepare(const HydrocapGrabRegion& region) = 0;

    /**
     * @brief 抓一帧。
     * @param[in]  region 目标区域，必须与最近一次 prepare() 一致。
     * @param[out] result 成功时写入像素数据、行跨度与实际格式。
     * @return 成功返回 Ok；失败返回具体错误码（下游会据此停止录制并上报）。
     * @note 实现必须返回**紧凑排列**的像素：BGRA 时 `buffer->size() == w * 4 * h`
     *       （w/h 取 `region.resolvedOutputSize()`），且行内不留尾部填充。
     *       允许忽略 `region.targetWidth/targetHeight/targetPixelFormat`，此时
     *       输出尺寸等于区域尺寸、格式为 BGRA——**但必须如实填 `result` 的
     *       `pixelFormat`/`stride`/`stride2`**，采集源按它装配帧。
     */
    virtual HydrocapStatus grab(const HydrocapGrabRegion& region, HydrocapGrabResult& result) = 0;

    /**
     * @brief 释放内部资源，可重复调用。
     * @note 停止采集后调用，确保设备句柄不会悬着。
     */
    virtual void release() noexcept = 0;

protected:
    HydrocapScreenGrabber() = default;
};

} // namespace hydrocap::capture
