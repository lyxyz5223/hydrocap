#pragma once

/**
 * @file fakemuxer.h
 * @brief 假封装器：记录收到的流与包，验证"编码器 → 封装器"的时序与失败传播。
 * @note 它也演示了封装器对模态无感：视频包、音频包走同一条 writePacket。
 */

#include "wpsrec/port/iwpsrecmuxer.h"

#include <string>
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
        record("open");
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
        record("addStream");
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
        record("writeHeader");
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
        record("writePacket");
        return WpsRecStatus{};
    }

    /**
     * @brief 标记已收尾，可被 failOnFinalize() 强制失败。
     * @return 未写头返回 failedPrecondition；模拟失败返回 muxFailed；否则 ok。
     */
    WpsRecStatus finalize() override
    {
        if (!m_headerWritten) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "nothing to finalize"};
        }
        if (m_finalized) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "already finalized"};
        }
        if (m_failOnFinalize) {
            return WpsRecStatus{WpsRecErrorCode::MuxFailed, "simulated trailer failure"};
        }
        m_finalized = true;
        record("finalize");
        return WpsRecStatus{};
    }

    /**
     * @brief 标记已放弃，幂等。
     * @note 这里**刻意**只记账、不做"删不删文件"的判定：替身没有文件，删不删由真实现的
     *       m_trailerWritten 决定。想验证"finalize 失败后 abort 必须删文件"，
     *       只能在 tests/mux 里对 WpsRecLibavMuxer 测，用替身测不出这条。
     */
    void abort() noexcept override
    {
        record("abort");
        m_aborted = true;
    }

    /**
     * @brief 让后续 writePacket 失败，用于验证错误能否沿链路穿回采集端。
     * @param[in] value true 表示开始失败。
     */
    void failOnWrite(bool value) noexcept { m_failOnWrite = value; }

    /**
     * @brief 让下一次 finalize 失败，用于验证收尾失败时会话是否放弃半成品。
     * @param[in] value true 表示开始失败。
     */
    void failOnFinalize(bool value) noexcept { m_failOnFinalize = value; }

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

    /**
     * @brief 测试专用：在文件头已写之后补一条流，返回它的索引。
     * @param[in] parameters 流的参数集。
     * @return 新流的索引（等于 streams().size() - 1）。
     * @note 存在的理由：会话目前只给视频调 addStream（音频要到 S5 才接），而
     *       "音频包必须写到自己那条轨"这条用例需要第二条在册的流。它绕过
     *       "流必须在 writeHeader() 之前加"的时序检查，但**不**绕过 writePacket 的
     *       越界校验——用例要验的正是后者。S5 接上音频后这方法应删掉。
     */
    int appendStreamForTest(const media::WpsRecCodecParameters& parameters)
    {
        m_streams.push_back(parameters);
        return static_cast<int>(m_streams.size()) - 1;
    }

    /**
     * @brief 让本对象把生命周期事件写进一份外部日志。
     * @param[in] log 事件日志，可为空表示不记录；生命周期由调用方保证。
     * @note 与编码器替身共用同一份日志，才能断言"flush 在 finalize 之前"这种跨对象的顺序。
     */
    void setEventLog(std::vector<std::string>* log) noexcept { m_log = log; }

private:
    /**
     * @brief 记录一条生命周期事件。
     * @param[in] event 事件名。
     */
    void record(const char* event) const noexcept
    {
        if (m_log == nullptr) {
            return;
        }
        try {
            m_log->emplace_back(event);
        } catch (...) {
            // 替身只服务于测试，记录失败不该把被测对象拖进异常路径。
        }
    }

    std::vector<std::string>* m_log{nullptr}; /**< 事件日志，可为空。 */
    bool m_opened{false};
    bool m_headerWritten{false};
    bool m_finalized{false};
    bool m_aborted{false};
    bool m_failOnWrite{false};
    bool m_failOnFinalize{false};
    port::WpsRecMuxerConfig m_config{};
    std::vector<media::WpsRecCodecParameters> m_streams;
    std::vector<media::WpsRecEncodedPacket> m_packets;
};

} // namespace wpsrec::test
