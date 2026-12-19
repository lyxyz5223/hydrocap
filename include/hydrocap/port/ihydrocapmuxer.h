#pragma once

/**
 * @file ihydrocapmuxer.h
 * @brief 封装器抽象。
 *
 * 只接受 HydrocapCodecParameters 与 HydrocapEncodedPacket，因此它同时支持"视频+音频"、
 * "仅视频"、"仅音频"，也能接未来的字幕轨——对模态无感。
 *
 * 生命周期：
 *   closed --open--> addStream(...)* --> writeHeader --> writePacket(...)* --> finalize
 *   任何一步失败后允许 abort()；abort 必须幂等且不抛异常。
 *
 * 线程契约：writePacket 非线程安全，必须由**同一线程**按时间戳（DTS）交错调用；
 *           多轨录制时由会话层做 interleaving，封装器不猜顺序。
 */

#include "hydrocap/core/hydrocapresult.h"
#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocapcodecparameters.h"
#include "hydrocap/media/hydrocapencodedpacket.h"

#include <filesystem>
#include <string>

namespace hydrocap::port {

/**
 * @brief 封装参数。
 */
struct HydrocapMuxerConfig {
    std::filesystem::path path;         /**< 输出文件路径。 */
    std::string container{"mp4"};       /**< 容器名："mp4" / "mkv"。 */
    bool fastStart{true};               /**< moov 前置，便于边下边播。 */
    bool fragmented{false};             /**< 分片 MP4：断电更抗损。 */

    /**
     * @brief abort() 时是否保留已写入内容的文件。
     * @note 默认 false，即"放弃 = 删掉半成品"——没有 moov 的 mp4 确实打不开，留着只是垃圾。
     *       写 `<目标>.part`（容器固定 MKV）时必须置 true：MKV 缺尾部索引也能播到最后
     *       一个簇，那里面是用户已经录到的东西，删掉等于把一次失败的收尾变成数据丢失。
     *       0 字节的文件不受此开关保护，照样删除。
     */
    bool keepOnAbort{false};
};

/**
 * @brief 容器写入器。
 */
class IHydrocapMuxer {
public:
    virtual ~IHydrocapMuxer() = default;

    IHydrocapMuxer(const IHydrocapMuxer&) = delete;
    IHydrocapMuxer& operator=(const IHydrocapMuxer&) = delete;

    /**
     * @brief 打开输出文件并初始化容器。
     * @param[in] config 路径、容器类型与排布选项。
     * @return 成功返回 Ok；路径不可写返回 IoError；重复打开返回 AlreadyExists。
     */
    virtual HydrocapStatus open(const HydrocapMuxerConfig& config) = 0;

    /**
     * @brief 添加一条流。
     * @param[in] parameters 编码器协商出的参数集。
     * @return 成功时携带该流的索引（写进 HydrocapEncodedPacket::streamIndex）；
     *         未 open 返回 FailedPrecondition；参数不自洽返回 InvalidArgument。
     * @pre 已 open，且尚未调用 writeHeader()。
     */
    virtual HydrocapResult<int> addStream(const media::HydrocapCodecParameters& parameters) = 0;

    /**
     * @brief 写出文件头。
     * @return 成功返回 Ok；没有任何流返回 FailedPrecondition。
     * @pre 至少 addStream 过一次。
     */
    virtual HydrocapStatus writeHeader() = 0;

    /**
     * @brief 写入一个包。
     * @param[in] packet 编码包，其 streamIndex 必须来自 addStream 的返回值。
     * @return 成功返回 Ok；未写头返回 FailedPrecondition；写盘失败返回 MuxFailed / IoError。
     */
    virtual HydrocapStatus writePacket(const media::HydrocapEncodedPacket& packet) = 0;

    /**
     * @brief 冲刷缓冲并写文件尾。
     * @return 成功返回 Ok；未写头返回 FailedPrecondition。
     * @post 未调用它产出的文件不可播放；调用后对象不可再写入。
     */
    virtual HydrocapStatus finalize() = 0;

    /**
     * @brief 放弃当前文件（可删除半成品）。
     * @note 异常路径专用，幂等且不抛异常。
     * @note 是否真的删掉文件由 `HydrocapMuxerConfig::keepOnAbort` 决定，默认删。
     */
    virtual void abort() noexcept = 0;

protected:
    IHydrocapMuxer() = default;
};

} // namespace hydrocap::port
