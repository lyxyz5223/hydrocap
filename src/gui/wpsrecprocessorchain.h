#pragma once

/**
 * @file wpsrecprocessorchain.h
 * @brief 把多个 `IWpsRecVideoProcessor` 串成一条链。
 * @note 会话层只接受一个 `videoOverlay`，但画中画、标注可以同时开。与其把会话接口改成
 *       "处理器数组"，不如在 GUI 层把多个处理器合成一个——会话仍然只看见一个处理器，
 *       处理器之间的顺序与组合方式留在真正知道业务含义的那一层。
 */

#include "wpsrec/port/iwpsrecmediaprocessor.h"

#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

namespace wpsrec::gui {

class WpsRecVideoProcessorChain final : public port::IWpsRecVideoProcessor {
public:
    explicit WpsRecVideoProcessorChain(
        std::vector<std::shared_ptr<port::IWpsRecVideoProcessor>> processors);

    [[nodiscard]] std::string_view name() const noexcept override { return "chain"; }

    WpsRecStatus process(const media::WpsRecVideoFrame& in,
                         port::IWpsRecVideoFrameSink& out) override;

    [[nodiscard]] media::WpsRecVideoFormat outputFormat(
        const media::WpsRecVideoFormat& in) const override;

private:
    class StageSink;

    WpsRecStatus run(std::size_t index, const media::WpsRecVideoFrame& frame,
                     port::IWpsRecVideoFrameSink& out);

    std::vector<std::shared_ptr<port::IWpsRecVideoProcessor>> m_processors;
};

/**
 * @brief 录制帧的只读取样点：记住最近一帧，供截图使用。
 * @note 帧自带 `shared_ptr` 所有权，这里只复制一个引用，不拷贝像素，也不阻塞采集线程。
 *       截图因此可以直接取"正在录的那一帧"，不需要再开第二个采集源。
 */
class WpsRecFrameTap final : public port::IWpsRecVideoProcessor {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "frame-tap"; }

    WpsRecStatus process(const media::WpsRecVideoFrame& in,
                         port::IWpsRecVideoFrameSink& out) override;

    [[nodiscard]] media::WpsRecVideoFormat outputFormat(
        const media::WpsRecVideoFormat& in) const override
    {
        return in;
    }

    /** @brief 取最近一帧；尚未收到帧时返回空。 */
    [[nodiscard]] std::optional<media::WpsRecVideoFrame> latest() const;

    /** @brief 丢弃缓存的帧（开始新一轮录制时调用）。 */
    void clear();

private:
    mutable std::mutex m_mutex;
    std::optional<media::WpsRecVideoFrame> m_frame;
};

} // namespace wpsrec::gui
