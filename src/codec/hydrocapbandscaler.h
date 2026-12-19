#pragma once

/**
 * @file hydrocapbandscaler.h
 * @brief 把「同尺寸、换像素格式」的 sws 转换切成水平带并行做。
 *
 * 为什么需要它：硬件编码器（h264_qsv 等）要 NV12，而采集层给的是 BGRA。两者尺寸相同、
 * 只有像素格式不同，所以编码器内部每帧都要跑一次 sws_scale。3072x1920 实测单线程
 * 16.3 ms，已经吃掉 60fps 的全部预算（16.67 ms），帧率因此掉到 50 fps 上下。
 *
 * 为什么能切：把画面按水平带切开，每一带**单独建一个 SwsContext**（高度取这一带的
 * 高度），各自转换到自己的临时缓冲，再把中间那段按行搬回目标帧。每带上下各多喂 2 行
 * 源数据（overlap），只把中间部分写回：色度是 2x2 抽取，带的第一行/最后一行需要邻带
 * 的像素才能算出与整幅一致的色度，没有 overlap 就会在接缝处出现 ±20 的色度误差
 * （实测 0.647% 的字节不同，全部落在切点 ±2 行内）。
 *
 * 为什么是"逐字节一致"：同尺寸时缩放因子恒为 1，每带的行映射是恒等映射，子上下文
 * 第 k 行采样的源行与整幅计算完全相同，因此结果与单线程 sws_scale 逐字节相同。
 * 带缩放时缩放因子是分数，子上下文的垂直相位会重启，做不到逐字节一致（实测
 * 3072x1920 -> 1920x1080 时 2/4/8/12 线程分别有 41992/62319/73010/75278 字节不同），
 * 所以本类只接管同尺寸，缩放一律由调用方回退单线程。
 *
 * 线程契约：同一时刻只允许一个线程调用 run()；内部线程池由本对象持有，configure()
 * 后一直存活到析构。
 */

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

struct SwsContext;

namespace hydrocap::codec {

class HydrocapBandScaler {
public:
    HydrocapBandScaler() = default;
    ~HydrocapBandScaler();

    HydrocapBandScaler(const HydrocapBandScaler&) = delete;
    HydrocapBandScaler& operator=(const HydrocapBandScaler&) = delete;

    /**
     * @brief 判断这份几何能不能切（同宽同高、偶数高、带够高）。
     * @param[in] width        画面宽。
     * @param[in] sourceHeight 源高。
     * @param[in] targetHeight 目标高。
     * @return true 表示可以切，且结果与单线程逐字节一致。
     * @note 只接受"同尺寸"：一旦要缩放，子上下文的垂直相位会重启，做不到逐字节一致。
     */
    [[nodiscard]] static bool supports(int width, int sourceHeight, int targetHeight) noexcept;

    /**
     * @brief 按几何与像素格式准备（必要时重建）分带上下文、临时缓冲与线程池。
     * @param[in] width      画面宽。
     * @param[in] height     画面高（源与目标相同）。
     * @param[in] srcFormat  源像素格式（AVPixelFormat 的整数值，头文件里不出现 AV* 类型）。
     * @param[in] dstFormat  目标像素格式。
     * @param[in] threads    期望的带数上限。
     * @return true 表示可用；false 表示这份几何/格式不支持，调用方应回退单线程。
     * @note 参数没变时是复用，不重建任何东西；重建只在分辨率/格式变化时发生（录制期间几乎不发生）。
     */
    bool configure(int width, int height, int srcFormat, int dstFormat, int threads);

    /**
     * @brief 并行转换一帧。
     * @param[in] srcData   源平面指针（与 configure 声明的格式一致）。
     * @param[in] srcStride 源平面行字节。
     * @param[out] dstData  目标平面指针。
     * @param[in] dstStride 目标平面行字节。
     * @return true 表示已完整写入目标；false 表示未配置或失败，调用方应回退单线程。
     * @note 目标平面允许有行填充（linesize > 平面宽），按行拷贝。
     */
    bool run(const std::uint8_t* const* srcData, const int* srcStride,
             std::uint8_t* const* dstData, const int* dstStride);

    /**
     * @brief 当前实际用到的带数（排障用）。
     */
    [[nodiscard]] int bandCount() const noexcept
    {
        return static_cast<int>(m_bands.size());
    }

private:
    /** 一条水平带的几何与资源。 */
    struct Band {
        int dy0{0};       /**< 目标起始行（整幅坐标）。 */
        int dy1{0};       /**< 目标结束行（整幅坐标，不含）。 */
        int sy0{0};       /**< 源起始行（含 overlap）。 */
        int sh{0};        /**< 源带高度（含 overlap）。 */
        int org{0};       /**< 临时缓冲里要跳过多少行才是 dy0。 */
        SwsContext* sws{nullptr};
        std::vector<std::uint8_t> scratch;  /**< 本带的目标缓冲（紧凑排列，按带高布局）。 */
        std::uint8_t* scratchPlane[4]{};    /**< scratch 里各平面的起点。 */
        int scratchStride[4]{};             /**< scratch 里各平面的行字节。 */
    };

    bool buildBands(int width, int height, int srcFormat, int dstFormat, int threads);
    void releaseBands() noexcept;
    bool processBand(std::size_t index) noexcept;
    void workerLoop(std::size_t slot);
    void startPool(std::size_t workers);
    void stopPool() noexcept;

    std::vector<Band> m_bands;
    int m_width{0};
    int m_height{0};
    int m_srcFormat{0};
    int m_dstFormat{0};
    int m_configuredThreads{0};
    int m_planeCount{0};       /**< 目标平面数（决定回搬时循环几次）。 */
    int m_sourcePlaneCount{0}; /**< 源平面数（决定读源时循环几次，BGRA 是 1）。 */
    int m_planeShift[4]{};  /**< 各平面在垂直方向的 2 的幂次下采样（色度 = log2_chroma_h）。 */
    int m_planeBytes[4]{};  /**< 各平面在宽度 width 下的紧凑行字节。 */

    // 一帧的任务上下文：run() 调用线程填好，工作线程按 nextBand 原子取号。
    const std::uint8_t* const* m_jobSrcData{nullptr};
    const int* m_jobSrcStride{nullptr};
    std::uint8_t* const* m_jobDstData{nullptr};
    const int* m_jobDstStride{nullptr};
    std::size_t m_jobBandCount{0};
    std::atomic<std::size_t> m_nextBand{0};
    std::atomic<bool> m_jobOk{true};

    std::vector<std::thread> m_pool;
    std::mutex m_mutex;
    std::condition_variable m_startCv;
    std::condition_variable m_doneCv;
    std::uint64_t m_generation{0};
    std::size_t m_pending{0};
    bool m_busy{false};
    bool m_stop{false};
};

} // namespace hydrocap::codec
