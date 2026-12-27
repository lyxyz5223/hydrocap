#pragma once

// D3D11 是 hydrocap_preview 的可选后端；本头只在 Windows 且启用 GUI 时编译。
// handler 通过 D3D11ItemRenderer 注册，核心不认识任何具体图元。

#include "preview/hydrocappreview.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <map>
#include <memory>
#include <unordered_map>

namespace hydrocap::preview {

struct D3D11TextureCacheEntry {
    std::shared_ptr<const Image> image;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    std::uint64_t lastUsed{0};
};

struct D3D11Pipeline;

struct D3D11ClickRing {
    // Offset and size in source pixels within the clipped ring quad.
    Point offset;
    Point extent;
    float radius{0};
    float thickness{0};
    Color foreground;
    Color shadow;
};

class D3D11DrawContext final {
public:
    D3D11DrawContext(ID3D11Device* device, ID3D11DeviceContext* context, Size canvas,
                     ID3D11RenderTargetView* target,
                     std::unordered_map<const Image*, D3D11TextureCacheEntry>& cache,
                     std::uint64_t generation, D3D11Pipeline* pipeline) noexcept;

    [[nodiscard]] ID3D11Device* device() const noexcept { return m_device; }
    [[nodiscard]] ID3D11DeviceContext* context() const noexcept { return m_context; }
    [[nodiscard]] Size canvas() const noexcept { return m_canvas; }
    [[nodiscard]] ID3D11RenderTargetView* renderTarget() const noexcept { return m_target; }

    // 后端公共设施：按不可变 Image 的身份缓存 GPU 纹理；场景释放后下一帧自动淘汰。
    // 返回 nullptr 表示上传失败，error 会给出 InvalidPixelData/DeviceFailure。
    [[nodiscard]] ID3D11ShaderResourceView* textureFor(const std::shared_ptr<const Image>& image,
                                                       Error& error);
    [[nodiscard]] Error drawTexturedQuad(ID3D11ShaderResourceView* texture,
                                         const Geometry& geometry, bool straightAlpha = false);

    [[nodiscard]] Error drawClickRing(const Geometry& geometry, const D3D11ClickRing& ring);

private:
    [[nodiscard]] Error drawQuad(ID3D11ShaderResourceView* texture, const Geometry& geometry,
                                 bool straightAlpha, const D3D11ClickRing* ring);

    ID3D11Device* m_device{nullptr};
    ID3D11DeviceContext* m_context{nullptr};
    Size m_canvas;
    ID3D11RenderTargetView* m_target{nullptr};
    std::unordered_map<const Image*, D3D11TextureCacheEntry>& m_textures;
    std::uint64_t m_generation{0};
    D3D11Pipeline* m_pipeline{nullptr};
};

// The aliasing pixel pointer owns the source frame for the duration of the upload.
class D3D11VideoItem final : public RenderItem {
public:
    inline static constexpr std::string_view kTypeId = "hydrocap.preview.d3d11.video";

    D3D11VideoItem(std::shared_ptr<const std::uint8_t> pixels, Size size, unsigned stride,
                   Geometry geometry, std::uint64_t stream = 0, bool rgba = false)
        : pixels(std::move(pixels)), size(size), stride(stride), placement(geometry),
          stream(stream), rgba(rgba) {}

    D3D11VideoItem(std::shared_ptr<ID3D11ShaderResourceView> view, Geometry geometry)
        : size{}, stride(0), placement(geometry), view(std::move(view)) {}

    [[nodiscard]] std::string_view typeId() const noexcept override { return kTypeId; }
    [[nodiscard]] const Geometry& geometry() const noexcept override { return placement; }

    const std::shared_ptr<const std::uint8_t> pixels;
    const Size size;
    const unsigned stride;
    const Geometry placement;
    const std::shared_ptr<ID3D11ShaderResourceView> view;
    const std::uint64_t stream{0};
    const bool rgba{false};
};

class D3D11ClickRingItem final : public RenderItem {
public:
    inline static constexpr std::string_view kTypeId = "hydrocap.preview.d3d11.click-ring";

    D3D11ClickRingItem(Geometry geometry, D3D11ClickRing ring)
        : ring(ring), m_geometry(geometry) {}

    [[nodiscard]] std::string_view typeId() const noexcept override { return kTypeId; }
    [[nodiscard]] const Geometry& geometry() const noexcept override { return m_geometry; }

    const D3D11ClickRing ring;

private:
    Geometry m_geometry;
};

class D3D11ItemRenderer : public ItemRenderer {
public:
    virtual Error initialize(ID3D11Device* device, ID3D11DeviceContext* context)
    {
        (void)device;
        (void)context;
        return {};
    }
    virtual Error draw(D3D11DrawContext& context, const RenderItem& item) = 0;
    virtual void endFrame(D3D11DrawContext& context) { (void)context; }
};

class D3D11RenderBackend final : public RenderBackend {
public:
    D3D11RenderBackend();
    ~D3D11RenderBackend() override;
    D3D11RenderBackend(const D3D11RenderBackend&) = delete;
    D3D11RenderBackend& operator=(const D3D11RenderBackend&) = delete;

    // 创建硬件设备，不可用时退化到 WARP。可重复调用；返回后可用 initialized() 查询。
    Error initialize();
    [[nodiscard]] ID3D11Device* deviceForCapture();
    [[nodiscard]] bool initialized() const noexcept { return m_device && m_context; }
    [[nodiscard]] std::string_view id() const noexcept override { return "d3d11"; }
    using RenderBackend::registerRenderer;
    Error registerRenderer(RendererKey key, std::shared_ptr<ItemRenderer> renderer,
                           bool replace) override;
    [[nodiscard]] bool supports(const RendererKey& key) const override;
    Result<RenderOutput> render(const Scene& scene) override;

    // 主界面直出：把同一份 Scene 画到绑定窗口的 DXGI 交换链并 Present。
    // 这条路径不创建 staging、不 Map 回读，像素始终留在 GPU 上。
    Error initializeSwapChain(HWND window, Size size);
    Error resizeSwapChain(Size size);
    [[nodiscard]] bool swapChainInitialized() const noexcept
    {
        return m_swapChain != nullptr && m_swapTarget != nullptr;
    }
    [[nodiscard]] Error renderToSwapChain(const Scene& scene);

private:
    Error createDevice();
    Error createSwapChain(HWND window, Size size);
    void releaseSwapChain();
    void pruneTextures(std::uint64_t generation);
    Error drawScene(const Scene& scene, ID3D11RenderTargetView* target,
                    std::uint64_t generation);
    Error createTarget(const Scene& scene, Microsoft::WRL::ComPtr<ID3D11Texture2D>& color,
                       Microsoft::WRL::ComPtr<ID3D11Texture2D>& staging,
                       Microsoft::WRL::ComPtr<ID3D11RenderTargetView>& target);

    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;
    std::map<RendererKey, std::shared_ptr<D3D11ItemRenderer>> m_renderers;
    std::unordered_map<const Image*, D3D11TextureCacheEntry> m_textures;
    std::uint64_t m_generation{0};
    std::unique_ptr<D3D11Pipeline> m_pipeline;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_swapTarget;
    HWND m_swapWindow{nullptr};
    Size m_swapSize;
};

} // namespace hydrocap::preview
