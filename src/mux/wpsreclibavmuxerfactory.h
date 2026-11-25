#pragma once

/**
 * @file wpsreclibavmuxerfactory.h
 * @brief 封装器工厂：把"造一个 libavformat 封装器"收在一个函数调用后面。
 *
 * 会话层持有的是 IWpsRecMuxerFactory&，不认识 WpsRecLibavMuxer。这样将来换成
 * 别的封装实现（或测试里换成 Fake）时，会话代码一行都不用改。
 */

#include "wpsrec/port/iwpsrecfactories.h"

namespace wpsrec::mux {

/**
 * @brief libavformat 封装器工厂。
 */
class WpsRecLibavMuxerFactory final : public port::IWpsRecMuxerFactory {
public:
    /**
     * @brief 按配置创建一个尚未打开的封装器。
     * @param[in] config 输出路径与容器选项。
     * @return 成功时携带封装器；容器名不受支持返回 NotSupported。
     * @note 这里只校验参数，不创建文件——文件在 open() 时才出现，失败不会留下空文件。
     */
    WpsRecResult<std::unique_ptr<port::IWpsRecMuxer>> createMuxer(
        const port::WpsRecMuxerConfig& config) override;

    /**
     * @brief 创建一个重封装器。
     * @return 成功时携带重封装器；本实现恒成功。
     * @note 与 createMuxer 不同，这里没有可校验的参数——源、目标与容器都在 remux() 时给出。
     */
    WpsRecResult<std::unique_ptr<port::IWpsRecRemuxer>> createRemuxer() override;
};

} // namespace wpsrec::mux
