#pragma once

/**
 * @file wpsrecdefaultsessionfactory.h
 * @brief 组合根之外唯一需要认识的会话工厂：把三个后端工厂装配成一次录制。
 *
 * 入口（CLI / GUI）只持有一个 `IWpsRecSessionFactory&`，
 * 既不需要知道采集走 GDI 还是 DXGI，也不需要知道封装走 libavformat。
 */

#include "wpsrec/config/wpsrecrecordingconfig.h"
#include "wpsrec/core/wpsrecresult.h"
#include "wpsrec/port/iwpsrecfactories.h"

#include <memory>

namespace wpsrec::session {

/**
 * @brief 默认会话工厂：不做任何后端决策，只负责校验配置并转交构造。
 */
class WpsRecDefaultSessionFactory final : public port::IWpsRecSessionFactory {
public:
    /**
     * @brief 构造函数。
     * @param[in] sources  采集源工厂，生命周期必须长于本对象及其创建出的会话。
     * @param[in] encoders 编码器工厂，生命周期同上。
     * @param[in] muxers   封装器工厂，生命周期同上。
     */
    WpsRecDefaultSessionFactory(port::IWpsRecSourceFactory& sources,
                                port::IWpsRecEncoderFactory& encoders,
                                port::IWpsRecMuxerFactory& muxers);

    /**
     * @brief 按配置创建一个尚未开始的会话。
     * @param[in] config 完整录制配置。
     * @return 成功时携带会话；配置不自洽返回 InvalidArgument；
     *         当前只支持"仅视频"，音频轨道未实现返回 NotSupported。
     * @note 这里只校验与构造，不碰设备——设备在 start() 时才被占用。
     */
    WpsRecResult<std::unique_ptr<port::IWpsRecRecordingSession>> create(
        const config::WpsRecRecordingConfig& config) override;

private:
    port::IWpsRecSourceFactory& m_sources;   /**< 采集源工厂。 */
    port::IWpsRecEncoderFactory& m_encoders; /**< 编码器工厂。 */
    port::IWpsRecMuxerFactory& m_muxers;     /**< 封装器工厂。 */
};

} // namespace wpsrec::session
