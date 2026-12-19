// 分带并行转换的实现：把「同尺寸换像素格式」的 sws_scale 切成水平带，多线程同时做。
//
// 前提与依据见头文件；这里只记实现上的三个要点：
//   1. 每带的色度行必须对齐到偶数行，否则子上下文的色度下采样落点与整幅不一致；
//   2. 每带上下各多喂 2 行源数据（overlap），只把中间部分搬回目标，接缝才逐字节相同；
//   3. 线程池在 configure() 里建好并常驻，run() 不创建线程、不分配内存。
//
// MSVC 把 getenv 一类标成不安全函数，本文件不读环境变量，但保持与相邻模块一致的开关。
#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "codec/hydrocapbandscaler.h"

#include <algorithm>
#include <cstring>

// FFmpeg 是纯 C 头且自身没有 extern "C"，从 C++ 包含必须自己包；第三方头的警告在这里关掉。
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

namespace hydrocap::codec {
namespace {

/** 每带至少多少行才值得单独开一条线程（再小就只剩下同步开销）。 */
constexpr int g_minBandRows = 64;

/** 每带上下各多喂几行源数据。实测 2 行即可与整幅逐字节一致，4 行只增加成本。 */
constexpr int g_overlapRows = 2;

/** 各平面在垂直方向的 2 的幂次下采样：平面 0（亮度）恒为 0，其余取格式的 log2_chroma_h。 */
void fillPlaneShifts(AVPixelFormat format, int* shifts, int capacity)
{
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(format);
    const int chromaShift = desc != nullptr ? desc->log2_chroma_h : 0;
    for (int i = 0; i < capacity; ++i) {
        shifts[i] = (i == 0) ? 0 : chromaShift;
    }
}

} // namespace

HydrocapBandScaler::~HydrocapBandScaler()
{
    stopPool();
    releaseBands();
}

bool HydrocapBandScaler::supports(int width, int sourceHeight, int targetHeight) noexcept
{
    // 只接管"同尺寸"：缩放时子上下文的垂直相位会重启，做不到与整幅逐字节一致。
    if (width <= 0 || sourceHeight <= 0 || sourceHeight != targetHeight) {
        return false;
    }
    // 色度是 2 行一组，高度必须是偶数，带边界才能落在色度行上。
    if ((sourceHeight % 2) != 0) {
        return false;
    }
    // 只有 2 行就切成两条带没有任何意义。
    return sourceHeight >= 2 * g_minBandRows;
}

void HydrocapBandScaler::releaseBands() noexcept
{
    for (Band& band : m_bands) {
        if (band.sws != nullptr) {
            sws_freeContext(band.sws);
            band.sws = nullptr;
        }
        band.scratch.clear();
        band.scratch.shrink_to_fit();
        for (int plane = 0; plane < 4; ++plane) {
            band.scratchPlane[plane] = nullptr;
            band.scratchStride[plane] = 0;
        }
    }
    m_bands.clear();
}

bool HydrocapBandScaler::configure(int width, int height, int srcFormat, int dstFormat, int threads)
{
    const auto sourceFormat = static_cast<AVPixelFormat>(srcFormat);
    const auto targetFormat = static_cast<AVPixelFormat>(dstFormat);
    if (!supports(width, height, height)) {
        return false;
    }
    if (sourceFormat == AV_PIX_FMT_NONE || targetFormat == AV_PIX_FMT_NONE) {
        return false;
    }

    // 请求的带数：既不超过调用方给的上限，也要保证每带够高。
    int wanted = std::min(threads, height / g_minBandRows);
    wanted = std::max(wanted, 1);

    // 参数没变就复用：录制期间分辨率与格式是常量，这条路径每帧都走。
    if (!m_bands.empty() && m_width == width && m_height == height && m_srcFormat == srcFormat
        && m_dstFormat == dstFormat) {
        return true;
    }

    stopPool();
    releaseBands();
    m_width = width;
    m_height = height;
    m_srcFormat = srcFormat;
    m_dstFormat = dstFormat;
    m_planeCount = av_pix_fmt_count_planes(targetFormat);
    if (m_planeCount <= 0) {
        m_planeCount = 1;
    }
    m_sourcePlaneCount = av_pix_fmt_count_planes(sourceFormat);
    if (m_sourcePlaneCount <= 0) {
        m_sourcePlaneCount = 1;
    }
    fillPlaneShifts(targetFormat, m_planeShift, 4);
    if (av_image_fill_linesizes(m_planeBytes, targetFormat, width) < 0) {
        return false;
    }

    // 每带的行数：取"能塞进 wanted 条带的最大偶数"，而不是 height / wanted 再取偶。
    // 后者（如 1082 高、9 带 -> 120 行）会把 1082 - 8*120 = 2 行留成最后一条带，
    // 那条带的 sws 上下文只有 4 行高，色度滤波拿不到足量的邻域，接缝就不再逐字节一致
    // （实测 740 字节不同）。向上取整再取偶之后，最后一条带至少还有大半条带高。
    const int perBand = (height + wanted - 1) / wanted;
    int bandRows = (perBand + 1) & ~1;
    if (bandRows < 2) {
        bandRows = 2;
    }
    if (bandRows > height) {
        bandRows = height;
    }

    std::vector<Band> bands;
    for (int dy = 0; dy < height; dy += bandRows) {
        const int dy1 = std::min(height, dy + bandRows);
        if (((dy1 - dy) & 1) != 0) {
            return false;  // 高度是偶数时不会发生，留一道保险
        }
        Band band;
        band.dy0 = dy;
        band.dy1 = dy1;
        band.sy0 = std::max(0, dy - g_overlapRows);
        const int sy1 = std::min(height, dy1 + g_overlapRows);
        band.sh = sy1 - band.sy0;
        band.org = dy - band.sy0;
        band.sws = sws_getContext(width, band.sh, sourceFormat, width, band.sh, targetFormat,
                                  SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (band.sws == nullptr) {
            for (Band& built : bands) {
                if (built.sws != nullptr) {
                    sws_freeContext(built.sws);
                }
            }
            return false;
        }

        // 临时缓冲按这一带自己的高度做紧凑布局：sws 写进去，再按行搬回目标的中间段。
        const int bytes = av_image_get_buffer_size(targetFormat, width, band.sh, 1);
        if (bytes <= 0) {
            for (Band& built : bands) {
                if (built.sws != nullptr) {
                    sws_freeContext(built.sws);
                }
            }
            sws_freeContext(band.sws);
            return false;
        }
        band.scratch.resize(static_cast<std::size_t>(bytes));
        if (av_image_fill_arrays(band.scratchPlane, band.scratchStride, band.scratch.data(),
                                 targetFormat, width, band.sh, 1)
            < 0) {
            for (Band& built : bands) {
                if (built.sws != nullptr) {
                    sws_freeContext(built.sws);
                }
            }
            sws_freeContext(band.sws);
            return false;
        }
        bands.push_back(std::move(band));
    }

    if (bands.empty()) {
        return false;
    }
    m_bands = std::move(bands);
    m_configuredThreads = static_cast<int>(m_bands.size());
    startPool(m_bands.size());
    return true;
}

bool HydrocapBandScaler::processBand(std::size_t index) noexcept
{
    Band& band = m_bands[index];

    // 源平面：各自按本带的起始行偏移。亮度行按 sy0 偏，色度行按 sy0/2 偏（sy0 恒为偶数）。
    const std::uint8_t* sourceData[4]{};
    int sourceStride[4]{};
    int sourceShift[4]{};
    fillPlaneShifts(static_cast<AVPixelFormat>(m_srcFormat), sourceShift, 4);
    for (int plane = 0; plane < 4; ++plane) {
        if (plane >= m_sourcePlaneCount || m_jobSrcData[plane] == nullptr) {
            break;
        }
        const int shift = sourceShift[plane];
        const std::ptrdiff_t offset =
            static_cast<std::ptrdiff_t>((band.sy0 >> shift) * m_jobSrcStride[plane]);
        sourceData[plane] = m_jobSrcData[plane] + offset;
        sourceStride[plane] = m_jobSrcStride[plane];
    }

    const int scaled = sws_scale(band.sws, sourceData, sourceStride, 0, band.sh,
                                 band.scratchPlane, band.scratchStride);
    if (scaled <= 0) {
        return false;
    }

    // 把本带中间那段（去掉上下 overlap）按行搬回目标帧。
    for (int plane = 0; plane < m_planeCount; ++plane) {
        const int shift = m_planeShift[plane];
        const int step = 1 << shift;
        const int bytes = m_planeBytes[plane];
        if (bytes <= 0 || m_jobDstStride[plane] <= 0) {
            continue;
        }
        // 目标行 dy 对应本带临时缓冲的行 (dy - dy0 + org)；色度平面只处理偶数行。
        for (int dy = band.dy0; dy < band.dy1; dy += step) {
            const int dstRow = dy >> shift;
            const int srcRow = (dy - band.dy0 + band.org) >> shift;
            if (srcRow < 0) {
                return false;
            }
            std::memcpy(m_jobDstData[plane]
                            + static_cast<std::ptrdiff_t>(dstRow) * m_jobDstStride[plane],
                        band.scratchPlane[plane]
                            + static_cast<std::ptrdiff_t>(srcRow) * band.scratchStride[plane],
                        static_cast<std::size_t>(bytes));
        }
    }
    return true;
}

bool HydrocapBandScaler::run(const std::uint8_t* const* srcData, const int* srcStride,
                           std::uint8_t* const* dstData, const int* dstStride)
{
    // 注意不能要求 m_pool 非空：只有一条带时 startPool() 按设计不建线程，
    // 由调用线程自己干完，这是合法配置（小图不值得开线程）。
    if (m_bands.empty()) {
        return false;
    }
    if (srcData == nullptr || srcStride == nullptr || dstData == nullptr || dstStride == nullptr) {
        return false;
    }

    std::size_t workers = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_busy) {
            return false;  // 契约是串行调用；并发进来就回退，宁可慢也不要踩内存。
        }
        m_busy = true;
        m_jobSrcData = srcData;
        m_jobSrcStride = srcStride;
        m_jobDstData = dstData;
        m_jobDstStride = dstStride;
        m_jobBandCount = m_bands.size();
        m_nextBand.store(0, std::memory_order_relaxed);
        m_jobOk.store(true, std::memory_order_relaxed);
        workers = m_pool.size();
        m_pending = workers;
        ++m_generation;
    }
    m_startCv.notify_all();

    // 调用线程也干活，避免只发号不干活。
    for (;;) {
        const std::size_t index = m_nextBand.fetch_add(1, std::memory_order_relaxed);
        if (index >= m_jobBandCount) {
            break;
        }
        if (!processBand(index)) {
            m_jobOk.store(false, std::memory_order_relaxed);
            break;
        }
    }

    std::unique_lock<std::mutex> lock(m_mutex);
    m_doneCv.wait(lock, [this] { return m_pending == 0; });
    m_busy = false;
    return m_jobOk.load(std::memory_order_relaxed);
}

void HydrocapBandScaler::workerLoop(std::size_t /*slot*/)
{
    std::uint64_t seen = 0;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_startCv.wait(lock, [this, seen] { return m_stop || m_generation != seen; });
            if (m_stop) {
                return;
            }
            seen = m_generation;
        }

        for (;;) {
            const std::size_t index = m_nextBand.fetch_add(1, std::memory_order_relaxed);
            if (index >= m_jobBandCount) {
                break;
            }
            if (!processBand(index)) {
                m_jobOk.store(false, std::memory_order_relaxed);
                break;
            }
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_pending > 0) {
                --m_pending;
                if (m_pending == 0) {
                    m_doneCv.notify_all();
                }
            }
        }
    }
}

void HydrocapBandScaler::startPool(std::size_t workers)
{
    // 调用线程自己算一条带，所以线程池只需 bands-1 条。
    if (workers <= 1) {
        return;
    }
    m_stop = false;
    m_pool.reserve(workers - 1);
    for (std::size_t slot = 0; slot + 1 < workers; ++slot) {
        m_pool.emplace_back([this, slot] { workerLoop(slot); });
    }
}

void HydrocapBandScaler::stopPool() noexcept
{
    if (m_pool.empty()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
    }
    m_startCv.notify_all();
    for (std::thread& thread : m_pool) {
        if (thread.joinable()) {
            thread.join();
        }
    }
    m_pool.clear();
    std::lock_guard<std::mutex> lock(m_mutex);
    m_pending = 0;
    m_busy = false;
    m_stop = false;
}

} // namespace hydrocap::codec
