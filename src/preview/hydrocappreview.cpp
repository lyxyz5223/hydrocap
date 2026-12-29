#include "preview/hydrocappreview.h"
#include "preview/hydrocappreviewcpu.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>

namespace hydrocap::preview {

Image Image::create(int width, int height, std::uint8_t red, std::uint8_t green,
                    std::uint8_t blue, std::uint8_t alpha)
{
    Image result;
    if (width <= 0 || height <= 0)
        return result;
    result.width = width;
    result.height = height;
    result.pixels.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U);
    const auto premultiply = [alpha](std::uint8_t value) {
        return static_cast<std::uint8_t>((static_cast<unsigned>(value) * alpha + 127U) / 255U);
    };
    const std::uint8_t r = premultiply(red);
    const std::uint8_t g = premultiply(green);
    const std::uint8_t b = premultiply(blue);
    for (std::size_t offset = 0; offset < result.pixels.size(); offset += 4U) {
        result.pixels[offset] = r;
        result.pixels[offset + 1U] = g;
        result.pixels[offset + 2U] = b;
        result.pixels[offset + 3U] = alpha;
    }
    return result;
}

void CpuDrawContext::blendPixel(int x, int y, std::uint8_t red, std::uint8_t green,
                                std::uint8_t blue, std::uint8_t alpha, float opacity) noexcept
{
    if (x < 0 || y < 0 || x >= m_target.width || y >= m_target.height)
        return;
    const float factor = std::clamp(opacity, 0.0f, 1.0f);
    if (factor <= 0.0f)
        return;
    auto* pixel = m_target.pixels.data()
        + (static_cast<std::size_t>(y) * static_cast<std::size_t>(m_target.width)
           + static_cast<std::size_t>(x)) * 4U;
    const float sourceAlpha = static_cast<float>(alpha) * factor / 255.0f;
    const float destinationFactor = 1.0f - sourceAlpha;
    const std::array<std::uint8_t, 4> source{red, green, blue, alpha};
    for (int channel = 0; channel < 4; ++channel) {
        const float blended = static_cast<float>(source[channel]) * factor
            + static_cast<float>(pixel[channel]) * destinationFactor;
        pixel[channel] = static_cast<std::uint8_t>(std::clamp(blended + 0.5f, 0.0f, 255.0f));
    }
}

namespace {

class ImageItemRenderer final : public CpuItemRenderer {
public:
    Error draw(CpuDrawContext& context, const RenderItem& item) const override
    {
        const auto* imageItem = dynamic_cast<const ImageItem*>(&item);
        if (imageItem == nullptr || !imageItem->image() || !imageItem->image()->valid())
            return {ErrorCode::InvalidItem, std::string(item.typeId()), item.typeVersion(),
                    "image item has no valid premultiplied RGBA pixels"};
        const Geometry& geometry = item.geometry();
        const Image& source = *imageItem->image();
        Image& target = context.target();
        if (geometry.destination.empty() || geometry.source.empty()
            || !std::isfinite(geometry.destination.x) || !std::isfinite(geometry.destination.y)
            || !std::isfinite(geometry.destination.width)
            || !std::isfinite(geometry.destination.height)
            || !std::isfinite(geometry.source.x) || !std::isfinite(geometry.source.y)
            || !std::isfinite(geometry.source.width)
            || !std::isfinite(geometry.source.height)
            || !std::isfinite(geometry.rotationDegrees) || !std::isfinite(geometry.opacity)) {
            return {ErrorCode::InvalidItem, std::string(item.typeId()), item.typeVersion(),
                    "image geometry contains an empty rect or a non-finite number"};
        }
        if (geometry.source.x < 0.0f || geometry.source.y < 0.0f
            || geometry.source.x + geometry.source.width > 1.0001f
            || geometry.source.y + geometry.source.height > 1.0001f || geometry.opacity < 0.0f
            || geometry.opacity > 1.0f) {
            return {ErrorCode::InvalidItem, std::string(item.typeId()), item.typeVersion(),
                    "image source crop or opacity is outside its valid range"};
        }
        if (geometry.opacity == 0.0f)
            return {};

        const Rect& destination = geometry.destination;
        const float centerX = destination.x + destination.width * 0.5f;
        const float centerY = destination.y + destination.height * 0.5f;
        const double radians = geometry.rotationDegrees * std::numbers::pi / 180.0;
        const float cosine = static_cast<float>(std::cos(radians));
        const float sine = static_cast<float>(std::sin(radians));
        const float halfW = destination.width * 0.5f;
        const float halfH = destination.height * 0.5f;
        // 先把旋转后的目标矩形包围盒裁到画布，避免为框外像素做逐像素逆变换。
        const float extentX = std::abs(cosine) * halfW + std::abs(sine) * halfH;
        const float extentY = std::abs(sine) * halfW + std::abs(cosine) * halfH;
        const auto clip = context.scene().clip.value_or(Rect{0, 0, float(target.width), float(target.height)});
        const int left = std::max({0, int(std::floor(clip.x)), int(std::floor(centerX - extentX))});
        const int top = std::max({0, int(std::floor(clip.y)), int(std::floor(centerY - extentY))});
        const int right = std::min({target.width - 1, int(std::ceil(clip.x + clip.width)) - 1,
                                    int(std::ceil(centerX + extentX))});
        const int bottom = std::min({target.height - 1, int(std::ceil(clip.y + clip.height)) - 1,
                                     int(std::ceil(centerY + extentY))});
        for (int y = top; y <= bottom; ++y) {
            for (int x = left; x <= right; ++x) {
                const float dx = static_cast<float>(x) + 0.5f - centerX;
                const float dy = static_cast<float>(y) + 0.5f - centerY;
                const float lx = cosine * dx + sine * dy + centerX;
                const float ly = -sine * dx + cosine * dy + centerY;
                const float u = (lx - destination.x) / destination.width;
                const float v = (ly - destination.y) / destination.height;
                if (u < 0.0f || u >= 1.0f || v < 0.0f || v >= 1.0f)
                    continue;
                const float sourceX = (geometry.source.x
                    + (geometry.mirrorX ? 1.0f - u : u) * geometry.source.width)
                    * static_cast<float>(source.width);
                const float sourceY = (geometry.source.y + v * geometry.source.height)
                    * static_cast<float>(source.height);
                std::array<std::uint8_t, 4> sample{};
                sampleSource(source, sourceX, sourceY, geometry.filter, sample);
                context.blendPixel(x, y, sample[0], sample[1], sample[2], sample[3],
                                   geometry.opacity);
            }
        }
        return {};
    }

private:
    static void sampleSource(const Image& source, float x, float y, Filter filter,
                             std::array<std::uint8_t, 4>& output) noexcept
    {
        if (filter == Filter::Nearest) {
            const int sx = std::clamp(static_cast<int>(std::floor(x)), 0, source.width - 1);
            const int sy = std::clamp(static_cast<int>(std::floor(y)), 0, source.height - 1);
            const auto* pixel = source.pixels.data()
                + (static_cast<std::size_t>(sy) * static_cast<std::size_t>(source.width)
                   + static_cast<std::size_t>(sx)) * 4U;
            std::copy_n(pixel, 4, output.begin());
            return;
        }
        const float px = x - 0.5f;
        const float py = y - 0.5f;
        const int x0 = static_cast<int>(std::floor(px));
        const int y0 = static_cast<int>(std::floor(py));
        const float tx = px - static_cast<float>(x0);
        const float ty = py - static_cast<float>(y0);
        const int left = std::clamp(x0, 0, source.width - 1);
        const int right = std::clamp(x0 + 1, 0, source.width - 1);
        const int top = std::clamp(y0, 0, source.height - 1);
        const int bottom = std::clamp(y0 + 1, 0, source.height - 1);
        const auto* p00 = source.pixels.data()
            + (static_cast<std::size_t>(top) * static_cast<std::size_t>(source.width)
               + static_cast<std::size_t>(left)) * 4U;
        const auto* p10 = source.pixels.data()
            + (static_cast<std::size_t>(top) * static_cast<std::size_t>(source.width)
               + static_cast<std::size_t>(right)) * 4U;
        const auto* p01 = source.pixels.data()
            + (static_cast<std::size_t>(bottom) * static_cast<std::size_t>(source.width)
               + static_cast<std::size_t>(left)) * 4U;
        const auto* p11 = source.pixels.data()
            + (static_cast<std::size_t>(bottom) * static_cast<std::size_t>(source.width)
               + static_cast<std::size_t>(right)) * 4U;
        for (int channel = 0; channel < 4; ++channel) {
            const float upper = static_cast<float>(p00[channel]) * (1.0f - tx)
                + static_cast<float>(p10[channel]) * tx;
            const float lower = static_cast<float>(p01[channel]) * (1.0f - tx)
                + static_cast<float>(p11[channel]) * tx;
            output[channel] = static_cast<std::uint8_t>(
                std::clamp(upper * (1.0f - ty) + lower * ty + 0.5f, 0.0f, 255.0f));
        }
    }
};

Error invalidScene(std::string message)
{
    return {ErrorCode::InvalidScene, {}, 0, std::move(message)};
}

} // namespace

CpuRenderBackend::CpuRenderBackend()
{
    m_renderers.emplace(RendererKey{std::string(ImageItem::kTypeId), 1},
                        std::make_shared<ImageItemRenderer>());
}

Error CpuRenderBackend::registerRenderer(RendererKey key, std::shared_ptr<ItemRenderer> renderer,
                                          bool replace)
{
    auto cpuRenderer = std::dynamic_pointer_cast<CpuItemRenderer>(std::move(renderer));
    if (key.typeId.empty() || key.version == 0 || !cpuRenderer)
        return {ErrorCode::InvalidRenderer, key.typeId, key.version,
                "CPU renderer must be non-null and have a non-empty typeId and non-zero version"};
    const auto [position, inserted] = m_renderers.emplace(std::move(key), std::move(cpuRenderer));
    if (!inserted) {
        if (!replace)
            return {ErrorCode::DuplicateRenderer, position->first.typeId, position->first.version,
                    "a CPU renderer is already registered for this item type and version"};
        position->second = std::move(cpuRenderer);
    }
    return {};
}

bool CpuRenderBackend::supports(const RendererKey& key) const
{
    return m_renderers.contains(key);
}

Result<RenderOutput> CpuRenderBackend::render(const Scene& scene)
{
    if (scene.canvas.empty())
        return Result<RenderOutput>::failure(invalidScene("scene canvas is empty"));
    Image target = Image::create(scene.canvas.width, scene.canvas.height, scene.background.red,
                                 scene.background.green, scene.background.blue,
                                 scene.background.alpha);
    if (!target.valid())
        return Result<RenderOutput>::failure(invalidScene("scene canvas is too large"));
    CpuDrawContext context(scene, target);
    for (const auto& item : scene.items) {
        if (!item)
            return Result<RenderOutput>::failure(invalidScene("scene contains a null item"));
        const RendererKey key{std::string(item->typeId()), item->typeVersion()};
        if (key.typeId.empty() || key.version == 0)
            return Result<RenderOutput>::failure({ErrorCode::InvalidItem, key.typeId, key.version,
                                                  "item has no stable renderer key"});
        const auto renderer = m_renderers.find(key);
        if (renderer == m_renderers.end())
            return Result<RenderOutput>::failure(unsupportedItem(
                *item, "no CPU renderer is registered for this item type and version"));
        Error error = renderer->second->draw(context, *item);
        if (error)
            return Result<RenderOutput>::failure(std::move(error));
    }
    return Result<RenderOutput>::success(RenderOutput{scene.revision, std::move(target)});
}

} // namespace hydrocap::preview
