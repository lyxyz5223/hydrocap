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

#include "hydrocap/port/ihydrocapfactories.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace hydrocap::test {

/**
 * @brief 采集源工厂替身：造 HydrocapFakeVideoSource，并记住最后一个。
 */
class HydrocapFakeSourceFactory final : public port::IHydrocapSourceFactory {
public:
    /**
     * @brief 造一个假视频源。
     * @param[in] trackConfig 视频轨道配置；format 会被原样用作源格式。
     * @return 成功时携带源对象；设置过失败注入时返回注入的错误。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapVideoSource>> createVideoSource(
        const config::HydrocapVideoTrackConfig& trackConfig) override
    {
        if (!m_failure.ok()) {
            return m_failure;
        }
        ++m_created;
        auto source = std::make_unique<HydrocapFakeVideoSource>(trackConfig.format);
        m_last = source.get();
        return std::unique_ptr<port::IHydrocapVideoSource>{std::move(source)};
    }

    /**
     * @brief 造一个假音频源。
     * @param[in] trackConfig 音频轨道配置；format 会被原样用作源格式。
     * @return 成功时携带源对象；设置过音频失败注入时返回注入的错误。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapAudioSource>> createAudioSource(
        const config::HydrocapAudioTrackConfig& trackConfig) override
    {
        if (!m_audioFailure.ok()) {
            return m_audioFailure;
        }
        ++m_createdAudio;
        auto source = std::make_unique<HydrocapFakeAudioSource>(trackConfig.format);
        source->setEmitOnStart(m_audioEmitOnStart);
        source->setStartDelay(m_audioStartDelay);
        // 单独让"某一路"不预热：用来构造"两路里有一路始终不交帧"的场景。
        // 会话层造的第二路音频源走这里，登记顺序就是路号顺序。
        if (static_cast<std::size_t>(m_audioSources.size()) == m_audioSilentIndex) {
            source->setEmitOnStart(false);
        }
        m_lastAudio = source.get();
        m_audioSources.push_back(source.get());
        return std::unique_ptr<port::IHydrocapAudioSource>{std::move(source)};
    }

    /**
     * @brief 让下一次 createVideoSource 失败。
     * @param[in] status 要返回的错误；传 Ok 取消注入。
     */
    void failWith(const HydrocapStatus& status) { m_failure = status; }

    /**
     * @brief 让下一次 createAudioSource 失败。
     * @param[in] status 要返回的错误；传 Ok 取消注入。
     */
    void failAudioWith(const HydrocapStatus& status) { m_audioFailure = status; }

    /**
     * @brief 造出来的音频源在 start() 时是否自动交出一块。
     * @param[in] value false 表示要测试自己驱动首块（会话的预热会等满超时）。
     */
    void setAudioEmitOnStart(bool value) noexcept { m_audioEmitOnStart = value; }

    /**
     * @brief 指定第几路音频源始终不交帧。
     * @param[in] index 路号（0 开始）。
     */
    void setAudioSilentIndex(std::size_t index) noexcept { m_audioSilentIndex = index; }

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
    [[nodiscard]] HydrocapFakeVideoSource* lastVideoSource() const noexcept { return m_last; }

    /**
     * @brief 最近一次造出的音频源。
     * @return 裸指针，仅供测试驱动；会话析构后失效。
     */
    [[nodiscard]] HydrocapFakeAudioSource* lastAudioSource() const noexcept { return m_lastAudio; }

    /**
     * @brief 按创建顺序取第几路音频源。
     * @param[in] index 路号，0 起。
     * @return 该路源的裸指针；没有这一路时返回 nullptr。
     * @note 混音要两路，只保留"最后一个"就不够了。
     */
    [[nodiscard]] HydrocapFakeAudioSource* audioSourceAt(std::size_t index) const noexcept
    {
        return index < m_audioSources.size() ? m_audioSources[index] : nullptr;
    }

    /**
     * @brief 造过几路音频源。
     * @return 数量。
     */
    [[nodiscard]] std::size_t audioSourceCount() const noexcept { return m_audioSources.size(); }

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
    HydrocapStatus m_failure;                    /**< 视频失败注入。 */
    HydrocapStatus m_audioFailure;               /**< 音频失败注入。 */
    bool m_audioEmitOnStart{true};             /**< 音频源 start 时是否自动出一块。 */
    /**
     * @brief 第几路音频源不预热（始终不交帧）。
     * @note 默认等于 audioSourceCount() 的哨兵值，即"都预热"。
     *       设成 1 就能构造"第二路设备起来了却一个包都不给"的场景。
     */
    std::size_t m_audioSilentIndex{static_cast<std::size_t>(-1)};
    std::chrono::milliseconds m_audioStartDelay{0}; /**< 音频源 start 里先等多久。 */
    HydrocapFakeVideoSource* m_last{nullptr};    /**< 最近造出的视频源。 */
    HydrocapFakeAudioSource* m_lastAudio{nullptr}; /**< 最近造出的音频源。 */
    std::vector<HydrocapFakeAudioSource*> m_audioSources; /**< 造过的全部音频源（按创建顺序）。 */
    int m_created{0};                          /**< 已创建的视频源数量。 */
    int m_createdAudio{0};                     /**< 已创建的音频源数量。 */
};

/**
 * @brief 编码器工厂替身：造 HydrocapFakeVideoEncoder，并把事件日志接上。
 */
class HydrocapFakeEncoderFactory final : public port::IHydrocapEncoderFactory {
public:
    /**
     * @brief 造一个假视频编码器。
     * @param[in] codecId 编码标识，替身不区分。
     * @return 成功时携带编码器。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapVideoEncoder>> createVideoEncoder(
        std::string_view /*codecId*/) override
    {
        auto encoder = std::make_unique<HydrocapFakeVideoEncoder>();
        encoder->setEventLog(m_log);
        m_last = encoder.get();
        return std::unique_ptr<port::IHydrocapVideoEncoder>{std::move(encoder)};
    }

    /**
     * @brief 造一个假音频编码器。
     * @param[in] codecId 编码标识，替身不区分。
     * @return 成功时携带编码器。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapAudioEncoder>> createAudioEncoder(
        std::string_view /*codecId*/) override
    {
        auto encoder = std::make_unique<HydrocapFakeAudioEncoder>();
        encoder->setEventLog(m_log);
        encoder->setEncodeDelay(m_audioEncodeDelay);
        m_lastAudio = encoder.get();
        return std::unique_ptr<port::IHydrocapAudioEncoder>{std::move(encoder)};
    }

    /**
     * @brief 造一个假视频处理器：只改宽高并透传，用来验证会话层的接线。
     * @param[in] target 目标格式。
     * @return 恒成功。
     * @note 真实缩放（sws_scale）在 `tests/codec/testlibavscaler.cpp` 里用真像素验；
     *       这里只需要一个"能被插进管线、且输出尺寸确实变了"的替身。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapVideoProcessor>> createVideoProcessor(
        const media::HydrocapVideoFormat& target) override
    {
        m_processorCreated.fetch_add(1, std::memory_order_relaxed);
        m_lastProcessorTarget = target;
        return std::unique_ptr<port::IHydrocapVideoProcessor>{
            std::make_unique<HydrocapFakeVideoProcessor>(target.width, target.height)};
    }

    /**
     * @brief 造一个两路混音替身。
     * @param[in] inputs 每路的增益与标签，长度必须是 2。
     * @return 成功时携带混音器；没有任何输入时返回 InvalidArgument。
     * @note 替身只做"逐样本相加再乘增益"，不做对齐——对齐逻辑在
     *       `codec/hydrocaplibavaudiomixer.cpp`，由 `tests/codec/testlibavaudiomixer.cpp`
     *       用真数据验。这里需要它，是为了让会话层能跑通"多路 → 一个编码器"这条接线。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapAudioProcessor>> createAudioMixer(
        std::vector<port::HydrocapMixerInput> inputs) override
    {
        if (inputs.empty()) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                                "the mixer needs at least one input"};
        }
        m_mixerCreated.fetch_add(1, std::memory_order_relaxed);
        auto mixer = std::make_unique<HydrocapFakeAudioMixer>(std::move(inputs));
        m_lastMixer = mixer.get();
        return std::unique_ptr<port::IHydrocapAudioProcessor>{std::move(mixer)};
    }

    /**
     * @brief 造过几个混音器。
     * @return 计数。
     * @note 会话层"没配混音就不造混音器"这条只能靠它验。
     */
    [[nodiscard]] int mixerCreated() const noexcept
    {
        return m_mixerCreated.load(std::memory_order_relaxed);
    }

    /**
     * @brief 最后一次造出的混音器（不持有所有权）。
     * @return 混音器指针；没造过返回 nullptr。
     * @note 存在的理由：`setInputStartTimes()` 是会话层报给混音器的跨路对齐输入，
     *       它有没有被调用、调得对不对，只有拿到混音器实例才验得了。
     *       之前这个替身写好了 `startTimes()` 却没有任何用例读它，
     *       于是会话层把那行调用删掉，全部用例照样绿。
     */
    [[nodiscard]] const HydrocapFakeAudioMixer* lastMixer() const noexcept { return m_lastMixer; }

    /**
     * @brief 设置事件日志。
     * @param[in] log 与封装器共用的日志，可为空。
     */
    void setEventLog(HydrocapEventLog* log) noexcept { m_log = log; }

    /**
     * @brief 造过几个处理器。
     * @return 计数。
     * @note 会话层"尺寸相同就不插处理器"这条只能靠它验：恒为 0 才是对的。
     */
    [[nodiscard]] int processorCreated() const noexcept
    {
        return m_processorCreated.load(std::memory_order_relaxed);
    }

    /**
     * @brief 最近一次要求的处理器目标格式。
     * @return 目标格式。
     */
    [[nodiscard]] const media::HydrocapVideoFormat& lastProcessorTarget() const noexcept
    {
        return m_lastProcessorTarget;
    }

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
    [[nodiscard]] HydrocapFakeVideoEncoder* lastVideoEncoder() const noexcept { return m_last; }

    /**
     * @brief 最近一次造出的音频编码器。
     * @return 裸指针，仅供测试检查；会话析构后失效。
     */
    [[nodiscard]] HydrocapFakeAudioEncoder* lastAudioEncoder() const noexcept { return m_lastAudio; }

private:
    HydrocapEventLog* m_log{nullptr};                  /**< 事件日志，线程安全由日志自己保证。 */
    std::chrono::milliseconds m_audioEncodeDelay{0}; /**< 造音频编码器时套用的编码延迟。 */
    std::atomic<int> m_processorCreated{0};          /**< 造过的处理器数量。 */
    std::atomic<int> m_mixerCreated{0};              /**< 造过的混音器数量。 */
    const HydrocapFakeAudioMixer* m_lastMixer{nullptr}; /**< 最后一次造出的混音器（不持有）。 */
    media::HydrocapVideoFormat m_lastProcessorTarget{}; /**< 最近一次的目标格式。 */
    HydrocapFakeVideoEncoder* m_last{nullptr};         /**< 最近造出的视频编码器。 */
    HydrocapFakeAudioEncoder* m_lastAudio{nullptr};    /**< 最近造出的音频编码器。 */};

/**
 * @brief 封装器工厂替身：造 HydrocapFakeMuxer，并把事件日志接上。
 */
class HydrocapFakeMuxerFactory final : public port::IHydrocapMuxerFactory {
public:
    /**
     * @brief 造一个假封装器。
     * @param[in] muxerConfig 封装参数，替身只留存不落盘。
     * @return 成功时携带封装器。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapMuxer>> createMuxer(
        const port::HydrocapMuxerConfig& muxerConfig) override
    {
        auto muxer = std::make_unique<HydrocapFakeMuxer>();
        muxer->setEventLog(m_log);
        muxer->setThreadLog(m_threads);
        m_last = muxer.get();
        m_lastConfig = muxerConfig;
        muxer->setCreateFileOnOpen(m_createFileOnOpen);
        return std::unique_ptr<port::IHydrocapMuxer>{std::move(muxer)};
    }

    /**
     * @brief 造一个假重封装器。
     * @return 成功时携带重封装器；本替身恒成功，失败由 remuxer 自己的开关模拟。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapRemuxer>> createRemuxer() override
    {
        auto remuxer = std::make_unique<HydrocapFakeRemuxer>();
        remuxer->setEventLog(m_log);
        remuxer->failOnRemux(m_failRemux);
        if (m_rejectRemuxExisting) {
            remuxer->rejectWithExistingTarget(m_remuxOccupant);
        }
        remuxer->setReport(&m_remuxReport);
        m_remuxReport = HydrocapRemuxReport{};
        return std::unique_ptr<port::IHydrocapRemuxer>{std::move(remuxer)};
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
    void setEventLog(HydrocapEventLog* log) noexcept { m_log = log; }

    /**
     * @brief 设置"写包线程"集合。
     * @param[in] threads 目标集合，可为空。
     */
    void setThreadLog(std::set<std::thread::id>* threads) noexcept { m_threads = threads; }

    /**
     * @brief 最近一次造出的封装器。
     * @return 裸指针，仅供测试检查；会话析构后失效。
     */
    [[nodiscard]] HydrocapFakeMuxer* lastMuxer() const noexcept { return m_last; }

    /**
     * @brief 最近一次收到的封装参数（会话解析出的路径在里面）。
     * @return 配置的常引用。
     */
    [[nodiscard]] const port::HydrocapMuxerConfig& lastConfig() const noexcept { return m_lastConfig; }

    /**
     * @brief 最近一次重封装调用的记录。
     * @return 记录的常引用。
     * @note 不返回重封装器指针：会话收尾一结束就销毁它，指针立刻悬空。
     */
    [[nodiscard]] const HydrocapRemuxReport& remuxReport() const noexcept { return m_remuxReport; }

private:
    HydrocapEventLog* m_log{nullptr};            /**< 事件日志，线程安全由日志自己保证。 */
    std::set<std::thread::id>* m_threads{nullptr}; /**< 写包线程集合。 */
    HydrocapFakeMuxer* m_last{nullptr};          /**< 最近造出的封装器。 */
    HydrocapRemuxReport m_remuxReport{};         /**< 最近一次重封装调用记录。 */
    bool m_failRemux{false};                   /**< 之后造出的重封装器是否失败。 */
    bool m_rejectRemuxExisting{false};         /**< 之后造出的重封装器是否报目标已占用。 */
    std::string m_remuxOccupant;               /**< 占用时先写进目标的内容。 */
    bool m_createFileOnOpen{false};            /**< 之后造出的封装器是否真的落盘。 */
    port::HydrocapMuxerConfig m_lastConfig{};    /**< 最近一次封装参数。 */
};

} // namespace hydrocap::test
