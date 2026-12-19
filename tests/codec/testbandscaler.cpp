// 分带并行转换的测试。
//
// 这个类换掉的是"编码器内部每帧都要跑一次 sws_scale"的那一段，判据只有一条：
// **输出必须与单线程 sws_scale 逐字节相同**。快而画错是没有意义的，所以每个几何用例
// 都真的跑一遍单线程整幅转换做基准，而不是只检查像素格式或尺寸。
//
// 五层：
//   1. supports() 的几何门槛——同尺寸才接、奇数高不接、太矮不接；
//   2. 逐字节一致性——NV12 与 yuv420p 各 4 种分辨率，目标缓冲带行填充
//      （linesize > 平面宽，正是 av_frame_get_buffer 对齐后的样子），
//      行填充没处理对会立刻在"每行尾部"露馅；
//   3. 带数不整除——1920x1082 切 9 条带，最后一条比其余短；
//   4. 参数复用与几何变化后的重建；
//   5. 回退行为——未 configure 或传空指针时 run() 返回 false，让调用方走单线程。
//
// 为什么用 3072x1920 而不是小图：接缝误差在小图上占比会被放大，也可能恰好被
// 边缘处理吸收掉；2560x1440、3072x1920 正是本项目实际录制的一档。

#include "codec/hydrocapbandscaler.h"

#include <gtest/gtest.h>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace hydrocap::codec {
namespace {

/**
 * @brief 一份带行填充的目标缓冲，模仿 av_frame_get_buffer 对齐后的布局。
 * @note 析构时 av_freep，所以移动后源对象把 m_size 清零，避免二次释放。
 */
class DstBuffer {
public:
    DstBuffer(AVPixelFormat format, int width, int height)
        : m_format(format)
        , m_width(width)
        , m_height(height)
    {
        // align = 32 与 av_frame_get_buffer 的默认对齐一致。
        m_size = av_image_alloc(m_data, m_stride, width, height, format, 32);
        // 预填 0xCC：没被写到的字节会留在结果里，接缝漏搬一眼可见。
        if (m_size > 0) {
            std::fill(m_data[0], m_data[0] + m_size, static_cast<std::uint8_t>(0xCC));
        }
    }

    ~DstBuffer() { reset(); }

    DstBuffer(const DstBuffer&) = delete;
    DstBuffer& operator=(const DstBuffer&) = delete;

    DstBuffer(DstBuffer&& other) noexcept { *this = std::move(other); }

    DstBuffer& operator=(DstBuffer&& other) noexcept
    {
        if (this != &other) {
            reset();
            m_format = other.m_format;
            m_width = other.m_width;
            m_height = other.m_height;
            m_size = other.m_size;
            for (int i = 0; i < 4; ++i) {
                m_data[i] = other.m_data[i];
                m_stride[i] = other.m_stride[i];
                other.m_data[i] = nullptr;
                other.m_stride[i] = 0;
            }
            other.m_size = 0;
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept { return m_size > 0; }
    [[nodiscard]] std::uint8_t** data() noexcept { return m_data; }
    [[nodiscard]] int* stride() noexcept { return m_stride; }

    // 只读视图：基准帧在比较时是 const 的，不能拿它去调非 const 版本。
    [[nodiscard]] std::uint8_t* const* data() const noexcept { return m_data; }
    [[nodiscard]] const int* stride() const noexcept { return m_stride; }

    /** 各平面的紧凑行字节（不含行填充）。 */
    [[nodiscard]] int planeRowBytes(int plane) const
    {
        int sizes[4]{};
        av_image_fill_linesizes(sizes, m_format, m_width);
        return sizes[plane];
    }

    /** 各平面的行数。 */
    [[nodiscard]] int planeRows(int plane) const
    {
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(m_format);
        const int chromaShift = desc != nullptr ? desc->log2_chroma_h : 0;
        return (plane == 0) ? m_height : ((m_height + 1) >> chromaShift);
    }

    [[nodiscard]] int planeCount() const
    {
        const int planes = av_pix_fmt_count_planes(m_format);
        return planes > 0 ? planes : 1;
    }

private:
    void reset() noexcept
    {
        if (m_size > 0) {
            av_freep(&m_data[0]);
        }
        m_size = 0;
        for (int i = 0; i < 4; ++i) {
            m_data[i] = nullptr;
            m_stride[i] = 0;
        }
    }

    AVPixelFormat m_format{AV_PIX_FMT_NONE};
    int m_width{0};
    int m_height{0};
    int m_size{0};
    std::uint8_t* m_data[4]{};
    int m_stride[4]{};
};

/** 造一帧有横向渐变的 BGRA 源：纯色会让接缝误差藏起来，渐变才能暴露色度错位。 */
std::vector<std::uint8_t> makeSource(int width, int height, int stride)
{
    std::vector<std::uint8_t> source(static_cast<std::size_t>(stride)
                                     * static_cast<std::size_t>(height));
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            std::uint8_t* pixel = source.data() + static_cast<std::size_t>(y) * stride + x * 4;
            // 横向按 x 渐变、纵向按 y 微变：两个方向都有内容，才真正考验色度抽取。
            pixel[0] = static_cast<std::uint8_t>((x * 7 + y * 3) & 0xFF);
            pixel[1] = static_cast<std::uint8_t>((x * 3 + y * 11) & 0xFF);
            pixel[2] = static_cast<std::uint8_t>((x * 5 + y * 5) & 0xFF);
            pixel[3] = 0xFF;
        }
    }
    return source;
}

/** 源平面指针与行字节的固定视图（BGRA 单平面）。 */
struct SourceView {
    const std::uint8_t* data[4]{};
    int stride[4]{};
};

SourceView makeSourceView(const std::vector<std::uint8_t>& source, int stride)
{
    SourceView view;
    view.data[0] = source.data();
    view.stride[0] = stride;
    return view;
}

/** 单线程整幅转换，作为逐字节比对的基准。 */
DstBuffer reference(const std::vector<std::uint8_t>& source, int width, int height, int stride,
                    AVPixelFormat targetFormat)
{
    DstBuffer dst(targetFormat, width, height);
    if (!dst.valid()) {
        return dst;
    }
    SwsContext* sws = sws_getContext(width, height, AV_PIX_FMT_BGRA, width, height, targetFormat,
                                     SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (sws == nullptr) {
        return DstBuffer(AV_PIX_FMT_NONE, 0, 0);
    }
    const SourceView view = makeSourceView(source, stride);
    sws_scale(sws, view.data, view.stride, 0, height, dst.data(), dst.stride());
    sws_freeContext(sws);
    return dst;
}

/** 逐平面逐行比对两份缓冲的有效区域，返回不同的字节数。 */
int countDifferences(const DstBuffer& expected, const DstBuffer& actual)
{
    int differences = 0;
    const int planes = expected.planeCount();
    for (int plane = 0; plane < planes; ++plane) {
        const int rowBytes = expected.planeRowBytes(plane);
        const int rows = expected.planeRows(plane);
        for (int row = 0; row < rows; ++row) {
            const std::uint8_t* lhs = expected.data()[plane]
                + static_cast<std::ptrdiff_t>(row) * expected.stride()[plane];
            const std::uint8_t* rhs = actual.data()[plane]
                + static_cast<std::ptrdiff_t>(row) * actual.stride()[plane];
            // 只比有效列：行填充的尾部 sws 不保证写。
            for (int column = 0; column < rowBytes; ++column) {
                if (lhs[column] != rhs[column]) {
                    ++differences;
                }
            }
        }
    }
    return differences;
}

/** 一个几何 + 格式组合的完整往返：分带跑一次，与基准逐字节比对。 */
void expectBandEqualsReference(int width, int height, AVPixelFormat targetFormat, int threads)
{
    const int stride = width * 4;
    const std::vector<std::uint8_t> source = makeSource(width, height, stride);

    DstBuffer expected = reference(source, width, height, stride, targetFormat);
    ASSERT_TRUE(expected.valid()) << width << "x" << height << " 基准缓冲创建失败";

    DstBuffer actual(targetFormat, width, height);
    ASSERT_TRUE(actual.valid());

    HydrocapBandScaler scaler;
    ASSERT_TRUE(scaler.configure(width, height, AV_PIX_FMT_BGRA, targetFormat, threads))
        << width << "x" << height << " configure 失败";
    ASSERT_GE(scaler.bandCount(), 1);

    const SourceView view = makeSourceView(source, stride);
    ASSERT_TRUE(scaler.run(view.data, view.stride, actual.data(), actual.stride())) << "run 失败";

    EXPECT_EQ(countDifferences(expected, actual), 0)
        << width << "x" << height << " 格式 " << targetFormat << " 与单线程不一致";
}

} // namespace

TEST(HydrocapBandScaler, SupportsOnlySameSizeEvenHeight)
{
    EXPECT_TRUE(HydrocapBandScaler::supports(3072, 1920, 1920));
    EXPECT_TRUE(HydrocapBandScaler::supports(1920, 1080, 1080));

    // 要缩放就不接：缩放时子上下文的垂直相位会重启，做不到逐字节一致。
    EXPECT_FALSE(HydrocapBandScaler::supports(3072, 1920, 1080));
    EXPECT_FALSE(HydrocapBandScaler::supports(3072, 1080, 1920));

    // 奇数高：色度是 2 行一组，切点落不到色度行上。
    EXPECT_FALSE(HydrocapBandScaler::supports(1920, 1081, 1081));

    // 太矮：切成两条带没有任何意义。
    EXPECT_FALSE(HydrocapBandScaler::supports(64, 64, 64));

    // 非正数。
    EXPECT_FALSE(HydrocapBandScaler::supports(0, 0, 0));
    EXPECT_FALSE(HydrocapBandScaler::supports(-2, -2, -2));
}

TEST(HydrocapBandScaler, MatchesSingleThreadedForNv12)
{
    // NV12 是 qsv 要的格式，也是原生分辨率路径上最常走的分支。
    expectBandEqualsReference(3072, 1920, AV_PIX_FMT_NV12, 8);
    expectBandEqualsReference(2560, 1440, AV_PIX_FMT_NV12, 8);
    expectBandEqualsReference(1920, 1080, AV_PIX_FMT_NV12, 4);
    expectBandEqualsReference(1280, 720, AV_PIX_FMT_NV12, 4);
}

TEST(HydrocapBandScaler, MatchesSingleThreadedForYuv420p)
{
    // yuv420p 是软件后端（h264_mf / libopenh264）要的格式。
    expectBandEqualsReference(3072, 1920, AV_PIX_FMT_YUV420P, 8);
    expectBandEqualsReference(2560, 1440, AV_PIX_FMT_YUV420P, 8);
    expectBandEqualsReference(1920, 1080, AV_PIX_FMT_YUV420P, 4);
    expectBandEqualsReference(1280, 720, AV_PIX_FMT_YUV420P, 4);
}

TEST(HydrocapBandScaler, MatchesSingleThreadedWithPaddedLinesize)
{
    // 宽不是 32 的倍数：av_image_alloc 给的行字节会大于平面宽，临时缓冲与目标帧的
    // 行字节因此不相等。回搬时用错 stride（拿目标的行字节当临时缓冲的行字节）会立刻错位。
    expectBandEqualsReference(1918, 1080, AV_PIX_FMT_YUV420P, 4);
    expectBandEqualsReference(1918, 1080, AV_PIX_FMT_NV12, 4);
}

TEST(HydrocapBandScaler, MatchesSingleThreadedWithNonDivisibleBandCount)
{
    // 1082 高切 9 条带不整除，最后一条比其余短：切点对齐最容易在这里出错。
    expectBandEqualsReference(1920, 1082, AV_PIX_FMT_YUV420P, 9);
}

TEST(HydrocapBandScaler, MatchesSingleThreadedWithSingleBand)
{
    // 带数降到 1 时等价于不分带，仍必须与基准一致。
    expectBandEqualsReference(640, 480, AV_PIX_FMT_YUV420P, 1);
}

TEST(HydrocapBandScaler, ReusesConfigurationWhenNothingChanged)
{
    HydrocapBandScaler scaler;
    ASSERT_TRUE(scaler.configure(1920, 1080, AV_PIX_FMT_BGRA, AV_PIX_FMT_YUV420P, 4));
    const int bands = scaler.bandCount();
    ASSERT_GE(bands, 1);

    // 同参数再 configure 应命中复用分支，带数不变。
    ASSERT_TRUE(scaler.configure(1920, 1080, AV_PIX_FMT_BGRA, AV_PIX_FMT_YUV420P, 4));
    EXPECT_EQ(scaler.bandCount(), bands);
}

TEST(HydrocapBandScaler, RebindsWhenGeometryChanges)
{
    HydrocapBandScaler scaler;
    ASSERT_TRUE(scaler.configure(1920, 1080, AV_PIX_FMT_BGRA, AV_PIX_FMT_YUV420P, 4));
    ASSERT_TRUE(scaler.configure(3072, 1920, AV_PIX_FMT_BGRA, AV_PIX_FMT_YUV420P, 8));

    // 换了几何之后必须仍然正确，不能沿用旧上下文。
    const int stride = 3072 * 4;
    const std::vector<std::uint8_t> source = makeSource(3072, 1920, stride);
    DstBuffer expected = reference(source, 3072, 1920, stride, AV_PIX_FMT_YUV420P);
    DstBuffer actual(AV_PIX_FMT_YUV420P, 3072, 1920);
    ASSERT_TRUE(expected.valid());
    ASSERT_TRUE(actual.valid());

    const SourceView view = makeSourceView(source, stride);
    ASSERT_TRUE(scaler.run(view.data, view.stride, actual.data(), actual.stride()));

    EXPECT_EQ(countDifferences(expected, actual), 0);
}

TEST(HydrocapBandScaler, ConfigureRejectsOddHeight)
{
    HydrocapBandScaler scaler;
    // 奇数高：切点落不到色度行上，必须干脆拒绝，让调用方回退单线程。
    EXPECT_FALSE(scaler.configure(1920, 1081, AV_PIX_FMT_BGRA, AV_PIX_FMT_YUV420P, 8));
    EXPECT_EQ(scaler.bandCount(), 0);

    // 拒绝之后 run() 也必须是失败的，不能拿着一半配置去写内存。
    std::uint8_t scratch[64]{};
    const std::uint8_t* srcData[4]{scratch, nullptr, nullptr, nullptr};
    const int srcStride[4]{64, 0, 0, 0};
    std::uint8_t* dstData[4]{scratch, nullptr, nullptr, nullptr};
    const int dstStride[4]{64, 0, 0, 0};
    EXPECT_FALSE(scaler.run(srcData, srcStride, dstData, dstStride));
}

TEST(HydrocapBandScaler, RunBeforeConfigureFails)
{
    HydrocapBandScaler scaler;
    std::uint8_t fake[64]{};
    const std::uint8_t* srcData[4]{fake, nullptr, nullptr, nullptr};
    const int srcStride[4]{64, 0, 0, 0};
    std::uint8_t* dstData[4]{fake, nullptr, nullptr, nullptr};
    const int dstStride[4]{64, 0, 0, 0};

    // 未 configure：必须干脆地返回 false，让调用方知道要回退。
    EXPECT_FALSE(scaler.run(srcData, srcStride, dstData, dstStride));
    EXPECT_EQ(scaler.bandCount(), 0);
}

TEST(HydrocapBandScaler, RejectsNullPointers)
{
    HydrocapBandScaler scaler;
    ASSERT_TRUE(scaler.configure(1920, 1080, AV_PIX_FMT_BGRA, AV_PIX_FMT_YUV420P, 4));
    EXPECT_FALSE(scaler.run(nullptr, nullptr, nullptr, nullptr));
}

} // namespace hydrocap::codec
