#include "codec/hydrocaplibavaudiomixer.h"

#include "hydrocap/media/hydrocapframebuffer.h"

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libswresample/swresample.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/samplefmt.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace hydrocap::codec {
namespace {

/**
 * @brief 混音器内部使用的输出采样格式。
 * @note 用 s16 而不是 float：输出直接进 AAC 编码器，工程内的音频格式枚举里 s16 是
 *       WASAPI 共享模式的常见格式，中间再转一次 float 只多一次拷贝。
 *       **混音本身在 float 域做**（见 mixInto），s16 只用于最终输出与缓冲。
 */
constexpr media::HydrocapSampleFormat g_outputSampleFormat = media::HydrocapSampleFormat::S16;

/**
 * @brief 单路暂存区的上限（字节）。
 *
 * 为什么需要上限：`pending` 只在"各路都已定位"之后才会被消费。若某一路设备打开成功
 * 却一直不交帧（或交得极慢），另一路就会无休止地往里塞——48 kHz 立体声 s16 是
 * 192 KB/s，10 分钟约 115 MB，直接顶 FR-B1-6 的内存约束，而且**没有任何报错**，
 * 用户只看到"视频没声音"。
 *
 * 取 16 MB ≈ 约 87 秒的单路缓冲：正常录制里各路都持续交付，pending 只有几百毫秒的
 * 深度，远达不到这个量；一旦达到，说明另一路确实没在供数，此时宁可报错也不能
 * 让内存无限涨下去。
 */
constexpr std::size_t g_maxPendingBytes = 16U * 1024U * 1024U;

/**
 * @brief 取 libav 的错误描述。
 */
std::string avErrorText(int code)
{
    char buffer[AV_ERROR_MAX_STRING_SIZE]{};
    if (av_strerror(code, buffer, sizeof(buffer)) < 0) {
        return "unknown libav error";
    }
    return buffer;
}

/**
 * @brief 工程枚举 → libav 采样格式。
 * @param[in] format 工程枚举。
 * @return libav 格式；不认识时 AV_SAMPLE_FMT_NONE。
 */
AVSampleFormat toAvSampleFormat(media::HydrocapSampleFormat format) noexcept
{
    switch (format) {
    case media::HydrocapSampleFormat::U8: return AV_SAMPLE_FMT_U8;
    case media::HydrocapSampleFormat::S16: return AV_SAMPLE_FMT_S16;
    case media::HydrocapSampleFormat::S24: return AV_SAMPLE_FMT_S32; // s24 在 libav 里按 32 位容器装
    case media::HydrocapSampleFormat::S32: return AV_SAMPLE_FMT_S32;
    case media::HydrocapSampleFormat::F32: return AV_SAMPLE_FMT_FLT;
    case media::HydrocapSampleFormat::F64: return AV_SAMPLE_FMT_DBL;
    }
    return AV_SAMPLE_FMT_NONE;
}

/**
 * @brief 读一个样本并归一化到 [-1, 1]。
 * @param[in] data   样本地址。
 * @param[in] format 采样格式。
 * @return 归一化样本值。
 */
float readSample(const std::uint8_t* data, media::HydrocapSampleFormat format) noexcept
{
    switch (format) {
    case media::HydrocapSampleFormat::U8: {
        // 无符号 8 位以 128 为零点：先减去中点再缩放。
        const auto value = static_cast<int>(*data) - 128;
        return static_cast<float>(value) / 128.0F;
    }
    case media::HydrocapSampleFormat::S16: {
        std::int16_t value = 0;
        std::memcpy(&value, data, sizeof(value));
        return static_cast<float>(value) / 32768.0F;
    }
    case media::HydrocapSampleFormat::S24: {
        // 24 位样本装在 32 位容器的高 24 位（libav 的 S32 约定是左对齐）。
        std::int32_t value = 0;
        std::memcpy(&value, data, sizeof(value));
        return static_cast<float>(value) / 2147483648.0F;
    }
    case media::HydrocapSampleFormat::S32: {
        std::int32_t value = 0;
        std::memcpy(&value, data, sizeof(value));
        return static_cast<float>(value) / 2147483648.0F;
    }
    case media::HydrocapSampleFormat::F32: {
        float value = 0.0F;
        std::memcpy(&value, data, sizeof(value));
        return value;
    }
    case media::HydrocapSampleFormat::F64: {
        double value = 0.0;
        std::memcpy(&value, data, sizeof(value));
        return static_cast<float>(value);
    }
    }
    return 0.0F;
}

/**
 * @brief 把一个混音结果限幅写回 s16。
 * @param[in]  value 浮点样本，可能超出 [-1, 1]。
 * @param[out] out   目标地址。
 * @note 削波用硬限幅而不是软压缩：FR-B3-7 要求"削波时限幅而不是爆音"，硬限幅把溢出
 *       钉在满刻度，听感上是一点失真但不会变成刺耳的数字噪声；软压缩会改变音量包络，
 *       录会议语音时反而更怪。
 * @note 缩放系数与 readSample 保持**同一套**：读用 /32768、写用 ×32768 再夹到
 *       [-32768, 32767]。早先写用 ×32767，与读不对称，往返一次就有约 −0.003 dB 的
 *       系统性衰减；虽然听不出来，但同一份代码里两个尺度会让人怀疑别处也算错了。
 */
void writeSample(float value, std::uint8_t* out) noexcept
{
    const float clamped = std::clamp(value, -1.0F, 1.0F);
    const long rounded = std::lround(clamped * 32768.0F);
    const auto scaled = static_cast<std::int16_t>(std::clamp<long>(rounded, -32768L, 32767L));
    std::memcpy(out, &scaled, sizeof(scaled));
}

} // namespace

media::HydrocapAudioFormat mixedAudioFormat() noexcept
{
    media::HydrocapAudioFormat format;
    format.sampleRate = 48000;
    format.channels = 2;
    format.sampleFormat = g_outputSampleFormat;
    format.layout = media::HydrocapChannelLayout::Stereo;
    return format;
}

/**
 * @brief 一路输入的运行状态。
 */
struct HydrocapLibavAudioMixer::InputState {
    port::HydrocapMixerInput config{};     /**< 增益与标签。 */
    SwrContext* swr{nullptr};           /**< 重采样到输出格式的上下文。 */
    media::HydrocapAudioFormat format{};  /**< 建 swr 时的输入格式，变了就重建。 */
    std::vector<std::uint8_t> pending;  /**< 已重采样但还没被混走的数据（交错 s16）。 */
    /**
     * @brief pending 里已被混走、但还没从数组头部丢弃的字节数。
     * @note 用"读偏移 + 集中丢弃"代替每块 erase：erase 会搬移整个剩余缓冲，
     *       长录制下每块都是一次 O(n) memmove。缓冲超过两倍块大小时才真正丢弃一次。
     */
    std::size_t consumedBytes{0};
    bool positioned{false};             /**< 是否已经在这条时间轴上找到位置。 */
    std::int64_t cursor{0};             /**< 这一路下一个样本在时间轴上的位置（采样序号）。 */
    /**
     * @brief 本路**第一块**的 pts。
     * @note 必须在收到首块时就锁定，不能等定位时再取：定位可能被推迟到
     *       `setInputStartTimes()` 到达之后，那时已经收到第 N 块了，拿它的 pts
     *       当基准会把前 N-1 块的偏移重复计入。
     *       用途只有一处：本路首块不一定从时间轴 0 开始（采集源首次交付的块可能
     *       已经过了一段），要靠它把这一段补进 cursor。
     */
    std::int64_t firstPtsNs{0};
    bool hasFirstPts{false};            /**< firstPtsNs 是否已锁定。 */
};

struct HydrocapLibavAudioMixer::Impl {
    mutable std::mutex mutex;              /**< 各路采集线程并发进入 process 时的串行化。 */
    std::vector<InputState> inputs;        /**< 各路的运行状态。 */
    std::int64_t emitted{0};               /**< 已输出样本数（每声道），只在持锁时写。 */
    /**
     * @brief 时间轴原点（ns）；-1 表示还没定。
     * @note 取"第一块喂进来的数据"的 pts，只在真正放行时锁定。
     */
    std::int64_t originNs{-1};
    std::int64_t earliestStartNs{0};       /**< 各路里最早的那个启动时刻，作为对齐基准。 */
    /**
     * @brief 启动时刻是否已由调用方补齐。
     * @note 这是 P0「启动时刻时序」的核心开关。
     *
     * 接口契约（ihydrocapmediaprocessor.h:123）要求"必须在第一块数据到达之前调用"，
     * 但会话层做不到：它必须 `start()` 采集源之后才知道真实时刻，而采集线程
     * 在 `start()` 里就可能开始交付。
     *
     * 既然调用方保证不了，处理器就得自己容错：**时刻没到齐之前不定位、不输出**，
     * 数据先攒在 pending 里。时刻到了再统一按它定位并放行。
     * 这样无论调用方是"先给时刻再灌数据"还是"先灌数据再给时刻"，结果都一样。
     *
     * 不这么做会怎样：第二路在时刻到达前交了首块，它按 startedAtNs(0) - 基准(0)
     * 算出 cursor = 0，与第一路完全重叠，启动差整段丢失；而且这段错位数据一旦
     * 被混出去进了编码器，事后再补时刻也修不回来。
     */
    bool startTimesKnown{false};
    /**
     * @brief 当前调用属于哪一路。
     * @note 用 thread_local 而不是成员变量：各路是不同线程，成员变量会被另一路覆盖；
     *       process() 全程持锁，同线程内的两次调用是串行的，thread_local 同样成立。
     */
    static thread_local std::size_t currentInput;
};

thread_local std::size_t HydrocapLibavAudioMixer::Impl::currentInput = 0;

HydrocapLibavAudioMixer::HydrocapLibavAudioMixer(std::vector<port::HydrocapMixerInput> inputs)
    : m_impl(std::make_unique<Impl>())
{
    m_impl->inputs.resize(inputs.size());
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        m_impl->inputs[i].config = inputs[i];
    }
    // 构造参数里的 startedAtNs 只是"将来会被覆盖的预置值"，**不算真实时刻**：
    // 会话层要先 start() 采集源才知道真实时刻，所以真实值由 setInputStartTimes() 补。
    //
    // 关键：不把构造函数当成"已声明"。只要 setInputStartTimes() 没被调用过，
    // startTimesKnown 就是 false，混音器只攒数据、不定位、不输出。
    // 于是"调用方没告诉我们两路各从几点开始"这个状态永远不会被误当成"两路同时开始"。
}

HydrocapLibavAudioMixer::~HydrocapLibavAudioMixer()
{
    for (auto& input : m_impl->inputs) {
        if (input.swr != nullptr) {
            swr_free(&input.swr);
        }
    }
}

media::HydrocapAudioFormat HydrocapLibavAudioMixer::outputFormat(
    const media::HydrocapAudioFormat& /*in*/) const
{
    // 恒定的输出格式：不随输入变。会话层正是靠这一点把编码器参数写死。
    return mixedAudioFormat();
}

void HydrocapLibavAudioMixer::setCurrentInput(std::size_t index) noexcept
{
    const std::size_t count = m_impl->inputs.size();
    // 0 路时没有"最后一路"可夹（count - 1 会下溢），直接保留 0；反正 process() 会拒绝。
    Impl::currentInput = count == 0 ? 0 : std::min(index, count - 1);
}

void HydrocapLibavAudioMixer::setInputStartTimes(const std::vector<std::int64_t>& startTimesNs)
{
    const std::lock_guard<std::mutex> lock(m_impl->mutex);
    std::int64_t earliest = 0;
    bool hasStart = false;
    for (std::size_t i = 0; i < m_impl->inputs.size() && i < startTimesNs.size(); ++i) {
        m_impl->inputs[i].config.startedAtNs = startTimesNs[i];
        if (!hasStart || startTimesNs[i] < earliest) {
            earliest = startTimesNs[i];
            hasStart = true;
        }
    }
    if (hasStart) {
        m_impl->earliestStartNs = earliest;
    }

    // 时刻到齐，从此允许定位与输出。之前攒下的数据原封不动留在 pending 里，
    // 下一次 process() 会按新的基准把它们一起算进 cursor——不需要在这里回补，
    // 因为定位本来就发生在"下一次 process"里，而不是在数据到达时。
    //
    // **只对"还没定位"的输入生效**。已定位的状态是粘性的（`positioned` 一旦为真就
    // 不会再改），所以**第二次调用本方法不会重新定位**：新的启动时刻只会覆盖
    // startedAtNs，已经排好的 cursor 不动。
    //
    // 这是为分段录制（每段重新 start 采集源）留下的坑：想在段间重新对齐，
    // 必须先调 `resetForResume()` 把 positioned/cursor 清掉，再调本方法给新时刻。
    // 当前的会话层不会对同一次录制调两次，所以碰不到；但下一个给分段录制接线的人
    // 会踩——所以写在这里，而不是留给别人从代码里推断。
    m_impl->startTimesKnown = true;
}

void HydrocapLibavAudioMixer::resetForResume()
{
    const std::lock_guard<std::mutex> lock(m_impl->mutex);
    for (auto& state : m_impl->inputs) {
        // 暂存数据全部丢掉：它是暂停**之前**那一段的，已经不再和恢复后的 pts 对应。
        // 留着的话下一次定位会把它当"恢复后刚到的数据"算进 cursor，整段错位。
        state.pending.clear();
        state.consumedBytes = 0;
        // 定位状态全部清回初始值，否则 `positioned` 为真就再也不重新定位。
        state.positioned = false;
        state.cursor = 0;
        state.firstPtsNs = 0;
        state.hasFirstPts = false;
        // 重采样器内部有滤波器延迟：它攒着"上一次输入留下的尾巴"。
        // 恢复后那段尾巴属于暂停前的数据，继续用它会让第一块输出带上旧内容的残余。
        // swr_init 可以反复调，作用是重置内部状态、保留配置。
        if (state.swr != nullptr) {
            swr_init(state.swr);
        }
    }
    // 输出时间轴与原点也归零：恢复后要按新的启动时刻重新建立。
    m_impl->emitted = 0;
    m_impl->originNs = -1;
    m_impl->earliestStartNs = 0;
    // 关键：把"已声明启动时刻"也置回未声明。
    // 采集源重新 start() 之后两路的启动时刻是新的，旧时刻对恢复后的 pts 毫无意义；
    // 不置回的话混音器会拿旧基准直接定位，又把两路对齐搞错。
    // 置回之后 process() 会重新进入"只攒数据、不定位、不输出"，等会话层补新时刻。
    m_impl->startTimesKnown = false;
}

HydrocapStatus HydrocapLibavAudioMixer::process(const media::HydrocapAudioFrame& in,
                                            port::IHydrocapAudioFrameSink& out)
{
    if (!in.valid()) {
        return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid audio frame"};
    }

    // 各路采集线程会并发进来：混音的状态（原点、各路游标、输出进度）必须串行访问。
    // 与单路处理器（HydrocapLibavScaler，只在一条线程上跑）不同，这里必须自带锁。
    const std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (m_impl->inputs.empty()) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition,
                            "audio mixer has no inputs configured"};
    }
    // 路号来自调用前的 setCurrentInput()；这里再夹一次，防止跨实例共用 thread_local
    // 或调用方漏调时越界。
    const std::size_t index = std::min(Impl::currentInput, m_impl->inputs.size() - 1);
    InputState& state = m_impl->inputs[index];

    // ── ① 把这一块搬到输出采样率的坐标系上 ──────────────────────────────
    //
    // 关键事实（实测）：swr 不是"进多少出多少"。1 kHz → 48 kHz 时灌 10 个样本，
    // swr_convert 返回 0，而 swr_get_out_samples() 报 1298——它内部有滤波器，要攒够
    // 一整个处理窗口才吐一次。所以混音器**不能**设计成"等 swr 攒够再混"：小块输入
    // 会被长期压住，混音器就永远不出数据。
    //
    // 做法：按"输出采样数 = 输出时长 × 输出采样率"自己算每一路该占多少输出样本，
    // 再决定要不要重采样。只有"每声道一个样本的输出占位数"与"一段输入对应的输出数"
    // 严格相等这种退化情形，才直接搬样本；其余一律走 swr，并且容量按 swr 自己报的
    // 需求给足（见下面 maxOut）。
    const media::HydrocapAudioFormat target = mixedAudioFormat();
    const std::size_t bytesPerFrame = target.bytesPerFrame();
    const int inSamples = static_cast<int>(in.frameCount());

    // 这一块在输出坐标系里占多少个样本：按**时长**折算，而不是按采样数比例。
    // 用时长折算的好处是它对任意比例都成立，且与 pts 用的是同一个时间基准。
    const std::int64_t inDurationNs =
        in.format().sampleRate > 0
            ? av_rescale(inSamples, 1'000'000'000LL, in.format().sampleRate)
            : 0;
    const std::int64_t outSamplesForBlock =
        av_rescale(inDurationNs, target.sampleRate, 1'000'000'000LL);

    // **一律走 swr**，哪怕采样率和样本格式完全相同。
    //
    // 早先分了两条路：格式相同就手写声道复制（mono 复制到左右，不衰减），格式不同才走
    // swr。后果是两条路的音量不一致——swr 会把 mono 上混时给每声道乘 0.7071
    // （源码 rematrix.c 的 M_SQRT1_2），手写那条不乘。同一个麦克风换个采样率，
    // 音量就跳了 3 dB。统一走 swr 消掉这个差异。
    //
    // 成本：格式相同时 swr 内部就是 memcpy + 一次单位矩阵，可以忽略；换来的是一条路径
    // 与一致的音量，还顺手消掉了手写循环按 inSamples 写、按 outSamples 分配的越界隐患。

    if (state.swr == nullptr || state.format != in.format()) {
        if (state.swr != nullptr) {
            swr_free(&state.swr);
        }
        AVChannelLayout inLayout{};
        av_channel_layout_default(&inLayout, static_cast<int>(in.format().channels));
        AVChannelLayout outLayout{};
        av_channel_layout_default(&outLayout, static_cast<int>(target.channels));

        const int ret = swr_alloc_set_opts2(
            &state.swr, &outLayout, toAvSampleFormat(target.sampleFormat), target.sampleRate,
            &inLayout, toAvSampleFormat(in.format().sampleFormat), in.format().sampleRate, 0,
            nullptr);
        if (ret < 0 || state.swr == nullptr) {
            return HydrocapStatus{HydrocapErrorCode::EncodeFailed,
                                "cannot create the mixer resampler: " + avErrorText(ret)};
        }
        if (swr_init(state.swr) < 0) {
            swr_free(&state.swr);
            return HydrocapStatus{HydrocapErrorCode::EncodeFailed,
                                "cannot initialize the mixer resampler"};
        }
        state.format = in.format();
    }

    // ── ② 定位到这条时间轴上 ────────────────────────────────────────────
    //
    // 对齐需要**两类**信息，缺一不可：
    //   ① 物理时刻差：两路各自什么时候开始出数据（`HydrocapMixerInput::startedAtNs`）；
    //   ② 帧内偏移：这一块在它本路时间轴上的位置（帧 pts）。
    //
    // 只用 ② 是不够的：采集源的 pts 从本路第一块起算、每次 start 归零，两路首块
    // pts 都是 0，相减恒等于 0——完全没对齐（这是曾经的实现，注释还写着"后到的那一路
    // 自然被平移"，而那个"自然"需要两路 pts 同源，前提不成立）。
    // 只用 ① 也不够：块与块之间的连续性得靠 pts 推进。
    //
    // 所以 cursor = (本路启动时刻 - 最早那一路的启动时刻) + (本路首块 pts - 时间轴原点)。
    //
    // 第二项处理"本路首块不从时间轴 0 开始"：采集源首次交付的块可能已经过了一段
    // （用例 LateInputIsPlacedByItsTimestampNotByArrivalOrder 就是这种）。注意用的是
    // **首块** pts，不是当前块：pending 从首块开始连续攒着，块间衔接由 swr 产出的
    // 样本数自然保证。用当前块会把前面已攒的块重复计入——"数据先到、时刻后到"时
    // 定位发生在第 N 块，那正是最坏的情形。
    if (!state.hasFirstPts) {
        state.firstPtsNs = in.pts().count();
        state.hasFirstPts = true;
    }
    if (m_impl->originNs < 0) {
        m_impl->originNs = in.pts().count();
    }
    if (!state.positioned && m_impl->startTimesKnown) {
        // 本路相对"最早启动的那一路"晚了多少：这就是恒定错位的来源。
        const std::int64_t startLagNs =
            state.config.startedAtNs - m_impl->earliestStartNs;
        // 本路首块相对时间轴原点偏了多少（块不从头开始时补这一段）。
        const std::int64_t ptsOffsetNs = state.firstPtsNs - m_impl->originNs;
        const std::int64_t totalOffsetNs =
            std::max<std::int64_t>(0, startLagNs + ptsOffsetNs);
        const std::int64_t samples =
            totalOffsetNs * target.sampleRate / 1'000'000'000LL;
        state.cursor = samples;
        state.positioned = true;
    }

    // 这一路的起点在时间轴当前位置之后时，**不补静音**：cursor 就停在那个位置，
    // 混音窗口（见 ④）从两路 cursor 的较小值开始，缺席的那一段按静音算。
    //
    // 曾经试过"插一块静音把 cursor 拉到 emitted"，那是错的：静音进了 pending 就成为
    // 这一路的真实数据，后面按 (localBegin - cursor) 算偏移时整块错位，后起的那一路
    // 的声音会晚 240 个采样才出现（踩过：混音只有第一路的 1000）。
    // 让 cursor 保持在后，靠窗口的下界去处理缺席，才是"按时间轴对齐"的正确含义。

    // ── ③ 生成这一块的输出样本并暂存 ────────────────────────────────────
    //
    // 只做**一次**容量计算：早先先按 outSamplesForBlock resize 一次、再按 swr 报的
    // 容量 resize 第二次，第一次完全多余（`needResample` 恒为 true）。
    // 更糟的是第一次 resize 后取 `data() + oldSize` 作写入指针，当 oldSize == 0 且
    // blockBytes == 0 时那是 `nullptr + 0`——值虽然随后被覆盖，仍是个不该留的 UB 表达式。
    //
    // 容量按 swr 自己报的需求给：它内部窗口可能比"输入样本数 × 比例"大得多
    // （实测 1 kHz → 48 kHz 时一颗 10 样本的块要 1298 个输出位）。给不够它只返回 0。
    const std::size_t oldSize = state.pending.size();
    const int declared = swr_get_out_samples(state.swr, inSamples);
    const int capacity = std::max<int>(
        declared > 0 ? declared : 0,
        static_cast<int>(std::max<std::int64_t>(outSamplesForBlock, 0))
            + static_cast<int>(target.sampleRate) / 10 + 1024);

    // 暂存区上限检查放在**追加之前**：另一路一直不供数时，这一路会无休止地涨。
    // 报错而不是静默丢弃——丢弃会让音画在不知不觉中错开，报错至少能让用户知道
    // "混音这一路没在供数"。这个条件正常录制永远碰不到（见 g_maxPendingBytes 注释）。
    const std::size_t grownBytes = static_cast<std::size_t>(capacity) * bytesPerFrame;
    if (oldSize + grownBytes > g_maxPendingBytes) {
        return HydrocapStatus{
            HydrocapErrorCode::EncodeFailed,
            "audio mixer input " + std::to_string(index)
                + " has buffered more than "
                + std::to_string(g_maxPendingBytes / (1024U * 1024U))
                + " MB while waiting for the other inputs; another audio source "
                  "is probably not delivering any frames"};
    }
    state.pending.resize(oldSize + grownBytes);

    const std::uint8_t* source[1] = {in.data()};
    std::uint8_t* target8[1] = {state.pending.data() + oldSize};
    const int produced = swr_convert(state.swr, target8, capacity, source, inSamples);
    if (produced < 0) {
        state.pending.resize(oldSize);
        return HydrocapStatus{HydrocapErrorCode::EncodeFailed,
                            "mixer swr_convert failed: " + avErrorText(produced)};
    }
    // 收到多少就留多少：多给的那块容量收回去，不然 pending 会一直虚胖，
    // 下面 available() 按 size 算可混样本时也会多算。
    state.pending.resize(oldSize + static_cast<std::size_t>(produced) * bytesPerFrame);

    // ── ④ 只输出"各路都已知"的那一段 ─────────────────────────────────────
    // 混音必须"各路都到齐"才算完整：只有一部分路的数据就输出，后到路的样本就永远
    // 混不进已经写出去的那一段（那一段已经交给编码器了）。
    //
    // 但"到齐"不能理解成"必须完全同步到达"：先起的那一路会一直往前跑，后起的那一路
    // 永远差一截。所以判据是**各路都已定位**（positioned）——定位之后，每一路从自己的
    // cursor 到 cursor+pending 的区间就是它已知的全部内容；超出这个区间的部分，
    // 说明那一块还没到，输出的那一段里它缺席，按静音算。
    //
    // 具体做法：输出上限取两路 pending 覆盖范围里靠前的那一个（也就是两路都已交出的
    // 最小时间点），但下限至少推进到"两路 cursor 的最小值"——否则后起的那一路还在
    // 原点之前，时间轴就没法往下走。
    auto available = [&target](const InputState& s) -> std::int64_t {
        const std::size_t usable = s.pending.size() - s.consumedBytes;
        return s.cursor + static_cast<std::int64_t>(usable / target.bytesPerFrame());
    };

    std::int64_t ready = available(m_impl->inputs[0]);
    bool allPositioned = m_impl->inputs[0].positioned;
    for (std::size_t i = 1; i < m_impl->inputs.size(); ++i) {
        ready = std::min(ready, available(m_impl->inputs[i]));
        allPositioned = allPositioned && m_impl->inputs[i].positioned;
    }

    // 只要有路还没定位（第一次进来），先不输出：原点刚定，还没有可比的东西。
    if (!allPositioned) {
        return HydrocapStatus{};
    }
    if (ready <= m_impl->emitted) {
        return HydrocapStatus{}; // 还凑不齐一段可混的，等另一路
    }

    const std::size_t channels = target.channels;
    std::vector<float> mix(static_cast<std::size_t>(ready - m_impl->emitted) * channels, 0.0F);

    for (std::size_t i = 0; i < m_impl->inputs.size(); ++i) {
        InputState& each = m_impl->inputs[i];

        const float gain = static_cast<float>(each.config.gain);
        if (gain == 0.0F) {
            continue;
        }
        // 这一路在本次输出窗口里能贡献的区间：与本路 pending 的交集。
        const std::int64_t windowBegin = m_impl->emitted;
        const std::int64_t windowEnd = ready;
        const std::int64_t localBegin = std::max(windowBegin, each.cursor);
        const std::int64_t localEnd = std::min(windowEnd, available(each));
        if (localEnd <= localBegin) {
            continue;
        }
        const std::size_t sourceFrames = static_cast<std::size_t>(localEnd - localBegin);
        const std::size_t sourceOffset = each.consumedBytes
            + static_cast<std::size_t>(localBegin - each.cursor) * bytesPerFrame;
        const std::size_t destOffset =
            static_cast<std::size_t>(localBegin - windowBegin) * channels;

        for (std::size_t f = 0; f < sourceFrames; ++f) {
            for (std::size_t c = 0; c < channels; ++c) {
                const std::uint8_t* sample = each.pending.data() + sourceOffset
                    + f * bytesPerFrame + c * 2;
                mix[destOffset + f * channels + c] +=
                    readSample(sample, g_outputSampleFormat) * gain;
            }
        }
    }

    // ── ⑤ 写出去 ───────────────────────────────────────────────────────
    const std::size_t outFrames = static_cast<std::size_t>(ready - m_impl->emitted);
    const std::size_t outBytes = outFrames * bytesPerFrame;
    auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(outBytes);
    for (std::size_t f = 0; f < outFrames; ++f) {
        for (std::size_t c = 0; c < channels; ++c) {
            writeSample(mix[f * channels + c],
                        buffer->data() + f * bytesPerFrame + c * 2);
        }
    }

    const std::int64_t outputPtsNs =
        m_impl->originNs + m_impl->emitted * 1'000'000'000LL / target.sampleRate;
    const media::HydrocapAudioFrame mixed(target, media::HydrocapMediaTime{outputPtsNs}, buffer,
                                        static_cast<std::int64_t>(outFrames));

    // ── ⑥ 消费掉已混走的数据，推进两路游标 ──────────────────────────────
    //
    // 只推进读偏移，不每块 erase：erase 会把剩余缓冲整体前移，长录制下每块一次
    // O(n) memmove。等读偏移超过缓冲一半时才集中丢弃一次，摊销下来是 O(1)。
    for (auto& each : m_impl->inputs) {
        const std::int64_t consumed =
            std::min(ready, available(each)) - each.cursor;
        if (consumed > 0) {
            each.consumedBytes += static_cast<std::size_t>(consumed) * bytesPerFrame;
            each.cursor += consumed;
            // 丢到对齐到样本边界的整块位置，避免留下半帧残渣。
            if (each.consumedBytes * 2 >= each.pending.size()) {
                each.pending.erase(
                    each.pending.begin(),
                    each.pending.begin() + static_cast<std::ptrdiff_t>(each.consumedBytes));
                each.consumedBytes = 0;
            }
        }
    }
    m_impl->emitted = ready;

    // 注意：这里仍在持锁状态下调用 out.onAudioFrame()，下游一路走到 AAC 编码。
    //
    // 代价是另一路的采集线程会被编码耗时挡住（表现为 WASAPI 缓冲压力）。
    // 但**不能**简单地把这次调用挪到锁外：两路是两条线程，锁外调用意味着两者可能
    // 同时进入编码器，那是比"慢一点"严重得多的正确性问题（编码器不是可重入的）。
    // 要安全地挪出去，得再加一层"输出串行化"（第二个锁或条件变量），改动面比
    // 这点性能损失大，而且没有可量化的测试能证明改完更好。
    // 结论：保持现状，把原因写在这里，避免以后有人顺手挪走。
    return out.onAudioFrame(mixed);
}

HydrocapStatus HydrocapLibavAudioMixer::flush(port::IHydrocapAudioFrameSink& out)
{
    const std::lock_guard<std::mutex> lock(m_impl->mutex);
    const media::HydrocapAudioFormat target = mixedAudioFormat();
    const std::int64_t bytesPerFrame = target.bytesPerFrame();
    if (bytesPerFrame <= 0) {
        return HydrocapStatus{};
    }
    if (m_impl->inputs.empty()) {
        return HydrocapStatus{};
    }

    // 没有传过启动时刻（一次都没定位）就没什么可交的：攒下的数据连原点都不知道，
    // 交出去也只能是错的。
    bool allPositioned = true;
    for (const auto& each : m_impl->inputs) {
        allPositioned = allPositioned && each.positioned;
    }
    if (!m_impl->startTimesKnown || !allPositioned) {
        return HydrocapStatus{};
    }

    auto available = [&target](const InputState& s) -> std::int64_t {
        const std::size_t usable = s.pending.size() - s.consumedBytes;
        return s.cursor + static_cast<std::int64_t>(usable / target.bytesPerFrame());
    };

    // 与 process() 唯一的差别：上限取各路里**较丰**的那一个，而不是 min。
    //
    // 理由：录制已经结束，不会再有数据补齐另一路。取 min 永远停在"较贫的那一路"，
    // 剩下的就是丢掉。取 max 让较丰的那一路走完，另一路缺席的部分自然留作静音
    // （mix 数组初始化为 0）。这正是"这一段已经结束"应有的处理。
    std::int64_t ready = available(m_impl->inputs[0]);
    for (std::size_t i = 1; i < m_impl->inputs.size(); ++i) {
        ready = std::max(ready, available(m_impl->inputs[i]));
    }
    if (ready <= m_impl->emitted) {
        return HydrocapStatus{};
    }

    const std::size_t channels = target.channels;
    std::vector<float> mix(static_cast<std::size_t>(ready - m_impl->emitted) * channels, 0.0F);

    for (std::size_t i = 0; i < m_impl->inputs.size(); ++i) {
        InputState& each = m_impl->inputs[i];
        const float gain = static_cast<float>(each.config.gain);
        if (gain == 0.0F) {
            continue;
        }
        const std::int64_t windowBegin = m_impl->emitted;
        const std::int64_t windowEnd = ready;
        const std::int64_t localBegin = std::max(windowBegin, each.cursor);
        const std::int64_t localEnd = std::min(windowEnd, available(each));
        if (localEnd <= localBegin) {
            continue; // 这一路已经没有剩余数据，这一段按静音
        }
        const std::size_t sourceFrames = static_cast<std::size_t>(localEnd - localBegin);
        const std::size_t sourceOffset = each.consumedBytes
            + static_cast<std::size_t>(localBegin - each.cursor) * bytesPerFrame;
        const std::size_t destOffset =
            static_cast<std::size_t>(localBegin - windowBegin) * channels;

        for (std::size_t f = 0; f < sourceFrames; ++f) {
            for (std::size_t c = 0; c < channels; ++c) {
                const std::uint8_t* sample = each.pending.data() + sourceOffset
                    + f * bytesPerFrame + c * 2;
                mix[destOffset + f * channels + c] +=
                    readSample(sample, g_outputSampleFormat) * gain;
            }
        }
    }

    // 按**普通块大小**分段交出去，不要整段塞进一个音频帧。
    //
    // 收尾时 ready - emitted 可能很大：第二路"很慢但不是零"（比如 5 秒才交一块）
    // 时 pending 会攒出十几秒的音频，一次全塞进一个 HydrocapAudioFrame 交给编码器，
    // 那既不是编码器预期的工作单元，也让下游的内存与延迟统计失真。
    // 零帧检查挡不住"慢"这一档，所以这里必须自己分块。
    constexpr std::size_t g_flushBlockFrames = 480; // 48 kHz 下 10 ms，与设备一块同量级

    HydrocapStatus status;
    std::size_t offset = 0;
    const std::size_t totalFrames = static_cast<std::size_t>(ready - m_impl->emitted);
    while (offset < totalFrames) {
        const std::size_t chunkFrames = std::min(g_flushBlockFrames, totalFrames - offset);
        const std::size_t chunkBytes = chunkFrames * bytesPerFrame;
        auto buffer = media::HydrocapFrameBuffer::allocateUninitialized(chunkBytes);
        for (std::size_t f = 0; f < chunkFrames; ++f) {
            for (std::size_t c = 0; c < channels; ++c) {
                writeSample(mix[(offset + f) * channels + c],
                            buffer->data() + f * bytesPerFrame + c * 2);
            }
        }
        const std::int64_t chunkPtsNs =
            m_impl->originNs
            + (m_impl->emitted + static_cast<std::int64_t>(offset)) * 1'000'000'000LL
                / target.sampleRate;
        const media::HydrocapAudioFrame mixed(target, media::HydrocapMediaTime{chunkPtsNs}, buffer,
                                            static_cast<std::int64_t>(chunkFrames));
        status = out.onAudioFrame(mixed);
        if (!status.ok()) {
            // 交失败就停：后面的块也没必要再试，pending 反正要清掉。
            break;
        }
        offset += chunkFrames;
    }

    // 收尾了，pending 里已经没有任何数据（上面按 ready 消费过一轮，剩下的全在这里清掉）。
    //
    // 只清缓冲、**不动 cursor**：早先这里还写了一句
    // `each.cursor = std::min(available(each), ready)`，但 pending 刚清空、consumedBytes
    // 已归零，`available()` 算出来就是 `each.cursor` 本身，`min(cursor, ready)` 是恒等
    // （cursor ≤ ready 由窗口定义保证）。那一行看起来在"收尾对齐"，实际什么都没做。
    // 游标该推进的地方是正常消费（process 里那套），flush 不需要再补。
    for (auto& each : m_impl->inputs) {
        each.pending.clear();
        each.consumedBytes = 0;
    }
    m_impl->emitted = ready;

    return status;
}

} // namespace hydrocap::codec
