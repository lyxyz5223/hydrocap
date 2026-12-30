#pragma once

/**
 * @file hydrocapmediaengine.h
 * @brief 进程内 FFmpeg 媒体能力：探测、缩略图、预览代理、导出、字幕、识别、配音混音。
 *
 * 这一层不依赖 Qt，也不启动任何外部进程。GUI 的剪辑页、字幕对话框都通过它调用
 * libavformat/libavcodec/libavfilter 等动态库，接口里不出现任何 AV* 类型。
 */

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace hydrocap::media {

/** @brief 探测到的媒体基本信息。 */
struct HydrocapMediaProbe {
    double durationSeconds{0.0};
    int width{0};
    int height{0};
    int fps{30};
    bool hasVideo{false};
    bool hasAudio{false};
};

/** @brief 一帧 BGRA（内存顺序 B,G,R,A，逐行自顶向下）像素。 */
struct HydrocapBgraFrame {
    int width{0};
    int height{0};
    std::vector<std::uint8_t> pixels;
};

/** @brief 导出时间线上的一段音频来源；path 为空表示等长静音。 */
struct HydrocapAudioSlice {
    std::string path;
    double startSeconds{0.0};
    double durationSeconds{0.0};
};

enum class HydrocapExportFormat {
    Mp4,
    Mkv,
    WebM,
};

/** @brief 导出视频画质档位。 */
enum class HydrocapExportQuality {
    High,
    Medium,
    Low,
};

/** @brief 导出视频编码器偏好。 */
enum class HydrocapExportEncoder {
    Auto,
    Hardware,
    Software,
};

/** @brief 导出编码可选参数（画质档位与编码器偏好）。 */
struct HydrocapExportOptions {
    HydrocapExportQuality quality{HydrocapExportQuality::Medium};
    HydrocapExportEncoder encoder{HydrocapExportEncoder::Auto};
};

/** @brief 进程内媒体工具函数集合。全部返回 false 时 error 给出一行可读原因。 */
class HydrocapMediaEngine final {
public:
    HydrocapMediaEngine() = delete;

    static bool probe(const std::string& path, HydrocapMediaProbe& result,
                      std::string* error = nullptr);
    static bool thumbnail(const std::string& path, int width, int height,
                          HydrocapBgraFrame& frame, std::string* error = nullptr);
    static bool makePreviewProxy(const std::string& input, const std::string& output,
                                 const std::function<bool()>& cancelled,
                                 std::string* error = nullptr);
    static bool burnSubtitles(const std::string& input, const std::string& srtPath,
                              const std::string& style, const std::string& output,
                              const std::function<bool()>& cancelled,
                              std::string* error = nullptr);
    static bool transcribe(const std::string& input, const std::string& modelPath,
                           const std::string& language, const std::string& outputSrt,
                           const std::function<bool()>& cancelled,
                           std::string* error = nullptr);
    static bool synthesizeVoiceover(const std::string& input, const std::string& wavPath,
                                    const std::string& output, double originalVolume,
                                    const std::function<bool()>& cancelled,
                                    std::string* error = nullptr);
};

/**
 * @brief 导出编码会话：逐帧写入 BGRA，同时按时间线把音频片段拼成一条音轨。
 *
 * 时间线约定：writeFrame 第 i 帧对应 [i/fps, (i+1)/fps) 秒；音频在第 i 帧写入后补齐到
 * (i+1)/fps 秒。这样视频/音频不依赖外部进程管道，也不会出现管道缓冲被单帧撑爆的问题。
 */
class HydrocapMediaExportSession final {
public:
    HydrocapMediaExportSession();
    ~HydrocapMediaExportSession();
    HydrocapMediaExportSession(const HydrocapMediaExportSession&) = delete;
    HydrocapMediaExportSession& operator=(const HydrocapMediaExportSession&) = delete;

    bool open(const std::string& output, HydrocapExportFormat format, int width, int height,
              int fps, const std::vector<HydrocapAudioSlice>& audioSlices,
              std::string* error = nullptr);
    bool open(const std::string& output, HydrocapExportFormat format, int width, int height,
              int fps, const std::vector<HydrocapAudioSlice>& audioSlices,
              const HydrocapExportOptions& options, std::string* error = nullptr);
    bool writeFrame(const HydrocapBgraFrame& frame, std::string* error = nullptr);
    bool finish(std::string* error = nullptr);
    void abort();

private:
    struct Impl;
    Impl* m_impl{nullptr};
};

/** @brief 按固定输出帧率读取一个视频文件，输出缩放后的 BGRA 帧。 */
class HydrocapMediaDecoder final {
public:
    enum class ReadResult {
        Frame,
        End,
        Error,
    };

    HydrocapMediaDecoder();
    ~HydrocapMediaDecoder();
    HydrocapMediaDecoder(const HydrocapMediaDecoder&) = delete;
    HydrocapMediaDecoder& operator=(const HydrocapMediaDecoder&) = delete;

    bool open(const std::string& path, int width, int height, int fps, double startSeconds,
              std::string* error = nullptr);
    /**
     * @brief 按输出帧率取下一帧。
     *
     * 尚未 open 或已 close 时返回 End（不会崩溃）；素材用尽、最后一帧的显示时段也过去后
     * 同样返回 End，不会无限重复最后一帧。非末帧显示到下一帧的 PTS 为止；末帧优先用
     * 容器记录的轨道时长（取不到时退回文件总时长）作终点，二者都没有才按 1/inputFps 估算。
     *
     * @param[out] error 可选；给了就写入失败原因。解码失败总是返回 Error，与传不传 error 无关。
     */
    ReadResult read(HydrocapBgraFrame& frame, std::string* error = nullptr);
    void close();

private:
    struct Impl;
    Impl* m_impl{nullptr};
};

} // namespace hydrocap::media
