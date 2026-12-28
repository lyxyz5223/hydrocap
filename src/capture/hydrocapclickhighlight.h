#pragma once

/**
 * @file hydrocapclickhighlight.h
 * @brief 点击高亮：把"某个坐标刚被点了一下"画成一个随时间衰减的圆圈。
 *
 * 为什么这一层不碰 Win32：鼠标钩子是"哪里、什么时候被点"的采集，与"怎么把圆圈画到
 * BGRA 像素上"是两件完全独立的事。拆开之后，衰减曲线、越界裁剪、偶数取偶这些容易写错
 * 又必须逐像素正确的地方可以用纯内存单测（不需要屏幕、不需要钩子、不需要交互），
 * 采集线程上只剩下"读一份热点快照 → 叠到帧上"。
 *
 * 线程约定：`HydrocapClickHotspot` 由钩子线程写（`noteClick` / `prune`），
 * 采集线程读（`HydrocapClickHighlightRenderer::draw`）。拍快照与写热点都在同一把锁里完成，
 * 绘制本身在锁外——4K 帧上画一笔要上百微秒，不该挡住钩子回调。
 */

#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocapframebuffer.h"

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <vector>

namespace hydrocap::capture {

/**
 * @brief 抓屏区域：虚拟桌面坐标下的一块矩形。
 * @note 与 `hydrocapscreengrabber.h` 里的同名结构**必须是同一个类型**，否则两个头一起用会
 *       "重定义"。这里单独声明而不包含那个头，是为了让 `hydrocapscreengrabber.h` 能反过来
 *       包含本头（热点样式挂在抓屏区域上）。
 */
struct HydrocapGrabRegion;

/**
 * @brief 一次点击的落点。
 */
struct HydrocapClickMark {
    std::int32_t x{0};        /**< 光标位置 X（虚拟桌面坐标，可为负）。 */
    std::int32_t y{0};        /**< 光标位置 Y。 */
    std::int64_t timeMs{0};   /**< 落在同一个单调时间轴上的毫秒时刻。 */
    std::uint8_t button{1};
};

/**
 * @brief 点击热点样式。
 * @note 主色描边与同心的柔边衬底一起提供明暗对比。
 */
struct HydrocapClickHighlightStyle {
    bool enabled{false};        /**< 是否画。关掉时渲染器直接返回，不做任何像素操作。 */
    std::uint32_t radiusPx{36}; /**< 展开后的外圈半径（像素）。 */
    std::uint32_t durationMs{500}; /**< 从按下到完全消失的时间。 */
    std::uint8_t red{255};      /**< 主色（环本身）。 */
    std::uint8_t green{255};    /**< 主色。 */
    std::uint8_t blue{255};     /**< 主色。 */
    std::uint8_t shadowRed{0};  /**< 同心柔边衬底的颜色。 */
    std::uint8_t shadowGreen{0}; /**< 阴影色。 */
    std::uint8_t shadowBlue{0};  /**< 阴影色。 */
    std::uint32_t ringWidthPx{0}; /**< 环宽（像素）；0 表示自动。 */
    std::uint8_t buttonMask{7};
    std::uint32_t rightColor{0xffffffff};
    std::uint32_t middleColor{0xffffffff};
    std::int32_t offsetX{0};
    std::int32_t offsetY{0};

    [[nodiscard]] std::uint32_t colorFor(std::uint8_t button) const noexcept
    {
        const auto custom = button == 2 ? rightColor : button == 4 ? middleColor : 0xffffffffu;
        return custom == 0xffffffffu ? (std::uint32_t(red) << 16) | (std::uint32_t(green) << 8) | blue
                                     : custom;
    }

    /**
     * @brief 判断样式是否可用。
     * @return true 表示半径与时长都是正数。
     */
    [[nodiscard]] constexpr bool valid() const noexcept
    {
        return radiusPx > 0 && durationMs > 0;
    }
};

/**
 * @brief 点击热点表：最近一小段时间内的点击，按时间先后排列。
 * @note 容量固定为 8：一秒内连点十几次时，屏幕上也只剩最后几个还看得见，留着更早的只是白占内存。
 */
class HydrocapClickHotspot {
public:
    /** @brief 最多同时记住几次点击。 */
    static constexpr std::size_t kCapacity = 8;

    /**
     * @brief 记一次点击，超过容量时丢最旧的那次。
     * @param[in] mark 落点与时刻。
     */
    void noteClick(const HydrocapClickMark& mark)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (m_marks.size() >= kCapacity) {
            m_marks.erase(m_marks.begin());
        }
        m_marks.push_back(mark);
    }

    /**
     * @brief 丢掉某个时刻之前的所有点击。
     * @param[in] timeMs 早于它的都丢掉。
     * @note 由钩子线程顺带调用，保证这张表不会无限留着已经画不出来的旧记录。
     */
    void prune(std::int64_t timeMs)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_marks.erase(std::remove_if(m_marks.begin(), m_marks.end(),
                                     [timeMs](const HydrocapClickMark& mark) {
                                         return mark.timeMs < timeMs;
                                     }),
                      m_marks.end());
    }

    /**
     * @brief 取当前所有点击的副本。
     * @return 副本；读完之后原表怎么变都不影响它。
     */
    [[nodiscard]] std::vector<HydrocapClickMark> snapshot() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_marks;
    }

    [[nodiscard]] std::vector<HydrocapClickMark> snapshotSince(std::int64_t timeMs) const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        const auto first = std::lower_bound(m_marks.begin(), m_marks.end(), timeMs,
            [](const HydrocapClickMark& mark, std::int64_t time) { return mark.timeMs < time; });
        return {first, m_marks.end()};
    }

    /** @brief 清空（停止采集时调一次，免得下次开录先看见上次的残影）。 */
    void clear()
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_marks.clear();
    }

    /**
     * @brief 当前记着几次点击。
     * @return 条数。
     */
    [[nodiscard]] std::size_t size() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_marks.size();
    }

private:
    mutable std::mutex m_mutex;       /**< 保护 m_marks。 */
    std::vector<HydrocapClickMark> m_marks; /**< 点击记录，按时间先后。 */
};

/**
 * @brief 把点击热点画到一帧 BGRA 上。
 */
class HydrocapClickHighlightRenderer {
public:
    struct Coverage {
        double ring{0};
        double halo{0};
    };

    static constexpr double edgePadding = 5.0;

    [[nodiscard]] static Coverage sample(double distanceSquared, double radius,
                                         double thickness) noexcept;

    [[nodiscard]] static constexpr double thicknessAt(double radius, std::uint32_t widthPx,
                                                       double scale = 1.0) noexcept
    {
        const double width = widthPx == 0 ? std::min(radius * 0.085, 3.0 * scale) : widthPx * scale;
        return std::clamp(width, 0.75, std::max(0.75, radius - 1.0));
    }
    /**
     * @brief 描点：某一时刻某个点击的圈还剩多透明。
     * @param[in] ageMs      距按下过了多少毫秒。
     * @param[in] durationMs 完整衰减时长。
     * @return 0~1 的不透明度；已经过期或参数非法时返回 0。
     * @note 点击时立即出现，短暂停留后平滑淡出。
     */
    [[nodiscard]] static constexpr double alphaAt(std::int64_t ageMs,
                                                  std::uint32_t durationMs) noexcept
    {
        if (durationMs == 0 || ageMs < 0 || ageMs >= static_cast<std::int64_t>(durationMs)) {
            return 0.0;
        }
        const double fade = std::clamp((static_cast<double>(ageMs) / durationMs - 0.14)
                                       / 0.86, 0.0, 1.0);
        return 1.0 - fade * fade * (3.0 - 2.0 * fade);
    }

    /**
     * @brief 描点：某一时刻某个点击的圈有多大。
     * @param[in] ageMs      距按下过了多少毫秒。
     * @param[in] durationMs 完整衰减时长。
     * @param[in] radiusPx   外圈半径。
     * @return 当前半径（像素），至少 1；过期时返回 0。
     * @note 点击后迅速向外展开，逐渐减速。
     */
    [[nodiscard]] static constexpr double radiusAt(std::int64_t ageMs,
                                                         std::uint32_t durationMs,
                                                         std::uint32_t radiusPx) noexcept
    {
        const double alpha = alphaAt(ageMs, durationMs);
        if (alpha <= 0.0) {
            return 0;
        }
        const double remaining = 1.0 - static_cast<double>(ageMs) / durationMs;
        return std::max(1.0, radiusPx * (1.0 - 0.35 * remaining * remaining * remaining));
    }

    /**
     * @brief 把热点叠到一帧上。
     * @param[in]     style  样式；`enabled` 为 false 时立即返回成功。
     * @param[in]     marks  热点快照。
     * @param[in]     nowMs  当前时刻（与 `HydrocapClickMark::timeMs` 同一时间轴）。
     * @param[in]     region 本帧对应的虚拟桌面区域。
     * @param[in,out] buffer 帧像素；BGRA，紧凑排列（`stride == width * 4`）。
     * @param[in]     stride 每行字节数。
     * @param[in]     width  帧宽。
     * @param[in]     height 帧高。
     * @return 成功返回 Ok；参数自相矛盾时返回 InvalidArgument。
     * @note 越界的点击直接跳过（录的是区域，点在区域外本来就不该出现在画面里）。
     *       环带按每个像素覆盖率混合。
     * @note `width/height` 与 `region` 的宽高**不一样**时，圆心与半径按比例换算：抓屏
     *       后端可以在 GPU 上顺手缩到目标尺寸（省掉编码侧一次全画面颜色转换），那时
     *       帧内存的是缩放后的像素，而标记点仍是虚拟桌面坐标。
     */
    [[nodiscard]] static HydrocapStatus draw(const HydrocapClickHighlightStyle& style,
                                           const std::vector<HydrocapClickMark>& marks,
                                           std::int64_t nowMs, const HydrocapGrabRegion& region,
                                           std::uint8_t* buffer, std::ptrdiff_t stride,
                                           std::int32_t width, std::int32_t height);

    /**
     * @brief 把单个圆画进一块 BGRA 内存。
     * @param[out] buffer   帧首地址。
     * @param[in]  stride   每行字节数。
     * @param[in]  width    帧宽。
     * @param[in]  height   帧高。
     * @param[in]  centerX  圆心列（可为负，会被裁掉）。
     * @param[in]  centerY  圆心行（可为负，会被裁掉）。
     * @param[in]  radius   外圈半径，必须为正。
     * @param[in]  ringRed  主色。
     * @param[in]  ringGreen 主色。
     * @param[in]  ringBlue 主色。
     * @param[in]  shadowRed 阴影色。
     * @param[in]  shadowGreen 阴影色。
     * @param[in]  shadowBlue 阴影色。
     * @param[in]  alpha    不透明度 0~1。
     * @return 实际画到几个像素；0 表示整个圆都在画面外。
     * @note 阴影画在环之前：环要压住阴影，否则影子会从环的缺口里透出来。
     */
    static std::int64_t drawRing(std::uint8_t* buffer, std::ptrdiff_t stride,
                                 std::int32_t width, std::int32_t height, std::int32_t centerX,
                                 std::int32_t centerY, double radius, double thickness,
                                 std::uint8_t ringRed,
                                 std::uint8_t ringGreen, std::uint8_t ringBlue,
                                 std::uint8_t shadowRed, std::uint8_t shadowGreen,
                                 std::uint8_t shadowBlue, double alpha) noexcept;

    /**
     * @brief 把光圈画进 NV12 帧（WGC 直出 NV12 时用）。
     *
     * 为什么需要单独一份：录制帧是 NV12 时，抓屏后端已经把 BGRA 在 GPU 上转成了 NV12，
     * 若为了画圈再转回 BGRA，一帧要多搬 23.6 MB（4K）——实测那正是 GUI 录制 12% CPU 的主因。
     * 这里直接在 Y 平面按覆盖率混合亮度、在 UV 平面写色度，只碰圆环包围盒内的那点像素。
     *
     * @param[in]     style        样式；`enabled` 为 false 时立刻返回成功。
     * @param[in]     marks        热点快照。
     * @param[in]     nowMs        当前时刻（与 `HydrocapClickMark::timeMs` 同一时间轴）。
     * @param[in]     region       这一帧对应的抓取区域。
     * @param[in,out] luma         Y 平面起始地址。
     * @param[in]     lumaStride   Y 平面每行字节数。
     * @param[in,out] chroma       UV 平面起始地址（交织）。
     * @param[in]     chromaStride UV 平面每行字节数。
     * @param[in]     width        帧宽（像素，偶数）。
     * @param[in]     height       帧高（像素，偶数）。
     * @return 成功返回 Ok；参数矛盾时返回 InvalidArgument。
     * @note 色度取 2×2 单元内的平均覆盖率。
     */
    [[nodiscard]] static HydrocapStatus drawOnNv12(const HydrocapClickHighlightStyle& style,
                                                 const std::vector<HydrocapClickMark>& marks,
                                                 std::int64_t nowMs, const HydrocapGrabRegion& region,
                                                 std::uint8_t* luma, std::ptrdiff_t lumaStride,
                                                 std::uint8_t* chroma, std::ptrdiff_t chromaStride,
                                                 std::int32_t width, std::int32_t height);
};

} // namespace hydrocap::capture
