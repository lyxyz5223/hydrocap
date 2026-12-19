#pragma once

/**
 * @file hydrocaplibavencoderfactory.h
 * @brief 编码器工厂：把"造一个 libavcodec 编码器"收在一个函数调用后面。
 *
 * 会话层持有 IHydrocapEncoderFactory&，不认识 HydrocapLibavVideoEncoder。将来接入硬件
 * 编码器实现、或测试里换成 Fake 时，会话代码一行都不用改。
 */

#include "hydrocap/port/ihydrocapfactories.h"

#include <string_view>
#include <vector>

namespace hydrocap::codec {

/**
 * @brief libavcodec 编码器工厂。
 */
class HydrocapLibavEncoderFactory final : public port::IHydrocapEncoderFactory {
public:
    /**
     * @brief 创建一个尚未打开的视频编码器。
     * @param[in] codecId "h264" / "hevc"；空表示 h264。
     * @return 成功时携带编码器；编码名不认识返回 NotSupported。
     * @note 这里只校验名字，不探测本机后端——真正的可用性由 open() 回答，
     *       这样"名字支持但机器上没有编码器"会得到一条带具体原因的 NotSupported。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapVideoEncoder>> createVideoEncoder(
        std::string_view codecId) override;

    /**
     * @brief 创建一个尚未打开的音频编码器。
     * @param[in] codecId "aac"；空表示 aac。
     * @return 成功时携带编码器；编码名不认识返回 NotSupported。
     * @note 与视频同样只校验名字，不探测本机后端——真正的可用性由 open() 回答，
     *       这样"名字支持但机器上没有编码器"会得到一条带具体原因的 NotSupported。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapAudioEncoder>> createAudioEncoder(
        std::string_view codecId) override;

    /**
     * @brief 创建一个视频处理器：把帧缩放到目标尺寸。
     * @param[in] target 目标格式，只用 width/height。
     * @return 成功时携带处理器；宽高非正或奇数返回 InvalidArgument。
     * @note 只造对象、不建 sws 上下文：真正按输入格式建上下文发生在第一次 process()。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapVideoProcessor>> createVideoProcessor(
        const media::HydrocapVideoFormat& target) override;

    /**
     * @brief 创建一个两路混音器。
     * @param[in] inputs 每路的增益与标签，长度必须是 2。
     * @return 成功时携带混音器；路数不对返回 InvalidArgument。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapAudioProcessor>> createAudioMixer(
        std::vector<port::HydrocapMixerInput> inputs) override;
};

} // namespace hydrocap::codec
