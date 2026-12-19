#pragma once

/**
 * @file ihydrocaptranscoder.h
 * @brief 后期处理（转码 / 裁剪 / 拼接 / 转 GIF）。
 * @note 与录制共用"编码 + 封装"的抽象，但它是独立入口：可以脱离录制会话单独跑，
 *       也可以由 CLI 的 post 子命令驱动。
 */

#include "hydrocap/core/hydrocapresult.h"
#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocaptimebase.h"
#include "hydrocap/port/ihydrocapencoder.h"

#include <filesystem>
#include <string>
#include <vector>

namespace hydrocap::port {

/**
 * @brief 一次转码/裁剪请求。
 */
struct HydrocapClickFocus {
    media::HydrocapMediaTime time{0};
    double x{0};
    double y{0};
};

struct HydrocapTranscodeRequest {
    std::filesystem::path input;  /**< 输入文件。 */
    std::filesystem::path output; /**< 输出文件。 */

    media::HydrocapMediaTime trimBegin{0}; /**< 裁剪起点。 */
    media::HydrocapMediaTime trimEnd{0};   /**< 裁剪终点；0 表示到结尾。 */

    HydrocapEncoderConfig video;    /**< 视频重编码参数。 */
    HydrocapEncoderConfig audio;    /**< 音频重编码参数。 */
    std::string container{"mp4"}; /**< 输出容器。 */
    std::vector<HydrocapClickFocus> clickFocus;
    bool copyStreams{false};      /**< true 表示只重封装不重编码；参数不匹配时实现应回退重编码。 */
};

/**
 * @brief 后期处理的进度观察者。
 */
class IHydrocapProgressObserver {
public:
    virtual ~IHydrocapProgressObserver() = default;

    /**
     * @brief 进度更新。
     * @param[in] fraction 已完成比例，范围 0.0 ~ 1.0。
     */
    virtual void onProgress(double /*fraction*/) {}

    /**
     * @brief 查询是否请求取消。
     * @return true 表示调用方要求尽快中止。
     * @note 实现应在每个关键节点检查一次，命中后返回 cancelled 并清理半成品。
     */
    [[nodiscard]] virtual bool cancelled() const { return false; }
};

/**
 * @brief 不关心进度、永不取消的观察者。
 * @note 给"只想跑完、不需要 UI 反馈"的调用方（测试、批量脚本）当实参用。
 */
class HydrocapNullProgressObserver final : public IHydrocapProgressObserver {};

/**
 * @brief 转码器：读一个文件、按请求写出另一个文件。
 */
class IHydrocapTranscoder {
public:
    virtual ~IHydrocapTranscoder() = default;

    IHydrocapTranscoder(const IHydrocapTranscoder&) = delete;
    IHydrocapTranscoder& operator=(const IHydrocapTranscoder&) = delete;

    /**
     * @brief 执行转码。
     * @param[in] request  转码请求。
     * @param[in] observer 进度与取消回调，全程有效。
     * @return 成功返回 Ok；输入不可读返回 IoError；参数不支持返回 NotSupported；
     *         被取消返回 cancelled（此时不应留下半成品文件）。
     */
    virtual HydrocapStatus run(const HydrocapTranscodeRequest& request,
                             IHydrocapProgressObserver& observer) = 0;

protected:
    IHydrocapTranscoder() = default;
};

/**
 * @brief 分段拼接器：多段同参数文件无损合并。
 * @note 服务的是"把几段录好的文件拼成一条"的剪辑需求。
 *       暂停/续录**不**依赖它：D1 用单文件 + pts 平移，崩溃恢复用 D2 的 `<目标名>.part`
 *       + 收尾重封装——两条路都不产生多段。产品上由 `IHydrocapPostProcessFactory::createJoiner()`
 *       产出（GUI 合并页与 CLI 的 `--join` 都用它）。
 */
class IHydrocapSegmentJoiner {
public:
    virtual ~IHydrocapSegmentJoiner() = default;

    IHydrocapSegmentJoiner(const IHydrocapSegmentJoiner&) = delete;
    IHydrocapSegmentJoiner& operator=(const IHydrocapSegmentJoiner&) = delete;

    /**
     * @brief 按顺序拼接分段。
     * @param[in] segments 分段文件列表，顺序即播放顺序。
     * @param[in] output   输出文件路径。
     * @param[in] observer 进度与取消回调，全程有效；实现应在每段开始前和拷贝过程中检查
     *                     `cancelled()`，命中后返回 cancelled 并删除半成品输出。
     * @return 成功时携带输出路径；分段参数不一致返回 InvalidArgument（调用方应改为重编码）；
     *         被取消返回 cancelled（此时不应留下半成品文件）。
     */
    virtual HydrocapResult<std::filesystem::path> join(
        const std::vector<std::filesystem::path>& segments,
        const std::filesystem::path& output,
        IHydrocapProgressObserver& observer) = 0;

protected:
    IHydrocapSegmentJoiner() = default;
};

} // namespace hydrocap::port
