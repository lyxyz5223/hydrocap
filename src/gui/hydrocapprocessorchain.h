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

namespace hydrocap::gui {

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
