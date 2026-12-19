#pragma once

/**
 * @file ihydrocapremuxer.h
 * @brief 重封装（remux）抽象：把一个已存在的文件里的编码包原样搬进另一个容器。
 *
 * 它和 IHydrocapMuxer 的区别只有一个：包从哪儿来。IHydrocapMuxer 的包由调用方（编码器）交进来，
 * 本接口自己从文件里读。共同点是**都不解码**——码流字节原样搬运，所以画质、音质零损失。
 *
 * 用途：D2 的收尾。录制期间写 `<目标名>.part`（固定 MKV，断电可播），停止时用本接口把它
 * 换封装成用户要的容器。崩溃留下的 `.part` 将来也走这条路（"修复"就是同一次流拷贝），
 * 但**"发现残留并触发修复"的入口还没有实现**，它在宿主程序里，见 `docs/03` S7。
 *
 * 契约：
 *   - 不重编码。输入流的 codec 参数原样复制，时间戳按各自时间基换算后重排。
 *   - 目标已存在时返回 AlreadyExists，绝不覆盖——调用方负责先确定一个空路径。
 *   - 失败时只删除**本次调用自己创建**的目标文件；`remux()` 返回前就已存在的目标一律不动
 *     （AlreadyExists 时连打开都不做）。
 *   - **调用方不得代为删除 target**：它无法区分"上次留下的半截文件"和"别人已经写好的
 *     成品"，而无差别删除会把后者不可逆地清掉。
 *   - 源文件一律不动（它是唯一的恢复依据）。
 *   - 时间戳精度受目标与中间容器限制：MKV 的时间基是 1/1000，经过它之后
 *     帧间隔会有 <0.5 ms 的舍入偏差，有界且不累积（见 docs/02 D2 的代价）。
 */

#include "hydrocap/core/hydrocapresult.h"
#include "hydrocap/core/hydrocapstatus.h"

#include <filesystem>
#include <string>

namespace hydrocap::port {

/**
 * @brief 重封装请求。
 */
struct HydrocapRemuxConfig {
    std::filesystem::path source;  /**< 输入文件，必须存在且可读。 */
    std::filesystem::path target;  /**< 输出文件；已存在时拒绝执行。 */
    std::string container{"mp4"};  /**< 目标容器名："mp4" / "mkv"。 */
    bool fastStart{true};          /**< 目标为 mp4 时把 moov 前置（对 mkv 无意义，会被忽略）。 */
};

/**
 * @brief 重封装器。
 * @note 一次调用处理一个文件；不持有跨调用的状态，可重复使用。
 */
class IHydrocapRemuxer {
public:
    virtual ~IHydrocapRemuxer() = default;

    IHydrocapRemuxer(const IHydrocapRemuxer&) = delete;
    IHydrocapRemuxer& operator=(const IHydrocapRemuxer&) = delete;

    /**
     * @brief 把 source 里的所有音视频流原样写进 target。
     * @param[in] config 源、目标与容器选项。
     * @return 成功返回 Ok；源不存在或不可读返回 IoError / PermissionDenied；
     *         源里没有任何音视频流返回 FailedPrecondition；容器不支持返回 NotSupported；
     *         目标已存在返回 AlreadyExists；写盘失败返回 MuxFailed / IoError。
     * @post 成功时 target 是完整可播的成品，source 未变；失败时 target 上不留**本次**创建的
     *       文件（AlreadyExists 的场合 target 里是别人的东西，一个字节都不动），source 未变。
     * @note 看到失败就自己去删 target 是错的：调用方不知道那个文件是谁写的。
     */
    virtual HydrocapStatus remux(const HydrocapRemuxConfig& config) = 0;

protected:
    IHydrocapRemuxer() = default;
};

} // namespace hydrocap::port
