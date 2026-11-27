// 录制模块：屏幕采集（Qt）+ 视频编码（libavcodec）+ 音频回环采集（WASAPI）+ 封装（libavformat）
//
// 音画同步的四条规则，代码里一一对应：
//   ① 一个容器 —— 音视频写进同一个 MP4，不是各录各的
//   ② 一个时钟 —— QPC 单调时钟，两路时间戳同源
//   ③ 一个零点 recT0 —— 由 main 在"音频预热完成"那一刻设定
//   ④ 预热 + 丢弃 —— 音频先跑起来，早于 recT0 的数据全部丢掉，开头不留空档
//
// 分工：Qt / WASAPI 负责"采"，FFmpeg 库负责"编 + 封"。

#pragma once

#include <QImage>
#include <QRect>
#include <QString>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>

class QScreen;

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libswresample/swresample.h>   // SwrContext：下面的成员要用到完整类型
#include <libswscale/swscale.h>
}

// 全局统一时基：毫秒。音视频两条流的流时间基都用它
static constexpr AVRational kTimeBase = {1, 1000};

// 全局单调时钟（QPC，毫秒）。WASAPI 回环给的时间戳也换算到这把尺子上
int64_t nowMs();
int64_t qpcToMs(int64_t qpc);          // WASAPI 的 QPC 时间戳 → 同一把尺子

// 录制零点：整个文件的时间轴 0 就是这一刻。由 main 设定，两路共用
//
// 它是**跨线程写、跨线程读**的：main 在预热完成后 set，音频线程在 feed() 里读来算 pts。
// `ready_` 的原子性只建立了"采集线程 → main"这一个方向，反方向没有 happens-before，
// 所以这里必须是原子变量，不能是普通 int64_t（那样音频线程可能永远读到 0，pts 变成巨大值）。
extern std::atomic<int64_t> recT0;

// 写盘锁：音视频两路共用同一个 AVFormatContext。av_interleaved_write_frame() 会按 dts
// 在 context 内部的交错队列里排队，两个线程同时调就是同时改同一份队列；FFmpeg 对
// AVFormatContext 没有任何并发安全承诺（见 avformat.h，里头唯一的 thread-safety 说明
// 是 avformat_network_init，与此无关）。两处 drainEncoder() 的写盘调用都要拿这把锁。
extern std::mutex g_muxMutex;

// 写一包：内部拿 g_muxMutex，所以调用方不要自己再加锁。
// 失败返回 false，并把 AVERROR 的原文打到 stderr，只报第一次（30 fps 下刷屏没法看）。
// 音视频两路都必须检查返回值：磁盘写满、文件被拔掉时，以前的表现是"跑完 10 秒、
// 退出码 0、文件里没内容"。
bool writePacket(AVFormatContext *fmt, AVPacket *pkt);

// ── 容器：三步走，中间夹着两条流的创建 ──────────────────────────
AVFormatContext *createMp4(const QString &path);   // 建容器 + 打开文件；失败返回 nullptr
bool startMp4(AVFormatContext *fmt);               // 流都建好后写文件头；失败返回 false
void finishMp4(AVFormatContext *fmt);              // 冲刷并写 trailer（不调=文件不可播）

// ── 采集：抓一帧 ────────────────────────────────────────────────
QImage grabFrame(QScreen *screen, QRect region);

// ═══════════════════════════════════════════════════════════════
//  视频：QImage → H.264
// ═══════════════════════════════════════════════════════════════
class VideoRecorder
{
public:
    bool attach(AVFormatContext *fmt, int width, int height, int fps, int crf);
    void writeFrame(const QImage &image);
    void close();

    /** @brief 有没有包没写下去。 @return true 表示 out.mp4 必然不完整。 */
    bool failed() const noexcept { return writeFailed_; }

private:
    void drainEncoder();

    AVFormatContext *fmt_ = nullptr;
    AVCodecContext  *enc_ = nullptr;
    AVStream        *st_  = nullptr;
    AVFrame         *yuv_ = nullptr;
    SwsContext      *sws_ = nullptr;
    AVPacket        *pkt_ = nullptr;
    bool             writeFailed_ = false;   // 只在主线程写，不需要原子
};

// ═══════════════════════════════════════════════════════════════
//  音频：WASAPI 回环（系统声音）→ PCM → AAC
// ═══════════════════════════════════════════════════════════════
class AudioRecorder
{
public:
    // 构造与析构都必须写在 audio.cpp：Wasapi 是不完整类型，unique_ptr 的删除器
    // 要在这里展开就会撞上 "can't delete an incomplete type"。
    AudioRecorder();
    ~AudioRecorder();

    bool attach(AVFormatContext *fmt, int sampleRate, int channels);
    bool start();                       // 打开回环设备并起采集线程（预热）；设备打不开返回 false
    bool ready() const { return ready_; }   // 已经收到第一包真实数据
    void stop();                        // 停线程 + 冲刷 AAC

    /** @brief 采集线程里有没有包没写下去。 @return true 表示 out.mp4 必然不完整。 */
    bool failed() const noexcept { return writeFailed_; }

private:
    void loop();
    void feed(const void *pcm, int frames);
    void drainEncoder();

    struct Wasapi;                      // WASAPI 细节藏在 .cpp
    std::unique_ptr<Wasapi> cap_;

    AVFormatContext *fmt_ = nullptr;
    AVCodecContext  *enc_ = nullptr;
    AVStream        *st_  = nullptr;
    AVFrame         *frame_ = nullptr;
    AVPacket        *pkt_ = nullptr;
    AVAudioFifo     *fifo_ = nullptr;
    SwrContext      *swr_ = nullptr;
    std::thread      thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> ready_{false};    // 预热完成标志
    std::atomic<bool> writeFailed_{false}; // 采集线程写，main 收尾后读

    int     sampleRate_ = 48000;
    int64_t firstMs_ = -1;              // 第一包音频的绝对时刻（毫秒，WASAPI 给的 QPC）
    int64_t written_ = 0;               // 已编码的采样数
};
