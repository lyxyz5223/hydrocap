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
#include <cstdint>
#include <deque>
#include <string>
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
     * @return true 表示 encode 还能被接受（还要看 isDrained）。
     */
    [[nodiscard]] bool isOpen() const noexcept override { return m_open; }

    /**
     * @brief 判断本次编码会话是否已被 flush 结束。
     * @return true 表示 flush 过，encode 会返回 failedPrecondition。
     */
    [[nodiscard]] bool isDrained() const noexcept override { return m_drained; }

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
        m_drained = false;
        record("open");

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
     * @return 成功返回 ok；未打开或已 flush 返回 failedPrecondition；帧非法或格式不符返回 invalidArgument。
     * @note 这里刻意复刻真实现的三个拒绝路径（未开、已冲刷、格式不符）：
     *       替身比接口更宽容，契约测试就会退化成"假实现的行为快照"，真机才炸。
     */
    WpsRecStatus encode(const media::WpsRecVideoFrame& frame, port::IWpsRecPacketSink& sink) override
    {
        if (!m_open) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "encoder not open"};
        }
        if (m_drained) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition,
                                "encoder was flushed; create a new encoder to keep encoding"};
        }
        if (!frame.valid()) {
            return WpsRecStatus{WpsRecErrorCode::InvalidArgument, "invalid frame"};
        }
        if (frame.format() != m_format) {
            return WpsRecStatus{WpsRecErrorCode::InvalidArgument,
                                "frame format does not match the format passed to open()"};
        }

        ++m_encodedFrames;
        record("encode");
        const bool keyframe = ((m_encodedFrames - 1) % m_keyframeInterval) == 0;

        WpsRecStatus status;
        if (m_packetDelay > 0) {
            m_pending.push_back(Pending{frame.pts(), frame.duration(), keyframe});
            // 还在编码器里缓存着的帧，这一帧还没变成包。
            status = static_cast<int>(m_pending.size()) <= m_packetDelay ? WpsRecStatus{}
                                                                        : emitOldest(sink);
        } else {
            status = emit(sink, frame.pts(), frame.duration(), keyframe);
        }
        if (!status.ok()) {
            return status;
        }
        return emitExtraAudio(sink, frame.pts());
    }

    /**
     * @brief 记录一次冲刷并结束编码会话，同时吐出缓存里的帧。
     * @param[in] sink 包出口。
     * @return 未打开返回 failedPrecondition；下游写入失败时原样透出。
     * @note 必须真的置 m_drained：真实现冲刷后拒绝继续编码，替身若仍接受，
     *       契约测试就测不出这个语义（见 docs/06 §9）。
     */
    WpsRecStatus flush(port::IWpsRecPacketSink& sink) override
    {
        if (!m_open) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "encoder not open"};
        }
        ++m_flushCalls;
        // 真编码器 flush 会把缓存里的帧全部吐出来；替身照做，否则延迟模式下
        // 包数会永远比帧数少一截，会话层用例就变成在测替身的缺陷。
        while (!m_pending.empty()) {
            const WpsRecStatus status = emitOldest(sink);
            if (!status.ok()) {
                m_drained = true;
                return status;
            }
        }
        m_drained = true;
        record("flush");
        return WpsRecStatus{};
    }

    /**
     * @brief 关闭编码器，幂等。
     */
    void close() noexcept override
    {
        record("close");
        m_open = false;
        m_drained = false;
        m_pending.clear();
    }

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

    /**
     * @brief 让本对象把生命周期事件写进一份外部日志。
     * @param[in] log 事件日志，可为空表示不记录；生命周期由调用方保证。
     * @note 会话测试靠它断言"停止序列"：flush 必须发生在最后一次 encode 之后、
     *       finalize 之前，且 flush 之后不许再出现 encode。
     */
    void setEventLog(std::vector<std::string>* log) noexcept { m_log = log; }

    /**
     * @brief 让包延迟 frames 帧才吐出来，模拟带重排 / lookahead 的编码器。
     * @param[in] frames 缓存帧数；0 表示逐帧出包（默认，与原行为一致）。
     * @note 有了它才能验证"暂停恢复的接续基准取输入帧而不是输出包"：
     *       编码器一旦有延迟，输出包的 pts 就落后于已经吃进去的帧。
     */
    void setPacketDelay(int frames) noexcept { m_packetDelay = frames; }

    /**
     * @brief 每编码一帧，额外向下游推 count 个音频包。
     * @param[in] count 音频包数量；0 表示不推（默认，与原行为一致）。
     * @note 用途只有一个：S5 之前没有真音频轨，而 `frameCount` / `fps` 在接口里的定义
     *       是"视频帧"——只有让音频包真的流过一次 `routePacket`，才能证明计数口径没把它们
     *       算进去。真实音频轨由 S5 的独立编码器承担，不会走这条路。
     */
    void setExtraAudioPacketsPerFrame(int count) noexcept { m_extraAudioPerFrame = count; }

    /**
     * @brief 让额外推的音频包比同帧视频早或晚多少纳秒。
     * @param[in] offsetNs 相对同帧视频 pts 的偏移，可为负（默认 0）。
     * @note 用来验证"两路各记各的账"：偏移取负时，最后写入的音频包 pts 比视频末帧小，
     *       合并成一个"最后一个包"的记账方式会让进度倒退。
     */
    void setExtraAudioPtsOffsetNs(std::int64_t offsetNs) noexcept { m_extraAudioPtsOffsetNs = offsetNs; }

private:
    /** @brief 一帧被缓存等待出包时的快照。 */
    struct Pending {
        media::WpsRecMediaTime pts;      /**< 该帧的 pts。 */
        media::WpsRecMediaTime duration; /**< 该帧的时长。 */
        bool keyframe{false};            /**< 是否为关键帧。 */
    };

    /**
     * @brief 把一个包推给下游。
     * @param[in] sink     包出口。
     * @param[in] pts      包时间戳。
     * @param[in] duration 包时长。
     * @param[in] keyframe 是否关键帧。
     * @return 下游返回的状态原样透出。
     */
    WpsRecStatus emit(port::IWpsRecPacketSink& sink,
                      media::WpsRecMediaTime pts,
                      media::WpsRecMediaTime duration,
                      bool keyframe)
    {
        auto payload = media::WpsRecFrameBuffer::allocate(32);
        std::fill(payload->data(), payload->data() + payload->size(), std::uint8_t{0xAB});

        const media::WpsRecEncodedPacket packet(
            media::WpsRecMediaKind::Video, 0, payload, payload->size(), pts, pts, duration, keyframe);
        return sink.onPacket(packet);
    }

    /**
     * @brief 吐出缓存里最老的一帧。
     * @param[in] sink 包出口。
     * @return 下游返回的状态原样透出。
     */
    WpsRecStatus emitOldest(port::IWpsRecPacketSink& sink)
    {
        const Pending front = m_pending.front();
        m_pending.pop_front();
        return emit(sink, front.pts, front.duration, front.keyframe);
    }

    /**
     * @brief 按 setExtraAudioPacketsPerFrame 的设置推若干个音频包。
     * @param[in] sink 包出口。
     * @param[in] pts  与当前视频帧相同的 pts（刻意如此：好让用例只测"计数口径"，
     *                 而不是顺带测时间轴）。时长取 21 ms，约等于 48 kHz / 1024 采样。
     *                 需要测"两路时间轴各自记账"时可用 setExtraAudioPtsOffsetNs 挪开。
     * @return 下游返回的状态原样透出。
     */
    WpsRecStatus emitExtraAudio(port::IWpsRecPacketSink& sink, media::WpsRecMediaTime pts)
    {
        const media::WpsRecMediaTime audioPts =
            pts + media::WpsRecMediaTime{m_extraAudioPtsOffsetNs};
        for (int index = 0; index < m_extraAudioPerFrame; ++index) {
            auto payload = media::WpsRecFrameBuffer::allocate(16);
            std::fill(payload->data(), payload->data() + payload->size(), std::uint8_t{0xCD});

            const media::WpsRecEncodedPacket packet(media::WpsRecMediaKind::Audio,
                                                    0,
                                                    payload,
                                                    payload->size(),
                                                    audioPts,
                                                    audioPts,
                                                    media::WpsRecMediaTime{21'000'000},
                                                    false);
            const WpsRecStatus status = sink.onPacket(packet);
            if (!status.ok()) {
                return status;
            }
        }
        return WpsRecStatus{};
    }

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
    bool m_open{false};
    bool m_drained{false}; /**< 是否已 flush；冲刷后不再接受新帧，与真实现一致。 */
    int m_encodedFrames{0};
    int m_flushCalls{0};
    int m_keyframeInterval{1};
    int m_packetDelay{0};          /**< 延迟出包的帧数，0 表示逐帧出包。 */
    int m_extraAudioPerFrame{0};   /**< 每帧额外推出的音频包数，0 表示不推。 */
    std::int64_t m_extraAudioPtsOffsetNs{0}; /**< 音频包 pts 相对同帧视频的偏移。 */
    std::deque<Pending> m_pending; /**< 已编码但还没出包的帧。 */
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
     * @return true 表示 encode 还能被接受（还要看 isDrained）。
     */
    [[nodiscard]] bool isOpen() const noexcept override { return m_open; }

    /**
     * @brief 判断本次编码会话是否已被 flush 结束。
     * @return true 表示 flush 过，encode 会返回 failedPrecondition。
     */
    [[nodiscard]] bool isDrained() const noexcept override { return m_drained; }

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
        m_drained = false;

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
        if (m_drained) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition,
                                "encoder was flushed; create a new encoder to keep encoding"};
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
     * @brief 记录一次冲刷并结束编码会话。
     * @param[in] sink 包出口，替身实现不使用。
     * @return 未打开返回 failedPrecondition，否则 ok。
     * @note 与视频替身保持同一语义；音频编码器（S5）落地后由同一套契约验证。
     */
    WpsRecStatus flush(port::IWpsRecPacketSink& /*sink*/) override
    {
        if (!m_open) {
            return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "encoder not open"};
        }
        m_drained = true;
        return WpsRecStatus{};
    }

    /**
     * @brief 关闭编码器，幂等。
     */
    void close() noexcept override
    {
        m_open = false;
        m_drained = false;
    }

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
    bool m_drained{false}; /**< 是否已 flush；冲刷后不再接受新段，与真实现一致。 */
    int m_encodedFrames{0};
    media::WpsRecAudioFormat m_format{};
    port::WpsRecEncoderConfig m_config{};
    media::WpsRecCodecParameters m_parameters{};
};

} // namespace wpsrec::test
