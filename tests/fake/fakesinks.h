#pragma once

/**
 * @file fakesinks.h
 * @brief 测试用的"胶水"适配器。
 *
 * 它们在真实工程里对应会话层里的同名组件（编码阶段 / 封装阶段）。放在测试里有两个作用：
 *   1) 证明接口之间确实能靠纯抽象拼起来，不需要任何具体实现；
 *   2) 给"流水线"测试一个最小可运行的装配样例。
 */

#include "hydrocap/port/ihydrocapencoder.h"
#include "hydrocap/port/ihydrocapframesink.h"
#include "hydrocap/port/ihydrocapmuxer.h"

namespace hydrocap::test {

/**
 * @brief 包 → 封装器的桥接：把 IHydrocapPacketSink 的调用直接转给 IHydrocapMuxer。
 */
class HydrocapPacketToMuxerSink final : public port::IHydrocapPacketSink {
public:
    /**
     * @brief 绑定目标封装器。
     * @param[in] muxer 封装器引用，生命周期由调用方保证。
     */
    explicit HydrocapPacketToMuxerSink(port::IHydrocapMuxer& muxer)
        : m_muxer(muxer)
    {
    }

    /**
     * @brief 把包写入封装器。
     * @param[in] packet 编码包。
     * @return 封装器返回的状态，原样透传。
     */
    HydrocapStatus onPacket(const media::HydrocapEncodedPacket& packet) override
    {
        return m_muxer.writePacket(packet);
    }

private:
    port::IHydrocapMuxer& m_muxer;
};

/**
 * @brief 帧 → 编码器：采集源只认识 IHydrocapVideoFrameSink，看不到编码器的存在。
 */
class HydrocapVideoEncodeStage final : public port::IHydrocapVideoFrameSink {
public:
    /**
     * @brief 绑定编码器与包出口。
     * @param[in] encoder 视频编码器。
     * @param[in] packets 包出口。
     */
    HydrocapVideoEncodeStage(port::IHydrocapVideoEncoder& encoder, port::IHydrocapPacketSink& packets)
        : m_encoder(encoder)
        , m_packets(packets)
    {
    }

    /**
     * @brief 把帧交给编码器。
     * @param[in] frame 输入帧。
     * @return 编码器返回的状态，原样透传（含失败码）。
     */
    HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
    {
        return m_encoder.encode(frame, m_packets);
    }

private:
    port::IHydrocapVideoEncoder& m_encoder;
    port::IHydrocapPacketSink& m_packets;
};

/**
 * @brief 音频帧 → 编码器。
 */
class HydrocapAudioEncodeStage final : public port::IHydrocapAudioFrameSink {
public:
    /**
     * @brief 绑定编码器与包出口。
     * @param[in] encoder 音频编码器。
     * @param[in] packets 包出口。
     */
    HydrocapAudioEncodeStage(port::IHydrocapAudioEncoder& encoder, port::IHydrocapPacketSink& packets)
        : m_encoder(encoder)
        , m_packets(packets)
    {
    }

    /**
     * @brief 把音频段交给编码器。
     * @param[in] frame 输入帧。
     * @return 编码器返回的状态，原样透传。
     */
    HydrocapStatus onAudioFrame(const media::HydrocapAudioFrame& frame) override
    {
        return m_encoder.encode(frame, m_packets);
    }

private:
    port::IHydrocapAudioEncoder& m_encoder;
    port::IHydrocapPacketSink& m_packets;
};

} // namespace hydrocap::test
