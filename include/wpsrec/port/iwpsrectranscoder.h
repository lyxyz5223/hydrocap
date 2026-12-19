#pragma once

/**
 * @file iwpsrectranscoder.h
 * @brief 后期处理（转码 / 裁剪 / 拼接 / 转 GIF）。
 * @note 与录制共用"编码 + 封装"的抽象，但它是独立入口：可以脱离录制会话单独跑，
 *       也可以由 CLI 的 post 子命令驱动。
 */

#include "wpsrec/core/wpsrecresult.h"
#include "wpsrec/core/wpsrecstatus.h"
#include "wpsrec/media/wpsrectimebase.h"
#include "wpsrec/port/iwpsrecencoder.h"

#include <filesystem>
#include <string>
#include <vector>

namespace wpsrec::port {

/**
 * @brief 一次转码/裁剪请求。
 */
struct WpsRecClickFocus {
    media::WpsRecMediaTime time{0};
    double x{0};
    double y{0};
};

struct WpsRecTranscodeRequest {
    std::filesystem::path input;  /**< 输入文件。 */
    std::filesystem::path output; /**< 输出文件。 */

    media::WpsRecMediaTime trimBegin{0}; /**< 裁剪起点。 */
    media::WpsRecMediaTime trimEnd{0};   /**< 裁剪终点；0 表示到结尾。 */

    WpsRecEncoderConfig video;    /**< 视频重编码参数。 */
    WpsRecEncoderConfig audio;    /**< 音频重编码参数。 */
    std::string container{"mp4"}; /**< 输出容器。 */
    std::vector<WpsRecClickFocus> clickFocus;
    bool copyStreams{false};      /**< true 表示只重封装不重编码；参数不匹配时实现应回退重编码。 */
};

/**
 * @brief 后期处理的进度观察者。
 */
class IWpsRecProgressObserver {
public:
    virtual ~IWpsRecProgressObserver() = default;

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
class WpsRecNullProgressObserver final : public IWpsRecProgressObserver {};

/**
 * @brief 转码器：读一个文件、按请求写出另一个文件。
 */
class IWpsRecTranscoder {
public:
    virtual ~IWpsRecTranscoder() = default;

    IWpsRecTranscoder(const IWpsRecTranscoder&) = delete;
    IWpsRecTranscoder& operator=(const IWpsRecTranscoder&) = delete;

    /**
     * @brief 执行转码。
     * @param[in] request  转码请求。
     * @param[in] observer 进度与取消回调，全程有效。
     * @return 成功返回 Ok；输入不可读返回 IoError；参数不支持返回 NotSupported；
     *         被取消返回 cancelled（此时不应留下半成品文件）。
     */
    virtual WpsRecStatus run(const WpsRecTranscodeRequest& request,
                             IWpsRecProgressObserver& observer) = 0;

protected:
    IWpsRecTranscoder() = default;
};

/**
 * @brief 分段拼接器：多段同参数文件无损合并。
 * @note 服务的是"把几段录好的文件拼成一条"的剪辑需求。
 *       暂停/续录**不**依赖它：D1 用单文件 + pts 平移，崩溃恢复用 D2 的 `<目标名>.part`
 *       + 收尾重封装——两条路都不产生多段。产品上由 `IWpsRecPostProcessFactory::createJoiner()`
 *       产出（GUI 合并页与 CLI 的 `--join` 都用它）。
 */
class IWpsRecSegmentJoiner {
public:
    virtual ~IWpsRecSegmentJoiner() = default;

    IWpsRecSegmentJoiner(const IWpsRecSegmentJoiner&) = delete;
    IWpsRecSegmentJoiner& operator=(const IWpsRecSegmentJoiner&) = delete;

    /**
     * @brief 按顺序拼接分段。
     * @param[in] segments 分段文件列表，顺序即播放顺序。
     * @param[in] output   输出文件路径。
     * @param[in] observer 进度与取消回调，全程有效；实现应在每段开始前和拷贝过程中检查
     *                     `cancelled()`，命中后返回 cancelled 并删除半成品输出。
     * @return 成功时携带输出路径；分段参数不一致返回 InvalidArgument（调用方应改为重编码）；
     *         被取消返回 cancelled（此时不应留下半成品文件）。
     */
    virtual WpsRecResult<std::filesystem::path> join(
        const std::vector<std::filesystem::path>& segments,
        const std::filesystem::path& output,
        IWpsRecProgressObserver& observer) = 0;

protected:
    IWpsRecSegmentJoiner() = default;
};

} // namespace wpsrec::port
