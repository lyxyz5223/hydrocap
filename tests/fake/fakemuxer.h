#pragma once

/**
 * @file fakemuxer.h
 * @brief 假封装器：记录收到的流与包，验证"编码器 → 封装器"的时序与失败传播。
 * @note 它也演示了封装器对模态无感：视频包、音频包走同一条 writePacket。
 */

#include "wpsrec/port/iwpsrecmuxer.h"

#include <vector>

namespace wpsrec::test {

/**
 * @brief 封装器替身：只在内存里记账，不产生任何文件。
 */
class WpsRecFakeMuxer final : public port::IWpsRecMuxer {
public:
    /**
     * @brief 记录配置并进入打开状态。
     * @param[in] config 封装参数。
     * @return 首次调用返回 ok；重复调用返回 alreadyExists。
     */
    WpsRecStatus open(const port::WpsRecMuxerConfig& config) override
    {
        if (m_opened) {
            return WpsRecStatus{WpsRecErrorCode::AlreadyExists, "muxer already open"};
        }
        m_config = config;
        m_opened = true;
        return WpsRecStatus{};
    }

    /**
     * @brief 记录一条流。
     * @param[in] parameters 编码器协商出的参数集。
     * @return 成功时携带流索引；未打开返回 failedPrecondition；参数非法返回 invalidArgument。
     */
    WpsRecResult<int> addStream(const media::WpsRecCodecParameters& parameters) override
    {
        if (!m_opened) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "muxer not open"};
        }
        if (m_headerWritten) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "header already written"};
        }
        if (!parameters.valid()) {
            return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "invalid codec parameters"};
        }
        m_streams.push_back(parameters);
        return static_cast<int>(m_streams.size()) - 1;
    }

    /**
     * @brief 标记文件头已写。
     * @return 没有流返回 failedPrecondition，否则 ok。
     */
    WpsRecStatus writeHeader() override
    {
        if (m_streams.empty()) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "no stream added"};
        }
        if (m_headerWritten) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "header already written"};
        }
        m_headerWritten = true;
        return WpsRecStatus{};
    }

    /**
     * @brief 记录一个包，可被 failOnWrite() 强制失败。
     * @param[in] packet 编码包。
     * @return 未写头返回 failedPrecondition；模拟失败返回 muxFailed；否则 ok。
     */
    WpsRecStatus writePacket(const media::WpsRecEncodedPacket& packet) override
    {
        if (!m_headerWritten) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "header not written"};
        }
        if (m_finalized) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "already finalized"};
        }
        if (m_failOnWrite) {
            return WpsRecStatus{WpsRecErrorCode::MuxFailed, "simulated mux failure"};
        }
        // 契约的一部分：越界索引必须被挡住。替身也照做，否则契约测试在替身上永远是绿的。
        if (packet.streamIndex() < 0
            || static_cast<std::size_t>(packet.streamIndex()) >= m_streams.size()) {
            return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "stream index out of range"};
        }
        m_packets.push_back(packet);
        return WpsRecStatus{};
    }

    /**
     * @brief 标记已收尾。
     * @return 未写头返回 failedPrecondition，否则 ok。
     */
    WpsRecStatus finalize() override
    {
        if (!m_headerWritten) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "nothing to finalize"};
        }
        if (m_finalized) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "already finalized"};
        }
        m_finalized = true;
        return WpsRecStatus{};
    }

    /**
     * @brief 标记已放弃，幂等。
     */
    void abort() noexcept override { m_aborted = true; }

    /**
     * @brief 让后续 writePacket 失败，用于验证错误能否沿链路穿回采集端。
     * @param[in] value true 表示开始失败。
     */
    void failOnWrite(bool value) noexcept { m_failOnWrite = value; }

    /**
     * @brief 收到的包。
     * @return 按写入顺序排列的包列表。
     */
    [[nodiscard]] const std::vector<media::WpsRecEncodedPacket>& packets() const noexcept
    {
        return m_packets;
    }

    /**
     * @brief 收到的流。
     * @return 按 addStream 顺序排列的参数集列表。
     */
    [[nodiscard]] const std::vector<media::WpsRecCodecParameters>& streams() const noexcept
    {
        return m_streams;
    }

    /**
     * @brief 是否已写文件头。
     * @return 标志位。
     */
    [[nodiscard]] bool headerWritten() const noexcept { return m_headerWritten; }

    /**
     * @brief 是否已收尾。
     * @return 标志位。
     */
    [[nodiscard]] bool finalized() const noexcept { return m_finalized; }

    /**
     * @brief 是否被放弃。
     * @return 标志位。
     */
    [[nodiscard]] bool aborted() const noexcept { return m_aborted; }

private:
    bool m_opened{false};
    bool m_headerWritten{false};
    bool m_finalized{false};
    bool m_aborted{false};
    bool m_failOnWrite{false};
    port::WpsRecMuxerConfig m_config{};
    std::vector<media::WpsRecCodecParameters> m_streams;
    std::vector<media::WpsRecEncodedPacket> m_packets;
};

} // namespace wpsrec::test
