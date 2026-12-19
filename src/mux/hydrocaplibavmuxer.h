#pragma once

/**
 * @file hydrocaplibavmuxer.h
 * @brief libavformat 的 IHydrocapMuxer 实现。
 *
 * 为什么放在 src/mux 而不是 include/hydrocap：它提供的知识只有一条——"怎么用 libavformat
 * 写容器"。会话层需要的是一个 IHydrocapMuxer&，并不需要知道背后是 FFmpeg，所以本头文件
 * 刻意不出现任何 AV* 类型，FFmpeg 的 include 全在 .cpp 里。
 *
 * 状态机（每个箭头都对应一个错误分支，测试按这张图逐条覆盖）：
 *
 *   Closed --open--> Opened --addStream(*)--> Opened --writeHeader--> HeaderWritten
 *          --writePacket(*)--> HeaderWritten --finalize--> Finished
 *   任意状态 --abort--> Closed（幂等；删不删半成品只看 trailer 写成功过没有）
 *
 * 注意 finalize() 失败时状态也会落到 Closed，所以"是否成品"不能从状态推——
 * 由 m_trailerWritten 单独记录。abort() 依赖这条判据决定保留还是删除文件。
 *
 * 就绪意味着：opened 且至少一条流之后才能写头；写头之后不能再加流；写盘只发生在
 * HeaderWritten 状态。顺序错了返回 FailedPrecondition，而不是静默丢数据。
 */

#include "hydrocap/port/ihydrocapmuxer.h"

#include <chrono>
#include <filesystem>
#include <string_view>
#include <vector>

struct AVFormatContext;
struct AVStream;

namespace hydrocap::mux {

/**
 * @brief 判断容器名是否被本实现支持。
 * @param[in] container 配置里的容器名，例如 "mp4"。
 * @return true 表示支持 "mp4"/"mov"/"mkv"/"matroska"。
 */
[[nodiscard]] bool isSupportedContainer(std::string_view container) noexcept;

/**
 * @brief 基于 libavformat 的封装器。
 * @note 非线程安全：写入必须由同一线程按 DTS 顺序调用，交错责任在会话层。
 */
class HydrocapLibavMuxer final : public port::IHydrocapMuxer {
public:
    /**
     * @brief 构造一个未打开、未持有任何资源的封装器。
     * @post 未调用 open() 前，所有写入操作返回 FailedPrecondition。
     */
    HydrocapLibavMuxer() = default;

    /**
     * @brief 析构：未 finalize 的文件会被收尾释放（但不删除文件）。
     */
    ~HydrocapLibavMuxer() override;

    HydrocapLibavMuxer(const HydrocapLibavMuxer&) = delete;
    HydrocapLibavMuxer& operator=(const HydrocapLibavMuxer&) = delete;

    /**
     * @brief 打开输出文件并创建对应容器上下文。
     * @param[in] config 路径、容器名与排布选项。
     * @return 成功返回 Ok；路径为空返回 InvalidArgument；容器不支持返回 NotSupported；
     *         已有打开的文件返回 AlreadyExists；路径不可写返回 IoError / PermissionDenied。
     * @post 成功后对象处于 Opened 状态，文件已被创建（可能还是 0 字节）。
     * @note fastStart 与 fragmented 都通过 mp4 的 movflags 表达；fragmented 优先，因为
     *       分片 MP4 本身就没有"moov 前置"这个概念。mkv 忽略这两个选项。
     */
    HydrocapStatus open(const port::HydrocapMuxerConfig& config) override;

    /**
     * @brief 按参数集添加一条流。
     * @param[in] parameters 编码器协商出的参数集。
     * @return 成功时携带流索引；未打开或已写头返回 FailedPrecondition；参数不自洽返回
     *         InvalidArgument；codecId 无法识别返回 NotSupported。
     * @pre 已 open 且尚未 writeHeader()。
     * @note 流的 time_base 直接取 parameters.timebase。包时间戳仍以纳秒传入，写包时
     *       一次性换到流时间基（writeHeader 之后这个基可能被 muxer 改成 1/1000 之类）。
     */
    HydrocapResult<int> addStream(const media::HydrocapCodecParameters& parameters) override;

    /**
     * @brief 写出文件头。
     * @return 成功返回 Ok；未打开或已写头返回 FailedPrecondition；没有流返回
     *         FailedPrecondition；libavformat 报错返回 MuxFailed。
     * @pre 至少成功 addStream 过一次。
     * @post 成功后对象处于 HeaderWritten 状态，此后不再接受 addStream。
     */
    HydrocapStatus writeHeader() override;

    /**
     * @brief 写入一个编码包。
     * @param[in] packet 编码包，streamIndex 必须来自 addStream 的返回值。
     * @return 成功返回 Ok；未写头/已收尾返回 FailedPrecondition；流索引越界、包为空或
     *         dts > pts 返回 InvalidArgument；写盘失败返回 MuxFailed / IoError。
     * @note 包数据在这里被拷贝一次进 AVPacket：编码器的缓冲可能被复用，封装器不能持有
     *       调用方的引用。
     */
    HydrocapStatus writePacket(const media::HydrocapEncodedPacket& packet) override;

    /**
     * @brief 写文件尾并释放资源。
     * @return 成功返回 Ok；未写头或已收尾返回 FailedPrecondition；写尾失败返回 MuxFailed。
     * @post 成功后对象处于 Finished 状态，不可再写入；输出文件已可被播放器读取。
     * @post 失败后对象处于 Closed 状态，输出文件是**半成品**，调用方必须 abort() 把它删掉。
     */
    HydrocapStatus finalize() override;

    /**
     * @brief 放弃当前文件：关闭句柄并删除自己写出的半成品。
     * @note 幂等且 noexcept。判据是"trailer 有没有写成功"，不是当前状态：
     *       finalize() 失败后状态同样是 Closed，但那时文件必须删。
     *       已 finalize 的对象调用它只做清理，不会删掉成品文件。
     * @note 配置里 keepOnAbort() 为真且文件非空时不删：那是写 `<目标>.part` 的场景，
     *       MKV 缺索引也能播，里面是用户已经录到的东西（见 HydrocapMuxerConfig::keepOnAbort）。
     */
    void abort() noexcept override;

#ifdef HYDROCAP_TEST_HOOKS
    /**
     * @brief 让下一次 finalize() 跳过 av_write_trailer，模拟写尾失败。
     * @note 编译期只对测试可见（HYDROCAP_BUILD_TESTS=ON 时由 CMake 注入宏）。
     *       为什么需要它：这条分支要 I/O 层出错才可能触发，试过的注入办法全部无效——
     *       把文件设成只读（faststart 第二遍写的是 open 时已建立的写句柄）、
     *       写到 NUL 设备、满盘都不产生 "trailer 失败"。留下一个未覆盖的分支，
     *       比留一个只有测试能打开的开关更糟：这条判据是 abort() 唯一会删错/漏删的地方。
     *       见 docs/05 §2。
     */
    void failTrailerForTest() noexcept { m_failTrailerForTest = true; }

    /**
     * @brief 查询周期落盘间隔。
     * @return 录制期间两次 AVIO flush 的最大间隔。
     * @note 不是每包 flush：磁盘满只要在 500 ms 内报出来就够，用户不需要硬实时。
     *       默认 AVIO 缓冲会把 ENOSPC 拖到 finalize，这才是要避免的。
     */
    [[nodiscard]] std::chrono::milliseconds periodicFlushIntervalForTest() const noexcept;
#endif

private:
    /**
     * @brief 内部状态。
     */
    enum class State {
        Closed,        /**< 未打开，或已 abort。 */
        Opened,        /**< 文件已创建，可加流。 */
        HeaderWritten, /**< 文件头已写，可写包。 */
        Finished,      /**< 文件尾已写，只读状态。 */
    };

    /**
     * @brief 释放 AVFormatContext 与 avio，不写文件尾。
     * @post m_context == nullptr 且 m_streams 为空。
     */
    void closeNative() noexcept;

    AVFormatContext* m_context{nullptr};  /**< libavformat 的上下文，拥有所有 AVStream。 */
    std::vector<AVStream*> m_streams;     /**< 按 addStream 顺序记录，索引即流索引。 */
    State m_state{State::Closed};         /**< 当前状态。 */
    std::filesystem::path m_path;         /**< 输出路径，abort 时用于清理半成品。 */
    bool m_trailerWritten{false};         /**< trailer 是否写成功；abort 的删除判据之一。 */
    bool m_keepOnAbort{false};            /**< 放弃时保留非空文件（`.part` 模式）。 */
    // 测试注入标志**常驻**，不跟着 HYDROCAP_TEST_HOOKS 走：那个宏是 PUBLIC 传播的，
    // 一旦有人拿着"宏对不上"的方式 include 本头（预编译制品、混编的第三方 TU），
    // 类布局就会不一致——而这个类正持着 AVFormatContext，布局错位是静默的内存踩踏，
    // 不是链接错误。一个 bool 本来就在 padding 里，代价为零。
    bool m_failTrailerForTest{false};     /**< 测试注入：下一次 finalize 直接失败。 */
    std::chrono::steady_clock::time_point m_lastAvioFlush{}; /**< 上次主动 flush 的时刻。 */
};

} // namespace hydrocap::mux
