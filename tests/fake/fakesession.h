#pragma once

/**
 * @file fakesession.h
 * @brief 会话测试用的三个假工厂：把假采集源、假编码器、假封装器接进真实会话实现。
 *
 * 会话层只依赖接口，所以"没有屏幕、没有 FFmpeg"也能跑完整的状态机、
 * 停止序列与错误路径；真机产物由 tests/session/testlibavsession.cpp 单独验证。
 *
 * 工厂还负责把"造出来的那个对象"暴露给测试（lastVideoSource 等）：
 * 会话持有 unique_ptr，测试拿裸指针驱动它发帧、翻故障开关。
 */

#include "fake/fakeencoders.h"
#include "fake/fakemuxer.h"
#include "fake/fakesources.h"

#include "wpsrec/port/iwpsrecfactories.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wpsrec::test {

/**
 * @brief 采集源工厂替身：造 WpsRecFakeVideoSource，并记住最后一个。
 */
class WpsRecFakeSourceFactory final : public port::IWpsRecSourceFactory {
public:
    /**
     * @brief 造一个假视频源。
     * @param[in] trackConfig 视频轨道配置；format 会被原样用作源格式。
     * @return 成功时携带源对象；设置过失败注入时返回注入的错误。
     */
    WpsRecResult<std::unique_ptr<port::IWpsRecVideoSource>> createVideoSource(
        const config::WpsRecVideoTrackConfig& trackConfig) override
    {
        if (!m_failure.ok()) {
            return m_failure;
        }
        ++m_created;
        auto source = std::make_unique<WpsRecFakeVideoSource>(trackConfig.format);
        m_last = source.get();
        return std::unique_ptr<port::IWpsRecVideoSource>{std::move(source)};
    }

    /**
     * @brief 音频源尚未实现。
     * @return 恒返回 NotSupported。
     */
    WpsRecResult<std::unique_ptr<port::IWpsRecAudioSource>> createAudioSource(
        const config::WpsRecAudioTrackConfig& /*trackConfig*/) override
    {
        return WpsRecStatus{WpsRecErrorCode::NotSupported, "audio capture is S5"};
    }

    /**
     * @brief 让下一次 createVideoSource 失败。
     * @param[in] status 要返回的错误；传 Ok 取消注入。
     */
    void failWith(const WpsRecStatus& status) { m_failure = status; }

    /**
     * @brief 最近一次造出的视频源。
     * @return 裸指针，仅供测试驱动；会话析构后失效。
     */
    [[nodiscard]] WpsRecFakeVideoSource* lastVideoSource() const noexcept { return m_last; }

    /**
     * @brief 已创建的视频源数量。
     * @return 计数器。
     */
    [[nodiscard]] int createdVideoSources() const noexcept { return m_created; }

private:
    WpsRecStatus m_failure;                    /**< 失败注入。 */
    WpsRecFakeVideoSource* m_last{nullptr};    /**< 最近造出的源。 */
    int m_created{0};                          /**< 已创建数量。 */
};

/**
 * @brief 编码器工厂替身：造 WpsRecFakeVideoEncoder，并把事件日志接上。
 */
class WpsRecFakeEncoderFactory final : public port::IWpsRecEncoderFactory {
public:
    /**
     * @brief 造一个假视频编码器。
     * @param[in] codecId 编码标识，替身不区分。
     * @return 成功时携带编码器。
     */
    WpsRecResult<std::unique_ptr<port::IWpsRecVideoEncoder>> createVideoEncoder(
        std::string_view /*codecId*/) override
    {
        auto encoder = std::make_unique<WpsRecFakeVideoEncoder>();
        encoder->setEventLog(m_log);
        m_last = encoder.get();
        return std::unique_ptr<port::IWpsRecVideoEncoder>{std::move(encoder)};
    }

    /**
     * @brief 音频编码器尚未实现。
     * @return 恒返回 NotSupported。
     */
    WpsRecResult<std::unique_ptr<port::IWpsRecAudioEncoder>> createAudioEncoder(
        std::string_view /*codecId*/) override
    {
        return WpsRecStatus{WpsRecErrorCode::NotSupported, "audio encoding is S5"};
    }

    /**
     * @brief 设置事件日志。
     * @param[in] log 与封装器共用的日志，可为空。
     */
    void setEventLog(std::vector<std::string>* log) noexcept { m_log = log; }

    /**
     * @brief 最近一次造出的视频编码器。
     * @return 裸指针，仅供测试检查；会话析构后失效。
     */
    [[nodiscard]] WpsRecFakeVideoEncoder* lastVideoEncoder() const noexcept { return m_last; }

private:
    std::vector<std::string>* m_log{nullptr};        /**< 事件日志。 */
    WpsRecFakeVideoEncoder* m_last{nullptr};         /**< 最近造出的编码器。 */
};

/**
 * @brief 封装器工厂替身：造 WpsRecFakeMuxer，并把事件日志接上。
 */
class WpsRecFakeMuxerFactory final : public port::IWpsRecMuxerFactory {
public:
    /**
     * @brief 造一个假封装器。
     * @param[in] muxerConfig 封装参数，替身只留存不落盘。
     * @return 成功时携带封装器。
     */
    WpsRecResult<std::unique_ptr<port::IWpsRecMuxer>> createMuxer(
        const port::WpsRecMuxerConfig& muxerConfig) override
    {
        auto muxer = std::make_unique<WpsRecFakeMuxer>();
        muxer->setEventLog(m_log);
        m_last = muxer.get();
        m_lastConfig = muxerConfig;
        return std::unique_ptr<port::IWpsRecMuxer>{std::move(muxer)};
    }

    /**
     * @brief 设置事件日志。
     * @param[in] log 与编码器共用的日志，可为空。
     */
    void setEventLog(std::vector<std::string>* log) noexcept { m_log = log; }

    /**
     * @brief 最近一次造出的封装器。
     * @return 裸指针，仅供测试检查；会话析构后失效。
     */
    [[nodiscard]] WpsRecFakeMuxer* lastMuxer() const noexcept { return m_last; }

    /**
     * @brief 最近一次收到的封装参数（会话解析出的路径在里面）。
     * @return 配置的常引用。
     */
    [[nodiscard]] const port::WpsRecMuxerConfig& lastConfig() const noexcept { return m_lastConfig; }

private:
    std::vector<std::string>* m_log{nullptr};  /**< 事件日志。 */
    WpsRecFakeMuxer* m_last{nullptr};          /**< 最近造出的封装器。 */
    port::WpsRecMuxerConfig m_lastConfig{};    /**< 最近一次封装参数。 */
};

} // namespace wpsrec::test
