#pragma once

/**
 * @file wpsrecclickhighlight.h
 * @brief 点击高亮：把"某个坐标刚被点了一下"画成一个随时间衰减的圆圈。
 *
 * 为什么这一层不碰 Win32：鼠标钩子是"哪里、什么时候被点"的采集，与"怎么把圆圈画到
 * BGRA 像素上"是两件完全独立的事。拆开之后，衰减曲线、越界裁剪、偶数取偶这些容易写错
 * 又必须逐像素正确的地方可以用纯内存单测（不需要屏幕、不需要钩子、不需要交互），
 * 采集线程上只剩下"读一份热点快照 → 叠到帧上"。
 *
 * 线程约定：`WpsRecClickHotspot` 由钩子线程写（`noteClick` / `prune`），
 * 采集线程读（`WpsRecClickHighlightRenderer::draw`）。拍快照与写热点都在同一把锁里完成，
 * 绘制本身在锁外——4K 帧上画一笔要上百微秒，不该挡住钩子回调。
 */

#include "wpsrec/core/wpsrecstatus.h"
#include "wpsrec/media/wpsrecframebuffer.h"

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <vector>

namespace wpsrec::capture {

/**
 * @brief 抓屏区域：虚拟桌面坐标下的一块矩形。
 * @note 与 `wpsrecscreengrabber.h` 里的同名结构**必须是同一个类型**，否则两个头一起用会
 *       "重定义"。这里单独声明而不包含那个头，是为了让 `wpsrecscreengrabber.h` 能反过来
 *       包含本头（热点样式挂在抓屏区域上）。
 */
struct WpsRecGrabRegion;

/**
 * @brief 一次点击的落点。
 */
struct WpsRecClickMark {
    std::int32_t x{0};        /**< 光标位置 X（虚拟桌面坐标，可为负）。 */
    std::int32_t y{0};        /**< 光标位置 Y。 */
    std::int64_t timeMs{0};   /**< 落在同一个单调时间轴上的毫秒时刻。 */
};

/**
 * @brief 点击热点样式。
 */
struct WpsRecClickHighlightStyle {
    bool enabled{false};        /**< 是否画。关掉时渲染器直接返回，不做任何像素操作。 */
    std::uint32_t radiusPx{36}; /**< **外圈**半径（像素）；整体直径就是这个值。 */
    std::uint32_t durationMs{500}; /**< 从按下到完全消失的时间。 */
    std::uint8_t red{255};      /**< 圆圈颜色。 */
    std::uint8_t green{255};    /**< 圆圈颜色。 */
    std::uint8_t blue{255};     /**< 圆圈颜色。 */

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
class WpsRecClickHotspot {
public:
    /** @brief 最多同时记住几次点击。 */
    static constexpr std::size_t kCapacity = 8;

    /**
     * @brief 记一次点击，超过容量时丢最旧的那次。
     * @param[in] mark 落点与时刻。
     */
    void noteClick(const WpsRecClickMark& mark)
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
                                     [timeMs](const WpsRecClickMark& mark) {
                                         return mark.timeMs < timeMs;
                                     }),
                      m_marks.end());
    }

    /**
     * @brief 取当前所有点击的副本。
     * @return 副本；读完之后原表怎么变都不影响它。
     */
    [[nodiscard]] std::vector<WpsRecClickMark> snapshot() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_marks;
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
    std::vector<WpsRecClickMark> m_marks; /**< 点击记录，按时间先后。 */
};

/**
 * @brief 把点击热点画到一帧 BGRA 上。
 */
class WpsRecClickHighlightRenderer {
public:
    /**
     * @brief 描点：某一时刻某个点击的圈还剩多透明。
     * @param[in] ageMs      距按下过了多少毫秒。
     * @param[in] durationMs 完整衰减时长。
     * @return 0~1 的不透明度；已经过期或参数非法时返回 0。
     * @note 线性衰减，不透明 → 透明。做成静态的，是为了让它能被单独验证：
     *       "越老越淡"这条一旦写反，画面上出现的是"点下去没影、之后才冒出来"。
     */
    [[nodiscard]] static constexpr double alphaAt(std::int64_t ageMs,
                                                  std::uint32_t durationMs) noexcept
    {
        if (durationMs == 0 || ageMs < 0 || ageMs >= static_cast<std::int64_t>(durationMs)) {
            return 0.0;
        }
        return 1.0 - static_cast<double>(ageMs) / static_cast<double>(durationMs);
    }

    /**
     * @brief 描点：某一时刻某个点击的圈有多大。
     * @param[in] ageMs      距按下过了多少毫秒。
     * @param[in] durationMs 完整衰减时长。
     * @param[in] radiusPx   外圈半径。
     * @return 当前半径（像素），至少 1；过期时返回 0。
     * @note 边缩边淡。只淡不缩的话，两个挨着的点会变成一片糊影。
     */
    [[nodiscard]] static constexpr std::int32_t radiusAt(std::int64_t ageMs,
                                                         std::uint32_t durationMs,
                                                         std::uint32_t radiusPx) noexcept
    {
        const double alpha = alphaAt(ageMs, durationMs);
        if (alpha <= 0.0) {
            return 0;
        }
        const auto radius = static_cast<std::int32_t>(
            static_cast<double>(radiusPx) * (0.5 + 0.5 * alpha));
        return radius > 0 ? radius : 1;
    }

    /**
     * @brief 把热点叠到一帧上。
     * @param[in]     style  样式；`enabled` 为 false 时立即返回成功。
     * @param[in]     marks  热点快照。
     * @param[in]     nowMs  当前时刻（与 `WpsRecClickMark::timeMs` 同一时间轴）。
     * @param[in]     region 本帧对应的虚拟桌面区域。
     * @param[in,out] buffer 帧像素；BGRA，紧凑排列（`stride == width * 4`）。
     * @param[in]     stride 每行字节数。
     * @param[in]     width  帧宽。
     * @param[in]     height 帧高。
     * @return 成功返回 Ok；参数自相矛盾时返回 InvalidArgument。
     * @note 越界的点击直接跳过（录的是区域，点在区域外本来就不该出现在画面里）。
     *       圆圈按"每个像素到圆心的距离落在环带内"逐像素混合，不做抗锯齿：录屏内容里
     *       一个几十像素的圆，边缘那点锯齿看不出来，而逐像素判距离本身就是准的。
     */
    [[nodiscard]] static WpsRecStatus draw(const WpsRecClickHighlightStyle& style,
                                           const std::vector<WpsRecClickMark>& marks,
                                           std::int64_t nowMs, const WpsRecGrabRegion& region,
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
     * @param[in]  red      颜色。
     * @param[in]  green    颜色。
     * @param[in]  blue     颜色。
     * @param[in]  alpha    不透明度 0~1。
     * @return 实际画到几个像素；0 表示整个圆都在画面外。
     */
    static std::int64_t drawRing(std::uint8_t* buffer, std::ptrdiff_t stride,
                                 std::int32_t width, std::int32_t height, std::int32_t centerX,
                                 std::int32_t centerY, std::int32_t radius, std::uint8_t red,
                                 std::uint8_t green, std::uint8_t blue, double alpha) noexcept;
};

} // namespace wpsrec::capture
