#pragma once

/**
 * @file wpsreclibavscaler.h
 * @brief 视频帧缩放处理器（libswscale）。
 *
 * 为什么需要它：GDI 抓屏只能拿都到显示器原生像素，`WpsRecVideoTrackConfig::format` 里的
 * 宽高一贯被采集层忽略（采集层只认区域或显示器矩形）。需求 FR-B2-3 要求"分辨率可配置"，
 * 所以缩放必须由采集之后、编码之前这一步完成 —— 编码器打开时按目标尺寸配置，
 * 喂进去的帧也必须是目标尺寸（`WpsRecLibavVideoEncoder` 会核对帧格式，不一致直接拒）。
 *
 * 位置：会话层把 `source → [processor] → encoder` 串起来，处理器只是中间一环，
 * 因此它不认识编码器，也不决定"要不要缩放"——那是会话层按配置与真实格式判的。
 */

#include "wpsrec/core/wpsrecstatus.h"
#include "wpsrec/media/wpsrecvideoformat.h"
#include "wpsrec/port/iwpsrecmediaprocessor.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <string_view>

struct SwsContext;

namespace wpsrec::codec {

/**
 * @brief 把 BGRA/RGBA 的帧缩放到目标宽高（可同时改像素格式）。
 * @note 线程契约：只在采集线程上串行调用（与会话层的流水线锁同一路），实现无需自带锁。
 * @note 目标像素格式省略时保持输入格式（只做几何变换）。会话层会显式传
 *       `Yuv420p`：编码器统一以 4:2:0 打开，缩放直接输出它就能一次完成
 *       "缩放 + RGB→YUV"，不必先生成一份 BGRA 中间帧再由编码器转一遍。
 *       实测（1920x1080 → 1280x720）单线程：BGRA 目标 21.5 ms，YUV420P 目标约 5 ms。
 */
class WpsRecLibavScaler final : public port::IWpsRecVideoProcessor {
public:
    /**
     * @brief 构造。
     * @param[in] targetWidth       目标宽（必须为正偶数）。
     * @param[in] targetHeight      目标高（必须为正偶数）。
     * @param[in] targetPixelFormat 目标像素格式；省略表示跟随输入格式。
     * @note 构造不分配 sws 上下文：第一次 process() 才按真实输入格式建，
     *       这样同一对象在参数没到时也能先造出来。
     */
    WpsRecLibavScaler(std::int32_t targetWidth, std::int32_t targetHeight,
                      std::optional<media::WpsRecPixelFormat> targetPixelFormat = std::nullopt);

    ~WpsRecLibavScaler() override;

    WpsRecLibavScaler(const WpsRecLibavScaler&) = delete;
    WpsRecLibavScaler& operator=(const WpsRecLibavScaler&) = delete;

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
    WpsRecStatus process(const media::WpsRecVideoFrame& in,
                         port::IWpsRecVideoFrameSink& out) override;

    /**
     * @brief 预判输出格式。
     * @param[in] in 输入格式。
     * @return 宽高换成目标值、像素格式换成目标格式（未指定时与输入相同）的格式。
     */
    [[nodiscard]] media::WpsRecVideoFormat outputFormat(
        const media::WpsRecVideoFormat& in) const override;

    /**
     * @brief 目标宽高。
     * @return 宽、高。
     */
    [[nodiscard]] std::int32_t targetWidth() const noexcept { return m_targetWidth; }
    [[nodiscard]] std::int32_t targetHeight() const noexcept { return m_targetHeight; }

private:
    std::int32_t m_targetWidth{0};   /**< 目标宽。 */
    std::int32_t m_targetHeight{0};  /**< 目标高。 */
    /** 目标像素格式；空表示跟随输入。 */
    std::optional<media::WpsRecPixelFormat> m_targetPixelFormat{};
    SwsContext* m_sws{nullptr};      /**< sws 上下文，按第一次输入格式建。 */
};

} // namespace wpsrec::codec
