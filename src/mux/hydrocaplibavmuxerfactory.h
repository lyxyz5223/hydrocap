#pragma once

/**
 * @file hydrocaplibavmuxerfactory.h
 * @brief 封装器工厂：把"造一个 libavformat 封装器"收在一个函数调用后面。
 *
 * 会话层持有的是 IHydrocapMuxerFactory&，不认识 HydrocapLibavMuxer。这样将来换成
 * 别的封装实现（或测试里换成 Fake）时，会话代码一行都不用改。
 */

#include "hydrocap/port/ihydrocapfactories.h"

#include <memory>

namespace hydrocap::mux {

/**
 * @brief libavformat 封装器工厂。
 */
class HydrocapLibavMuxerFactory final : public port::IHydrocapMuxerFactory {
public:
    /**
     * @brief 按配置创建一个尚未打开的封装器。
     * @param[in] config 输出路径与容器选项。
     * @return 成功时携带封装器；容器名不受支持返回 NotSupported。
     * @note 这里只校验参数，不创建文件——文件在 open() 时才出现，失败不会留下空文件。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapMuxer>> createMuxer(
        const port::HydrocapMuxerConfig& config) override;

    /**
     * @brief 创建一个重封装器。
     * @return 成功时携带重封装器；本实现恒成功。
     * @note 与 createMuxer 不同，这里没有可校验的参数——源、目标与容器都在 remux() 时给出。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapRemuxer>> createRemuxer() override;
};

/**
 * @brief libav 后期处理工厂：造转码器与分段拼接器。
 * @note 单独一个工厂而不是挂在封装器工厂上：剪辑与"换容器"是两类能力，
 *       接口里本来就是两个工厂（见 IHydrocapPostProcessFactory 的注释）。
 */
class HydrocapLibavPostProcessFactory final : public port::IHydrocapPostProcessFactory {
public:
    /**
     * @brief 造一个转码器。
     * @return 成功时携带转码器；本实现恒成功。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapTranscoder>> createTranscoder() override;

    /**
     * @brief 造一个分段拼接器。
     * @return 成功时携带拼接器；本实现恒成功。
     */
    HydrocapResult<std::unique_ptr<port::IHydrocapSegmentJoiner>> createJoiner() override;
};

} // namespace hydrocap::mux
