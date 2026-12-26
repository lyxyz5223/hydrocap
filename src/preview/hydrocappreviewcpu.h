#pragma once

#include "preview/hydrocappreview.h"

#include <memory>
#include <map>

namespace hydrocap::preview {

class CpuDrawContext final {
public:
    CpuDrawContext(const Scene& scene, Image& target) noexcept
        : m_scene(scene), m_target(target) {}

    [[nodiscard]] const Scene& scene() const noexcept { return m_scene; }
    [[nodiscard]] Image& target() noexcept { return m_target; }
    [[nodiscard]] const Image& target() const noexcept { return m_target; }

    // 通用像素工具，供新增的 CPU 图元 handler 使用。混合与 ImageItem 一致。
    void blendPixel(int x, int y, std::uint8_t red, std::uint8_t green, std::uint8_t blue,
                    std::uint8_t alpha, float opacity = 1.0f) noexcept;

private:
    const Scene& m_scene;
    Image& m_target;
};

class CpuItemRenderer : public ItemRenderer {
public:
    virtual Error draw(CpuDrawContext& context, const RenderItem& item) const = 0;
};

class CpuRenderBackend final : public RenderBackend {
public:
    CpuRenderBackend();
    [[nodiscard]] std::string_view id() const noexcept override { return "cpu"; }
    using RenderBackend::registerRenderer;
    Error registerRenderer(RendererKey key, std::shared_ptr<ItemRenderer> renderer,
                          bool replace) override;
    [[nodiscard]] bool supports(const RendererKey& key) const override;
    Result<RenderOutput> render(const Scene& scene) override;

private:
    std::map<RendererKey, std::shared_ptr<CpuItemRenderer>> m_renderers;
};

} // namespace hydrocap::preview
