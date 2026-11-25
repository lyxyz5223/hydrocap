#pragma once

/**
 * @file wpsreclibavencoderfactory.h
 * @brief 编码器工厂：把"造一个 libavcodec 编码器"收在一个函数调用后面。
 *
 * 会话层持有 IWpsRecEncoderFactory&，不认识 WpsRecLibavVideoEncoder。将来接入硬件
 * 编码器实现、或测试里换成 Fake 时，会话代码一行都不用改。
 */

#include "wpsrec/port/iwpsrecfactories.h"

namespace wpsrec::codec {

/**
 * @brief libavcodec 编码器工厂。
 */
class WpsRecLibavEncoderFactory final : public port::IWpsRecEncoderFactory {
public:
    /**
     * @brief 创建一个尚未打开的视频编码器。
     * @param[in] codecId "h264" / "hevc"；空表示 h264。
     * @return 成功时携带编码器；编码名不认识返回 NotSupported。
     * @note 这里只校验名字，不探测本机后端——真正的可用性由 open() 回答，
     *       这样"名字支持但机器上没有编码器"会得到一条带具体原因的 NotSupported。
     */
    WpsRecResult<std::unique_ptr<port::IWpsRecVideoEncoder>> createVideoEncoder(
        std::string_view codecId) override;

    /**
     * @brief 创建一个尚未打开的音频编码器。
     * @param[in] codecId "aac"；空表示 aac。
     * @return 成功时携带编码器；编码名不认识返回 NotSupported。
     * @note 与视频同样只校验名字，不探测本机后端——真正的可用性由 open() 回答，
     *       这样"名字支持但机器上没有编码器"会得到一条带具体原因的 NotSupported。
     */
    WpsRecResult<std::unique_ptr<port::IWpsRecAudioEncoder>> createAudioEncoder(
        std::string_view codecId) override;
};

} // namespace wpsrec::codec
