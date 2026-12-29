#pragma once

/**
 * @file hydrocapvideoframe.h
 * @brief 一帧视频：格式 + 时间戳 + 若干平面视图 + 底层内存的所有权。
 * @note 调用方只需要 format()/pts()/planes()，不需要知道数据来自 Qt 抓屏还是 D3D 纹理。
 *       平面视图是"值"，底层内存是"共享只读"，因此帧可以安全地在模块间传递和排队。
 */

#include "hydrocap/media/hydrocapframebuffer.h"
#include "hydrocap/media/hydrocaptimebase.h"
#include "hydrocap/media/hydrocapvideoformat.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>

namespace hydrocap::media {

/** @brief 单帧最多支持的平面数（yuv420p 为 3，留一个余量）。 */
inline constexpr std::size_t g_maxVideoPlanes = 4;

/**
 * @brief 一个平面的只读视图：首地址 + 行跨度。
 */
struct HydrocapPlaneView {
    const std::uint8_t* data{nullptr}; /**< 平面首地址。 */
    std::ptrdiff_t stride{0};          /**< 每行字节数，可大于有效宽度（对齐填充）。 */
};

/**
 * @brief 视频帧：不可变的只读快照。
 * @note 通过 shared_ptr<const HydrocapFrameBuffer> 自持有内存，因此下游可以安全地
 *       越过上游的生存期使用它（有测试专门钉住这一点）。
 */
class HydrocapVideoFrame final {
public:
    /**
     * @brief 构造一帧视频。
     * @param[in] format      帧格式。
     * @param[in] pts         显示时间戳，相对录制零点。
     * @param[in] buffer      底层内存，为空表示无效帧。
     * @param[in] planes      平面视图数组，未使用的槽位保持默认值。
     * @param[in] planeCount 实际平面数，必须等于 format.planeCount()。
     * @param[in] duration    本帧显示时长，未知时传 0，由下游按帧率推算。
     */
    HydrocapVideoFrame(HydrocapVideoFormat format,
                     HydrocapMediaTime pts,
                     std::shared_ptr<const HydrocapFrameBuffer> buffer,
                     std::array<HydrocapPlaneView, g_maxVideoPlanes> planes,
                     std::size_t planeCount,
                     HydrocapMediaTime duration = HydrocapMediaTime::zero(),
                     bool captureCanvasPlaced = false)
        : m_format(format)
        , m_pts(pts)
        , m_duration(duration)
        , m_buffer(std::move(buffer))
        , m_planes(planes)
        , m_planeCount(planeCount)
        , m_captureCanvasPlaced(captureCanvasPlaced)
    {
    }

    /**
     * @brief 取帧格式。
     * @return 构造时传入格式的常引用。
     */
    [[nodiscard]] const HydrocapVideoFormat& format() const noexcept { return m_format; }

    /**
     * @brief 取显示时间戳。
     * @return 相对录制零点的时间。
     */
    [[nodiscard]] HydrocapMediaTime pts() const noexcept { return m_pts; }

    /**
     * @brief 取显示时长。
     * @return 时长；构造时未指定则为 0。
     */
    [[nodiscard]] HydrocapMediaTime duration() const noexcept { return m_duration; }
    [[nodiscard]] bool captureCanvasPlaced() const noexcept { return m_captureCanvasPlaced; }

    /**
     * @brief 取有效平面视图。
     * @return 长度为 planeCount() 的只读视图，指向对象内部存储。
     */
    [[nodiscard]] std::span<const HydrocapPlaneView> planes() const noexcept
    {
        return {m_planes.data(), m_planeCount};
    }

    /**
     * @brief 取底层内存的所有权句柄。
     * @return 共享指针的常引用；可用于跨模块延长内存生命周期。
     */
    [[nodiscard]] const std::shared_ptr<const HydrocapFrameBuffer>& buffer() const noexcept
    {
        return m_buffer;
    }

    /**
     * @brief 结构性自检。
     * @return true 表示格式有效、内存非空、平面数与像素格式一致。
     * @note 不校验像素内容，只校验"能不能被下游安全读取"。
     */
    [[nodiscard]] bool valid() const noexcept
    {
        return m_format.valid() && m_buffer != nullptr && m_planeCount > 0
            && m_planeCount <= g_maxVideoPlanes && m_planeCount == m_format.planeCount();
    }

private:
    HydrocapVideoFormat m_format;
    HydrocapMediaTime m_pts{0};
    HydrocapMediaTime m_duration{0};
    std::shared_ptr<const HydrocapFrameBuffer> m_buffer;
    std::array<HydrocapPlaneView, g_maxVideoPlanes> m_planes{};
    std::size_t m_planeCount{0};
    bool m_captureCanvasPlaced{false};
};

/** @brief 视频帧的共享只读句柄，用于队列与跨线程传递。 */
using HydrocapVideoFramePtr = std::shared_ptr<const HydrocapVideoFrame>;

} // namespace hydrocap::media
