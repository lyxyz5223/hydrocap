#include "preview/hydrocappreviewd3d11.h"

#include <d3dcompiler.h>
#include <d3d11_4.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <numbers>
#include <string>

namespace hydrocap::preview {

namespace {

using Microsoft::WRL::ComPtr;

struct Vertex {
    float x;
    float y;
    float u;
    float v;
};

constexpr char kVertexShader[] = R"(
cbuffer Constants : register(b0)
{
    float2 canvasSize;
    float opacity;
    float padding;
};
struct Input
{
    float2 position : POSITION;
    float2 uv : TEXCOORD0;
};
struct Output
{
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
};
Output main(Input input)
{
    Output output;
    output.position = float4(input.position.x / canvasSize.x * 2.0 - 1.0,
                             1.0 - input.position.y / canvasSize.y * 2.0, 0.0, 1.0);
    output.uv = input.uv;
    return output;
}
)";

constexpr char kPixelShader[] = R"(
cbuffer Constants : register(b0)
{
    float2 canvasSize;
    float opacity;
    float straightAlpha;
};
Texture2D imageTexture : register(t0);
SamplerState imageSampler : register(s0);
struct Input
{
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
};
float4 main(Input input) : SV_TARGET
{
    float4 color = imageTexture.Sample(imageSampler, input.uv);
    color.rgb *= lerp(1.0, color.a, straightAlpha);
    return color * opacity;
}
)";

constexpr char kClickRingShader[] = R"(
cbuffer Constants : register(b0)
{
    float2 canvasSize;
    float opacity;
    float padding;
    float2 offset;
    float2 extent;
    float radius;
    float thickness;
    float2 ringPadding;
    float4 foreground;
    float4 shadow;
};
float4 main(float4 position : SV_POSITION, float2 uv : TEXCOORD0) : SV_TARGET
{
    float distanceToCenter = length(offset + uv * extent);
    float inner = radius - thickness;
    float softEdge = clamp(thickness * 0.85, 1.25, 3.25);
    float edge = max(inner - distanceToCenter, distanceToCenter - radius);
    float clearCenter = smoothstep(0.0, 1.0, distanceToCenter / max(1.0, inner * 0.6));
    float ring = smoothstep(0.0, 1.0, 0.5 - edge) * clearCenter;
    float halo = 0.6 * smoothstep(0.0, 1.0, 1.0 - edge / softEdge) * clearCenter * (1.0 - ring);
    return float4(foreground.rgb * ring + shadow.rgb * halo, ring + halo) * opacity;
}
)";

std::string hrMessage(const char* action, HRESULT hr)
{
    return std::string(action) + " failed (HRESULT 0x"
        + [&] {
              char buffer[16]{};
              std::snprintf(buffer, sizeof(buffer), "%08lX", static_cast<unsigned long>(hr));
              return std::string(buffer);
          }()
        + ")";
}

Error deviceError(std::string message)
{
    return {ErrorCode::DeviceFailure, {}, 0, std::move(message)};
}

Error compileShader(const char* source, const char* target, ComPtr<ID3DBlob>& blob)
{
    ComPtr<ID3DBlob> errors;
    const HRESULT hr = D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, "main",
                                  target, D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &blob, &errors);
    if (FAILED(hr)) {
        std::string message = hrMessage(target, hr);
        if (errors && errors->GetBufferPointer() && errors->GetBufferSize() > 0)
            message.append(": ").append(static_cast<const char*>(errors->GetBufferPointer()),
                                        errors->GetBufferSize());
        return deviceError(std::move(message));
    }
    return {};
}

Error invalidImage(std::string message)
{
    return {ErrorCode::InvalidPixelData, std::string(ImageItem::kTypeId), 1, std::move(message)};
}

Error invalidGeometry(const RenderItem& item, std::string message)
{
    return {ErrorCode::InvalidItem, std::string(item.typeId()), item.typeVersion(),
            std::move(message)};
}

} // namespace

struct D3D11Pipeline {
    ComPtr<ID3D11VertexShader> vertexShader;
    ComPtr<ID3D11PixelShader> pixelShader;
    ComPtr<ID3D11PixelShader> clickRingShader;
    ComPtr<ID3D11InputLayout> inputLayout;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11Buffer> vertices;
    ComPtr<ID3D11SamplerState> linearSampler;
    ComPtr<ID3D11SamplerState> nearestSampler;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11RasterizerState> rasterizer;

    Error initialize(ID3D11Device* device)
    {
        ComPtr<ID3DBlob> vertexBlob;
        ComPtr<ID3DBlob> pixelBlob;
        if (Error error = compileShader(kVertexShader, "vs_5_0", vertexBlob); error)
            return error;
        if (Error error = compileShader(kPixelShader, "ps_5_0", pixelBlob); error)
            return error;
        if (HRESULT hr = device->CreateVertexShader(vertexBlob->GetBufferPointer(),
                                                     vertexBlob->GetBufferSize(), nullptr,
                                                     &vertexShader);
            FAILED(hr))
            return deviceError(hrMessage("CreateVertexShader", hr));
        if (HRESULT hr = device->CreatePixelShader(pixelBlob->GetBufferPointer(),
                                                    pixelBlob->GetBufferSize(), nullptr,
                                                    &pixelShader);
            FAILED(hr))
            return deviceError(hrMessage("CreatePixelShader", hr));
        ComPtr<ID3DBlob> ringBlob;
        if (Error error = compileShader(kClickRingShader, "ps_5_0", ringBlob); error)
            return error;
        if (HRESULT hr = device->CreatePixelShader(ringBlob->GetBufferPointer(),
                                                    ringBlob->GetBufferSize(), nullptr,
                                                    &clickRingShader);
            FAILED(hr))
            return deviceError(hrMessage("CreatePixelShader(click ring)", hr));

        const D3D11_INPUT_ELEMENT_DESC layout[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
        };
        if (HRESULT hr = device->CreateInputLayout(layout, 2, vertexBlob->GetBufferPointer(),
                                                    vertexBlob->GetBufferSize(), &inputLayout);
            FAILED(hr))
            return deviceError(hrMessage("CreateInputLayout", hr));

        D3D11_BUFFER_DESC buffer{};
        buffer.ByteWidth = sizeof(float) * 20U;
        buffer.Usage = D3D11_USAGE_DYNAMIC;
        buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (HRESULT hr = device->CreateBuffer(&buffer, nullptr, &constants); FAILED(hr))
            return deviceError(hrMessage("CreateBuffer(constants)", hr));
        buffer.ByteWidth = sizeof(Vertex) * 6U;
        buffer.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        if (HRESULT hr = device->CreateBuffer(&buffer, nullptr, &vertices); FAILED(hr))
            return deviceError(hrMessage("CreateBuffer(vertices)", hr));

        const auto createSampler = [&](ComPtr<ID3D11SamplerState>& output,
                                        D3D11_FILTER filter) -> Error {
            D3D11_SAMPLER_DESC sampler{};
            sampler.Filter = filter;
            sampler.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
            sampler.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
            sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
            sampler.MaxLOD = D3D11_FLOAT32_MAX;
            if (HRESULT hr = device->CreateSamplerState(&sampler, output.GetAddressOf());
                FAILED(hr))
                return deviceError(hrMessage("CreateSamplerState", hr));
            return {};
        };
        if (Error error = createSampler(linearSampler, D3D11_FILTER_MIN_MAG_MIP_LINEAR); error)
            return error;
        if (Error error = createSampler(nearestSampler, D3D11_FILTER_MIN_MAG_MIP_POINT); error)
            return error;

        D3D11_BLEND_DESC blendDesc{};
        blendDesc.RenderTarget[0].BlendEnable = TRUE;
        blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (HRESULT hr = device->CreateBlendState(&blendDesc, &blend); FAILED(hr))
            return deviceError(hrMessage("CreateBlendState", hr));

        D3D11_RASTERIZER_DESC rasterizerDesc{};
        rasterizerDesc.FillMode = D3D11_FILL_SOLID;
        rasterizerDesc.CullMode = D3D11_CULL_NONE;
        rasterizerDesc.DepthClipEnable = TRUE;
        rasterizerDesc.ScissorEnable = TRUE;
        if (HRESULT hr = device->CreateRasterizerState(&rasterizerDesc, &rasterizer); FAILED(hr))
            return deviceError(hrMessage("CreateRasterizerState", hr));
        return {};
    }
};

D3D11DrawContext::D3D11DrawContext(ID3D11Device* device, ID3D11DeviceContext* context, Size canvas,
                                   ID3D11RenderTargetView* target,
                                   std::unordered_map<const Image*, D3D11TextureCacheEntry>& cache,
                                   std::uint64_t generation, D3D11Pipeline* pipeline) noexcept
    : m_device(device), m_context(context), m_canvas(canvas), m_target(target),
      m_textures(cache), m_generation(generation), m_pipeline(pipeline)
{
}

ID3D11ShaderResourceView* D3D11DrawContext::textureFor(const std::shared_ptr<const Image>& image,
                                                       Error& error)
{
    if (!image || !image->valid()) {
        error = invalidImage("image item has no valid premultiplied RGBA pixels");
        return nullptr;
    }
    const Image* identity = image.get();
    if (const auto cached = m_textures.find(identity); cached != m_textures.end()) {
        cached->second.lastUsed = m_generation;
        return cached->second.view.Get();
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(image->width);
    desc.Height = static_cast<UINT>(image->height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{};
    data.pSysMem = image->pixels.data();
    data.SysMemPitch = static_cast<UINT>(image->width) * 4U;
    ComPtr<ID3D11Texture2D> texture;
    if (HRESULT hr = m_device->CreateTexture2D(&desc, &data, &texture); FAILED(hr)) {
        error = deviceError(hrMessage("CreateTexture2D", hr));
        return nullptr;
    }
    ComPtr<ID3D11ShaderResourceView> view;
    if (HRESULT hr = m_device->CreateShaderResourceView(texture.Get(), nullptr, &view);
        FAILED(hr)) {
        error = deviceError(hrMessage("CreateShaderResourceView", hr));
        return nullptr;
    }
    D3D11TextureCacheEntry entry;
    entry.image = image;
    entry.view = view;
    entry.lastUsed = m_generation;
    const auto inserted = m_textures.emplace(identity, std::move(entry));
    return inserted.first->second.view.Get();
}

Error D3D11DrawContext::drawTexturedQuad(ID3D11ShaderResourceView* texture, const Geometry& geometry,
                                        bool straightAlpha)
{
    if (!texture)
        return deviceError("D3D11 image has no texture");
    return drawQuad(texture, geometry, straightAlpha, nullptr);
}

Error D3D11DrawContext::drawClickRing(const Geometry& geometry, const D3D11ClickRing& ring)
{
    return drawQuad(nullptr, geometry, false, &ring);
}

Error D3D11DrawContext::drawQuad(ID3D11ShaderResourceView* texture, const Geometry& geometry,
                                bool straightAlpha, const D3D11ClickRing* ring)
{
    if (!m_pipeline || !m_context || !m_target)
        return deviceError("D3D11 quad renderer is not initialized");
    const Rect& destination = geometry.destination;
    if (destination.empty() || geometry.source.empty() || !std::isfinite(geometry.opacity))
        return {ErrorCode::InvalidItem, std::string(ImageItem::kTypeId), 1,
                "image geometry contains an empty destination/source or non-finite opacity"};
    if (!std::isfinite(destination.x) || !std::isfinite(destination.y)
        || !std::isfinite(destination.width) || !std::isfinite(destination.height)
        || !std::isfinite(geometry.source.x) || !std::isfinite(geometry.source.y)
        || !std::isfinite(geometry.source.width) || !std::isfinite(geometry.source.height)
        || !std::isfinite(geometry.rotationDegrees))
        return {ErrorCode::InvalidItem, std::string(ImageItem::kTypeId), 1,
                "image geometry contains a non-finite number"};
    if (geometry.source.x < 0.0f || geometry.source.y < 0.0f
        || geometry.source.x + geometry.source.width > 1.0001f
        || geometry.source.y + geometry.source.height > 1.0001f || geometry.opacity < 0.0f
        || geometry.opacity > 1.0f)
        return {ErrorCode::InvalidItem, std::string(ImageItem::kTypeId), 1,
                "image source crop or opacity is outside its valid range"};
    if (geometry.opacity == 0.0f)
        return {};

    const float centerX = destination.x + destination.width * 0.5f;
    const float centerY = destination.y + destination.height * 0.5f;
    const float halfW = destination.width * 0.5f;
    const float halfH = destination.height * 0.5f;
    const double radians = geometry.rotationDegrees * std::numbers::pi / 180.0;
    const float cosine = static_cast<float>(std::cos(radians));
    const float sine = static_cast<float>(std::sin(radians));
    const auto point = [&](float localX, float localY, float u, float v) {
        return Vertex{centerX + cosine * localX - sine * localY,
                      centerY + sine * localX + cosine * localY, u, v};
    };
    const float left = geometry.source.x;
    const float v0 = geometry.source.y;
    const float right = left + geometry.source.width;
    const float u0 = geometry.mirrorX ? right : left;
    const float u1 = geometry.mirrorX ? left : right;
    const float v1 = v0 + geometry.source.height;
    const Vertex topLeft = point(-halfW, -halfH, u0, v0);
    const Vertex topRight = point(halfW, -halfH, u1, v0);
    const Vertex bottomRight = point(halfW, halfH, u1, v1);
    const Vertex bottomLeft = point(-halfW, halfH, u0, v1);
    const std::array<Vertex, 6> quad{topLeft, topRight, bottomRight,
                                     topLeft, bottomRight, bottomLeft};

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (HRESULT hr = m_context->Map(m_pipeline->vertices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0,
                                    &mapped);
        FAILED(hr))
        return deviceError(hrMessage("Map(vertices)", hr));
    std::memcpy(mapped.pData, quad.data(), sizeof(quad));
    m_context->Unmap(m_pipeline->vertices.Get(), 0);

    const float canvasConstants[] = {static_cast<float>(m_canvas.width),
                                      static_cast<float>(m_canvas.height), geometry.opacity,
                                      straightAlpha ? 1.0f : 0.0f};
    if (HRESULT hr = m_context->Map(m_pipeline->constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0,
                                    &mapped);
        FAILED(hr))
        return deviceError(hrMessage("Map(constants)", hr));
    std::memcpy(mapped.pData, canvasConstants, sizeof(canvasConstants));
    if (ring) {
        const float ringConstants[] = {
            ring->offset.x, ring->offset.y, ring->extent.x, ring->extent.y,
            ring->radius, ring->thickness, 0.0f, 0.0f,
            ring->foreground.red / 255.0f, ring->foreground.green / 255.0f,
            ring->foreground.blue / 255.0f, 0.0f,
            ring->shadow.red / 255.0f, ring->shadow.green / 255.0f,
            ring->shadow.blue / 255.0f, 0.0f,
        };
        std::memcpy(static_cast<float*>(mapped.pData) + 4, ringConstants, sizeof(ringConstants));
    }
    m_context->Unmap(m_pipeline->constants.Get(), 0);

    ID3D11RenderTargetView* target = m_target;
    m_context->OMSetRenderTargets(1, &target, nullptr);
    const D3D11_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_canvas.width),
                                  static_cast<float>(m_canvas.height), 0.0f, 1.0f};
    m_context->RSSetViewports(1, &viewport);
    m_context->RSSetState(m_pipeline->rasterizer.Get());
    const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    m_context->OMSetBlendState(m_pipeline->blend.Get(), blendFactor, 0xFFFFFFFFU);
    m_context->IASetInputLayout(m_pipeline->inputLayout.Get());
    const UINT stride = sizeof(Vertex);
    const UINT offset = 0;
    ID3D11Buffer* vertices = m_pipeline->vertices.Get();
    m_context->IASetVertexBuffers(0, 1, &vertices, &stride, &offset);
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_context->VSSetShader(m_pipeline->vertexShader.Get(), nullptr, 0);
    ID3D11Buffer* constantBuffer = m_pipeline->constants.Get();
    m_context->VSSetConstantBuffers(0, 1, &constantBuffer);
    m_context->PSSetShader(ring ? m_pipeline->clickRingShader.Get() : m_pipeline->pixelShader.Get(),
                           nullptr, 0);
    m_context->PSSetConstantBuffers(0, 1, &constantBuffer);
    ID3D11ShaderResourceView* view = texture;
    m_context->PSSetShaderResources(0, 1, &view);
    ID3D11SamplerState* sampler = geometry.filter == Filter::Nearest
        ? m_pipeline->nearestSampler.Get() : m_pipeline->linearSampler.Get();
    m_context->PSSetSamplers(0, 1, &sampler);
    m_context->Draw(6, 0);
    ID3D11ShaderResourceView* nullView = nullptr;
    m_context->PSSetShaderResources(0, 1, &nullView);
    return {};
}

namespace {

class D3D11ImageRenderer final : public D3D11ItemRenderer {
public:
    Error draw(D3D11DrawContext& context, const RenderItem& item) override
    {
        const auto* imageItem = dynamic_cast<const ImageItem*>(&item);
        if (imageItem == nullptr)
            return invalidGeometry(item, "D3D11 built-in image renderer received another item type");
        Error error;
        ID3D11ShaderResourceView* texture = context.textureFor(imageItem->image(), error);
        if (!texture)
            return error;
        return context.drawTexturedQuad(texture, item.geometry());
    }
};

class D3D11ClickRingRenderer final : public D3D11ItemRenderer {
public:
    Error draw(D3D11DrawContext& context, const RenderItem& item) override
    {
        const auto* ring = dynamic_cast<const D3D11ClickRingItem*>(&item);
        if (!ring)
            return invalidGeometry(item, "D3D11 click ring renderer received another item type");
        return context.drawClickRing(ring->geometry(), ring->ring);
    }
};

class D3D11VideoRenderer final : public D3D11ItemRenderer {
public:
    Error draw(D3D11DrawContext& context, const RenderItem& item) override
    {
        const auto* video = dynamic_cast<const D3D11VideoItem*>(&item);
        if (video && video->view) {
            return context.drawTexturedQuad(video->view.get(), video->geometry(), true);
        }
        if (!video || !video->pixels || video->size.empty()
            || video->stride / 4U < static_cast<unsigned>(video->size.width)) {
            return invalidImage("video item has no valid packed pixels");
        }
        auto& stream = m_streams[video->stream];
        stream.used = true;
        if (!stream.view || stream.size != video->size || stream.rgba != video->rgba) {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = static_cast<UINT>(video->size.width);
            desc.Height = static_cast<UINT>(video->size.height);
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = video->rgba ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DYNAMIC;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            ComPtr<ID3D11Texture2D> texture;
            if (const HRESULT hr = context.device()->CreateTexture2D(&desc, nullptr, &texture);
                FAILED(hr)) {
                return deviceError(hrMessage("CreateTexture2D(video)", hr));
            }
            ComPtr<ID3D11ShaderResourceView> view;
            if (const HRESULT hr = context.device()->CreateShaderResourceView(texture.Get(), nullptr, &view);
                FAILED(hr)) {
                return deviceError(hrMessage("CreateShaderResourceView(video)", hr));
            }
            stream.texture = std::move(texture);
            stream.view = std::move(view);
            stream.size = video->size;
            stream.rgba = video->rgba;
            stream.pixels.reset();
        }
        if (stream.pixels != video->pixels) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            auto* gpu = context.context();
            if (const HRESULT hr = gpu->Map(stream.texture.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
                FAILED(hr)) {
                return deviceError(hrMessage("Map(video)", hr));
            }
            const auto rowBytes = static_cast<std::size_t>(video->size.width) * 4U;
            auto* destination = static_cast<std::uint8_t*>(mapped.pData);
            for (int row = 0; row < video->size.height; ++row) {
                const auto index = static_cast<std::size_t>(row);
                std::memcpy(destination + index * mapped.RowPitch,
                            video->pixels.get() + index * video->stride, rowBytes);
            }
            gpu->Unmap(stream.texture.Get(), 0);
            stream.pixels = video->pixels;
        }
        return context.drawTexturedQuad(stream.view.Get(), video->geometry(), true);
    }

    void endFrame(D3D11DrawContext&) override
    {
        std::erase_if(m_streams, [](const auto& entry) { return !entry.second.used; });
        for (auto& [id, stream] : m_streams) {
            stream.used = false;
        }
    }

private:
    struct Stream {
        Size size;
        bool rgba{false};
        bool used{false};
        std::shared_ptr<const std::uint8_t> pixels;
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> view;
    };
    std::unordered_map<std::uint64_t, Stream> m_streams;
};

} // namespace

D3D11RenderBackend::D3D11RenderBackend() = default;

D3D11RenderBackend::~D3D11RenderBackend()
{
    releaseSwapChain();
    m_textures.clear();
    m_renderers.clear();
    m_pipeline.reset();
    if (m_context)
        m_context->ClearState();
}

Error D3D11RenderBackend::createDevice()
{
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    HRESULT firstFailure = E_FAIL;
    for (const D3D_DRIVER_TYPE type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
        D3D_FEATURE_LEVEL reached{};
        const HRESULT hr = D3D11CreateDevice(nullptr, type, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                             levels, static_cast<UINT>(std::size(levels)),
                                             D3D11_SDK_VERSION, &m_device, &reached, &m_context);
        if (SUCCEEDED(hr))
            return {};
        m_device.Reset();
        m_context.Reset();
        if (firstFailure == E_FAIL)
            firstFailure = hr;
    }
    return deviceError(hrMessage("D3D11CreateDevice(hardware and WARP)", firstFailure));
}

Error D3D11RenderBackend::initialize()
{
    if (initialized())
        return {};
    if (Error error = createDevice(); error)
        return error;
    m_pipeline = std::make_unique<D3D11Pipeline>();
    if (Error error = m_pipeline->initialize(m_device.Get()); error) {
        m_pipeline.reset();
        m_context->ClearState();
        m_context.Reset();
        m_device.Reset();
        return error;
    }
    if (auto error = registerRenderer(RendererKey{std::string(ImageItem::kTypeId), 1},
                                      std::make_shared<D3D11ImageRenderer>(), true); error) {
        return error;
    }
    if (auto error = registerRenderer(RendererKey{std::string(D3D11VideoItem::kTypeId), 1},
                                      std::make_shared<D3D11VideoRenderer>(), true); error) {
        return error;
    }
    return registerRenderer(RendererKey{std::string(D3D11ClickRingItem::kTypeId), 1},
                            std::make_shared<D3D11ClickRingRenderer>(), true);
}

ID3D11Device* D3D11RenderBackend::deviceForCapture()
{
    if (initialize()) {
        return nullptr;
    }
    ComPtr<ID3D11Multithread> threading;
    if (FAILED(m_context.As(&threading))) {
        return nullptr;
    }
    threading->SetMultithreadProtected(TRUE);
    return m_device.Get();
}

Error D3D11RenderBackend::registerRenderer(RendererKey key, std::shared_ptr<ItemRenderer> renderer,
                                            bool replace)
{
    if (!initialized())
        return {ErrorCode::BackendUnavailable, key.typeId, key.version,
                "D3D11 backend is not initialized"};
    auto d3dRenderer = std::dynamic_pointer_cast<D3D11ItemRenderer>(std::move(renderer));
    if (key.typeId.empty() || key.version == 0 || !d3dRenderer)
        return {ErrorCode::InvalidRenderer, key.typeId, key.version,
                "D3D11 renderer must be non-null and have a non-empty typeId and non-zero version"};
    if (Error error = d3dRenderer->initialize(m_device.Get(), m_context.Get()); error)
        return error;
    const auto [position, inserted] = m_renderers.try_emplace(std::move(key), d3dRenderer);
    if (!inserted) {
        if (!replace)
            return {ErrorCode::DuplicateRenderer, position->first.typeId, position->first.version,
                    "a D3D11 renderer is already registered for this item type and version"};
        position->second = std::move(d3dRenderer);
    }
    return {};
}

bool D3D11RenderBackend::supports(const RendererKey& key) const
{
    return m_renderers.contains(key);
}

void D3D11RenderBackend::releaseSwapChain()
{
    m_swapTarget.Reset();
    m_swapChain.Reset();
    m_swapWindow = nullptr;
    m_swapSize = {};
}

Error D3D11RenderBackend::createSwapChain(HWND window, Size size)
{
    if (!m_device || !m_context)
        return {ErrorCode::BackendUnavailable, {}, 0, "D3D11 backend is not initialized"};
    if (!window || size.empty())
        return deviceError("D3D11 swap chain requires a window and a non-empty size");

    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
    if (HRESULT hr = m_device.As(&dxgiDevice); FAILED(hr))
        return deviceError(hrMessage("QueryInterface(IDXGIDevice)", hr));
    if (HRESULT hr = dxgiDevice->GetAdapter(&adapter); FAILED(hr))
        return deviceError(hrMessage("IDXGIDevice::GetAdapter", hr));
    if (HRESULT hr = adapter->GetParent(IID_PPV_ARGS(&factory)); FAILED(hr))
        return deviceError(hrMessage("IDXGIAdapter::GetParent(IDXGIFactory2)", hr));

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = static_cast<UINT>(size.width);
    desc.Height = static_cast<UINT>(size.height);
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    HRESULT hr = factory->CreateSwapChainForHwnd(m_device.Get(), window, &desc, nullptr, nullptr,
                                                  &m_swapChain);
    if (FAILED(hr)) {
        // 部分驱动/远程桌面不允许在子窗口上使用 flip 模型；降级到经典 discard，
        // 仍然直接 Present 到同一个 HWND，不经过 CPU 回读。
        desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        desc.BufferCount = 1;
        hr = factory->CreateSwapChainForHwnd(m_device.Get(), window, &desc, nullptr, nullptr,
                                              &m_swapChain);
    }
    if (FAILED(hr)) {
        m_swapChain.Reset();
        return deviceError(hrMessage("IDXGIFactory2::CreateSwapChainForHwnd", hr));
    }
    factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);

    Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
    if (HRESULT backResult = m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)); FAILED(backResult)) {
        releaseSwapChain();
        return deviceError(hrMessage("IDXGISwapChain1::GetBuffer", backResult));
    }
    if (HRESULT viewResult = m_device->CreateRenderTargetView(backBuffer.Get(), nullptr,
                                                               &m_swapTarget);
        FAILED(viewResult)) {
        releaseSwapChain();
        return deviceError(hrMessage("CreateRenderTargetView(swap chain)", viewResult));
    }
    m_swapWindow = window;
    m_swapSize = size;
    return {};
}

Error D3D11RenderBackend::initializeSwapChain(HWND window, Size size)
{
    if (size.empty())
        return deviceError("D3D11 swap chain size is empty");
    if (Error error = initialize(); error)
        return error;
    if (m_swapChain && m_swapTarget && m_swapWindow == window && m_swapSize == size)
        return {};
    if (m_swapChain && m_swapWindow == window) {
        if (Error error = resizeSwapChain(size); error)
            return error;
        return {};
    }
    releaseSwapChain();
    return createSwapChain(window, size);
}

Error D3D11RenderBackend::resizeSwapChain(Size size)
{
    if (!swapChainInitialized())
        return {ErrorCode::BackendUnavailable, {}, 0, "D3D11 swap chain is not initialized"};
    if (size.empty())
        return deviceError("D3D11 swap chain size is empty");
    if (m_swapSize == size)
        return {};
    m_context->OMSetRenderTargets(0, nullptr, nullptr);
    m_swapTarget.Reset();
    const HRESULT hr = m_swapChain->ResizeBuffers(0, static_cast<UINT>(size.width),
                                                  static_cast<UINT>(size.height),
                                                  DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr))
        return deviceError(hrMessage("IDXGISwapChain1::ResizeBuffers", hr));
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
    if (HRESULT bufferResult = m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
        FAILED(bufferResult))
        return deviceError(hrMessage("IDXGISwapChain1::GetBuffer(resize)", bufferResult));
    if (HRESULT viewResult = m_device->CreateRenderTargetView(backBuffer.Get(), nullptr,
                                                               &m_swapTarget);
        FAILED(viewResult))
        return deviceError(hrMessage("CreateRenderTargetView(swap chain resize)", viewResult));
    m_swapSize = size;
    return {};
}

void D3D11RenderBackend::pruneTextures(std::uint64_t generation)
{
    for (auto it = m_textures.begin(); it != m_textures.end();) {
        if (it->second.lastUsed != generation)
            it = m_textures.erase(it);
        else
            ++it;
    }
}

Error D3D11RenderBackend::drawScene(const Scene& scene, ID3D11RenderTargetView* target,
                                    std::uint64_t generation)
{
    ID3D11RenderTargetView* targetView = target;
    m_context->OMSetRenderTargets(1, &targetView, nullptr);
    const D3D11_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(scene.canvas.width),
                                  static_cast<float>(scene.canvas.height), 0.0f, 1.0f};
    m_context->RSSetViewports(1, &viewport);
    D3D11_RECT clip{0, 0, scene.canvas.width, scene.canvas.height};
    if (scene.clip) {
        clip.left = std::clamp(static_cast<LONG>(std::floor(scene.clip->x)), 0L, clip.right);
        clip.top = std::clamp(static_cast<LONG>(std::floor(scene.clip->y)), 0L, clip.bottom);
        clip.right = std::clamp(static_cast<LONG>(std::ceil(scene.clip->x + scene.clip->width)), clip.left, clip.right);
        clip.bottom = std::clamp(static_cast<LONG>(std::ceil(scene.clip->y + scene.clip->height)), clip.top, clip.bottom);
    }
    m_context->RSSetScissorRects(1, &clip);
    const auto channel = [alpha = scene.background.alpha](std::uint8_t value) {
        return static_cast<float>(value) * static_cast<float>(alpha) / (255.0f * 255.0f);
    };
    const float clear[4] = {channel(scene.background.red), channel(scene.background.green),
                            channel(scene.background.blue),
                            static_cast<float>(scene.background.alpha) / 255.0f};
    m_context->ClearRenderTargetView(target, clear);
    D3D11DrawContext context(m_device.Get(), m_context.Get(), scene.canvas, target, m_textures,
                             generation, m_pipeline.get());
    for (const auto& item : scene.items) {
        if (!item) {
            pruneTextures(generation);
            return {ErrorCode::InvalidScene, {}, 0, "scene contains a null item"};
        }
        const RendererKey key{std::string(item->typeId()), item->typeVersion()};
        if (key.typeId.empty() || key.version == 0) {
            pruneTextures(generation);
            return {ErrorCode::InvalidItem, key.typeId, key.version,
                    "item has no stable renderer key"};
        }
        const auto renderer = m_renderers.find(key);
        if (renderer == m_renderers.end()) {
            pruneTextures(generation);
            return unsupportedItem(*item,
                                   "no D3D11 renderer is registered for this item type and version");
        }
        if (Error error = renderer->second->draw(context, *item); error) {
            pruneTextures(generation);
            return error;
        }
    }
    for (auto& [key, renderer] : m_renderers)
        renderer->endFrame(context);
    m_context->OMSetRenderTargets(0, nullptr, nullptr);
    pruneTextures(generation);
    return {};
}

Error D3D11RenderBackend::createTarget(const Scene& scene, ComPtr<ID3D11Texture2D>& color,
                                        ComPtr<ID3D11Texture2D>& staging,
                                        ComPtr<ID3D11RenderTargetView>& target)
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(scene.canvas.width);
    desc.Height = static_cast<UINT>(scene.canvas.height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (HRESULT hr = m_device->CreateTexture2D(&desc, nullptr, &color); FAILED(hr))
        return deviceError(hrMessage("CreateTexture2D(render target)", hr));
    if (HRESULT hr = m_device->CreateRenderTargetView(color.Get(), nullptr, &target); FAILED(hr))
        return deviceError(hrMessage("CreateRenderTargetView", hr));
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (HRESULT hr = m_device->CreateTexture2D(&desc, nullptr, &staging); FAILED(hr))
        return deviceError(hrMessage("CreateTexture2D(staging)", hr));
    return {};
}

Result<RenderOutput> D3D11RenderBackend::render(const Scene& scene)
{
    if (!initialized())
        return Result<RenderOutput>::failure({ErrorCode::BackendUnavailable, {}, 0,
                                              "D3D11 backend is not initialized"});
    if (scene.canvas.empty())
        return Result<RenderOutput>::failure({ErrorCode::InvalidScene, {}, 0, "scene canvas is empty"});
    const std::uint64_t generation = ++m_generation;
    ComPtr<ID3D11Texture2D> color;
    ComPtr<ID3D11Texture2D> staging;
    ComPtr<ID3D11RenderTargetView> target;
    if (Error error = createTarget(scene, color, staging, target); error)
        return Result<RenderOutput>::failure(std::move(error));
    if (Error error = drawScene(scene, target.Get(), generation); error)
        return Result<RenderOutput>::failure(std::move(error));
    m_context->CopyResource(staging.Get(), color.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (HRESULT hr = m_context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped); FAILED(hr)) {
        return Result<RenderOutput>::failure(deviceError(hrMessage("Map(staging)", hr)));
    }
    Image output = Image::create(scene.canvas.width, scene.canvas.height, 0, 0, 0, 0);
    const std::size_t rowBytes = static_cast<std::size_t>(scene.canvas.width) * 4U;
    for (int y = 0; y < output.height; ++y) {
        std::memcpy(output.pixels.data() + static_cast<std::size_t>(y) * rowBytes,
                    static_cast<const std::uint8_t*>(mapped.pData)
                        + static_cast<std::size_t>(y) * mapped.RowPitch,
                    rowBytes);
    }
    m_context->Unmap(staging.Get(), 0);
    return Result<RenderOutput>::success(RenderOutput{scene.revision, std::move(output)});
}

Error D3D11RenderBackend::renderToSwapChain(const Scene& scene)
{
    if (!swapChainInitialized())
        return {ErrorCode::BackendUnavailable, {}, 0, "D3D11 swap chain is not initialized"};
    if (scene.canvas.empty())
        return {ErrorCode::InvalidScene, {}, 0, "scene canvas is empty"};
    if (scene.canvas != m_swapSize)
        return deviceError("scene canvas does not match the D3D11 swap chain size");
    const std::uint64_t generation = ++m_generation;
    if (Error error = drawScene(scene, m_swapTarget.Get(), generation); error)
        return error;
    const HRESULT hr = m_swapChain->Present(0, 0);
    if (FAILED(hr))
        return deviceError(hrMessage("IDXGISwapChain1::Present", hr));
    return {};
}

} // namespace hydrocap::preview
