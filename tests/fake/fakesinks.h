#pragma once

/**
 * @file fakesinks.h
 * @brief 测试用的"胶水"适配器。
 *
 * 它们在真实工程里对应会话层里的同名组件（编码阶段 / 封装阶段）。放在测试里有两个作用：
 *   1) 证明接口之间确实能靠纯抽象拼起来，不需要任何具体实现；
 *   2) 给"流水线"测试一个最小可运行的装配样例。
 */

#include "wpsrec/port/iwpsrecencoder.h"
#include "wpsrec/port/iwpsrecframesink.h"
#include "wpsrec/port/iwpsrecmuxer.h"

namespace wpsrec::test {

/**
 * @brief 包 → 封装器的桥接：把 IWpsRecPacketSink 的调用直接转给 IWpsRecMuxer。
 */
class WpsRecPacketToMuxerSink final : public port::IWpsRecPacketSink {
public:
    /**
     * @brief 绑定目标封装器。
     * @param[in] muxer 封装器引用，生命周期由调用方保证。
     */
    explicit WpsRecPacketToMuxerSink(port::IWpsRecMuxer& muxer)
        : m_muxer(muxer)
    {
    }

    /**
     * @brief 把包写入封装器。
     * @param[in] packet 编码包。
     * @return 封装器返回的状态，原样透传。
     */
    WpsRecStatus onPacket(const media::WpsRecEncodedPacket& packet) override
    {
        return m_muxer.writePacket(packet);
    }

private:
    port::IWpsRecMuxer& m_muxer;
};

/**
 * @brief 帧 → 编码器：采集源只认识 IWpsRecVideoFrameSink，看不到编码器的存在。
 */
class WpsRecVideoEncodeStage final : public port::IWpsRecVideoFrameSink {
public:
    /**
     * @brief 绑定编码器与包出口。
     * @param[in] encoder 视频编码器。
     * @param[in] packets 包出口。
     */
    WpsRecVideoEncodeStage(port::IWpsRecVideoEncoder& encoder, port::IWpsRecPacketSink& packets)
        : m_encoder(encoder)
        , m_packets(packets)
    {
    }

    /**
     * @brief 把帧交给编码器。
     * @param[in] frame 输入帧。
     * @return 编码器返回的状态，原样透传（含失败码）。
     */
    WpsRecStatus onVideoFrame(const media::WpsRecVideoFrame& frame) override
    {
        return m_encoder.encode(frame, m_packets);
    }

private:
    port::IWpsRecVideoEncoder& m_encoder;
    port::IWpsRecPacketSink& m_packets;
};

/**
 * @brief 音频帧 → 编码器。
 */
class WpsRecAudioEncodeStage final : public port::IWpsRecAudioFrameSink {
public:
    /**
     * @brief 绑定编码器与包出口。
     * @param[in] encoder 音频编码器。
     * @param[in] packets 包出口。
     */
    WpsRecAudioEncodeStage(port::IWpsRecAudioEncoder& encoder, port::IWpsRecPacketSink& packets)
        : m_encoder(encoder)
        , m_packets(packets)
    {
    }

    /**
     * @brief 把音频段交给编码器。
     * @param[in] frame 输入帧。
     * @return 编码器返回的状态，原样透传。
     */
    WpsRecStatus onAudioFrame(const media::WpsRecAudioFrame& frame) override
    {
        return m_encoder.encode(frame, m_packets);
    }

private:
    port::IWpsRecAudioEncoder& m_encoder;
    port::IWpsRecPacketSink& m_packets;
};

} // namespace wpsrec::test
