// hydrocap_snapshot：用真实屏幕验证采集模块。
//
//   用法 1（抓一帧存图）：hydrocap_snapshot [输出路径]
//   用法 2（连续采集）  ：hydrocap_snapshot [输出路径] [秒数]
//
// 存在的理由：单测用假后端跑，证明的是"逻辑对"；这个工具证明"这台机器上真的能抓、能按帧率出帧"。
// 采集后端从 GDI 换成 DXGI 之后，用它做一次前后对比最快。

#include "capture/hydrocapdesktopvideosource.h"
#include "capture/hydrocapgdiscreengrabber.h"
#include "capture/hydrocapsteadyclock.h"
#include "hydrocap/media/hydrocapframebuffer.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_set>

namespace {

/**
 * @brief 取主显示器的物理矩形（DPI 感知之后调用）。
 * @param[out] rect 输出矩形。
 * @return true 表示取到。
 */
bool primaryMonitorRect(RECT& rect)
{
    struct Context {
        RECT rect{};
        bool found{false};
    } context;

    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR monitor, HDC, LPRECT, LPARAM param) -> BOOL {
            auto* state = reinterpret_cast<Context*>(param);
            MONITORINFO info{};
            info.cbSize = sizeof(info);
            if (GetMonitorInfoW(monitor, &info) == FALSE) {
                return TRUE;
            }
            if ((info.dwFlags & MONITORINFOF_PRIMARY) == 0) {
                return TRUE;
            }
            state->rect = info.rcMonitor;
            state->found = true;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&context));

    rect = context.rect;
    return context.found;
}

/**
 * @brief 把 BGRA 帧写成 32 位 BMP。
 * @param[in] path   输出路径。
 * @param[in] pixels 像素数据，自上而下。
 * @param[in] width  宽。
 * @param[in] height 高。
 * @return true 表示写入成功。
 */
bool writeBmp(const std::string& path, const std::uint8_t* pixels, std::int32_t width,
              std::int32_t height)
{
    const std::uint32_t rowBytes = static_cast<std::uint32_t>(width) * 4U;
    const std::uint32_t imageBytes = rowBytes * static_cast<std::uint32_t>(height);

    BITMAPFILEHEADER fileHeader{};
    fileHeader.bfType = 0x4D42; // 'BM'
    fileHeader.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    fileHeader.bfSize = fileHeader.bfOffBits + imageBytes;

    BITMAPINFOHEADER infoHeader{};
    infoHeader.biSize = sizeof(infoHeader);
    infoHeader.biWidth = width;
    infoHeader.biHeight = height; // 正值 = 自下而上，所以下面要逐行倒着写
    infoHeader.biPlanes = 1;
    infoHeader.biBitCount = 32;
    infoHeader.biCompression = BI_RGB;
    infoHeader.biSizeImage = imageBytes;

    std::ofstream out(path, std::ios::binary);
    if (!out) {
        return false;
    }
    out.write(reinterpret_cast<const char*>(&fileHeader), sizeof(fileHeader));
    out.write(reinterpret_cast<const char*>(&infoHeader), sizeof(infoHeader));
    for (std::int32_t row = height - 1; row >= 0; --row) {
        out.write(reinterpret_cast<const char*>(pixels + static_cast<std::size_t>(row) * rowBytes),
                  static_cast<std::streamsize>(rowBytes));
    }
    return out.good();
}

/**
 * @brief 只数帧、不留数据的下游出口。
 */
class CountingSink final : public hydrocap::port::IHydrocapVideoFrameSink {
public:
    hydrocap::HydrocapStatus onVideoFrame(const hydrocap::media::HydrocapVideoFrame& frame) override
    {
        ++m_count;
        m_lastPts = frame.pts();
        m_lastBytes = frame.buffer() != nullptr ? frame.buffer()->size() : 0;
        return {};
    }

    [[nodiscard]] std::int64_t count() const noexcept { return m_count.load(); }
    [[nodiscard]] hydrocap::media::HydrocapMediaTime lastPts() const noexcept { return m_lastPts.load(); }
    [[nodiscard]] std::size_t lastBytes() const noexcept { return m_lastBytes.load(); }

private:
    std::atomic<std::int64_t> m_count{0};
    std::atomic<hydrocap::media::HydrocapMediaTime> m_lastPts{hydrocap::media::HydrocapMediaTime{0}};
    std::atomic<std::size_t> m_lastBytes{0};
};

/**
 * @brief 抓一帧存成 BMP，并打印像素统计。
 * @param[in] outputPath 输出路径。
 * @param[in] region     采集区域。
 * @return 进程退出码。
 */
int grabSingleFrame(const std::string& outputPath,
                    const hydrocap::capture::HydrocapGrabRegion& region)
{
    auto grabber = hydrocap::capture::createGdiScreenGrabber();
    auto status = grabber->prepare(region);
    if (!status.ok()) {
        std::printf("prepare 失败: %.*s\n", static_cast<int>(status.message().size()),
                    status.message().data());
        return 1;
    }

    hydrocap::capture::HydrocapGrabResult result;
    const auto started = std::chrono::steady_clock::now();
    status = grabber->grab(region, result);
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - started);
    if (!status.ok()) {
        std::printf("grab 失败: %.*s\n", static_cast<int>(status.message().size()),
                    status.message().data());
        return 1;
    }

    const std::uint8_t* pixels = result.buffer->data();
    const std::size_t pixelCount =
        static_cast<std::size_t>(region.width) * static_cast<std::size_t>(region.height);

    // 三个统计量用来判断"抓到的到底是不是桌面"：全黑比例、与左上角的差异、抽样色数
    std::size_t blackPixels = 0;
    std::size_t differentFromFirst = 0;
    std::unordered_set<std::uint32_t> distinctColors;
    std::uint32_t firstPixel = 0;
    std::memcpy(&firstPixel, pixels, sizeof(firstPixel));

    for (std::size_t index = 0; index < pixelCount; ++index) {
        std::uint32_t pixel = 0;
        std::memcpy(&pixel, pixels + index * 4U, sizeof(pixel));
        if ((pixel & 0x00FFFFFFU) == 0) {
            ++blackPixels;
        }
        if (pixel != firstPixel) {
            ++differentFromFirst;
        }
        if (index % 97 == 0) {
            distinctColors.insert(pixel & 0x00FFFFFFU);
        }
    }

    const bool saved = writeBmp(outputPath, pixels, region.width, region.height);

    std::printf("区域        : (%ld,%ld) %ldx%ld\n", static_cast<long>(region.x),
                static_cast<long>(region.y), static_cast<long>(region.width),
                static_cast<long>(region.height));
    std::printf("抓一帧耗时  : %.2f ms（含首帧冷启动）\n",
                static_cast<double>(elapsed.count()) / 1000.0);
    std::printf("全黑像素    : %.2f%%\n",
                100.0 * static_cast<double>(blackPixels) / static_cast<double>(pixelCount));
    std::printf("与左上角不同: %.2f%%\n",
                100.0 * static_cast<double>(differentFromFirst) / static_cast<double>(pixelCount));
    std::printf("抽样色数    : %zu\n", distinctColors.size());
    std::printf("已保存      : %s (%s)\n", outputPath.c_str(), saved ? "成功" : "失败");

    grabber->release();
    return saved ? 0 : 1;
}

/**
 * @brief 连续采集一段时间，验证定帧率与 pts。
 * @param[in] region 采集区域。
 * @param[in] seconds 采集时长（秒）。
 * @param[in] fps     目标帧率。
 * @return 进程退出码。
 */
int captureFor(const hydrocap::capture::HydrocapGrabRegion& region, double seconds, std::int32_t fps)
{
    auto clock = hydrocap::capture::createSteadyClock();

    hydrocap::capture::HydrocapDesktopSourceOptions options;
    options.sourceId = "gdi:primary";
    options.region = region;
    options.frameRate = hydrocap::media::HydrocapRational{fps, 1};

    hydrocap::capture::HydrocapDesktopVideoSource source(
        hydrocap::capture::createGdiScreenGrabber(), *clock, options);

    CountingSink sink;
    const auto started = std::chrono::steady_clock::now();
    const auto status = source.start(sink);
    if (!status.ok()) {
        std::printf("start 失败: %.*s\n", static_cast<int>(status.message().size()),
                    status.message().data());
        return 1;
    }

    const auto deadline =
        started + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                      std::chrono::duration<double>(seconds));
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    source.stop();

    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started);
    const double frames = static_cast<double>(sink.count());
    const double averageFps = frames / elapsed.count();
    const double averageBytesPerFrame = static_cast<double>(sink.lastBytes());

    std::printf("目标帧率    : %d fps\n", fps);
    std::printf("实际时长    : %.2f s\n", elapsed.count());
    std::printf("帧数        : %.0f\n", frames);
    std::printf("平均帧率    : %.2f fps（目标 %d）\n", averageFps, fps);
    std::printf("跳过帧      : %lld\n", static_cast<long long>(source.skippedFrames()));
    std::printf("单帧字节    : %.1f KB（%.1f MB/s）\n", averageBytesPerFrame / 1024.0,
                averageBytesPerFrame * averageFps / (1024.0 * 1024.0));
    std::printf("末帧 pts    : %.3f s\n",
                static_cast<double>(sink.lastPts().count()) / 1'000'000'000.0);
    const auto error = source.lastError();
    if (error.ok()) {
        std::printf("终止原因    : 正常停止（无下游错误）\n");
    } else {
        std::printf("终止原因    : %.*s\n", static_cast<int>(error.message().size()),
                    error.message().data());
    }
    return error.ok() ? 0 : 1;
}

} // namespace

int main(int argc, char** argv)
{
    const std::string outputPath = argc > 1 ? argv[1] : "snapshot.bmp";
    const double seconds = argc > 2 ? std::atof(argv[2]) : 0.0;

    hydrocap::capture::enablePerMonitorDpiAwareness();

    RECT rect{};
    if (!primaryMonitorRect(rect)) {
        std::printf("无法枚举主显示器\n");
        return 1;
    }

    hydrocap::capture::HydrocapGrabRegion region;
    region.x = rect.left;
    region.y = rect.top;
    region.width = rect.right - rect.left;
    region.height = rect.bottom - rect.top;
    region.drawCursor = true;

    // 可选：从主屏左上角裁一块区域，用于对比不同分辨率下的抓屏成本
    if (argc > 4) {
        const int width = std::atoi(argv[3]);
        const int height = std::atoi(argv[4]);
        if (width > 0 && height > 0 && width <= region.width && height <= region.height) {
            region.width = width;
            region.height = height;
        }
    }

    if (seconds > 0.0) {
        return captureFor(region, seconds, 30);
    }
    return grabSingleFrame(outputPath, region);
}
