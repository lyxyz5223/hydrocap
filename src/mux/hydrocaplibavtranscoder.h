#pragma once

/**
 * @file hydrocaplibavtranscoder.h
 * @brief libavformat/libavcodec 的 IHydrocapTranscoder 实现。
 *
 * 服务 FR-B5 的三件事：
 *   * 裁剪首尾（FR-B5-3）：`trimBegin` / `trimEnd` 之间导出成一个新文件；
 *   * 拆分（FR-B5-4）：同一个入口跑两次，一次 [0, split)，一次 [split, end)；
 *   * 流拷贝优先（FR-B5-6）：参数一致时不重编码，剪切点不在关键帧上时自动改重编码。
 *
 * 为什么"流拷贝 + 重编码"两条路写在同一个类里：它们共用"打开 → 定位 → 逐包处理 →
 * 收尾"这一整段骨架，差别只在"包原样搬"还是"解成帧再编"。拆成两个类的话，骨架会
 * 抄两遍，将来改一处（比如取消检查的位置）就得记得改第二处。
 *
 * 线程契约：一次 run() 在调用线程上同步跑完；进度与取消通过 IHydrocapProgressObserver
 * 回调，实现不另起线程。
 */

#include "hydrocap/port/ihydrocaptranscoder.h"

#include <mutex>

namespace hydrocap::mux {

/**
 * @brief 基于 libav 的转码器。
 * @note 无跨调用状态：每次 run() 自己开输入、开输出、收尾。可重复使用。
 */
class HydrocapLibavTranscoder final : public port::IHydrocapTranscoder {
public:
    HydrocapLibavTranscoder() = default;
    ~HydrocapLibavTranscoder() override = default;

    HydrocapLibavTranscoder(const HydrocapLibavTranscoder&) = delete;
    HydrocapLibavTranscoder& operator=(const HydrocapLibavTranscoder&) = delete;

    /**
     * @brief 执行一次裁剪/转码。
     * @param[in] request  请求。
     * @param[in] observer 进度与取消。
     * @return 成功返回 Ok；输入不可读返回 IoError；参数不支持返回 NotSupported；
     *         被取消返回 Cancelled 且**不留半成品**。
     */
    HydrocapStatus run(const port::HydrocapTranscodeRequest& request,
                     port::IHydrocapProgressObserver& observer) override;

private:
    /**
     * @brief 重编码路径：解码每一帧、重新编码、写进新容器。
     * @param[in] request    请求。
     * @param[in] observer   进度与取消。
     * @param[in] sourcePath 输入的 UTF-8 路径。
     * @param[in] targetPath 输出的 UTF-8 路径。
     * @return 成功返回 Ok；被取消返回 Cancelled 且不留半成品。
     * @note 与流拷贝分开实现：重编码要维护"解码器 + 编码器 + 时间基换算"三份状态，
     *       混进同一个函数里会让流拷贝那条最容易出错的边界（pts 平移）被淹掉。
     */
    HydrocapStatus runReencode(const port::HydrocapTranscodeRequest& request,
                             port::IHydrocapProgressObserver& observer,
                             const std::string& sourcePath,
                             const std::string& targetPath);
};

/**
 * @brief 基于 libav 的分段拼接器（FR-B5-5）。
 * @note 只做**流拷贝**拼接：要求各段编码参数一致，不一致时按接口约定报 InvalidArgument，
 *       由调用方改用重编码（`HydrocapLibavTranscoder`）。
 */
class HydrocapLibavSegmentJoiner final : public port::IHydrocapSegmentJoiner {
public:
    HydrocapLibavSegmentJoiner() = default;
    ~HydrocapLibavSegmentJoiner() override = default;

    HydrocapLibavSegmentJoiner(const HydrocapLibavSegmentJoiner&) = delete;
    HydrocapLibavSegmentJoiner& operator=(const HydrocapLibavSegmentJoiner&) = delete;

    /**
     * @brief 按顺序拼接分段。
     * @param[in] segments 分段文件列表，顺序即播放顺序。
     * @param[in] output   输出文件路径；已存在时拒绝执行。
     * @param[in] observer 进度与取消回调；每段开始前与拷贝过程中检查取消。
     * @return 成功时携带输出路径；参数不一致返回 InvalidArgument；被取消返回 cancelled
     *         并删除半成品输出。
     */
    HydrocapResult<std::filesystem::path> join(
        const std::vector<std::filesystem::path>& segments,
        const std::filesystem::path& output,
        port::IHydrocapProgressObserver& observer) override;
};

} // namespace hydrocap::mux
