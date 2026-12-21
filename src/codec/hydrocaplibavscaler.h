#pragma once

/**
 * @file hydrocaplibavscaler.h
 * @brief 视频帧缩放处理器（libswscale）。
 *
 * 为什么需要它：GDI 抓屏只能拿都到显示器原生像素，`HydrocapVideoTrackConfig::format` 里的
 * 宽高一贯被采集层忽略（采集层只认区域或显示器矩形）。需求 FR-B2-3 要求"分辨率可配置"，
 * 所以缩放必须由采集之后、编码之前这一步完成 —— 编码器打开时按目标尺寸配置，
 * 喂进去的帧也必须是目标尺寸（`HydrocapLibavVideoEncoder` 会核对帧格式，不一致直接拒）。
 *
 * 位置：会话层把 `source → [processor] → encoder` 串起来，处理器只是中间一环，
 * 因此它不认识编码器，也不决定"要不要缩放"——那是会话层按配置与真实格式判的。
 */

#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocapframebuffer.h"
#include "hydrocap/media/hydrocapvideoformat.h"
#include "hydrocap/port/ihydrocapmediaprocessor.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

struct SwsContext;

namespace hydrocap::codec {

/**
 * @brief 把 BGRA/RGBA 的帧缩放到目标宽高（可同时改像素格式）。
 * @note 线程契约：只在采集线程上串行调用（与会话层的流水线锁同一路），实现无需自带锁。
 * @note 目标像素格式省略时保持输入格式（只做几何变换）。会话层会显式传
 *       `Yuv420p`：编码器统一以 4:2:0 打开，缩放直接输出它就能一次完成
 *       "缩放 + RGB→YUV"，不必先生成一份 BGRA 中间帧再由编码器转一遍。
 *       实测（1920x1080 → 1280x720）单线程：BGRA 目标 21.5 ms，YUV420P 目标约 5 ms。
 */
class HydrocapLibavScaler final : public port::IHydrocapVideoProcessor {
public:
    /**
     * @brief 构造。
     * @param[in] targetWidth       目标宽（必须为正偶数）。
     * @param[in] targetHeight      目标高（必须为正偶数）。
     * @param[in] targetPixelFormat 目标像素格式；省略表示跟随输入格式。
     * @note 构造不分配 sws 上下文：第一次 process() 才按真实输入格式建，
     *       这样同一对象在参数没到时也能先造出来。
     */
    HydrocapLibavScaler(std::int32_t targetWidth, std::int32_t targetHeight,
                      std::optional<media::HydrocapPixelFormat> targetPixelFormat = std::nullopt);

    ~HydrocapLibavScaler() override;

    HydrocapLibavScaler(const HydrocapLibavScaler&) = delete;
    HydrocapLibavScaler& operator=(const HydrocapLibavScaler&) = delete;

    /**
     * @brief 处理器名。
     * @return "scale"。
     */
    [[nodiscard]] std::string_view name() const noexcept override { return "scale"; }

    /**
     * @brief 缩一帧。
     * @param[in]  in  输入帧。
     * @param[out] out 输出出口，收到的是**新分配**的帧（原帧内存不可改）。
     * @return 成功返回 Ok；输入格式不可缩放返回 NotSupported；分配失败返回 Internal。
     */
    HydrocapStatus process(const media::HydrocapVideoFrame& in,
                         port::IHydrocapVideoFrameSink& out) override;

    /**
     * @brief 预判输出格式。
     * @param[in] in 输入格式。
     * @return 宽高换成目标值、像素格式换成目标格式（未指定时与输入相同）的格式。
     */
    [[nodiscard]] media::HydrocapVideoFormat outputFormat(
        const media::HydrocapVideoFormat& in) const override;

    /**
     * @brief 目标宽高。
     * @return 宽、高。
     */
    [[nodiscard]] std::int32_t targetWidth() const noexcept { return m_targetWidth; }
    [[nodiscard]] std::int32_t targetHeight() const noexcept { return m_targetHeight; }

    /**
     * @brief 开关"同一块源缓冲就复用上次结果"的捷径。
     *
     * 默认开着，给采集层补帧用：会话层 `padVideoCadence` 会把**同一块** buffer 换个
     * pts 再送一遍，重算一遍是白费。但这条捷径的前提是"缓冲指针相同 ⇒ 内容相同"，
     * 对**反复复用同一块缓冲、每次往里灌新画面**的调用方就不成立——画中画就是这样
     * （`HydrocapCameraOverlay` 为了省分配，长期复用同一个 `m_imageBuffer`），
     * 一旦复用就会一直拿到第一帧的缩放结果，画面上表现为"摄像头画面冻住"。
     * 这类调用方必须关掉它。
     *
     * @param[in] enabled 是否启用复用。
     */
    void setSourceReuseEnabled(bool enabled) noexcept { m_sourceReuse = enabled; }

    /** @brief 是否启用"同一块源缓冲复用上次结果"。 */
    [[nodiscard]] bool sourceReuseEnabled() const noexcept { return m_sourceReuse; }

private:
    // process 串行调用，随对象销毁时一次汇总；多路缩放不共用计数器。
    struct HydrocapScaleProfile {
        std::int64_t allocNs{0};
        std::int64_t swsNs{0};
        std::int64_t scaleCalls{0};
        std::int64_t slowRebuilds{0};
        std::int64_t contextNs{0};
        std::int64_t reused{0};
        std::int32_t sourceWidth{0};
        std::int32_t sourceHeight{0};
    };
    HydrocapScaleProfile m_profile;

    std::int32_t m_targetWidth{0};   /**< 目标宽。 */
    std::int32_t m_targetHeight{0};  /**< 目标高。 */
    /** 目标像素格式；空表示跟随输入。 */
    std::optional<media::HydrocapPixelFormat> m_targetPixelFormat{};
    SwsContext* m_sws{nullptr};      /**< sws 上下文，按第一次输入格式建。 */

    /**
     * @brief 上一帧输入的"身份"，用于识别"这一帧的内容与上一帧完全相同"。
     *
     * 判据是**来源缓冲的指针同一**，而不是比较像素：采集层补帧（会话层的
     * `padVideoCadence` 用当前帧的 buffer 换一个 pts 再送一遍）与抓屏后端
     * 复用同一块缓冲（WGC 的 `acquireBuffer` 池）都会踩到这种情况，而
     * 比较像素本身就要把 21 MB 读一遍（实测 2.87 ms）。
     *
     * 持有 `shared_ptr` 而不是裸指针是必须的：抓屏后端的复用条件是
     * `use_count() == 1`，这里多持一份之后池就无法把同一块内存再发出来，
     * 于是"同一个指针"就一定是"同一份没被改写的内容"。只存裸指针的话，
     * 池完全可能把同一地址写成新画面再交出来，那时就会把旧帧当新帧编一遍
     * ——画面卡在旧内容上，而且没有任何报错。
     */
    std::shared_ptr<const media::HydrocapFrameBuffer> m_lastSourceBuffer;
    std::array<const std::uint8_t*, media::g_maxVideoPlanes> m_lastSourcePlane{};
    std::array<std::ptrdiff_t, media::g_maxVideoPlanes> m_lastSourceStride{};
    std::size_t m_lastSourcePlaneCount{0};
    /** 是否允许"同一块源缓冲 ⇒ 复用上次结果"（见 setSourceReuseEnabled）。 */
    bool m_sourceReuse{true};
    media::HydrocapVideoFormat m_lastSourceFormat{};
    /** 上一帧的缩放结果；与 `m_lastSource*` 同一次命中即直接再交出去。 */
    std::shared_ptr<media::HydrocapFrameBuffer> m_lastOutput;
    /** 上一帧结果的平面视图（含偏移与 stride），复用时要原样带出去。 */
    std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> m_lastOutputPlanes{};
    std::size_t m_lastOutputPlaneCount{0};
};

} // namespace hydrocap::codec
