#pragma once

/**
 * @file hydrocaplibavaudioencoder.h
 * @brief libavcodec 的 IHydrocapAudioEncoder 实现（AAC）。
 *
 * 与视频实现同一套边界：本头文件不出现任何 AV* 类型，FFmpeg 的 include 全在 .cpp 里。
 *
 * 生命周期与接口约定一致：
 *
 *   closed --open(format, config)--> open --encode(*)--> open --flush--> drained --close--> closed
 *
 * 音频比视频多出来的三件事，这里先定死：
 *   * **帧长对齐**：AAC 一帧固定 1024 采样，而采集端一次交来的是任意长度（WASAPI 一块
 *     常见 480 采样）。实现内部用 FIFO 攒够一帧再送，不足一帧的残留留到 flush 时补零送出。
 *   * **格式协商**：输入是交错 PCM，编码器要的是自己的采样格式（原生 aac 是 fltp、
 *     aac_mf 是 s16），采样率与声道数也可能被换掉（设备 44.1k、编码器只认 48k 这类）。
 *     转换由 libswresample 做，调用方只按 open() 声明的输入格式喂。
 *   * **pts 记账**：包时间戳由本实现按"第几个包"推导，不采用后端回的 pts——AAC 后端
 *     回的是编码器内部帧序号，不是采集时间轴（从 0 起），直接用会把音频拉回零点。
 *     但"按包序号推导"不等于"按累计采样数排"：输入 pts 一旦跳变（暂停恢复时会话会把
 *     帧平移到 anchor、设备重开会换零点），就要把包时间轴的起点挪过去，否则会话平移
 *     出去的那段就白做了。判据与取舍见 noteInputPts()。
 */

#include "hydrocap/port/ihydrocapencoder.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct AVAudioFifo;
struct SwrContext;

namespace hydrocap::codec {

/**
 * @brief 判断音频编码标识是否被本实现支持。
 * @param[in] codecId "aac"（也接受空串，表示默认的 aac）。
 * @return true 表示支持。
 * @note 只判断"这个名字我认不认识"，不判断本机装没装对应编码器。
 */
[[nodiscard]] bool isSupportedAudioCodec(std::string_view codecId) noexcept;

/**
 * @brief 列出本机真正能打开的音频编码后端，按优先级排序。
 * @param[in] codecId 编码标识，空表示 aac。
 * @return 后端名列表（例如 "aac"）；一个都没有时为空。
 * @note 探测会真的 avcodec_open2 并按配置协商一次，有开销，适合启动时打印或排障时调用。
 */
[[nodiscard]] std::vector<std::string> availableAudioEncoderBackends(std::string_view codecId);

/**
 * @brief 基于 libavcodec 的 AAC 编码器。
 * @note 非线程安全：send/receive 必须由同一线程调用。
 * @warning 后端顺序是原生 aac 优先、aac_mf 兜底。aac_mf 声明 VARIABLE_FRAME_SIZE，
 *          本实现只支持定长帧编码器，因此它会在 open 阶段被如实跳过（见 docs/06 §11）。
 */
class HydrocapLibavAudioEncoder final : public port::IHydrocapAudioEncoder {
public:
    /**
     * @brief 构造一个未打开的编码器。
     * @param[in] codecId     目标编码，"" 或 "aac"。
     * @param[in] streamIndex 输出包携带的流索引，由封装器的 addStream 分配；默认 0。
     * @post open() 之前 isOpen() == false，codecId() 已可读。
     */
    explicit HydrocapLibavAudioEncoder(std::string codecId = "aac", int streamIndex = 0);

    /**
     * @brief 析构：等价于 close()。
     */
    ~HydrocapLibavAudioEncoder() override;

    HydrocapLibavAudioEncoder(const HydrocapLibavAudioEncoder&) = delete;
    HydrocapLibavAudioEncoder& operator=(const HydrocapLibavAudioEncoder&) = delete;

    /**
     * @brief 取容器层面的编码标识。
     * @return "aac"，与实际选中的后端（aac / aac_mf）无关。
     */
    [[nodiscard]] std::string_view codecId() const noexcept override { return m_codecId; }

    /**
     * @brief 判断是否仍持有打开的编码器资源。
     * @return true 表示 open 成功且尚未 close。
     * @note flush 之后仍为 true（资源还在），此时 isDrained() 才是"会话已结束"的信号。
     */
    [[nodiscard]] bool isOpen() const noexcept override { return m_open; }

    /**
     * @brief 判断本次编码会话是否已被 flush 结束。
     * @return true 表示 flush 过；此后 encode 返回 FailedPrecondition。
     */
    [[nodiscard]] bool isDrained() const noexcept override { return m_drained; }

    /**
     * @brief 打开编码器并完成采样率 / 声道 / 采样格式协商。
     * @param[in] format 期望的输入格式（交错 PCM）。
     * @param[in] config 码率；bitrateKbps 为 0 时按 128 kbps。
     * @return 成功返回 Ok；格式非法返回 InvalidArgument；重复打开返回 AlreadyExists；
     *         本机没有可用后端返回 NotSupported；后端打开失败返回 Internal。
     * @post 成功后 isOpen() == true，parameters() 描述的是**编码输出**（可能已重采样/缩混）。
     * @note 输入采样率不被后端支持时会自动换到 48k / 44.1k，不因此失败；
     *       多声道（>2）会缩混成立体声，这是录制场景的默认口径。
     */
    HydrocapStatus open(const media::HydrocapAudioFormat& format,
                      const port::HydrocapEncoderConfig& config) override;

    /**
     * @brief 编码一段音频。
     * @param[in] frame 只读输入帧，格式必须与 open 时声明的一致。
     * @param[in] sink  包出口；输入会先攒进 FIFO，凑满一帧才产出包，因此可能 0..N 个。
     * @return Ok 表示这一段被接受；帧非法或格式不符返回 InvalidArgument；重采样失败返回
     *         EncodeFailed / Internal；编码失败返回 EncodeFailed；sink 的错误原样透传。
     */
    HydrocapStatus encode(const media::HydrocapAudioFrame& frame, port::IHydrocapPacketSink& sink) override;

    /**
     * @brief 冲刷 FIFO 残留并结束编码会话。
     * @param[in] sink 包出口。
     * @return 成功返回 Ok；未打开返回 FailedPrecondition；补零帧送不出去时返回
     *         EncodeFailed / Internal，此时**不会**进入 drained。
     * @post 不足一帧的残留会补零凑成完整帧送出（AAC 不接受半帧），然后进入 drained。
     *       补零最多让产物长出一帧（48k 下 21ms），不会丢数据。
     */
    HydrocapStatus flush(port::IHydrocapPacketSink& sink) override;

    /**
     * @brief 关闭并释放所有原生资源。
     * @note 幂等且 noexcept；析构函数调用它。
     */
    void close() noexcept override;

    /**
     * @brief 取编码参数集。
     * @return 打开后由实际协商结果填好的参数；未打开时为空壳（valid() == false）。
     */
    [[nodiscard]] const media::HydrocapCodecParameters& parameters() const noexcept override
    {
        return m_parameters;
    }

    /**
     * @brief 取实际选中的后端名。
     * @return 例如 "aac"；未打开时为空。
     */
    [[nodiscard]] std::string_view backendName() const noexcept { return m_backendName; }

    /**
     * @brief 取协商后的编码输出格式。
     * @return 采样率 / 声道 / 采样格式 / 布局；未打开时为空壳。
     * @note 与 parameters().audioFormat 同源；单独暴露是为了让排障日志能一眼看出
     *       "进来是 44.1k 立体声 s16，出去是 48k 立体声 fltp"这类协商结果。
     */
    [[nodiscard]] const media::HydrocapAudioFormat& outputFormat() const noexcept
    {
        return m_outputFormat;
    }

private:
    /**
     * @brief 记下这一段的输入时间轴，必要时把包时间轴的起点挪过去。
     * @param[in] frame 输入帧，格式已校验、且已被 pushToFifo 之外的上层接受。
     * @note 连续输入（WASAPI 按累计采样数推 pts）时偏差恒为 0，本函数只更新记账；
     *       偏差超过一个编码帧（AAC 下 1024 采样 = 21.3 ms）才认为是"源换了零点"，
     *       此时把 m_basePtsNs 挪到"新段首块"的位置上。见 .cpp 里为什么不逐采样判断。
     * @note noexcept 是硬要求：本函数在帧入口上调用，抛异常会直接穿出采集线程。
     */
    void noteInputPts(const media::HydrocapAudioFrame& frame) noexcept;

    /**
     * @brief 把一段交错 PCM 重采样后塞进 FIFO。
     * @param[in] frame 输入帧，格式已校验。
     * @return 成功返回 Ok；转换失败返回 EncodeFailed / Internal。
     */
    HydrocapStatus pushToFifo(const media::HydrocapAudioFrame& frame);

    /**
     * @brief 从 FIFO 取一整帧送进编码器。
     * @param[in] sink 包出口。
     * @return 成功返回 Ok；编码或下游失败时透传错误。
     */
    HydrocapStatus encodeOneFrame(port::IHydrocapPacketSink& sink);

    /**
     * @brief 把 m_frame 里已准备好的数据送进编码器并排空输出。
     * @param[in] sink 包出口。
     * @return 成功返回 Ok；编码失败返回 EncodeFailed。
     * @note 调用前必须设好 nb_samples 与 pts。encode 与 flush（补零收尾）共用这一条路径，
     *       免得两条路上出现"一条补 extraData、一条不补"的差异。
     */
    HydrocapStatus sendFrame(port::IHydrocapPacketSink& sink);

    /**
     * @brief 把编码器里攒着的包全部取出来交给 sink。
     * @param[in] sink 包出口。
     * @return 成功返回 Ok；编码失败返回 EncodeFailed；sink 报错则原样透传。
     */
    HydrocapStatus drainPackets(port::IHydrocapPacketSink& sink);

    /**
     * @brief 把一个 AVPacket 包装成工程的编码包并交给 sink。
     * @param[in] packet 原生包。
     * @param[in] sink   包出口。
     * @return sink 的返回值。
     */
    HydrocapStatus emitPacket(const AVPacket& packet, port::IHydrocapPacketSink& sink);

    /**
     * @brief 按"第几个包"推导时间戳。
     * @param[in] index 包序号，从 0 开始。
     * @return 相对录制零点的时间；整数运算，不累积浮点误差。
     */
    [[nodiscard]] media::HydrocapMediaTime ptsForPacket(std::int64_t index) const noexcept;

    /**
     * @brief 释放 FIFO / SwrContext / AVFrame / AVPacket / 上下文与重采样缓冲。
     * @post 所有原生指针为空。
     */
    void releaseNative() noexcept;

    AVCodecContext* m_context{nullptr}; /**< 编码器上下文。 */
    AVAudioFifo* m_fifo{nullptr};       /**< 攒帧用的 FIFO，样本格式与编码器输入一致。 */
    SwrContext* m_swr{nullptr};         /**< 输入交错 PCM → 编码器所需格式。 */
    AVFrame* m_frame{nullptr};          /**< 复用的编码器输入帧，固定 m_frameSize 采样。 */
    AVPacket* m_packet{nullptr};        /**< 复用的输出包。 */
    std::uint8_t** m_swrBuffer{nullptr}; /**< 重采样输出缓冲（平面指针数组）。 */
    int m_swrCapacity{0};                /**< m_swrBuffer 能容纳的每声道样本数。 */

    media::HydrocapCodecParameters m_parameters{}; /**< open 成功后填好的参数集。 */
    media::HydrocapAudioFormat m_inputFormat{};    /**< 允许 feed 进来的格式。 */
    media::HydrocapAudioFormat m_outputFormat{};   /**< 实际编码输出的格式。 */
    std::string m_codecId{"aac"};                /**< 容器层面的编码标识。 */
    std::string m_backendName;                   /**< 实际选中的后端。 */
    int m_streamIndex{0};                        /**< 输出包携带的流索引。 */
    int m_frameSize{0};                          /**< 编码器一帧的每声道采样数（AAC = 1024）。 */
    int m_outputSampleFormat{0};                 /**< 编码器输入的 AVSampleFormat 数值；头文件不暴露 FFmpeg 类型。 */
    std::int64_t m_basePtsNs{0};                 /**< 包时间轴的起点，包 pts 从这里起算。 */
    std::int64_t m_packetCount{0};               /**< 已产出的包数，用于推导 pts。 */
    std::int64_t m_sentSamples{0};               /**< 已送进编码器的每声道采样数，用作 AVFrame 的 pts。 */
    std::int64_t m_nextInputPtsNs{0};            /**< 按"上一段 pts + 上一段时长"算出的下一段期望起点。 */
    std::int64_t m_jumpThresholdNs{0};           /**< 输入 pts 偏离期望多少才算换零点：一个编码帧。 */
    bool m_hasBasePts{false};                    /**< 是否已从第一段输入取到时间轴原点。 */
    bool m_open{false};                          /**< 是否已打开。 */
    bool m_drained{false};                       /**< 是否已 flush；冲刷后不再接受新数据。 */
};

} // namespace hydrocap::codec
