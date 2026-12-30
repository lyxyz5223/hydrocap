#pragma once

/**
 * @file hydrocaplibavvideoencoder.h
 * @brief libavcodec 的 IHydrocapVideoEncoder 实现。
 *
 * 与封装模块同样的边界：本头文件不出现任何 AV* 类型，FFmpeg 的 include 全在 .cpp 里。
 * 调用方拿到的是 IHydrocapVideoEncoder，喂进 HydrocapVideoFrame，取出 HydrocapEncodedPacket，
 * 中间用什么编码器、怎么做色彩空间转换，都不需要知道。
 *
 * 生命周期（与接口约定一致，测试按它逐条覆盖）：
 *
 *   closed --open(format, config)--> open --encode(*)--> open --flush--> drained --close--> closed
 *
 * 三个容易踩的点，这里先定死：
 *   * open 失败不留半开状态：编码器上下文在局部变量里建好、打开成功后才交给成员；
 *   * flush 会把延迟编码器攒着的帧全部冲刷出来，但它同时结束本次编码会话——冲刷之后
 *     只能 close。原因是 h264_mf 这类后端收到 EOS 后无法再接受帧（见 .cpp 里的说明）；
 *   * 永远不开 B 帧：录制端要的是"喂进去就吐出来"，且 B 帧会让包内 pts 不再单调。
 */

#include "codec/hydrocapbandscaler.h"
#include "hydrocap/media/hydrocapvideoformat.h"
#include "hydrocap/port/ihydrocapencoder.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwsContext;

namespace hydrocap::codec {

/**
 * @brief 判断编码标识是否被本实现支持。
 * @param[in] codecId "h264" / "hevc"（也接受空串，表示用默认的 h264）。
 * @return true 表示支持。
 * @note 这里只判断"这个名字我认不认识"，不判断本机装没装对应的编码器——
 *       后者由 open() 在真实探测后回答（返回 NotSupported）。
 */
[[nodiscard]] bool isSupportedVideoCodec(std::string_view codecId) noexcept;

/**
 * @brief 这个目标格式是否应该优先用"启动快"的软件后端。
 * @param[in] format 编码器实际打开的目标格式（宽高是缩放之后的尺寸）。
 * @return true 表示先试 libx264 / libopenh264 等软件后端。
 * @note 判据是"帧率 ≤ 30 且像素率 ≤ 3072x1920@30 的 1.1 倍"。qsv / mf 的初始化在本机
 *       实测 1.2 s 起，而且探测要开两次；软件后端只要几十毫秒。普通 30fps 录屏不值得
 *       为吞吐付这笔启动成本（libopenh264 在 3072x1920@30 实测 29.3 fps，够用）。
 *       60fps 或更大像素率仍然硬件优先。
 * @note `HYDROCAP_VIDEO_BACKEND` 可以覆盖这个选择，固定到某个后端。
 */
[[nodiscard]] bool preferFastStartBackend(const media::HydrocapVideoFormat& format) noexcept;

/**
 * @brief 按偏好给出视频编码后端的尝试顺序。
 * @param[in] codecId    "h264" / "hevc"（也接受别名，空表示 h264）。
 * @param[in] preference Auto / Software / Hardware。
 * @param[in] format     编码器的目标格式；只有 Auto 会用它判断负载。
 * @return 后端名列表；名字不认识时为空。
 * @note `Software` / `Hardware` 只返回同类后端，**不跨类兜底**——调用方点明了
 *       软件/硬件，静默换掉等于把选择改掉。Auto 才按 `preferFastStartBackend` 选顺序。
 * @note `HYDROCAP_VIDEO_BACKEND` 环境变量在 open() 里仍然最高优先，用于诊断。
 */
[[nodiscard]] std::vector<std::string_view> videoEncoderBackendOrder(
    std::string_view codecId, port::HydrocapEncoderPreference preference,
    const media::HydrocapVideoFormat& format);

/**
 * @brief 通过 FFmpeg 通用编码 ID 查找白名单之外的兜底后端（解决 docs/06 §9 C1）。
 * @param[in] codecId    "h264" / "hevc"（也接受别名，空表示 h264）。
 * @param[in] preference Auto / Software / Hardware；显式软件/硬件不会跨类回退。
 * @return 注册在当前 FFmpeg 构建中的默认编码器名；不支持或与偏好冲突时返回空。
 */
[[nodiscard]] std::string_view genericVideoEncoderFallback(
    std::string_view codecId, port::HydrocapEncoderPreference preference) noexcept;

/**
 * @brief 列出本机真正能打开的视频编码后端，按优先级排序。
 * @param[in] codecId 编码标识，空表示 h264。
 * @return 后端名列表（例如 "libopenh264"）；一个都没有时为空。
 * @note 探测会实际尝试 avcodec_open2，因此有一定开销，适合在启动时打印一次日志或排障时调用。
 */
[[nodiscard]] std::vector<std::string> availableVideoEncoderBackends(std::string_view codecId);

/**
 * @brief 基于 libavcodec 的视频编码器。
 * @note 非线程安全：send/receive 必须由同一线程调用。
 * @note 按白名单优先级（硬件/软件）试开，列表耗尽后通过 `avcodec_find_encoder(codecId)`
 *       做通用兜底，并按编码器声明的像素格式列表协商输入格式（docs/06 §9 C1/C2 已闭环）。
 */
class HydrocapLibavVideoEncoder final : public port::IHydrocapVideoEncoder {
public:
    /**
     * @brief 构造一个未打开的编码器。
     * @param[in] codecId     目标编码，"" 或 "h264" / "hevc"。
     * @param[in] streamIndex 输出包携带的流索引，由封装器的 addStream 分配；默认 0。
     * @post open() 之前 isOpen() == false，codecId() 已可读。
     */
    explicit HydrocapLibavVideoEncoder(std::string codecId = "h264", int streamIndex = 0);

    /**
     * @brief 析构：等价于 close()。
     */
    ~HydrocapLibavVideoEncoder() override;

    HydrocapLibavVideoEncoder(const HydrocapLibavVideoEncoder&) = delete;
    HydrocapLibavVideoEncoder& operator=(const HydrocapLibavVideoEncoder&) = delete;

    /**
     * @brief 取容器层面的编码标识。
     * @return "h264" / "hevc"，与实际选中的后端（libopenh264、h264_mf…）无关。
     * @note 封装器按它查 codec_id，因此必须是 FFmpeg 认识的名字，而不是后端名。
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
     * @brief 打开编码器并按后端能力完成参数协商。
     * @param[in] format 期望的输入帧格式（宽高需为偶数）。
     * @param[in] config 码率 / 质量 / 调优档 / 低延迟。
     * @return 成功返回 Ok；格式或参数非法返回 InvalidArgument；重复打开返回 AlreadyExists；
     *         本机没有可用的后端返回 NotSupported；后端打开失败返回 Internal。
     * @post 成功后 isOpen() == true 且 parameters() 可用；失败时对象状态不变。
     * @note 按"硬件优先、软件兜底"的顺序逐个尝试后端，遇到打不开的（缺驱动、缺 DLL）
     *       自动换下一个，全部失败才报 NotSupported 并带上最后一次的真实原因。
     */
    HydrocapStatus open(const media::HydrocapVideoFormat& format,
                      const port::HydrocapEncoderConfig& config) override;

    /**
     * @brief 编码一帧。
     * @param[in] frame 只读输入帧，格式必须与 open 时声明的一致。
     * @param[in] sink  包出口；一帧可能产出 0 个包（被缓冲）或 1 个包。
     * @return Ok 表示这一帧被接受；帧非法或格式不符返回 InvalidArgument；编码失败返回 EncodeFailed。
     */
    HydrocapStatus encode(const media::HydrocapVideoFrame& frame, port::IHydrocapPacketSink& sink) override;

    /**
     * @brief 冲刷内部延迟帧。
     * @param[in] sink 包出口。
     * @return 成功返回 Ok；未打开返回 FailedPrecondition。
     * @post 编码器仍处于打开状态（isOpen() == true），可以重复 flush；但不能再 encode，
     *       继续编码请新建一台编码器（分段录制天然如此）。
     */
    HydrocapStatus flush(port::IHydrocapPacketSink& sink) override;

    /**
     * @brief 关闭并释放所有原生资源。
     * @note 幂等且 noexcept；析构函数调用它。
     */
    void close() noexcept override;

    /**
     * @brief 取编码参数集。
     * @return 打开后由实际后端协商出的参数；未打开时为空壳（valid() == false）。
     */
    [[nodiscard]] const media::HydrocapCodecParameters& parameters() const noexcept override
    {
        return m_parameters;
    }

    /**
     * @brief 取实际选中的后端名。
     * @return 例如 "libopenh264"；未打开时为空。
     * @note 只用于日志与排障：同一个 codecId 在不同机器上可能落到不同后端。
     */
    [[nodiscard]] std::string_view backendName() const noexcept { return m_backendName; }

private:
    /**
     * @brief 把一帧工程格式转换进内部 AVFrame。
     * @param[in] frame 输入帧，格式已校验。
     * @return 成功返回 Ok；像素格式不支持或转换失败返回 NotSupported / EncodeFailed。
     */
    HydrocapStatus convertFrame(const media::HydrocapVideoFrame& frame);

    /**
     * @brief 把编解码器里攒着的包全部取出来交给 sink。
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
     * @brief 释放 AVFrame / AVPacket / SwsContext / AVCodecContext。
     * @post 所有原生指针为空，m_open == false。
     */
    void releaseNative() noexcept;

    AVCodecContext* m_context{nullptr}; /**< 编码器上下文。 */
    /**
     * @brief 轮转使用的两块转换目标帧（编码器要求的格式）。
     * @note 单块不够：`avcodec_send_frame` 之后编码器可能仍持有这一帧的像素指针
     *       （MediaFoundation 这类异步后端要等到 `ProcessOutput` 才真正读完）。
     *       立刻复写同一块内存，正在被读的那帧就被后一帧覆盖，画面出现条纹/色块。
     *       两块轮转把"下一次写入"推到两帧之后，正常编码延迟下不会再撞上。
     *       `av_frame_make_writable` 仍是最后一道保险：万一后端确实 hold 着引用
     *       （引用计数 > 1），它会另分配一块而不是原地写。
     */
    AVFrame* m_convertFrames[2]{nullptr, nullptr};
    int m_convertCursor{0};             /**< 下一次写入 m_convertFrames 的哪一块。 */
    AVPacket* m_packet{nullptr};        /**< 复用的输出包。 */
    SwsContext* m_sws{nullptr};         /**< 色彩空间转换上下文，按需重建。 */
    /**
     * @brief 同尺寸换格式时的分带并行转换（见 hydrocapbandscaler.h）。
     * @note 只接管"宽高不变、只换像素格式"的情况——硬件编码器要 NV12 而采集层给 BGRA，
     *       正好是这一种。3072x1920 单线程 sws 要 16.3 ms，占满 60fps 的全部预算；
     *       切成 8 条带并行后约 4.9 ms。缩放（宽高变化）仍走 m_sws，因为分带会让
     *       子上下文的垂直相位重启，接缝处与整幅结果不一致。
     */
    HydrocapBandScaler m_bandScaler;
    /**
     * @brief 分带并行转换的耗时探针（仅 HYDROCAP_PROFILE=1 累加）。
     * @note 与 m_swsScaleNs 分开记：两者是互斥的两条路径，混在一起就看不出分带是否真的生效。
     */
    std::int64_t m_bandNs{0};           /**< 分带并行转换累计纳秒。 */
    std::int64_t m_bandCount{0};        /**< 走分带并行的帧数。 */

    media::HydrocapCodecParameters m_parameters{}; /**< open 成功后填好的参数集。 */
    media::HydrocapVideoFormat m_inputFormat{};    /**< 允许 feed 进来的帧格式。 */
    std::string m_codecId{"h264"};               /**< 容器层面的编码标识。 */
    std::string m_backendName;                   /**< 实际选中的后端。 */
    int m_streamIndex{0};                        /**< 输出包携带的流索引。 */
    std::int64_t m_lastPtsTicks{-1};             /**< 上一个包在编码时间基下的 pts；-1 表示还没有。 */
    std::int64_t m_frameIntervalTicks{0};        /**< 一个帧间隔（编码时间基下的 tick），用于补缺 pts。 */
    bool m_open{false};                          /**< 是否已打开。 */
    bool m_forceKeyframe{false};                 /**< 下一帧是否强制关键帧（每台编码器的首帧）。 */
    bool m_drained{false};                       /**< 是否已 flush；冲刷后不再接受新帧。 */
    bool m_layoutTraced{false};                  /**< 排障探针：首帧布局是否已打印。 */
    // 排障探针：送帧与取包各自的耗时（仅 HYDROCAP_PROFILE=1 累加）。
    // "编码耗时"是两者的和，但瓶颈完全不同——送帧慢是编码器内部等 GPU/队列，
    // 取包慢是包拷贝与封装堵塞。不分开就分不清该优化哪一头。
    std::int64_t m_sendNs{0};                    /**< avcodec_send_frame 累计纳秒。 */
    std::int64_t m_sendCount{0};                 /**< 送帧次数。 */
    std::int64_t m_drainNs{0};                   /**< avcodec_receive_packet 累计纳秒（含 emitPacket）。 */
    std::int64_t m_drainPacketCount{0};          /**< 取到的包数。 */
    // 排障探针：转换步骤（convertFrame）的分项耗时，仅 HYDROCAP_PROFILE=1 累加。
    std::int64_t m_swsBuildNs{0};                /**< sws_getCachedContext 累计纳秒（含重建）。 */
    std::int64_t m_swsScaleNs{0};                /**< sws_scale 累计纳秒。 */
    std::int64_t m_swsCount{0};                  /**< 走 sws 的帧数。 */
    std::int64_t m_copyNs{0};                    /**< av_image_copy 累计纳秒。 */
    std::int64_t m_copyCount{0};                 /**< 直搬的帧数。 */
    /** @brief 命中"与上一帧内容相同"而直接复用转换结果的帧数。 */
    std::int64_t m_reuseCount{0};
    /** @brief 复用路径上把上一份转换结果搬进本帧的累计纳秒（比重新转换便宜两个数量级）。 */
    std::int64_t m_reuseNs{0};

    /**
     * @brief 上一帧输入的底内存，用来判定"这一帧与上一帧内容相同"。
     *
     * 为什么持有强引用：判据是**指针相同**。抓屏后端有帧缓冲池（WGC 复用 8 块），
     * 若只存裸指针，池把同一块内存在后面某一帧重新发出来时会被误判成"内容没变"，
     * 于是把上一帧的画面又编一遍——画面卡在旧内容上，而且没有任何一处报错。
     * 拿着 shared_ptr 时 `use_count() > 1`，池的复用条件（`use_count() == 1`）
     * 必然不成立，同一个指针就只可能是同一份内容。
     */
    std::shared_ptr<const media::HydrocapFrameBuffer> m_lastSourceBuffer;
    /** @brief 上一帧的平面首地址与跨度，与 m_lastSourceBuffer 一起构成"内容身份"。 */
    std::array<const std::uint8_t*, media::g_maxVideoPlanes> m_lastSourcePlane{};
    std::array<std::ptrdiff_t, media::g_maxVideoPlanes> m_lastSourceStride{};
    std::size_t m_lastSourcePlaneCount{0};
    media::HydrocapVideoFormat m_lastSourceFormat{};
    /** @brief 上一份转换结果写在哪块目标帧里（m_convertFrames 的下标）。 */
    int m_lastConvertIndex{-1};
};

} // namespace hydrocap::codec
