#pragma once

/**
 * @file hydrocapruntime.h
 * @brief 组合根：整个程序里只有这里认识"真实实现是哪几个"。
 *
 * 两个入口（GUI / CLI）都持有一份 `HydrocapRuntime`，只从它身上取
 * `IHydrocapSessionFactory&` 之后就不再关心后端。测试要换掉采集或编码时，
 * 换的是这一层注入的对象，而不是入口里的分支——这也是为什么本文件里
 * 没有一处 `if (测试)`。
 *
 * 它原先叫 `hydrocapliruntime`、住在 `src/cli`：GUI 一落地，那个名字就成了假话——
 * 同一套装配被两个进程用着，谁也不是它的主人。
 */

#include "capture/hydrocapwindowssourcefactory.h"
#include "hydrocap/port/ihydrocapclock.h"
#include "hydrocap/port/ihydrocapdeviceenumerator.h"
#include "hydrocap/port/ihydrocapfactories.h"

#include <memory>

namespace hydrocap::runtime {

/**
 * @brief 一次进程运行需要的全部后端。
 * @note 成员声明顺序就是依赖顺序：会话工厂引用前三个，所以它必须最后声明
 *       （逆序析构 → 会话工厂先走）。
 */
struct HydrocapRuntime {
    std::unique_ptr<port::IHydrocapClock> clock;             /**< 单调时钟，采集与会话共用。 */
    std::unique_ptr<port::IHydrocapSourceFactory> sources;   /**< 采集源工厂（Win32）。 */
    std::unique_ptr<port::IHydrocapEncoderFactory> encoders; /**< 编码器工厂（libav）。 */
    std::unique_ptr<port::IHydrocapMuxerFactory> muxers;     /**< 封装/重封装工厂（libav）。 */
    /**
     * @brief 设备枚举器（显示器 / 麦克风 / 回环）。
     * @note GUI 的"录哪块屏、录哪只麦克风"下拉框都从这里取；CLI 暂未暴露。
     *       它不依赖采集源工厂——枚举只读系统状态，不打开设备。
     */
    std::unique_ptr<port::IHydrocapDeviceEnumerator> devices;
    std::unique_ptr<port::IHydrocapSessionFactory> sessions; /**< 会话工厂（组合前三个）。 */

    /**
     * @brief 后期处理工厂（剪辑：裁剪 / 拆分 / 合并）。
     * @note 与录制链路完全独立：录制不进它，它也不碰录制锁——录制中也能剪已有文件。
     */
    std::unique_ptr<port::IHydrocapPostProcessFactory> postProcess;
};

/**
 * @brief 装配一套真实后端。
 * @param[in] clickHooks 点击高亮的接线，可为空。
 * @return 成功时携带运行时；装配失败（时钟或工厂造不出来）返回对应错误。
 * @note 这里**不**需要 FFmpeg 是否就绪的判断：`hydrocap_mux` / `hydrocap_codec` 不存在时
 *       依赖它的入口目标根本不会被构建（见 src/cli/CMakeLists.txt、src/gui/CMakeLists.txt）。
 */
[[nodiscard]] HydrocapResult<std::unique_ptr<HydrocapRuntime>> createRuntime(
    capture::HydrocapClickHighlightHooks clickHooks = {});

} // namespace hydrocap::runtime
