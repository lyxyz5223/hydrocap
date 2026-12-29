#include "preview/hydrocappreview.h"
#include "preview/hydrocappreviewcpu.h"
#ifdef _WIN32
#include "preview/hydrocappreviewd3d11.h"
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace hydrocap::preview {
namespace {

struct MarkerItem final : RenderItem {
    Geometry transform;
    explicit MarkerItem(Geometry geometry) : transform(geometry) {}
    [[nodiscard]] std::string_view typeId() const noexcept override { return "test.marker"; }
    [[nodiscard]] std::uint32_t typeVersion() const noexcept override { return 7; }
    [[nodiscard]] const Geometry& geometry() const noexcept override { return transform; }
};

class MarkerRenderer final : public CpuItemRenderer {
public:
    Error draw(CpuDrawContext& context, const RenderItem&) const override
    {
        context.blendPixel(0, 0, 12, 200, 255, 255);
        return {};
    }
};

struct StampedItem final : RenderItem {
    std::shared_ptr<const Image> image;
    Geometry transform;
    StampedItem(std::shared_ptr<const Image> source, Geometry geometry)
        : image(std::move(source)), transform(geometry) {}
    [[nodiscard]] std::string_view typeId() const noexcept override { return "test.stamped"; }
    [[nodiscard]] std::uint32_t typeVersion() const noexcept override { return 3; }
    [[nodiscard]] const Geometry& geometry() const noexcept override { return transform; }
};

std::shared_ptr<const Image> makeQuad()
{
    auto image = std::make_shared<Image>(Image::create(2, 2));
    const std::array<std::array<std::uint8_t, 4>, 4> colors{{
        {255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 255, 255},
    }};
    for (std::size_t i = 0; i < colors.size(); ++i)
        std::copy(colors[i].begin(), colors[i].end(), image->pixels.begin() + i * 4);
    return image;
}

Scene referenceScene(std::shared_ptr<const Image> image)
{
    Scene scene;
    scene.revision = 42;
    scene.canvas = {4, 4};
    scene.background = {10, 20, 30, 255};
    scene.items.push_back(std::make_shared<ImageItem>(
        std::move(image), Geometry{{0.0f, 0.0f, 4.0f, 4.0f}, {0.0f, 0.0f, 1.0f, 1.0f},
                                   0.0, 0.75f, Filter::Nearest}));
    return scene;
}

std::uint8_t channel(const Image& image, int x, int y, int component)
{
    return image.pixels[(static_cast<std::size_t>(y) * image.width + x) * 4 + component];
}

void expectImageNear(const Image& actual, const Image& expected, int tolerance)
{
    ASSERT_EQ(actual.width, expected.width);
    ASSERT_EQ(actual.height, expected.height);
    ASSERT_EQ(actual.pixels.size(), expected.pixels.size());
    for (std::size_t i = 0; i < actual.pixels.size(); ++i) {
        EXPECT_NEAR(actual.pixels[i], expected.pixels[i], tolerance)
            << "pixel byte " << i << " (x=" << (i / 4) % actual.width
            << ", y=" << (i / 4) / actual.width << ", channel=" << i % 4 << ')';
    }
}

TEST(PreviewRendering, CpuRendersBackgroundAndImageWithRevision)
{
    CpuRenderBackend backend;
    ASSERT_TRUE(backend.supports({std::string(ImageItem::kTypeId), 1}));
    Scene scene = referenceScene(makeQuad());
    auto output = backend.render(scene);
    ASSERT_TRUE(output.ok()) << output.error.message;
    EXPECT_EQ(output->revision, 42);
    EXPECT_EQ(output->image.width, 4);
    EXPECT_EQ(output->image.height, 4);
    EXPECT_EQ(channel(output->image, 0, 0, 0), 194);
    EXPECT_EQ(channel(output->image, 0, 0, 1), 5);
    EXPECT_EQ(channel(output->image, 0, 0, 2), 8);
    EXPECT_EQ(channel(output->image, 0, 0, 3), 255);
    EXPECT_EQ(channel(output->image, 3, 3, 0), 194);
    EXPECT_EQ(channel(output->image, 3, 3, 1), 196);
    EXPECT_EQ(channel(output->image, 3, 3, 2), 199);
}

TEST(PreviewRendering, CpuReportsUnsupportedItemWithItsKey)
{
    CpuRenderBackend backend;
    Scene scene;
    scene.canvas = {2, 2};
    scene.items.push_back(std::make_shared<MarkerItem>(Geometry{{}}));
    auto output = backend.render(scene);
    EXPECT_FALSE(output.ok());
    EXPECT_EQ(output.error.code, ErrorCode::UnsupportedItem);
    EXPECT_EQ(output.error.typeId, "test.marker");
    EXPECT_EQ(output.error.typeVersion, 7U);
}

TEST(PreviewRendering, CpuRegistryValidatesAndAllowsExplicitReplacement)
{
    CpuRenderBackend backend;
    auto renderer = std::make_shared<MarkerRenderer>();
    RendererKey key{"test.marker", 7};
    EXPECT_EQ(backend.registerRenderer(key, renderer).code, ErrorCode::None);
    EXPECT_TRUE(backend.supports(key));
    EXPECT_EQ(backend.registerRenderer(key, renderer).code, ErrorCode::DuplicateRenderer);
    EXPECT_EQ(backend.registerRenderer(key, renderer, true).code, ErrorCode::None);
    EXPECT_EQ(backend.registerRenderer({"test.marker", 0}, renderer).code,
              ErrorCode::InvalidRenderer);
    EXPECT_EQ(backend.registerRenderer({"test.marker", 8}, nullptr).code,
              ErrorCode::InvalidRenderer);

    Scene scene;
    scene.canvas = {2, 2};
    scene.background = {0, 0, 0, 255};
    scene.items.push_back(std::make_shared<MarkerItem>(Geometry{{}}));
    auto output = backend.render(scene);
    ASSERT_TRUE(output.ok()) << output.error.message;
    EXPECT_EQ(channel(output->image, 0, 0, 0), 12);
    EXPECT_EQ(channel(output->image, 0, 0, 1), 200);
    EXPECT_EQ(channel(output->image, 0, 0, 2), 255);
    EXPECT_EQ(channel(output->image, 1, 0, 0), 0);
}

TEST(PreviewRendering, CpuValidatesSceneItemsAndPixels)
{
    CpuRenderBackend backend;
    Scene invalidCanvas;
    EXPECT_EQ(backend.render(invalidCanvas).error.code, ErrorCode::InvalidScene);
    Scene nullItem;
    nullItem.canvas = {2, 2};
    nullItem.items.push_back(nullptr);
    EXPECT_EQ(backend.render(nullItem).error.code, ErrorCode::InvalidScene);
    Scene badKey;
    badKey.canvas = {2, 2};
    badKey.items.push_back(std::make_shared<ImageItem>(
        std::make_shared<Image>(), Geometry{{0, 0, 1, 1}}));
    EXPECT_EQ(backend.render(badKey).error.code, ErrorCode::InvalidItem);
    Scene badImage;
    badImage.canvas = {2, 2};
    auto empty = std::make_shared<Image>(Image::create(1, 1));
    empty->pixels.pop_back();
    badImage.items.push_back(std::make_shared<ImageItem>(
        empty, Geometry{{0, 0, 1, 1}}));
    EXPECT_EQ(backend.render(badImage).error.code, ErrorCode::InvalidItem);
    Scene badCrop;
    badCrop.canvas = {2, 2};
    badCrop.items.push_back(std::make_shared<ImageItem>(
        makeQuad(), Geometry{{0, 0, 2, 2}, {0.5f, 0.5f, 0.75f, 0.5f}}));
    EXPECT_EQ(backend.render(badCrop).error.code, ErrorCode::InvalidItem);
}

#ifdef _WIN32
struct BackendPair {
    std::unique_ptr<D3D11RenderBackend> d3d;
    Error error;
};

BackendPair makeD3D()
{
    auto backend = std::make_unique<D3D11RenderBackend>();
    Error error = backend->initialize();
    if (error)
        return {nullptr, std::move(error)};
    return {std::move(backend), {}};
}

TEST(PreviewRendering, D3D11RendersSameSceneAsCpuWithoutCoreChanges)
{
    auto [backend, initError] = makeD3D();
    ASSERT_NE(backend, nullptr) << "D3D11 hardware and WARP failed: " << initError.message;
    CpuRenderBackend cpu;
    Scene scene = referenceScene(makeQuad());
    auto expected = cpu.render(scene);
    ASSERT_TRUE(expected.ok()) << expected.error.message;
    auto actual = backend->render(scene);
    ASSERT_TRUE(actual.ok()) << actual.error.message;
    EXPECT_EQ(actual->revision, expected->revision);
    expectImageNear(actual->image, expected->image, 1);
    // 同一个后端继续渲染同一场景，验证不可变纹理缓存不会改变结果。
    auto second = backend->render(scene);
    ASSERT_TRUE(second.ok()) << second.error.message;
    expectImageNear(second->image, expected->image, 1);

    scene.clip = Rect{1, 1, 2, 2};
    const auto clipped = cpu.render(scene);
    ASSERT_TRUE(clipped.ok()) << clipped.error.message;
    EXPECT_EQ(channel(clipped->image, 0, 0, 0), scene.background.red);
    EXPECT_EQ(channel(clipped->image, 1, 1, 0), channel(expected->image, 1, 1, 0));
    actual = backend->render(scene);
    ASSERT_TRUE(actual.ok()) << actual.error.message;
    expectImageNear(actual->image, clipped->image, 1);
}

TEST(PreviewRendering, D3D11UpdatesBgraVideoWithPaddedRows)
{
    auto [backend, initError] = makeD3D();
    ASSERT_NE(backend, nullptr) << initError.message;
    Scene scene;
    scene.canvas = {2, 4};
    const Geometry placement{{0, 0, 2, 4}};
    auto render = [&](std::uint8_t red, std::uint8_t blue) {
        auto data = std::make_shared<const std::array<std::uint8_t, 12>>(
            std::array<std::uint8_t, 12>{blue, 0, red, 255, 0, 0, 0, 0, red, 0, blue, 255});
        scene.items = {std::make_shared<D3D11VideoItem>(
            std::shared_ptr<const std::uint8_t>(data, data->data()), Size{1, 2}, 8, placement)};
        return backend->render(scene);
    };

    auto first = render(210, 30);
    ASSERT_TRUE(first) << first.error.message;
    EXPECT_EQ(first->image.pixels[0], 210);
    EXPECT_EQ(first->image.pixels[2], 30);
    EXPECT_EQ(first->image.pixels[24], 30);
    EXPECT_EQ(first->image.pixels[26], 210);

    auto second = render(90, 160);
    ASSERT_TRUE(second) << second.error.message;
    EXPECT_EQ(second->image.pixels[0], 90);
    EXPECT_EQ(second->image.pixels[26], 90);
}

TEST(PreviewRendering, D3D11UpdatesIndependentVideoStreamsAndMirrorsAtDrawTime)
{
    auto [backend, initError] = makeD3D();
    ASSERT_NE(backend, nullptr) << initError.message;
    Scene scene;
    scene.canvas = {4, 1};
    const auto item = [](std::array<std::uint8_t, 8> bytes, Geometry geometry,
                         std::uint64_t stream, bool rgba) {
        const auto data = std::make_shared<const std::array<std::uint8_t, 8>>(bytes);
        return std::make_shared<D3D11VideoItem>(
            std::shared_ptr<const std::uint8_t>(data, data->data()), Size{2, 1}, 8,
            geometry, stream, rgba);
    };
    const Geometry left{{0, 0, 2, 1}};
    Geometry right{{2, 0, 2, 1}};
    right.mirrorX = true;
    scene.items = {
        item({0, 0, 255, 255, 0, 255, 0, 255}, left, 1, false),
        item({255, 255, 0, 255, 0, 0, 255, 255}, right, 2, true),
    };
    const auto first = backend->render(scene);
    ASSERT_TRUE(first.ok()) << first.error.message;
    EXPECT_EQ(first->image.pixels, (std::vector<std::uint8_t>{
        255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255}));

    scene.items[0] = item({255, 0, 0, 255, 255, 255, 255, 255}, left, 1, false);
    const auto second = backend->render(scene);
    ASSERT_TRUE(second.ok()) << second.error.message;
    EXPECT_EQ(second->image.pixels, (std::vector<std::uint8_t>{
        0, 0, 255, 255, 255, 255, 255, 255, 0, 0, 255, 255, 255, 255, 0, 255}));
}

TEST(PreviewRendering, D3D11SamplesATextureFromTheCaptureDevice)
{
    D3D11RenderBackend backend;
    auto* device = backend.deviceForCapture();
    ASSERT_NE(device, nullptr);

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 1;
    desc.Height = 1;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const std::array<std::uint8_t, 4> bgra{40, 80, 160, 255};
    const D3D11_SUBRESOURCE_DATA data{bgra.data(), 4, 0};
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    ASSERT_TRUE(SUCCEEDED(device->CreateTexture2D(&desc, &data, &texture)));
    auto owner = std::make_shared<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>>();
    ASSERT_TRUE(SUCCEEDED(device->CreateShaderResourceView(texture.Get(), nullptr, owner->GetAddressOf())));

    Scene scene;
    scene.canvas = {1, 1};
    scene.items = {std::make_shared<D3D11VideoItem>(
        std::shared_ptr<ID3D11ShaderResourceView>(owner, owner->Get()), Geometry{{0, 0, 1, 1}})};
    owner.reset();
    texture.Reset();
    auto output = backend.render(scene);
    ASSERT_TRUE(output.ok()) << output.error.message;
    EXPECT_EQ(output->image.pixels, (std::vector<std::uint8_t>{160, 80, 40, 255}));
}

TEST(PreviewRendering, D3D11ClickRingBlendsOverTheScreenAndClipsAtTheScreenEdge)
{
    auto [backend, initError] = makeD3D();
    ASSERT_NE(backend, nullptr) << initError.message;
    Scene scene;
    scene.canvas = {26, 28};
    scene.background = {0, 0, 255, 255};
    // The circle is centered at the left edge of the screen. Only its right half is drawn.
    Geometry geometry{{4, 0, 12, 25}};
    geometry.opacity = 0.5f;
    const D3D11ClickRing ring{{-0.5f, -12.5f}, {12, 25}, 9, 2,
                             {255, 0, 0, 255}, {0, 0, 0, 255}};
    scene.items.push_back(std::make_shared<D3D11ClickRingItem>(geometry, ring));

    const auto output = backend->render(scene);
    ASSERT_TRUE(output.ok()) << output.error.message;
    const auto pixel = [&](int x, int y, int component) {
        return output->image.pixels[(y * scene.canvas.width + x) * 4 + component];
    };
    EXPECT_EQ(pixel(4, 12, 0), 0);
    EXPECT_EQ(pixel(4, 12, 2), 255);
    EXPECT_NEAR(pixel(12, 12, 0), 128, 1);
    EXPECT_NEAR(pixel(12, 12, 2), 128, 1);
    EXPECT_EQ(pixel(3, 4, 0), 0);
    EXPECT_EQ(pixel(3, 4, 2), 255);
}

TEST(PreviewRendering, D3D11ReportsMissingInitializationAndUnsupportedItems)
{
    D3D11RenderBackend uninitialized;
    Scene scene;
    scene.canvas = {2, 2};
    EXPECT_EQ(uninitialized.render(scene).error.code, ErrorCode::BackendUnavailable);
    EXPECT_EQ(uninitialized.registerRenderer({"test.marker", 7}, nullptr).code,
              ErrorCode::BackendUnavailable);

    auto [backend, initError] = makeD3D();
    ASSERT_NE(backend, nullptr) << initError.message;
    scene.items.push_back(std::make_shared<MarkerItem>(Geometry{{}}));
    auto output = backend->render(scene);
    EXPECT_FALSE(output.ok());
    EXPECT_EQ(output.error.code, ErrorCode::UnsupportedItem);
    EXPECT_EQ(output.error.typeId, "test.marker");
    EXPECT_EQ(output.error.typeVersion, 7U);
}

TEST(PreviewRendering, D3D11AndCpuAcceptTheSameCustomItemContract)
{
    auto [backend, initError] = makeD3D();
    ASSERT_NE(backend, nullptr) << initError.message;
    auto cpu = std::make_shared<CpuRenderBackend>();

    // 两个后端都只通过公开注册点认识 test.stamped；核心渲染循环没有类型分支。
    auto stamp = std::make_shared<const Image>(Image::create(1, 1, 40, 120, 200, 255));
    Scene scene;
    scene.canvas = {3, 3};
    scene.background = {5, 6, 7, 255};
    scene.items.push_back(std::make_shared<StampedItem>(stamp, Geometry{{1, 1, 1, 1}}));

    class CpuStamp final : public CpuItemRenderer {
    public:
        Error draw(CpuDrawContext& context, const RenderItem& item) const override
        {
            const auto& stamped = static_cast<const StampedItem&>(item);
            const Image& image = *stamped.image;
            const Rect& rect = stamped.geometry().destination;
            for (int y = static_cast<int>(rect.y); y < static_cast<int>(rect.y + rect.height); ++y)
                for (int x = static_cast<int>(rect.x); x < static_cast<int>(rect.x + rect.width); ++x)
                    context.blendPixel(x, y, image.pixels[0], image.pixels[1], image.pixels[2],
                                       image.pixels[3]);
            return {};
        }
    };
    class D3DStamp final : public D3D11ItemRenderer {
    public:
        Error draw(D3D11DrawContext& context, const RenderItem& item) override
        {
            const auto& stamped = static_cast<const StampedItem&>(item);
            Error error;
            auto* texture = context.textureFor(stamped.image, error);
            return texture ? context.drawTexturedQuad(texture, stamped.geometry()) : error;
        }
    };
    const RendererKey key{"test.stamped", 3};
    ASSERT_TRUE(cpu->registerRenderer(key, std::make_shared<CpuStamp>()).ok());
    ASSERT_TRUE(backend->registerRenderer(key, std::make_shared<D3DStamp>()).ok());
    EXPECT_EQ(cpu->registerRenderer(key, std::make_shared<CpuStamp>()).code,
              ErrorCode::DuplicateRenderer);
    EXPECT_EQ(backend->registerRenderer(key, std::make_shared<D3DStamp>()).code,
              ErrorCode::DuplicateRenderer);
    auto expected = cpu->render(scene);
    auto actual = backend->render(scene);
    ASSERT_TRUE(expected.ok()) << expected.error.message;
    ASSERT_TRUE(actual.ok()) << actual.error.message;
    expectImageNear(actual->image, expected->image, 1);
}
#endif

} // namespace
} // namespace hydrocap::preview
