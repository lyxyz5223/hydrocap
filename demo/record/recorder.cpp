#include "recorder.h"

#include <QByteArray>
#include <QScreen>
#include <QPixmap>

#include <windows.h>          // QueryPerformanceCounter：全系统最稳的单调时钟

extern "C" {
#include <libavutil/error.h>
#include <libavutil/opt.h>
}

#include <cstdio>

// ═══════════════════════════════════════════════════════════════
//  时钟：唯一的一把尺子
//  视频的"抓帧时刻"和音频的"采集时刻"都换算到它上面，才可能对齐
// ═══════════════════════════════════════════════════════════════
static int64_t qpcFreq()
{
    static int64_t f = [] { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return v.QuadPart; }();
    return f;
}

static int64_t qpcBase()
{
    static int64_t b = [] { LARGE_INTEGER v; QueryPerformanceCounter(&v);
                            return v.QuadPart * 1000 / qpcFreq(); }();
    return b;
}

int64_t nowMs()
{
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return v.QuadPart * 1000 / qpcFreq() - qpcBase();
}

// WASAPI 的 pu64QPCPosition 是 QPC 原始值，换个算法而已，和 nowMs() 同源
int64_t qpcToMs(int64_t qpc)
{
    return qpc * 1000 / qpcFreq() - qpcBase();
}

std::atomic<int64_t> recT0{0};   // 时间轴零点，由 main 设定（跨线程，必须原子）

// 两路写盘的共享锁：定义只有这一处，声明在 recorder.h。
std::mutex g_muxMutex;

bool writePacket(AVFormatContext *fmt, AVPacket *pkt)
{
    const std::lock_guard<std::mutex> guard(g_muxMutex);
    const int ret = av_interleaved_write_frame(fmt, pkt);
    if (ret >= 0) {
        return true;
    }

    // 只报第一次：写盘失败通常是持续性的（磁盘满、句柄失效），每条都打就是刷屏。
    static std::atomic<bool> s_reported{false};
    if (!s_reported.exchange(true)) {
        char text[AV_ERROR_MAX_STRING_SIZE]{};
        av_strerror(ret, text, sizeof(text));
        std::fprintf(stderr, "cannot write packet: %s\n", text);
    }
    return false;
}

// ═══════════════════════════════════════════════════════════════
//  容器
// ═══════════════════════════════════════════════════════════════
AVFormatContext *createMp4(const QString &path)
{
    AVFormatContext *fmt = nullptr;
    const QByteArray name = path.toUtf8();
    if (avformat_alloc_output_context2(&fmt, nullptr, nullptr, name.constData()) < 0
        || fmt == nullptr) {
        return nullptr;
    }
    // priv_data 只有带私有选项的封装器才有；没有就别往里写。
    if (fmt->priv_data != nullptr) {
        av_opt_set(fmt->priv_data, "movflags", "+faststart", 0);
    }
    if (avio_open(&fmt->pb, name.constData(), AVIO_FLAG_WRITE) < 0) {
        avformat_free_context(fmt);
        return nullptr;
    }
    return fmt;
}

bool startMp4(AVFormatContext *fmt)
{
    if (fmt == nullptr) {
        return false;
    }
    return avformat_write_header(fmt, nullptr) >= 0;   // 所有流都建完之后才能写
}

void finishMp4(AVFormatContext *fmt)
{
    if (fmt == nullptr) {
        return;
    }
    av_write_trailer(fmt);
    if (fmt->pb != nullptr) {
        avio_closep(&fmt->pb);
    }
    avformat_free_context(fmt);
}

// ═══════════════════════════════════════════════════════════════
//  采集
// ═══════════════════════════════════════════════════════════════
QImage grabFrame(QScreen *screen, QRect region)
{
    if (region.isEmpty())
        region = QRect(QPoint(0, 0), screen->geometry().size());

    QPixmap pm = screen->grabWindow(0, region.x(), region.y(),
                                    region.width(), region.height());
    return pm.toImage().convertToFormat(QImage::Format_RGB32);
}

// ═══════════════════════════════════════════════════════════════
//  视频编码
// ═══════════════════════════════════════════════════════════════
bool VideoRecorder::attach(AVFormatContext *fmt, int width, int height, int fps, int crf)
{
    if (fmt == nullptr) {
        return false;
    }
    fmt_ = fmt;

    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_H264);
    if (codec == nullptr) {
        return false;
    }
    enc_ = avcodec_alloc_context3(codec);
    if (enc_ == nullptr) {
        return false;
    }
    enc_->width  = width;
    enc_->height = height;
    enc_->time_base = kTimeBase;         // 和音频同一个时基（1/1000 秒）
    enc_->framerate = {fps, 1};
    enc_->pix_fmt   = AV_PIX_FMT_YUV420P;
    enc_->gop_size  = fps * 2;
    enc_->max_b_frames = 0;
    if (enc_->priv_data != nullptr) {
        av_opt_set(enc_->priv_data, "preset", "veryfast", 0);
        av_opt_set_int(enc_->priv_data, "crf", crf, 0);
    }
    if (avcodec_open2(enc_, codec, nullptr) < 0) {
        return false;
    }

    st_ = avformat_new_stream(fmt_, nullptr);
    if (st_ == nullptr || avcodec_parameters_from_context(st_->codecpar, enc_) < 0) {
        return false;
    }
    st_->time_base = kTimeBase;

    yuv_ = av_frame_alloc();
    if (yuv_ == nullptr) {
        return false;
    }
    yuv_->format = AV_PIX_FMT_YUV420P;
    yuv_->width  = width;
    yuv_->height = height;
    if (av_frame_get_buffer(yuv_, 0) < 0) {
        return false;
    }

    sws_ = sws_getContext(width, height, AV_PIX_FMT_BGR0,
                          width, height, AV_PIX_FMT_YUV420P,
                          SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (sws_ == nullptr) {
        return false;
    }

    pkt_ = av_packet_alloc();
    return pkt_ != nullptr;
}

void VideoRecorder::writeFrame(const QImage &image)
{
    if (yuv_ == nullptr || sws_ == nullptr || enc_ == nullptr) {
        return;
    }
    if (image.width() != yuv_->width || image.height() < yuv_->height) {
        // 抓帧尺寸与上下文不一致（屏幕分辨率变了、区域出屏）：跳过这一帧，不越界读。
        // 高度允许比上下文多一行——区域高为奇数时 main 会丢掉最后一行凑偶数。
        return;
    }
    av_frame_make_writable(yuv_);

    const uint8_t *src[4] = { image.constBits(), nullptr, nullptr, nullptr };
    int srcStride[4] = { int(image.bytesPerLine()), 0, 0, 0 };
    // 高度必须和 sws 上下文的（偶数化后的）高度一致：传 image.height() 在区域高为奇数时
    // 会比上下文多一行，那一行读的是 yuv_ 之外的内存。
    sws_scale(sws_, src, srcStride, 0, yuv_->height, yuv_->data, yuv_->linesize);

    // 这一帧被真正抓到的时刻，减去零点 = 它在文件里的位置
    yuv_->pts = nowMs() - recT0.load(std::memory_order_relaxed);

    avcodec_send_frame(enc_, yuv_);
    drainEncoder();
}

void VideoRecorder::drainEncoder()
{
    if (enc_ == nullptr || pkt_ == nullptr || st_ == nullptr || fmt_ == nullptr) {
        return;
    }
    while (avcodec_receive_packet(enc_, pkt_) == 0) {
        pkt_->stream_index = st_->index;
        av_packet_rescale_ts(pkt_, enc_->time_base, st_->time_base);
        // 音频线程可能同时在写同一个 fmt_：writePacket 内部拿锁，这里不要自己加。
        if (!writePacket(fmt_, pkt_)) {
            writeFailed_ = true;
        }
        av_packet_unref(pkt_);
    }
}

void VideoRecorder::close()
{
    if (enc_ != nullptr) {
        avcodec_send_frame(enc_, nullptr);
        drainEncoder();
    }

    av_packet_free(&pkt_);
    av_frame_free(&yuv_);
    sws_freeContext(sws_);  sws_ = nullptr;
    avcodec_free_context(&enc_);
}
