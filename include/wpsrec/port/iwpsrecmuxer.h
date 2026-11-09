#pragma once

/**
 * @file iwpsrecmuxer.h
 * @brief 封装器抽象。
 *
 * 只接受 WpsRecCodecParameters 与 WpsRecEncodedPacket，因此它同时支持"视频+音频"、
 * "仅视频"、"仅音频"，也能接未来的字幕轨——对模态无感。
 *
 * 生命周期：
 *   closed --open--> addStream(...)* --> writeHeader --> writePacket(...)* --> finalize
 *   任何一步失败后允许 abort()；abort 必须幂等且不抛异常。
 *
 * 线程契约：writePacket 非线程安全，必须由**同一线程**按时间戳（DTS）交错调用；
 *           多轨录制时由会话层做 interleaving，封装器不猜顺序。
 */

#include "wpsrec/core/wpsrecresult.h"
#include "wpsrec/core/wpsrecstatus.h"
#include "wpsrec/media/wpsreccodecparameters.h"
#include "wpsrec/media/wpsrecencodedpacket.h"

#include <filesystem>
#include <string>

namespace wpsrec::port {

/**
 * @brief 封装参数。
 */
struct WpsRecMuxerConfig {
    std::filesystem::path path;         /**< 输出文件路径。 */
    std::string container{"mp4"};       /**< 容器名："mp4" / "mkv"。 */
    bool fastStart{true};               /**< moov 前置，便于边下边播。 */
    bool fragmented{false};             /**< 分片 MP4：断电更抗损。 */
};

/**
 * @brief 容器写入器。
 */
class IWpsRecMuxer {
public:
    virtual ~IWpsRecMuxer() = default;

    IWpsRecMuxer(const IWpsRecMuxer&) = delete;
    IWpsRecMuxer& operator=(const IWpsRecMuxer&) = delete;

    /**
     * @brief 打开输出文件并初始化容器。
     * @param[in] config 路径、容器类型与排布选项。
     * @return 成功返回 Ok；路径不可写返回 IoError；重复打开返回 AlreadyExists。
     */
    virtual WpsRecStatus open(const WpsRecMuxerConfig& config) = 0;

    /**
     * @brief 添加一条流。
     * @param[in] parameters 编码器协商出的参数集。
     * @return 成功时携带该流的索引（写进 WpsRecEncodedPacket::streamIndex）；
     *         未 open 返回 FailedPrecondition；参数不自洽返回 InvalidArgument。
     * @pre 已 open，且尚未调用 writeHeader()。
     */
    virtual WpsRecResult<int> addStream(const media::WpsRecCodecParameters& parameters) = 0;

    /**
     * @brief 写出文件头。
     * @return 成功返回 Ok；没有任何流返回 FailedPrecondition。
     * @pre 至少 addStream 过一次。
     */
    virtual WpsRecStatus writeHeader() = 0;

    /**
     * @brief 写入一个包。
     * @param[in] packet 编码包，其 streamIndex 必须来自 addStream 的返回值。
     * @return 成功返回 Ok；未写头返回 FailedPrecondition；写盘失败返回 MuxFailed / IoError。
     */
    virtual WpsRecStatus writePacket(const media::WpsRecEncodedPacket& packet) = 0;

    /**
     * @brief 冲刷缓冲并写文件尾。
     * @return 成功返回 Ok；未写头返回 FailedPrecondition。
     * @post 未调用它产出的文件不可播放；调用后对象不可再写入。
     */
    virtual WpsRecStatus finalize() = 0;

    /**
     * @brief 放弃当前文件（可删除半成品）。
     * @note 异常路径专用，幂等且不抛异常。
     */
    virtual void abort() noexcept = 0;

protected:
    IWpsRecMuxer() = default;
};

} // namespace wpsrec::port
