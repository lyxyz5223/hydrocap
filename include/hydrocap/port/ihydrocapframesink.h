#pragma once

/**
 * @file ihydrocapframesink.h
 * @brief 帧与包的"出口"接口：模块之间唯一的推数据接缝。
 * @note 采集模块只认识 Sink，不认识编码器；编码模块只认识 Sink，不认识封装器。
 *       于是"采集 → 滤镜 → 编码 → 封装"这条链上，每一环都可以被替换。
 *
 * 线程契约：onVideoFrame()/onAudioFrame()/onPacket() 在**上游线程**上同步调用，
 *           实现方不得阻塞超过一帧时间；返回非 Ok 表示下游拒绝该数据，上游应立即
 *           stop() 并原样上报错误（不得吞掉、不得转义成别的错误码）。
 */

#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocapaudioframe.h"
#include "hydrocap/media/hydrocapencodedpacket.h"
#include "hydrocap/media/hydrocapvideoframe.h"

namespace hydrocap::port {

/**
 * @brief 视频帧的下游出口。
 * @note 典型实现：编码阶段（直接喂编码器）、丢弃统计探针、测试收集器。
 */
class IHydrocapVideoFrameSink {
public:
    virtual ~IHydrocapVideoFrameSink() = default;

    IHydrocapVideoFrameSink(const IHydrocapVideoFrameSink&) = delete;
    IHydrocapVideoFrameSink& operator=(const IHydrocapVideoFrameSink&) = delete;

    /**
     * @brief 接收一帧视频。
     * @param[in] frame 只读帧引用，回调返回后上游可能立即释放，需要留存请拷贝 shared_ptr 持有。
     * @return 成功返回 Ok；下游拒绝或处理失败时返回具体错误码。
     * @note 实现不得阻塞；不得在回调内反向调用上游的 stop()。
     */
    virtual HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) = 0;

protected:
    IHydrocapVideoFrameSink() = default;
};

/**
 * @brief 音频帧的下游出口。
 */
class IHydrocapAudioFrameSink {
public:
    virtual ~IHydrocapAudioFrameSink() = default;

    IHydrocapAudioFrameSink(const IHydrocapAudioFrameSink&) = delete;
    IHydrocapAudioFrameSink& operator=(const IHydrocapAudioFrameSink&) = delete;

    /**
     * @brief 接收一段音频。
     * @param[in] frame 只读帧引用，生命周期同视频帧的约定。
     * @return 成功返回 Ok；下游拒绝或处理失败时返回具体错误码。
     */
    virtual HydrocapStatus onAudioFrame(const media::HydrocapAudioFrame& frame) = 0;

protected:
    IHydrocapAudioFrameSink() = default;
};

/**
 * @brief 编码包的下游出口。
 * @note 编码器把包推给它，它可以是封装器、发送队列、码率统计探针或测试收集器。
 *       正因为只有这一个抽象，编码器才不需要知道封装格式。
 */
class IHydrocapPacketSink {
public:
    virtual ~IHydrocapPacketSink() = default;

    IHydrocapPacketSink(const IHydrocapPacketSink&) = delete;
    IHydrocapPacketSink& operator=(const IHydrocapPacketSink&) = delete;

    /**
     * @brief 接收一个编码包。
     * @param[in] packet 只读包引用。
     * @return 成功返回 Ok；写盘失败应返回 MuxFailed / IoError，由上层决定是否中止录制。
     */
    virtual HydrocapStatus onPacket(const media::HydrocapEncodedPacket& packet) = 0;

protected:
    IHydrocapPacketSink() = default;
};

} // namespace hydrocap::port
