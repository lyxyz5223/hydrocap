#pragma once

// 主界面预览的内部渲染契约。
//
// 这一层不依赖 Qt 或 Win32：场景只持有不可变数据，后端负责解释自己认识的
// RenderItem。GUI 负责命中、拖拽、选中框和快照版本；渲染后端不处理输入。
// 新增图元只需携带自己的 typeId/version 并由各后端注册 Renderer，不改这里。

#include <cstdint>
#include <compare>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hydrocap::preview {

enum class ErrorCode {
    None,
    InvalidScene,
    InvalidItem,
    UnsupportedItem,
    DuplicateRenderer,
    InvalidRenderer,
    InvalidPixelData,
    BackendUnavailable,
    DeviceFailure,
};

struct Error {
    ErrorCode code{ErrorCode::None};
    std::string typeId;
    std::uint32_t typeVersion{0};
    std::string message;

    [[nodiscard]] explicit operator bool() const noexcept { return code != ErrorCode::None; }
    [[nodiscard]] bool ok() const noexcept { return code == ErrorCode::None; }
};

template <class T>
struct Result {
    std::optional<T> value;
    Error error;

    [[nodiscard]] bool ok() const noexcept { return value.has_value(); }
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }
    [[nodiscard]] T& operator*() & { return *value; }
    [[nodiscard]] const T& operator*() const& { return *value; }
    [[nodiscard]] T* operator->() { return &*value; }
    [[nodiscard]] const T* operator->() const { return &*value; }
    [[nodiscard]] T&& operator*() && { return std::move(*value); }

    static Result success(T result)
    {
        return Result{std::optional<T>(std::move(result)), {}};
    }
    static Result failure(Error failure)
    {
        return Result{std::nullopt, std::move(failure)};
    }
};

struct Size {
    int width{0};
    int height{0};
    [[nodiscard]] bool empty() const noexcept { return width <= 0 || height <= 0; }
    [[nodiscard]] bool operator==(const Size&) const noexcept = default;
};

struct Point {
    float x{0.0f};
    float y{0.0f};
};

struct Rect {
    float x{0.0f};
    float y{0.0f};
    float width{0.0f};
    float height{0.0f};
    [[nodiscard]] bool empty() const noexcept { return width <= 0.0f || height <= 0.0f; }
};

// 预乘 alpha 的 8-bit sRGB RGBA，行间紧密排列。
struct Image {
    int width{0};
    int height{0};
    std::vector<std::uint8_t> pixels;

    [[nodiscard]] bool valid() const noexcept
    {
        return width > 0 && height > 0
            && pixels.size() == static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U;
    }
    [[nodiscard]] static Image create(int width, int height, std::uint8_t red = 0,
                                      std::uint8_t green = 0, std::uint8_t blue = 0,
                                      std::uint8_t alpha = 255);
};

enum class Filter {
    Nearest,
    Bilinear,
};

struct Geometry {
    Rect destination;              // 未旋转的轴对齐目标框，场景像素坐标
    Rect source{0.0f, 0.0f, 1.0f, 1.0f}; // 归一化的源裁切
    double rotationDegrees{0.0};   // 绕目标框中心，屏幕坐标系（顺时针为正）
    float opacity{1.0f};
    Filter filter{Filter::Bilinear};
    bool mirrorX{false};
};

struct RendererKey {
    std::string typeId;
    std::uint32_t version{0};
    [[nodiscard]] std::strong_ordering operator<=>(const RendererKey&) const noexcept = default;
};

class RenderItem {
public:
    virtual ~RenderItem() = default;
    [[nodiscard]] virtual std::string_view typeId() const noexcept = 0;
    [[nodiscard]] virtual std::uint32_t typeVersion() const noexcept { return 1; }
    [[nodiscard]] virtual const Geometry& geometry() const noexcept = 0;
};

// 后端无关的位图图元：屏幕快照、摄像头、图片/文字光栅层、绘图缓存都走这一种
// 通用图元。新模块可定义自己的 RenderItem，不必把类型塞进本头文件的枚举。
class ImageItem final : public RenderItem {
public:
    inline static constexpr std::string_view kTypeId = "hydrocap.preview.image";

    ImageItem(std::shared_ptr<const Image> image, Geometry geometry) noexcept
        : m_image(std::move(image)), m_geometry(geometry) {}

    [[nodiscard]] std::string_view typeId() const noexcept override { return kTypeId; }
    [[nodiscard]] const Geometry& geometry() const noexcept override { return m_geometry; }
    [[nodiscard]] const std::shared_ptr<const Image>& image() const noexcept { return m_image; }

private:
    std::shared_ptr<const Image> m_image;
    Geometry m_geometry;
};

struct Color {
    std::uint8_t red{0};
    std::uint8_t green{0};
    std::uint8_t blue{0};
    std::uint8_t alpha{255};
};

struct Scene {
    std::uint64_t revision{0};
    Size canvas;
    Color background{};
    // 从底到顶；shared_ptr<const> 让异步实现可以继续持有旧快照而无需复制资源。
    std::vector<std::shared_ptr<const RenderItem>> items;
    std::optional<Rect> clip;
};

struct RenderOutput {
    std::uint64_t revision{0};
    Image image;
};

// 后端的 handler 基类。它只是类型擦除标记；真正的 draw 虚函数由各后端的
// 接口（例如 CpuItemRenderer / D3D11ItemRenderer）提供，避免跨后端泄漏句柄。
class ItemRenderer {
public:
    virtual ~ItemRenderer() = default;
};

class RenderBackend {
public:
    virtual ~RenderBackend() = default;
    [[nodiscard]] virtual std::string_view id() const noexcept = 0;
    Error registerRenderer(RendererKey key, std::shared_ptr<ItemRenderer> renderer)
    {
        return registerRenderer(std::move(key), std::move(renderer), false);
    }
    virtual Error registerRenderer(RendererKey key, std::shared_ptr<ItemRenderer> renderer,
                                   bool replace) = 0;
    [[nodiscard]] virtual bool supports(const RendererKey& key) const = 0;
    // 第一阶段各后端返回一张像素可读的输出。显示设备/纹理租约以后可以复用同一
    // 场景契约扩展，场景和 handler 不需要改。
    virtual Result<RenderOutput> render(const Scene& scene) = 0;
};

[[nodiscard]] inline Error unsupportedItem(const RenderItem& item, std::string message)
{
    return Error{ErrorCode::UnsupportedItem, std::string(item.typeId()), item.typeVersion(),
                 std::move(message)};
}

} // namespace hydrocap::preview
