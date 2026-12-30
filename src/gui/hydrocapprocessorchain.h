#pragma once

/**
 * @file hydrocapprocessorchain.h
 * @brief 把多个 `IHydrocapVideoProcessor` 串成一条链。
 * @note 会话层只接受一个 `videoOverlay`，但画中画、标注可以同时开。与其把会话接口改成
 *       "处理器数组"，不如在 GUI 层把多个处理器合成一个——会话仍然只看见一个处理器，
 *       处理器之间的顺序与组合方式留在真正知道业务含义的那一层。
 */

#include "hydrocap/port/ihydrocapmediaprocessor.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

namespace hydrocap::media {
class HydrocapFrameBuffer;
}

namespace hydrocap::gui {

/**
 * @brief 标识当前处理器链上可安全就地覆写的链内独占帧缓冲。
 *
 * 上游阶段分配/复用缓冲并在当前线程同步向下游交付时建立此作用域（同时登记预期引用计数：
 * 缓冲留在上游复用池中时为 2，未入池时为 1）。下游阶段若观察到 `canMutateFrameInPlace(in)`
 * 为 true（同线程链路内且 `buffer.use_count() == expectedOwners`），即可直接就地混合脏区，
 * 既消除多组图层间的整帧拷贝，又不破坏上游缓冲池在帧被 FrameTap / 编码器暂存后的跨帧复用。
 */
class HydrocapMutableFrameScope final {
public:
    explicit HydrocapMutableFrameScope(const media::HydrocapFrameBuffer* buffer,
                                       long expectedOwners = 1) noexcept;
    ~HydrocapMutableFrameScope();
    HydrocapMutableFrameScope(const HydrocapMutableFrameScope&) = delete;
    HydrocapMutableFrameScope& operator=(const HydrocapMutableFrameScope&) = delete;

private:
    const media::HydrocapFrameBuffer* m_previous{nullptr};
    long m_previousExpectedOwners{0};
};

/** @brief 判断输入帧缓冲是否属于当前处理器链且独占所有权，可安全就地混合。 */
[[nodiscard]] bool canMutateFrameInPlace(const media::HydrocapVideoFrame& frame) noexcept;

class HydrocapVideoProcessorChain final : public port::IHydrocapVideoProcessor {
public:
    explicit HydrocapVideoProcessorChain(
        std::vector<std::shared_ptr<port::IHydrocapVideoProcessor>> processors,
        std::function<std::vector<bool>(int, int)> plan = {});

    [[nodiscard]] std::string_view name() const noexcept override { return "chain"; }

    HydrocapStatus process(const media::HydrocapVideoFrame& in,
                         port::IHydrocapVideoFrameSink& out) override;

    [[nodiscard]] media::HydrocapVideoFormat outputFormat(
        const media::HydrocapVideoFormat& in) const override;
    void reportProfile() noexcept;

private:
    friend class HydrocapProcessorChainTestAccess;
    class StageSink;
    struct StageProfile {
        std::uint64_t calls{0};
        std::chrono::steady_clock::duration total{};
        std::chrono::steady_clock::duration maximum{};
    };

    HydrocapStatus run(std::size_t index, const media::HydrocapVideoFrame& frame,
                     port::IHydrocapVideoFrameSink& out);

    std::vector<std::shared_ptr<port::IHydrocapVideoProcessor>> m_processors;
    std::function<std::vector<bool>(int, int)> m_plan;
    std::vector<bool> m_visibleStages;
    int m_planWidth{0};
    int m_planHeight{0};
    // 录制视频消费者串行调用，停止并等待消费者退出后由 GUI 汇总。
    std::vector<StageProfile> m_stageProfiles;
};

/**
 * @brief 录制帧的只读取样点：记住最近一帧，供截图使用。
 * @note 帧自带 `shared_ptr` 所有权，这里只复制一个引用，不拷贝像素，也不阻塞采集线程。
 *       截图因此可以直接取"正在录的那一帧"，不需要再开第二个采集源。
 */
class HydrocapFrameTap final : public port::IHydrocapVideoProcessor {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "frame-tap"; }

    HydrocapStatus process(const media::HydrocapVideoFrame& in,
                         port::IHydrocapVideoFrameSink& out) override;

    [[nodiscard]] media::HydrocapVideoFormat outputFormat(
        const media::HydrocapVideoFormat& in) const override
    {
        return in;
    }

    /** @brief 取最近一帧；尚未收到帧时返回空。 */
    [[nodiscard]] std::optional<media::HydrocapVideoFrame> latest() const;

    /** @brief 丢弃缓存的帧（开始新一轮录制时调用）。 */
    void clear();

private:
    mutable std::mutex m_mutex;
    std::optional<media::HydrocapVideoFrame> m_frame;
};

} // namespace hydrocap::gui
