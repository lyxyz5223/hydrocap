#pragma once

/**
 * @file hydrocapaudioframe.h
 * @brief 一段音频：交错 PCM，frameCount 表示每个声道的采样数。
 * @note 时间戳仍用 HydrocapMediaTime，不用"采样序号"这种隐式时间——采样率不同的两路
 *       音频必须由各自的采集端换算到同一把时钟上，否则混音与同步一定会漂。
 */

#include "hydrocap/media/hydrocapaudioformat.h"
#include "hydrocap/media/hydrocapframebuffer.h"
#include "hydrocap/media/hydrocaptimebase.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace hydrocap::media {

/**
 * @brief 音频帧：不可变的只读快照。
 */
class HydrocapAudioFrame final {
public:
    /**
     * @brief 构造一段音频。
     * @param[in] format      采样率 / 声道 / 样本格式。
     * @param[in] pts         起始时间戳，相对录制零点。
     * @param[in] buffer      交错 PCM 数据，为空表示无效帧。
     * @param[in] frameCount 每个声道的采样数（不是字节数）。
     * @param[in] duration    本段时长，未知时传 0，由 durationFromSamples() 推算。
     */
    HydrocapAudioFrame(HydrocapAudioFormat format,
                     HydrocapMediaTime pts,
                     std::shared_ptr<const HydrocapFrameBuffer> buffer,
                     std::int64_t frameCount,
                     HydrocapMediaTime duration = HydrocapMediaTime::zero())
        : m_format(format)
        , m_pts(pts)
        , m_duration(duration)
        , m_buffer(std::move(buffer))
        , m_frameCount(frameCount)
    {
    }

    /**
     * @brief 取音频格式。
     * @return 构造时传入格式的常引用。
     */
    [[nodiscard]] const HydrocapAudioFormat& format() const noexcept { return m_format; }

    /**
     * @brief 取起始时间戳。
     * @return 相对录制零点的时间。
     */
    [[nodiscard]] HydrocapMediaTime pts() const noexcept { return m_pts; }

    /**
     * @brief 取时长。
     * @return 时长；构造时未指定则为 0。
     */
    [[nodiscard]] HydrocapMediaTime duration() const noexcept { return m_duration; }

    /**
     * @brief 取每声道采样数。
     * @return 采样帧数。
     */
    [[nodiscard]] std::int64_t frameCount() const noexcept { return m_frameCount; }

    /**
     * @brief 取交错数据的字节数。
     * @return frameCount() × bytesPerFrame()。
     */
    [[nodiscard]] std::size_t byteSize() const noexcept
    {
        return static_cast<std::size_t>(m_frameCount) * m_format.bytesPerFrame();
    }

    /**
     * @brief 取只读数据首地址。
     * @return 指向交错 PCM 首字节的指针；无内存时返回 nullptr。
     */
    [[nodiscard]] const std::uint8_t* data() const noexcept
    {
        return m_buffer ? m_buffer->data() : nullptr;
    }

    /**
     * @brief 取底层内存的所有权句柄。
     * @return 共享指针的常引用。
     */
    [[nodiscard]] const std::shared_ptr<const HydrocapFrameBuffer>& buffer() const noexcept
    {
        return m_buffer;
    }

    /**
     * @brief 结构性自检。
     * @return true 表示格式有效、内存非空、字节数不超过缓冲区容量。
     */
    [[nodiscard]] bool valid() const noexcept
    {
        return m_format.valid() && m_buffer != nullptr && m_frameCount > 0
            && byteSize() <= m_buffer->size();
    }

    /**
     * @brief 由采样数反推时长。
     * @return 采样数 / 采样率 对应的时长；采样率非法时返回 0。
     * @note 采集端拿不到硬件时间戳时用它兜底。
     */
    [[nodiscard]] HydrocapMediaTime durationFromSamples() const noexcept
    {
        if (m_format.sampleRate <= 0) {
            return HydrocapMediaTime::zero();
        }
        const auto ns = static_cast<std::int64_t>(
            1'000'000'000.0 * static_cast<double>(m_frameCount) / m_format.sampleRate);
        return HydrocapMediaTime{ns};
    }

private:
    HydrocapAudioFormat m_format;
    HydrocapMediaTime m_pts{0};
    HydrocapMediaTime m_duration{0};
    std::shared_ptr<const HydrocapFrameBuffer> m_buffer;
    std::int64_t m_frameCount{0};
};

/** @brief 音频帧的共享只读句柄，用于队列与跨线程传递。 */
using HydrocapAudioFramePtr = std::shared_ptr<const HydrocapAudioFrame>;

} // namespace hydrocap::media
