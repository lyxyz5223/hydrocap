#pragma once

/**
 * @file fakesources.h
 * @brief 假采集源：按调用方指定的 pts 推帧，用来验证"帧进出接口"这条链，不碰任何真实设备。
 */

#include "wpsrec/port/iwpsrecmediasource.h"

#include <array>
#include <cstring>
#include <memory>
#include <string_view>

namespace wpsrec::test {

/**
 * @brief 视频源替身：由测试主动驱动 emitFrame()，不启动任何线程。
 */
class WpsRecFakeVideoSource final : public port::IWpsRecVideoSource {
public:
    /**
     * @brief 用指定格式构造。
     * @param[in] format 推帧时使用的格式。
     */
    explicit WpsRecFakeVideoSource(media::WpsRecVideoFormat format)
        : m_format(format)
    {
    }

    /**
     * @brief 取后端标识。
     * @return 固定返回 "fake.video"。
     */
    [[nodiscard]] std::string_view sourceId() const noexcept override { return "fake.video"; }

    /**
     * @brief 判断是否已 start。
     * @return true 表示持有 sink。
     */
    [[nodiscard]] bool running() const noexcept override { return m_sink != nullptr; }

    /**
     * @brief 绑定下游 sink。
     * @param[in] sink 下游出口。
     * @return 首次调用返回 ok；重复调用返回 failedPrecondition。
     */
    WpsRecStatus start(port::IWpsRecVideoFrameSink& sink) override
    {
        if (m_sink != nullptr) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "source already started"};
        }
        m_sink = &sink;
        return WpsRecStatus{};
    }

    /**
     * @brief 解绑 sink。
     * @return 恒为 ok（幂等），返回后不再触碰 sink。
     */
    WpsRecStatus stop() override
    {
        m_sink = nullptr; // 约定：返回后不再触碰 sink
        return WpsRecStatus{};
    }

    /**
     * @brief 取当前格式。
     * @return 构造时传入的格式。
     */
    [[nodiscard]] media::WpsRecVideoFormat format() const override { return m_format; }

    /**
     * @brief 取能力声明。
     * @return 支持区域抓取、最高 60fps 的假能力。
     */
    [[nodiscard]] port::WpsRecVideoSourceCaps capabilities() const noexcept override
    {
        port::WpsRecVideoSourceCaps caps;
        caps.supportsRegion = true;
        caps.maxFps = 60;
        return caps;
    }

    /**
     * @brief 测试驱动：向下游推一帧。
     * @param[in] pts 该帧的时间戳。
     * @return 未 start 返回 failedPrecondition；否则原样返回下游的返回值。
     */
    WpsRecStatus emitFrame(media::WpsRecMediaTime pts)
    {
        if (m_sink == nullptr) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "source not started"};
        }

        const auto stride = static_cast<std::size_t>(m_format.width) * 4U;
        auto buffer = media::WpsRecFrameBuffer::allocate(stride
                                                         * static_cast<std::size_t>(m_format.height));
        std::memset(buffer->data(), 0x20, buffer->size());

        std::array<media::WpsRecPlaneView, media::g_maxVideoPlanes> planes{};
        planes[0] = media::WpsRecPlaneView{buffer->data(), static_cast<std::ptrdiff_t>(stride)};

        const media::WpsRecVideoFrame frame(m_format, pts, buffer, planes, 1,
                                            media::frameInterval(m_format.frameRate));
        ++m_emitted;
        return m_sink->onVideoFrame(frame);
    }

    /**
     * @brief 已推送的帧数。
     * @return 计数器。
     */
    [[nodiscard]] int emitted() const noexcept { return m_emitted; }

private:
    media::WpsRecVideoFormat m_format;
    port::IWpsRecVideoFrameSink* m_sink{nullptr};
    int m_emitted{0};
};

/**
 * @brief 音频源替身：由测试主动驱动 emitFrames()。
 */
class WpsRecFakeAudioSource final : public port::IWpsRecAudioSource {
public:
    /**
     * @brief 用指定格式构造。
     * @param[in] format 推帧时使用的格式。
     */
    explicit WpsRecFakeAudioSource(media::WpsRecAudioFormat format)
        : m_format(format)
    {
    }

    /**
     * @brief 取后端标识。
     * @return 固定返回 "fake.audio"。
     */
    [[nodiscard]] std::string_view sourceId() const noexcept override { return "fake.audio"; }

    /**
     * @brief 判断是否已 start。
     * @return true 表示持有 sink。
     */
    [[nodiscard]] bool running() const noexcept override { return m_sink != nullptr; }

    /**
     * @brief 绑定下游 sink。
     * @param[in] sink 下游出口。
     * @return 首次调用返回 ok；重复调用返回 failedPrecondition。
     */
    WpsRecStatus start(port::IWpsRecAudioFrameSink& sink) override
    {
        if (m_sink != nullptr) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "source already started"};
        }
        m_sink = &sink;
        return WpsRecStatus{};
    }

    /**
     * @brief 解绑 sink，幂等。
     * @return 恒为 ok。
     */
    WpsRecStatus stop() override
    {
        m_sink = nullptr;
        return WpsRecStatus{};
    }

    /**
     * @brief 取当前格式。
     * @return 构造时传入的格式。
     */
    [[nodiscard]] media::WpsRecAudioFormat format() const override { return m_format; }

    /**
     * @brief 取能力声明。
     * @return 标记为回环设备，采样率与通道数取自格式。
     */
    [[nodiscard]] port::WpsRecAudioSourceCaps capabilities() const noexcept override
    {
        port::WpsRecAudioSourceCaps caps;
        caps.isLoopback = true;
        caps.nativeSampleRate = m_format.sampleRate;
        caps.nativeChannels = m_format.channels;
        return caps;
    }

    /**
     * @brief 测试驱动：向下游推一段静音。
     * @param[in] frameCount 每声道采样数。
     * @param[in] pts         该段起始时间戳。
     * @return 未 start 返回 failedPrecondition；否则原样返回下游的返回值。
     */
    WpsRecStatus emitFrames(std::int64_t frameCount, media::WpsRecMediaTime pts)
    {
        if (m_sink == nullptr) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "source not started"};
        }
        auto buffer = media::WpsRecFrameBuffer::allocate(
            static_cast<std::size_t>(frameCount) * m_format.bytesPerFrame());
        std::memset(buffer->data(), 0x00, buffer->size());

        const media::WpsRecAudioFrame frame(m_format, pts, buffer, frameCount);
        return m_sink->onAudioFrame(frame);
    }

private:
    media::WpsRecAudioFormat m_format;
    port::IWpsRecAudioFrameSink* m_sink{nullptr};
};

} // namespace wpsrec::test
