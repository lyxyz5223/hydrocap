#pragma once

/**
 * @file fakeencoders.h
 * @brief 假编码器：不做真正编码，只把帧的时间戳变成"包"。
 *
 * 用途有两个：
 *   * 跑编码器契约（见 tests/contract/videoencodercontract.cpp）
 *   * 验证"编码器 → 封装器"之间只靠 IHydrocapPacketSink 连接
 *
 * 将来 libavcodec 实现要跑同一套契约，届时把工厂换成真实现即可。
 */

#include "fake/fakeeventlog.h"
#include "hydrocap/port/ihydrocapencoder.h"
#include "hydrocap/port/ihydrocapmediaprocessor.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace hydrocap::test {

/**
 * @brief 视频编码器替身：一帧进、一包出，关键帧间隔固定为 1。
 */
class HydrocapFakeVideoEncoder final : public port::IHydrocapVideoEncoder {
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
    HydrocapStatus open(const media::HydrocapVideoFormat& format,
                      const port::HydrocapEncoderConfig& config) override
    {
        if (m_open) {
            return HydrocapStatus{HydrocapErrorCode::AlreadyExists, "encoder already open"};
        }
        if (!format.valid()) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid video format"};
        }
        m_format = format;
        m_config = config;
        m_open = true;
        m_drained = false;
        record("video:open");

        m_parameters = media::HydrocapCodecParameters{};
        m_parameters.kind = media::HydrocapMediaKind::Video;
        m_parameters.codecId = "fake-h264";
        m_parameters.videoFormat = format;
        m_parameters.timebase = media::g_millisecondTimebase;
        m_parameters.extraData = {std::byte{0x00}, std::byte{0x01}}; // 假 SPS/PPS
        return HydrocapStatus{};
    }

    /**
     * @brief 把一帧伪装成一个包推给下游。
     * @param[in] frame 输入帧。
     * @param[in] sink  包出口。
     * @return 成功返回 ok；未打开或已 flush 返回 failedPrecondition；帧非法或格式不符返回 invalidArgument。
     * @note 这里刻意复刻真实现的三个拒绝路径（未开、已冲刷、格式不符）：
     *       替身比接口更宽容，契约测试就会退化成"假实现的行为快照"，真机才炸。
     */
    HydrocapStatus encode(const media::HydrocapVideoFrame& frame, port::IHydrocapPacketSink& sink) override
    {
        if (!m_open) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "encoder not open"};
        }
        if (m_drained) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                "encoder was flushed; create a new encoder to keep encoding"};
        }
        if (!frame.valid()) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid frame"};
        }
        if (frame.format() != m_format) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                                "frame format does not match the format passed to open()"};
        }

        ++m_encodedFrames;
        record("video:encode");
        const bool keyframe = ((m_encodedFrames - 1) % m_keyframeInterval) == 0;

        HydrocapStatus status;
        if (m_packetDelay > 0) {
            m_pending.push_back(Pending{frame.pts(), frame.duration(), keyframe});
            // 还在编码器里缓存着的帧，这一帧还没变成包。
            status = static_cast<int>(m_pending.size()) <= m_packetDelay ? HydrocapStatus{}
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
    HydrocapStatus flush(port::IHydrocapPacketSink& sink) override
    {
        if (!m_open) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "encoder not open"};
        }
        ++m_flushCalls;
        // 真编码器 flush 会把缓存里的帧全部吐出来；替身照做，否则延迟模式下
        // 包数会永远比帧数少一截，会话层用例就变成在测替身的缺陷。
        while (!m_pending.empty()) {
            const HydrocapStatus status = emitOldest(sink);
            if (!status.ok()) {
                m_drained = true;
                return status;
            }
        }
        m_drained = true;
        record("video:flush");
        return HydrocapStatus{};
    }

    /**
     * @brief 关闭编码器，幂等。
     */
    void close() noexcept override
    {
        record("video:close");
        m_open = false;
        m_drained = false;
        m_pending.clear();
    }

    /**
     * @brief 取参数集。
     * @return 打开时伪造的参数集。
     */
    [[nodiscard]] const media::HydrocapCodecParameters& parameters() const noexcept override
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
     *       finalize 之前，且 flush 之后不许再出现 encode。日志本身要线程安全——
     *       会话里视频在调用方线程编码、音频在采集线程编码，两条线共用这一份日志。
     */
    void setEventLog(HydrocapEventLog* log) noexcept { m_log = log; }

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
        media::HydrocapMediaTime pts;      /**< 该帧的 pts。 */
        media::HydrocapMediaTime duration; /**< 该帧的时长。 */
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
    HydrocapStatus emit(port::IHydrocapPacketSink& sink,
                      media::HydrocapMediaTime pts,
                      media::HydrocapMediaTime duration,
                      bool keyframe)
    {
        auto payload = media::HydrocapFrameBuffer::allocate(32);
        std::fill(payload->data(), payload->data() + payload->size(), std::uint8_t{0xAB});

        const media::HydrocapEncodedPacket packet(
            media::HydrocapMediaKind::Video, 0, payload, payload->size(), pts, pts, duration, keyframe);
        return sink.onPacket(packet);
    }

    /**
     * @brief 吐出缓存里最老的一帧。
     * @param[in] sink 包出口。
     * @return 下游返回的状态原样透出。
     */
    HydrocapStatus emitOldest(port::IHydrocapPacketSink& sink)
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
    HydrocapStatus emitExtraAudio(port::IHydrocapPacketSink& sink, media::HydrocapMediaTime pts)
    {
        const media::HydrocapMediaTime audioPts =
            pts + media::HydrocapMediaTime{m_extraAudioPtsOffsetNs};
        for (int index = 0; index < m_extraAudioPerFrame; ++index) {
            auto payload = media::HydrocapFrameBuffer::allocate(16);
            std::fill(payload->data(), payload->data() + payload->size(), std::uint8_t{0xCD});

            const media::HydrocapEncodedPacket packet(media::HydrocapMediaKind::Audio,
                                                    0,
                                                    payload,
                                                    payload->size(),
                                                    audioPts,
                                                    audioPts,
                                                    media::HydrocapMediaTime{21'000'000},
                                                    false);
            const HydrocapStatus status = sink.onPacket(packet);
            if (!status.ok()) {
                return status;
            }
        }
        return HydrocapStatus{};
    }

    /**
     * @brief 记录一条生命周期事件。
     * @param[in] event 事件名，带 `video:` 前缀：多路编码器与封装器共用一份日志时，
     *                  只有名字能确定"这条事件出自谁"。加锁与异常处理都在日志内部。
     */
    void record(const char* event) const noexcept
    {
        if (m_log != nullptr) {
            m_log->record(event);
        }
    }

    HydrocapEventLog* m_log{nullptr}; /**< 事件日志，可为空，由日志自己保证线程安全。 */
    bool m_open{false};
    bool m_drained{false}; /**< 是否已 flush；冲刷后不再接受新帧，与真实现一致。 */
    int m_encodedFrames{0};
    int m_flushCalls{0};
    int m_keyframeInterval{1};
    int m_packetDelay{0};          /**< 延迟出包的帧数，0 表示逐帧出包。 */
    int m_extraAudioPerFrame{0};   /**< 每帧额外推出的音频包数，0 表示不推。 */
    std::int64_t m_extraAudioPtsOffsetNs{0}; /**< 音频包 pts 相对同帧视频的偏移。 */
    std::deque<Pending> m_pending; /**< 已编码但还没出包的帧。 */
    media::HydrocapVideoFormat m_format{};
    port::HydrocapEncoderConfig m_config{};
    media::HydrocapCodecParameters m_parameters{};
};

/**
 * @brief 视频处理器替身：只把宽高改成目标值，像素内容原样引用。
 * @note 它不真的缩放（那要 sws_scale，见 `tests/codec/testlibavscaler.cpp`）。这里要验的
 *       是**会话层的接线**：插不插处理器、插了之后编码器收到的是不是目标尺寸。
 *       内容原样引用还有个好处：下游能断言"帧确实被透传过一次"而不必比像素。
 * @warning 输出帧的平面视图仍指向**输入帧的内存**，所以它只在"输入还活着"的同步链路上
 *          成立。这与真实处理器"新分配一块内存"不同；会话层的路径是同步的，够用。
 */
class HydrocapFakeVideoProcessor final : public port::IHydrocapVideoProcessor {
public:
    /**
     * @brief 构造。
     * @param[in] width  目标宽。
     * @param[in] height 目标高。
     */
    HydrocapFakeVideoProcessor(std::int32_t width, std::int32_t height)
        : m_targetWidth(width)
        , m_targetHeight(height)
    {
    }

    /**
     * @brief 处理器名。
     * @return "fake-scale"。
     */
    [[nodiscard]] std::string_view name() const noexcept override { return "fake-scale"; }

    /**
     * @brief 换宽高后交给下游。
     * @param[in]  in  输入帧。
     * @param[out] out 输出出口。
     * @return 成功返回 ok；输入帧非法返回 invalidArgument。
     */
    HydrocapStatus process(const media::HydrocapVideoFrame& in,
                         port::IHydrocapVideoFrameSink& out) override
    {
        if (!in.valid()) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid frame"};
        }
        ++m_processed;

        media::HydrocapVideoFormat format = in.format();
        format.width = m_targetWidth;
        format.height = m_targetHeight;

        std::array<media::HydrocapPlaneView, media::g_maxVideoPlanes> planes{};
        const std::span<const media::HydrocapPlaneView> source = in.planes();
        const std::size_t count = std::min(source.size(), planes.size());
        std::copy_n(source.begin(), count, planes.begin());

        const media::HydrocapVideoFrame scaled(format, in.pts(), in.buffer(), planes, count,
                                             in.duration());
        return out.onVideoFrame(scaled);
    }

    /**
     * @brief 预判输出格式。
     * @param[in] in 输入格式。
     * @return 宽高换成目标值的格式。
     */
    [[nodiscard]] media::HydrocapVideoFormat outputFormat(
        const media::HydrocapVideoFormat& in) const override
    {
        media::HydrocapVideoFormat out = in;
        out.width = m_targetWidth;
        out.height = m_targetHeight;
        return out;
    }

    /**
     * @brief 处理过几帧。
     * @return 计数。
     */
    [[nodiscard]] int processed() const noexcept { return m_processed; }

private:
    std::int32_t m_targetWidth{0};  /**< 目标宽。 */
    std::int32_t m_targetHeight{0}; /**< 目标高。 */
    int m_processed{0};             /**< 处理过的帧数。 */
};

/**
 * @brief 音频混音替身：逐样本相加（s16）再乘各自增益，输出固定 48k/立体声。
 * @note 它**不做时间轴对齐**——那部分是混音器的核心逻辑，在
 *       `codec/hydrocaplibavaudiomixer.cpp`，由 `tests/codec/testlibavaudiomixer.cpp` 用真
 *       数据验。替身的存在只为让会话层能跑通"两路 → 一个编码器"这条接线，
 *       所以它假定输入已经是 48k/立体声/s16，不做重采样。
 */
class HydrocapFakeAudioMixer final : public port::IHydrocapAudioProcessor {
public:
    /**
     * @brief 构造。
     * @param[in] inputs 每路的增益与标签，路数由向量长度决定（至少 1 路）。
     */
    explicit HydrocapFakeAudioMixer(std::vector<port::HydrocapMixerInput> inputs)
        : m_inputs(std::move(inputs)), m_seen(m_inputs.size(), false)
    {
    }

    /**
     * @brief 处理器名。
     * @return "fake-mix"。
     */
    [[nodiscard]] std::string_view name() const noexcept override { return "fake-mix"; }

    /**
     * @brief 指定当前调用属于哪一路。
     * @param[in] index 路号。
     */
    void setCurrentInput(std::size_t index) noexcept override
    {
        if (!m_inputs.empty()) {
            m_current = std::min(index, m_inputs.size() - 1);
        }
    }

    /**
     * @brief 把这一路累加进混音缓冲，并输出"凑齐的最小长度"。
     * @param[in]  in  该路的一段音频。
     * @param[out] out 输出出口。
     * @return 成功返回 ok；输入非法返回 invalidArgument。
     */
    HydrocapStatus process(const media::HydrocapAudioFrame& in,
                         port::IHydrocapAudioFrameSink& out) override
    {
        if (!in.valid()) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid audio frame"};
        }
        m_lastFormat = in.format();
        const std::size_t frames = static_cast<std::size_t>(in.frameCount());
        const std::size_t channels = in.format().channels;
        if (m_mixed.size() < frames * channels) {
            m_mixed.resize(frames * channels, 0);
        }

        const float gain = static_cast<float>(m_inputs[m_current].gain);
        const auto* samples = reinterpret_cast<const std::int16_t*>(in.data());
        for (std::size_t f = 0; f < frames; ++f) {
            for (std::size_t c = 0; c < channels; ++c) {
                const std::size_t index = f * channels + c;
                m_mixed[index] = std::clamp(
                    m_mixed[index] + static_cast<float>(samples[index]) / 32768.0F * gain, -1.0F,
                    1.0F);
            }
        }
        ++m_blocks;
        // "凑齐"的判据是**每一路都来过了**，不是"块数是路数的整数倍"。
        //
        // 早先写 `m_blocks % 2 != 0` 就返回：一路连着来两块时会把它当成"凑齐"，
        // 于是拿同一路的数据混两遍、另一路一次没参与——跟注释描述完全不是一回事。
        // 用按路标记的位图，来一路置一位，全置满才算凑齐。
        m_seen[m_current] = true;
        const bool allSeen =
            std::all_of(m_seen.begin(), m_seen.begin() + m_inputs.size(),
                        [](bool seen) { return seen; });
        if (!allSeen) {
            return HydrocapStatus{};
        }
        std::fill(m_seen.begin(), m_seen.end(), false);

        auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(frames * channels * 2);
        auto* target = reinterpret_cast<std::int16_t*>(buffer->data());
        for (std::size_t i = 0; i < frames * channels; ++i) {
            target[i] = static_cast<std::int16_t>(std::lround(m_mixed[i] * 32767.0F));
        }
        const media::HydrocapAudioFormat format = in.format();
        const media::HydrocapAudioFrame mixed(format, in.pts(), buffer,
                                            static_cast<std::int64_t>(frames));
        std::fill(m_mixed.begin(), m_mixed.end(), 0.0F);
        return out.onAudioFrame(mixed);
    }

    /**
     * @brief 预判输出格式。
     * @param[in] in 输入格式。
     * @return 原样返回（替身不重采样）。
     */
    [[nodiscard]] media::HydrocapAudioFormat outputFormat(
        const media::HydrocapAudioFormat& in) const override
    {
        return in;
    }

    /**
     * @brief 记录每路的启动时刻，供"对齐是否被调用"的断言使用。
     * @param[in] startTimesNs 每路时刻。
     */
    void setInputStartTimes(const std::vector<std::int64_t>& startTimesNs) override
    {
        m_startTimes = startTimesNs;
    }

    /**
     * @brief 取会话层报上来的启动时刻。
     * @return 每路时刻；没设置过为空。
     */
    [[nodiscard]] const std::vector<std::int64_t>& startTimes() const noexcept
    {
        return m_startTimes;
    }

    /**
     * @brief 输出过几块。
     * @return 计数。
     */
    [[nodiscard]] int mixedBlocks() const noexcept
    {
        return m_inputs.empty() ? 0 : m_blocks / static_cast<int>(m_inputs.size());
    }

    /**
     * @brief 暂停恢复后重整状态：清掉"哪一路已经来过"的标记与启动时刻。
     * @note 替身不复刻混音器的定位算术，但"恢复后必须重置"这一点要能被断言——
     *       所以这里计数，让用例能验会话层确实调过。
     */
    void resetForResume() override
    {
        ++m_resetCount;
        m_startTimes.clear();
        std::fill(m_seen.begin(), m_seen.end(), false);
        std::fill(m_mixed.begin(), m_mixed.end(), 0.0F);
    }

    /**
     * @brief 收尾：把攒着的块交出去。
     * @param[out] out 输出出口。
     * @note 替身只在"所有路都来过"时输出，与真混音器一致；收尾时如果还有没凑齐的块，
     *       就把已累加的部分交出去，这样会话层的 flush 调用能被验证到。
     */
    HydrocapStatus flush(port::IHydrocapAudioFrameSink& out) override
    {
        ++m_flushCount;
        const bool anySeen =
            std::any_of(m_seen.begin(), m_seen.begin() + m_inputs.size(),
                        [](bool seen) { return seen; });
        if (!anySeen) {
            return HydrocapStatus{};
        }
        std::fill(m_seen.begin(), m_seen.end(), false);

        // **必须真的调 sink**。早先这里只清标记就返回，于是"flush 在持着非递归
        // 流水线锁时回调进 encodeAudioFrame"这条死锁路径被完全瞒过了：
        // 用例全绿，真实现（hydrocaplibavaudiomixer.cpp 的 `out.onAudioFrame(mixed)`）
        // 一跑就挂。替身是观测工具，不能比真实现"少走一步"还声称在测会话层。
        // **声道数必须跟着格式走**，否则缓冲与帧声明不一致、`valid()` 直接判非法：
        // 早先这里写的是 `m_inputs.empty() ? 1U : 1U`（两个分支一样，明显是笔误），
        // 缓冲按单声道分配 480*1*2 = 960 字节，而帧声明成 m_lastFormat（测试里是
        // 48 kHz 立体声、每帧 4 字节 = 1920 字节）→ 半分缓冲。
        // 这帧经 MixedAudioSink 进 encodeAudioFrame，替身编码器第一道就是 frame.valid()，
        // 直接回 InvalidArgument → recordError → 整段录制判失败、产物只剩 .part。
        // 用例当时没炸，是因为会话测试里两路总是成对交块、收尾时 anySeen 恰好为 false。
        //
        // 格式无效（一次 process 都没来过）时退成单声道：此时帧本身就不合法，
        // 尺寸对得上只是为了让下游的报错落在"格式无效"上，而不是"缓冲不够"。
        const media::HydrocapAudioFormat format = m_lastFormat;
        const std::size_t channels =
            format.valid() ? static_cast<std::size_t>(format.channels) : 1U;
        auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(
            static_cast<std::size_t>(g_flushFrames) * channels * 2);
        auto* target = reinterpret_cast<std::int16_t*>(buffer->data());
        for (std::size_t i = 0; i < static_cast<std::size_t>(g_flushFrames) * channels; ++i) {
            // m_mixed 的长度是"最近一次输入块"决定的，不一定有 g_flushFrames 那么长；
            // 超出的部分按 0（静音）取，不让替身自己踩越界。
            const float value = i < m_mixed.size() ? std::min(m_mixed[i], 1.0F) : 0.0F;
            target[i] = static_cast<std::int16_t>(std::lround(value * 32767.0F));
        }
        const media::HydrocapAudioFrame mixed(format, media::HydrocapMediaTime{0}, buffer,
                                            g_flushFrames);
        // 与真实现一致：交出去之后把累加区清掉，否则下一次会叠加上一块的残留再钳位。
        std::fill(m_mixed.begin(), m_mixed.end(), 0.0F);
        return out.onAudioFrame(mixed);
    }

    /**
     * @brief flush() 被调用过几次。
     * @return 计数。
     */
    [[nodiscard]] int flushCount() const noexcept { return m_flushCount; }

    /**
     * @brief resetForResume() 被调用过几次。
     * @return 计数。
     */
    [[nodiscard]] int resetCount() const noexcept { return m_resetCount; }

private:
    /** @brief flush 交尾巴时用的块长度（采样数）。替身不追踪真实剩余量，给个固定值即可。 */
    static constexpr std::int64_t g_flushFrames = 480;

    std::vector<port::HydrocapMixerInput> m_inputs; /**< 每路的增益。 */
    media::HydrocapAudioFormat m_lastFormat;        /**< 最近一次输入格式，flush 复用。 */
    std::vector<float> m_mixed;                   /**< 累加区。 */
    std::size_t m_current{0};                     /**< 当前路号。 */
    int m_blocks{0};                              /**< 收到的块数。 */
    int m_resetCount{0};                          /**< resetForResume 被调用次数。 */
    int m_flushCount{0};                          /**< flush 被调用次数。 */
    std::vector<std::int64_t> m_startTimes;       /**< 会话层报上来的启动时刻。 */
    std::vector<bool> m_seen;                     /**< 每路是否已经来过了，长度同 m_inputs。 */
};

/**
 * @brief 音频编码器替身：一段进、一包出。
 */
class HydrocapFakeAudioEncoder final : public port::IHydrocapAudioEncoder {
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
    HydrocapStatus open(const media::HydrocapAudioFormat& format,
                      const port::HydrocapEncoderConfig& config) override
    {
        if (m_open) {
            return HydrocapStatus{HydrocapErrorCode::AlreadyExists, "encoder already open"};
        }
        if (!format.valid()) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid audio format"};
        }
        m_format = format;
        m_config = config;
        m_open = true;
        m_drained = false;

        m_parameters = media::HydrocapCodecParameters{};
        m_parameters.kind = media::HydrocapMediaKind::Audio;
        m_parameters.codecId = "fake-aac";
        m_parameters.audioFormat = format;
        m_parameters.timebase = media::g_millisecondTimebase;
        m_parameters.extraData = {std::byte{0x12}, std::byte{0x10}}; // 假 AudioSpecificConfig
        record("audio:open");
        return HydrocapStatus{};
    }

    /**
     * @brief 把一段音频伪装成一个包推给下游。
     * @param[in] frame 输入帧。
     * @param[in] sink  包出口。
     * @return 成功返回 ok；未打开返回 failedPrecondition；帧非法返回 invalidArgument。
     */
    HydrocapStatus encode(const media::HydrocapAudioFrame& frame, port::IHydrocapPacketSink& sink) override
    {
        if (!m_open) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "encoder not open"};
        }
        if (m_drained) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                                "encoder was flushed; create a new encoder to keep encoding"};
        }
        if (!frame.valid()) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid frame"};
        }
        if (frame.format() != m_format) {
            // 与视频替身同一判据：中途换采样率/声道会让下游收到与流描述不符的音频。
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument,
                                "frame format does not match the format passed to open()"};
        }

        ++m_encodedFrames;
        if (m_encodeDelay.count() > 0) {
            // 拖慢编码，把"预热信号放早了"从偶发变成必然：会话若在编码之前放信号，
            // start() 就会在首块还没落盘时返回。
            std::this_thread::sleep_for(m_encodeDelay);
        }
        auto payload = media::HydrocapFrameBuffer::allocate(16);
        std::fill(payload->data(), payload->data() + payload->size(), std::uint8_t{0xCD});

        // 采集端只在拿到硬件时间戳时才填 duration；没填时按采样数推算，
        // 否则会话的尾包补足会拿到 0，产物时长少一格。
        const media::HydrocapMediaTime duration =
            frame.duration().count() > 0 ? frame.duration() : frame.durationFromSamples();

        // 流号填 0 而不是 1：编码器只知道自己那一路的**局部**编号（真 AAC 编码器的
        // m_streamIndex 也是从 0 起，见 hydrocaplibavaudioencoder.cpp），改成容器里的
        // 全局索引是会话 routePacket 的活。这里若直接填 1，会话照抄一遍也还是 1，
        // `AudioPacketsGoToTheirOwnStream` 就变成"断言替身自己填的数"，测不出改写逻辑。
        const media::HydrocapEncodedPacket packet(media::HydrocapMediaKind::Audio,
                                                0,
                                                payload,
                                                payload->size(),
                                                frame.pts(),
                                                frame.pts(),
                                                duration,
                                                true);
        record("audio:encode");
        return sink.onPacket(packet);
    }

    /**
     * @brief 记录一次冲刷并结束编码会话。
     * @param[in] sink 包出口，替身实现不使用。
     * @return 未打开返回 failedPrecondition，否则 ok。
     * @note 与视频替身保持同一语义；音频编码器（S5）落地后由同一套契约验证。
     */
    HydrocapStatus flush(port::IHydrocapPacketSink& /*sink*/) override
    {
        if (!m_open) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "encoder not open"};
        }
        m_drained = true;
        record("audio:flush");
        return HydrocapStatus{};
    }

    /**
     * @brief 关闭编码器，幂等。
     * @note 无条件记事件，与视频替身一致：替身是观测工具，不是语义模型。
     *       若只在 m_open 时记录，"关一个从没打开的编码器""close 被调两次"
     *       在音频侧就看不见了，断言也就少了一双眼睛。
     */
    void close() noexcept override
    {
        record("audio:close");
        m_open = false;
        m_drained = false;
    }

    /**
     * @brief 取参数集。
     * @return 打开时伪造的参数集。
     */
    [[nodiscard]] const media::HydrocapCodecParameters& parameters() const noexcept override
    {
        return m_parameters;
    }

    /**
     * @brief 让本对象把生命周期事件写进一份外部日志。
     * @param[in] log 事件日志，可为空表示不记录；生命周期由调用方保证。
     * @note 事件名带 "audio:" 前缀：两路编码器共用一份日志时，断言才能分清是谁的 flush。
     *       这份日志会被三条线程同时写（调用方编码视频、采集线程编码音频、写盘线程收包），
     *       所以它必须是线程安全的类型，不能是裸的 vector。
     */
    void setEventLog(HydrocapEventLog* log) noexcept { m_log = log; }

    /**
     * @brief 测试钩子：让每次 encode 先等一段时间。
     * @param[in] delay 等待时长，0 表示不等待（默认，与原行为一致）。
     * @note 用途只有一个：把"预热信号必须放在编码之后"变成必然成立的断言。
     *       编码一慢，如果会话还在编码之前放信号，start() 就会在首块没处理完时返回。
     * @warning 这段等待睡在 encode() 里，而 encode() 是持音频流水线锁被调用的，所以它也会
     *          拖慢 stop() 的音频 flush/close（要等这把锁）。目前只有一条用例用它，
     *          不影响别的用例；复用前先想清楚"整条流水线都被拖慢"是不是你要的。
     */
    void setEncodeDelay(std::chrono::milliseconds delay) noexcept { m_encodeDelay = delay; }

    /**
     * @brief 记录一条生命周期事件。
     * @param[in] event 事件名，带 `audio:` 前缀。
     */
    void record(const char* event) const noexcept
    {
        if (m_log != nullptr) {
            m_log->record(event);
        }
    }

private:
    HydrocapEventLog* m_log{nullptr}; /**< 事件日志，可为空，由日志自己保证线程安全。 */
    bool m_open{false};
    bool m_drained{false}; /**< 是否已 flush；冲刷后不再接受新段，与真实现一致。 */
    int m_encodedFrames{0};
    std::chrono::milliseconds m_encodeDelay{0}; /**< 每次 encode 的等待时长，0 表示不等。 */
    media::HydrocapAudioFormat m_format{};
    port::HydrocapEncoderConfig m_config{};
    media::HydrocapCodecParameters m_parameters{};
};

} // namespace hydrocap::test
