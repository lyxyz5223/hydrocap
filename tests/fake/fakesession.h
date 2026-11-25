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

#include <chrono>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <thread>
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
     * @brief 造一个假音频源。
     * @param[in] trackConfig 音频轨道配置；format 会被原样用作源格式。
     * @return 成功时携带源对象；设置过音频失败注入时返回注入的错误。
     */
    WpsRecResult<std::unique_ptr<port::IWpsRecAudioSource>> createAudioSource(
        const config::WpsRecAudioTrackConfig& trackConfig) override
    {
        if (!m_audioFailure.ok()) {
            return m_audioFailure;
        }
        ++m_createdAudio;
        auto source = std::make_unique<WpsRecFakeAudioSource>(trackConfig.format);
        source->setEmitOnStart(m_audioEmitOnStart);
        source->setStartDelay(m_audioStartDelay);
        m_lastAudio = source.get();
        return std::unique_ptr<port::IWpsRecAudioSource>{std::move(source)};
    }

    /**
     * @brief 让下一次 createVideoSource 失败。
     * @param[in] status 要返回的错误；传 Ok 取消注入。
     */
    void failWith(const WpsRecStatus& status) { m_failure = status; }

    /**
     * @brief 让下一次 createAudioSource 失败。
     * @param[in] status 要返回的错误；传 Ok 取消注入。
     */
    void failAudioWith(const WpsRecStatus& status) { m_audioFailure = status; }

    /**
     * @brief 造出来的音频源在 start() 时是否自动交出一块。
     * @param[in] value false 表示要测试自己驱动首块（会话的预热会等满超时）。
     */
    void setAudioEmitOnStart(bool value) noexcept { m_audioEmitOnStart = value; }

    /**
     * @brief 造出来的音频源在 start() 里先等多久再交首块。
     * @param[in] delay 等待时长；0 表示立刻交（默认）。
     * @note 用来模拟真实设备打开要花的几十毫秒——会话会把这段差算进视频的偏移。
     */
    void setAudioStartDelay(std::chrono::milliseconds delay) noexcept
    {
        m_audioStartDelay = delay;
    }

    /**
     * @brief 最近一次造出的视频源。
     * @return 裸指针，仅供测试驱动；会话析构后失效。
     */
    [[nodiscard]] WpsRecFakeVideoSource* lastVideoSource() const noexcept { return m_last; }

    /**
     * @brief 最近一次造出的音频源。
     * @return 裸指针，仅供测试驱动；会话析构后失效。
     */
    [[nodiscard]] WpsRecFakeAudioSource* lastAudioSource() const noexcept { return m_lastAudio; }

    /**
     * @brief 已创建的视频源数量。
     * @return 计数器。
     */
    [[nodiscard]] int createdVideoSources() const noexcept { return m_created; }

    /**
     * @brief 已创建的音频源数量。
     * @return 计数器。
     */
    [[nodiscard]] int createdAudioSources() const noexcept { return m_createdAudio; }

private:
    WpsRecStatus m_failure;                    /**< 视频失败注入。 */
    WpsRecStatus m_audioFailure;               /**< 音频失败注入。 */
    bool m_audioEmitOnStart{true};             /**< 音频源 start 时是否自动出一块。 */
    std::chrono::milliseconds m_audioStartDelay{0}; /**< 音频源 start 里先等多久。 */
    WpsRecFakeVideoSource* m_last{nullptr};    /**< 最近造出的视频源。 */
    WpsRecFakeAudioSource* m_lastAudio{nullptr}; /**< 最近造出的音频源。 */
    int m_created{0};                          /**< 已创建的视频源数量。 */
    int m_createdAudio{0};                     /**< 已创建的音频源数量。 */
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
     * @brief 造一个假音频编码器。
     * @param[in] codecId 编码标识，替身不区分。
     * @return 成功时携带编码器。
     */
    WpsRecResult<std::unique_ptr<port::IWpsRecAudioEncoder>> createAudioEncoder(
        std::string_view /*codecId*/) override
    {
        auto encoder = std::make_unique<WpsRecFakeAudioEncoder>();
        encoder->setEventLog(m_log);
        encoder->setEncodeDelay(m_audioEncodeDelay);
        m_lastAudio = encoder.get();
        return std::unique_ptr<port::IWpsRecAudioEncoder>{std::move(encoder)};
    }

    /**
     * @brief 设置事件日志。
     * @param[in] log 与封装器共用的日志，可为空。
     */
    void setEventLog(WpsRecEventLog* log) noexcept { m_log = log; }

    /**
     * @brief 让之后造出的音频编码器每次编码都先等一段时间。
     * @param[in] delay 等待时长，0 表示不等待（默认）。
     * @note 编码器是 start() 里才造的，所以只能通过工厂在 create() 之前预设。
     */
    void setAudioEncodeDelay(std::chrono::milliseconds delay) noexcept
    {
        m_audioEncodeDelay = delay;
    }

    /**
     * @brief 最近一次造出的视频编码器。
     * @return 裸指针，仅供测试检查；会话析构后失效。
     */
    [[nodiscard]] WpsRecFakeVideoEncoder* lastVideoEncoder() const noexcept { return m_last; }

    /**
     * @brief 最近一次造出的音频编码器。
     * @return 裸指针，仅供测试检查；会话析构后失效。
     */
    [[nodiscard]] WpsRecFakeAudioEncoder* lastAudioEncoder() const noexcept { return m_lastAudio; }

private:
    WpsRecEventLog* m_log{nullptr};                  /**< 事件日志，线程安全由日志自己保证。 */
    std::chrono::milliseconds m_audioEncodeDelay{0}; /**< 造音频编码器时套用的编码延迟。 */
    WpsRecFakeVideoEncoder* m_last{nullptr};         /**< 最近造出的视频编码器。 */
    WpsRecFakeAudioEncoder* m_lastAudio{nullptr};    /**< 最近造出的音频编码器。 */};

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
        muxer->setThreadLog(m_threads);
        m_last = muxer.get();
        m_lastConfig = muxerConfig;
        muxer->setCreateFileOnOpen(m_createFileOnOpen);
        return std::unique_ptr<port::IWpsRecMuxer>{std::move(muxer)};
    }

    /**
     * @brief 造一个假重封装器。
     * @return 成功时携带重封装器；本替身恒成功，失败由 remuxer 自己的开关模拟。
     */
    WpsRecResult<std::unique_ptr<port::IWpsRecRemuxer>> createRemuxer() override
    {
        auto remuxer = std::make_unique<WpsRecFakeRemuxer>();
        remuxer->setEventLog(m_log);
        remuxer->failOnRemux(m_failRemux);
        if (m_rejectRemuxExisting) {
            remuxer->rejectWithExistingTarget(m_remuxOccupant);
        }
        remuxer->setReport(&m_remuxReport);
        m_remuxReport = WpsRecRemuxReport{};
        return std::unique_ptr<port::IWpsRecRemuxer>{std::move(remuxer)};
    }

    /**
     * @brief 让之后造出的每个重封装器都失败。
     * @param[in] value true 表示开始失败。
     * @note 重封装器是会话收尾时才造的，所以只能通过工厂预设。
     */
    void setRemuxFailure(bool value) noexcept { m_failRemux = value; }

    /**
     * @brief 让之后造出的每个重封装器都"发现目标已被占用"。
     * @param[in] content 占位内容，会先写进 target 再返回 AlreadyExists。
     * @note 复现"两个会话算出同一个路径、另一个先收尾"的场合，用来验证会话层
     *       **不会**把别人的成品删掉——它没有"这个文件是谁建的"这个信息。
     */
    void setRemuxTargetOccupied(std::string content)
    {
        m_rejectRemuxExisting = true;
        m_remuxOccupant = std::move(content);
    }

    /**
     * @brief 让之后造出的封装器在 open() 时真的建一个空文件。
     * @param[in] value true 表示落盘。
     * @note 验证收尾（改名、删除 `.part`、失败后保留）必须先有文件可断言。
     */
    void setCreateFileOnOpen(bool value) noexcept { m_createFileOnOpen = value; }

    /**
     * @brief 设置事件日志。
     * @param[in] log 与编码器共用的日志，可为空。
     */
    void setEventLog(WpsRecEventLog* log) noexcept { m_log = log; }

    /**
     * @brief 设置"写包线程"集合。
     * @param[in] threads 目标集合，可为空。
     */
    void setThreadLog(std::set<std::thread::id>* threads) noexcept { m_threads = threads; }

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

    /**
     * @brief 最近一次重封装调用的记录。
     * @return 记录的常引用。
     * @note 不返回重封装器指针：会话收尾一结束就销毁它，指针立刻悬空。
     */
    [[nodiscard]] const WpsRecRemuxReport& remuxReport() const noexcept { return m_remuxReport; }

private:
    WpsRecEventLog* m_log{nullptr};            /**< 事件日志，线程安全由日志自己保证。 */
    std::set<std::thread::id>* m_threads{nullptr}; /**< 写包线程集合。 */
    WpsRecFakeMuxer* m_last{nullptr};          /**< 最近造出的封装器。 */
    WpsRecRemuxReport m_remuxReport{};         /**< 最近一次重封装调用记录。 */
    bool m_failRemux{false};                   /**< 之后造出的重封装器是否失败。 */
    bool m_rejectRemuxExisting{false};         /**< 之后造出的重封装器是否报目标已占用。 */
    std::string m_remuxOccupant;               /**< 占用时先写进目标的内容。 */
    bool m_createFileOnOpen{false};            /**< 之后造出的封装器是否真的落盘。 */
    port::WpsRecMuxerConfig m_lastConfig{};    /**< 最近一次封装参数。 */
};

} // namespace wpsrec::test
