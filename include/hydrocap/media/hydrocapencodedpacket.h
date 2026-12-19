#pragma once

/**
 * @file hydrocapencodedpacket.h
 * @brief 编码输出：一个压缩后的包（H.264 NAL / AAC 帧）。
 * @note 它是编码模块交给封装模块的唯一载体——封装模块永远看不到未压缩帧。
 */

#include "hydrocap/media/hydrocapframebuffer.h"
#include "hydrocap/media/hydrocapmediakind.h"
#include "hydrocap/media/hydrocaptimebase.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>

namespace hydrocap::media {

/**
 * @brief 编码后的数据包，不可变。
 */
class HydrocapEncodedPacket final {
public:
    /**
     * @brief 构造一个编码包。
     * @param[in] kind         所属模态。
     * @param[in] streamIndex 目标流索引，由 IHydrocapMuxer::addStream 分配。
     * @param[in] data         承载数据的共享缓冲。
     * @param[in] usedBytes   缓冲中实际使用的字节数（缓冲可能被复用，容量大于有效长度）。
     * @param[in] pts          显示时间戳。
     * @param[in] dts          解码时间戳，必须不大于 pts。
     * @param[in] duration     本包覆盖的时长。
     * @param[in] keyframe     是否为关键帧（IDR / IRAP）。
     */
    HydrocapEncodedPacket(HydrocapMediaKind kind,
                        int streamIndex,
                        std::shared_ptr<const HydrocapFrameBuffer> data,
                        std::size_t usedBytes,
                        HydrocapMediaTime pts,
                        HydrocapMediaTime dts,
                        HydrocapMediaTime duration,
                        bool keyframe)
        : m_kind(kind)
        , m_streamIndex(streamIndex)
        , m_data(std::move(data))
        , m_usedBytes(usedBytes)
        , m_pts(pts)
        , m_dts(dts)
        , m_duration(duration)
        , m_keyframe(keyframe)
    {
    }

    /**
     * @brief 取模态。
     * @return 视频或音频。
     */
    [[nodiscard]] HydrocapMediaKind kind() const noexcept { return m_kind; }

    /**
     * @brief 取目标流索引。
     * @return 封装器分配的流编号。
     */
    [[nodiscard]] int streamIndex() const noexcept { return m_streamIndex; }

    /**
     * @brief 取有效数据视图。
     * @return 长度为 usedBytes 的只读视图；无缓冲时为空视图。
     */
    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept
    {
        return m_data ? std::span<const std::uint8_t>(m_data->data(), m_usedBytes)
                     : std::span<const std::uint8_t>{};
    }

    /**
     * @brief 取底层缓冲的所有权句柄。
     * @return 共享指针的常引用；无缓冲时为空。
     * @note 与 bytes() 的区别是它允许**零拷贝重建**一个包——会话层需要把编码器自行编号的
     *       streamIndex 改写成 muxer 分配的索引，重建包时靠它复用同一块内存。
     */
    [[nodiscard]] const std::shared_ptr<const HydrocapFrameBuffer>& buffer() const noexcept
    {
        return m_data;
    }

    /**
     * @brief 有效数据长度。
     * @return 缓冲中实际被占用的字节数（可能小于 buffer()->size()）。
     */
    [[nodiscard]] std::size_t size() const noexcept { return m_usedBytes; }

    /**
     * @brief 取显示时间戳。
     * @return 相对录制零点的时间。
     */
    [[nodiscard]] HydrocapMediaTime pts() const noexcept { return m_pts; }

    /**
     * @brief 取解码时间戳。
     * @return 相对录制零点的时间。
     */
    [[nodiscard]] HydrocapMediaTime dts() const noexcept { return m_dts; }

    /**
     * @brief 取本包时长。
     * @return 覆盖的时间长度。
     */
    [[nodiscard]] HydrocapMediaTime duration() const noexcept { return m_duration; }

    /**
     * @brief 判断是否为关键帧。
     * @return true 表示可独立解码（拼接、seek 依赖它）。
     */
    [[nodiscard]] bool keyframe() const noexcept { return m_keyframe; }

    /**
     * @brief 结构性自检。
     * @return true 表示数据非空、长度不越界且 dts <= pts。
     */
    [[nodiscard]] bool valid() const noexcept
    {
        return m_data != nullptr && m_usedBytes > 0 && m_usedBytes <= m_data->size() && m_dts <= m_pts;
    }

private:
    HydrocapMediaKind m_kind;
    int m_streamIndex{0};
    std::shared_ptr<const HydrocapFrameBuffer> m_data;
    std::size_t m_usedBytes{0};
    HydrocapMediaTime m_pts{0};
    HydrocapMediaTime m_dts{0};
    HydrocapMediaTime m_duration{0};
    bool m_keyframe{false};
};

/** @brief 编码包的共享只读句柄。 */
using HydrocapEncodedPacketPtr = std::shared_ptr<const HydrocapEncodedPacket>;

} // namespace hydrocap::media
