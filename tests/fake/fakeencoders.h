#pragma once

/**
 * @file fakeencoders.h
 * @brief 假编码器：不做真正编码，只把帧的时间戳变成"包"。
 *
 * 用途有两个：
 *   * 跑编码器契约（见 tests/contract/videoencodercontract.cpp）
 *   * 验证"编码器 → 封装器"之间只靠 IWpsRecPacketSink 连接
 *
 * 将来 libavcodec 实现要跑同一套契约，届时把工厂换成真实现即可。
 */

#include "wpsrec/port/iwpsrecencoder.h"

#include <algorithm>
#include <cstddef>
#include <vector>

namespace wpsrec::test {

/**
 * @brief 视频编码器替身：一帧进、一包出，关键帧间隔固定为 1。
 */
class WpsRecFakeVideoEncoder final : public port::IWpsRecVideoEncoder {
public:
    /**
     * @brief 取编码标识。
     * @return 固定返回 "fake-h264"。
     */
    [[nodiscard]] std::string_view codecId() const noexcept override { return "fake-h264"; }

    /**
     * @brief 判断是否已打开。
     * @return true 表示可以 encode。
     */
    [[nodiscard]] bool isOpen() const noexcept override { return m_open; }

    /**
     * @brief 打开编码器并伪造一份参数集。
     * @param[in] format 期望格式，非法格式将被拒绝。
     * @param[in] config 编码参数，仅留存以便断言。
     * @return 成功返回 ok；已打开返回 alreadyExists；格式非法返回 invalidArgument。
     */
    WpsRecStatus open(const media::WpsRecVideoFormat& format,
                      const port::WpsRecEncoderConfig& config) override
    {
        if (m_open) {
            return WpsRecStatus{WpsRecErrorCode::AlreadyExists, "encoder already open"};
        }
        if (!format.valid()) {
            return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "invalid video format"};
        }
        m_format = format;
        m_config = config;
        m_open = true;

        m_parameters = media::WpsRecCodecParameters{};
        m_parameters.kind = media::WpsRecMediaKind::Video;
        m_parameters.codecId = "fake-h264";
        m_parameters.videoFormat = format;
        m_parameters.timebase = media::g_millisecondTimebase;
        m_parameters.extraData = {std::byte{0x00}, std::byte{0x01}}; // 假 SPS/PPS
        return WpsRecStatus{};
    }

    /**
     * @brief 把一帧伪装成一个包推给下游。
     * @param[in] frame 输入帧。
     * @param[in] sink  包出口。
     * @return 成功返回 ok；未打开返回 failedPrecondition；帧非法返回 invalidArgument。
     */
    WpsRecStatus encode(const media::WpsRecVideoFrame& frame, port::IWpsRecPacketSink& sink) override
    {
        if (!m_open) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "encoder not open"};
        }
        if (!frame.valid()) {
            return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "invalid frame"};
        }

        ++m_encodedFrames;
        const bool keyframe = ((m_encodedFrames - 1) % m_keyframeInterval) == 0;

        auto payload = media::WpsRecFrameBuffer::allocate(32);
        std::fill(payload->data(), payload->data() + payload->size(), std::uint8_t{0xAB});

        const media::WpsRecEncodedPacket packet(media::WpsRecMediaKind::Video,
                                                0,
                                                payload,
                                                payload->size(),
                                                frame.pts(),
                                                frame.pts(),
                                                frame.duration(),
                                                keyframe);
        return sink.onPacket(packet);
    }

    /**
     * @brief 记录一次冲刷，不产生真实数据。
     * @param[in] sink 包出口，替身实现不使用。
     * @return 未打开返回 failedPrecondition，否则 ok。
     */
    WpsRecStatus flush(port::IWpsRecPacketSink& /*sink*/) override
    {
        if (!m_open) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "encoder not open"};
        }
        ++m_flushCalls;
        return WpsRecStatus{};
    }

    /**
     * @brief 关闭编码器，幂等。
     */
    void close() noexcept override { m_open = false; }

    /**
     * @brief 取参数集。
     * @return 打开时伪造的参数集。
     */
    [[nodiscard]] const media::WpsRecCodecParameters& parameters() const noexcept override
    {
        return m_parameters;
    }

    /**
     * @brief 已编码帧数。
     * @return 计数器。
     */
    [[nodiscard]] int encodedFrames() const noexcept { return m_encodedFrames; }

    /**
     * @brief flush 被调用的次数。
     * @return 计数器。
     */
    [[nodiscard]] int flushCalls() const noexcept { return m_flushCalls; }

private:
    bool m_open{false};
    int m_encodedFrames{0};
    int m_flushCalls{0};
    int m_keyframeInterval{1};
    media::WpsRecVideoFormat m_format{};
    port::WpsRecEncoderConfig m_config{};
    media::WpsRecCodecParameters m_parameters{};
};

/**
 * @brief 音频编码器替身：一段进、一包出。
 */
class WpsRecFakeAudioEncoder final : public port::IWpsRecAudioEncoder {
public:
    /**
     * @brief 取编码标识。
     * @return 固定返回 "fake-aac"。
     */
    [[nodiscard]] std::string_view codecId() const noexcept override { return "fake-aac"; }

    /**
     * @brief 判断是否已打开。
     * @return true 表示可以 encode。
     */
    [[nodiscard]] bool isOpen() const noexcept override { return m_open; }

    /**
     * @brief 打开编码器并伪造一份参数集。
     * @param[in] format 期望格式，非法格式将被拒绝。
     * @param[in] config 编码参数。
     * @return 成功返回 ok；已打开返回 alreadyExists；格式非法返回 invalidArgument。
     */
    WpsRecStatus open(const media::WpsRecAudioFormat& format,
                      const port::WpsRecEncoderConfig& config) override
    {
        if (m_open) {
            return WpsRecStatus{WpsRecErrorCode::AlreadyExists, "encoder already open"};
        }
        if (!format.valid()) {
            return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "invalid audio format"};
        }
        m_format = format;
        m_config = config;
        m_open = true;

        m_parameters = media::WpsRecCodecParameters{};
        m_parameters.kind = media::WpsRecMediaKind::Audio;
        m_parameters.codecId = "fake-aac";
        m_parameters.audioFormat = format;
        m_parameters.timebase = media::g_millisecondTimebase;
        m_parameters.extraData = {std::byte{0x12}, std::byte{0x10}}; // 假 AudioSpecificConfig
        return WpsRecStatus{};
    }

    /**
     * @brief 把一段音频伪装成一个包推给下游。
     * @param[in] frame 输入帧。
     * @param[in] sink  包出口。
     * @return 成功返回 ok；未打开返回 failedPrecondition；帧非法返回 invalidArgument。
     */
    WpsRecStatus encode(const media::WpsRecAudioFrame& frame, port::IWpsRecPacketSink& sink) override
    {
        if (!m_open) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "encoder not open"};
        }
        if (!frame.valid()) {
            return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "invalid frame"};
        }

        ++m_encodedFrames;
        auto payload = media::WpsRecFrameBuffer::allocate(16);
        std::fill(payload->data(), payload->data() + payload->size(), std::uint8_t{0xCD});

        const media::WpsRecEncodedPacket packet(media::WpsRecMediaKind::Audio,
                                                1,
                                                payload,
                                                payload->size(),
                                                frame.pts(),
                                                frame.pts(),
                                                frame.duration(),
                                                true);
        return sink.onPacket(packet);
    }

    /**
     * @brief 记录一次冲刷，不产生真实数据。
     * @param[in] sink 包出口，替身实现不使用。
     * @return 未打开返回 failedPrecondition，否则 ok。
     */
    WpsRecStatus flush(port::IWpsRecPacketSink& /*sink*/) override
    {
        if (!m_open) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "encoder not open"};
        }
        return WpsRecStatus{};
    }

    /**
     * @brief 关闭编码器，幂等。
     */
    void close() noexcept override { m_open = false; }

    /**
     * @brief 取参数集。
     * @return 打开时伪造的参数集。
     */
    [[nodiscard]] const media::WpsRecCodecParameters& parameters() const noexcept override
    {
        return m_parameters;
    }

private:
    bool m_open{false};
    int m_encodedFrames{0};
    media::WpsRecAudioFormat m_format{};
    port::WpsRecEncoderConfig m_config{};
    media::WpsRecCodecParameters m_parameters{};
};

} // namespace wpsrec::test
