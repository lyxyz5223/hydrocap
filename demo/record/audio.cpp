#include "recorder.h"

#include <chrono>
#include <vector>

// WASAPI（Windows 音频会话 API）。系统声音 = 录"扬声器正在播放的内容"，
// 靠 AUDCLNT_STREAMFLAGS_LOOPBACK 把渲染端点当采集端点用，不需要虚拟声卡。
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

// ═══════════════════════════════════════════════════════════════
//  WASAPI 回环设备
// ═══════════════════════════════════════════════════════════════
struct AudioRecorder::Wasapi
{
    IAudioClient        *client  = nullptr;
    IAudioCaptureClient *capture = nullptr;
    WAVEFORMATEX        *mix     = nullptr;
    AVSampleFormat       fmt     = AV_SAMPLE_FMT_FLT;
    int                  rate    = 48000;
    int                  channels = 2;
    bool                 comReady = false;   // CoInitializeEx 成功才配对 CoUninitialize

    ~Wasapi()
    {
        if (client != nullptr) {
            client->Stop();
        }
        if (capture != nullptr) {
            capture->Release();
        }
        if (client != nullptr) {
            client->Release();
        }
        if (mix != nullptr) {
            CoTaskMemFree(mix);
        }
        if (comReady) {
            CoUninitialize();
        }
    }

    bool open()
    {
        // COM 初始化失败必须当场返回：后面每个 CoCreateInstance 都依赖它。
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        // RPC_E_CHANGED_MODE：本线程已经以别的套间模式初始化过，此时不该再配对卸载。
        if (com == S_OK || com == S_FALSE) {
            comReady = true;
        } else if (com != RPC_E_CHANGED_MODE) {
            return false;
        }

        IMMDeviceEnumerator *en = nullptr;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      IID_PPV_ARGS(&en));
        if (FAILED(hr) || en == nullptr) {
            return false;
        }

        IMMDevice *dev = nullptr;
        hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);   // 默认播放设备
        if (SUCCEEDED(hr) && dev != nullptr) {
            hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void **>(&client));
        }
        if (dev != nullptr) {
            dev->Release();
        }
        en->Release();
        if (FAILED(hr) || client == nullptr) {
            return false;
        }

        hr = client->GetMixFormat(&mix);
        if (FAILED(hr) || mix == nullptr) {
            return false;
        }

        // LOOPBACK：把"正在播放的声音"变成"可采集的输入"
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                10000000, 0, mix, nullptr);
        if (FAILED(hr)) {
            return false;
        }

        hr = client->GetService(IID_PPV_ARGS(&capture));
        if (FAILED(hr) || capture == nullptr) {
            return false;
        }

        rate     = int(mix->nSamplesPerSec);
        channels = int(mix->nChannels);
        fmt      = (mix->wBitsPerSample == 16) ? AV_SAMPLE_FMT_S16 : AV_SAMPLE_FMT_FLT;

        hr = client->Start();
        return SUCCEEDED(hr);
    }
};

// ═══════════════════════════════════════════════════════════════
//  AAC 编码器 + 音频流
// ═══════════════════════════════════════════════════════════════
bool AudioRecorder::attach(AVFormatContext *fmt, int sampleRate, int channels)
{
    fmt_ = fmt;
    sampleRate_ = sampleRate;

    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (codec == nullptr) {
        return false;
    }
    enc_ = avcodec_alloc_context3(codec);
    if (enc_ == nullptr) {
        return false;
    }
    enc_->sample_rate = sampleRate;
    enc_->sample_fmt  = AV_SAMPLE_FMT_FLTP;      // AAC 只吃 planar float
    enc_->bit_rate    = 128000;
    av_channel_layout_default(&enc_->ch_layout, channels);

    // 音频编码器的时间基必须是 1/采样率：一帧正好 1024 个采样
    enc_->time_base = {1, sampleRate};
    if (avcodec_open2(enc_, codec, nullptr) < 0) {
        return false;
    }

    st_ = avformat_new_stream(fmt_, nullptr);
    if (st_ == nullptr || avcodec_parameters_from_context(st_->codecpar, enc_) < 0) {
        return false;
    }
    st_->time_base = kTimeBase;                  // 写进容器时统一成毫秒

    frame_ = av_frame_alloc();
    if (frame_ == nullptr) {
        return false;
    }
    frame_->format      = AV_SAMPLE_FMT_FLTP;
    frame_->sample_rate = sampleRate;
    av_channel_layout_default(&frame_->ch_layout, channels);
    frame_->nb_samples  = enc_->frame_size;      // 必须在 get_buffer 之前定下
    if (av_frame_get_buffer(frame_, 0) < 0) {
        return false;
    }

    fifo_ = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, channels, enc_->frame_size * 4);
    pkt_  = av_packet_alloc();
    return fifo_ != nullptr && pkt_ != nullptr;
}

bool AudioRecorder::start()
{
    cap_ = std::make_unique<Wasapi>();
    // 设备打不开就没有采集源：以前这里忽略返回值，后面解引用空 capture 直接崩。
    if (!cap_->open()) {
        cap_.reset();
        return false;
    }

    AVChannelLayout inCh, outCh;
    av_channel_layout_default(&inCh, cap_->channels);
    av_channel_layout_copy(&outCh, &enc_->ch_layout);
    if (swr_alloc_set_opts2(&swr_, &outCh, AV_SAMPLE_FMT_FLTP, sampleRate_,
                            &inCh, cap_->fmt, cap_->rate, 0, nullptr) < 0
        || swr_ == nullptr || swr_init(swr_) < 0) {
        return false;
    }

    running_ = true;
    thread_  = std::thread(&AudioRecorder::loop, this);
    return true;
}

// ═══════════════════════════════════════════════════════════════
//  采集线程：预热阶段就开始收数据，早于零点的部分在 feed 里丢掉
// ═══════════════════════════════════════════════════════════════
void AudioRecorder::loop()
{
    // open() 已经保证这两个非空；再判一次是因为这个循环里每个解引用都致命。
    while (running_ && cap_ != nullptr && cap_->capture != nullptr) {
        UINT32 size = 0;
        cap_->capture->GetNextPacketSize(&size);

        while (size > 0) {
            BYTE  *data = nullptr;
            UINT32 frames = 0;
            DWORD  flags = 0;
            UINT64 qpc = 0;

            // ★ 第六个参数给出"这包数据被采到的 QPC 时刻"，它就是音频的出生时间
            if (FAILED(cap_->capture->GetBuffer(&data, &frames, &flags, nullptr, &qpc))) {
                break;
            }

            if (firstMs_ < 0) {                    // 第一包：记住它在时间轴上的位置
                firstMs_ = qpcToMs(int64_t(qpc));
                ready_ = true;                     // 告诉 main：可以开始计时了
            }

            // 静音时 data 是空指针，必须补零，否则音频断档
            feed((flags & AUDCLNT_BUFFERFLAGS_SILENT) ? nullptr : data, int(frames));

            cap_->capture->ReleaseBuffer(frames);
            cap_->capture->GetNextPacketSize(&size);
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (cap_ != nullptr && cap_->client != nullptr) {
        cap_->client->Stop();
    }
}

void AudioRecorder::feed(const void *pcm, int frames)
{
    std::vector<char> zeros;
    if (!pcm) {
        int bytes = (cap_->fmt == AV_SAMPLE_FMT_S16) ? 2 : 4;
        zeros.assign(size_t(frames) * cap_->channels * bytes, 0);
        pcm = zeros.data();
    }

    // ① 格式统一（44.1k/16bit 也能变成 48k/FLTP）
    //
    // 缓冲要按**输出**声道数分配：swr 写出的是编码器的布局（main 固定 2 声道），
    // 输入可能是 1 声道。按输入声道分配时 conv[1] 会写到数组外。
    // 容量也要按重采样上限给：44.1k→48k 时输出采样数比输入多，按 frames 分配会截断。
    const int outChannels = enc_->ch_layout.nb_channels;
    const int maxOut = swr_get_out_samples(swr_, frames);
    if (maxOut <= 0) {
        return;
    }
    uint8_t **conv = nullptr;
    if (av_samples_alloc_array_and_samples(&conv, nullptr, outChannels, maxOut,
                                           AV_SAMPLE_FMT_FLTP, 0) < 0
        || conv == nullptr) {
        return;
    }
    const uint8_t *in[1] = { static_cast<const uint8_t *>(pcm) };
    const int got = swr_convert(swr_, conv, maxOut, in, frames);

    // ② 塞进缓冲池（声卡一次给四五百个采样，AAC 一次要 1024 个）
    if (got > 0) {
        av_audio_fifo_write(fifo_, (void **)conv, got);
    }
    av_freep(&conv[0]);
    av_freep(&conv);

    // ③ 攒够一帧就编码
    while (av_audio_fifo_size(fifo_) >= enc_->frame_size) {
        av_frame_make_writable(frame_);
        av_audio_fifo_read(fifo_, (void **)frame_->data, enc_->frame_size);
        frame_->nb_samples = enc_->frame_size;

        // ★ 时间戳 = 第一包的时刻（相对零点）+ 已编码采样数
        // recT0 由 main 在另一个线程写入，必须走原子读，普通 int64_t 没有 happens-before。
        const int64_t zero = recT0.load(std::memory_order_relaxed);
        const int64_t pts = (firstMs_ - zero) * sampleRate_ / 1000 + written_;
        written_ += enc_->frame_size;

        if (pts < 0)
            continue;                    // 预热阶段的声音：丢掉，不让它出现在文件里

        frame_->pts = pts;
        avcodec_send_frame(enc_, frame_);
        drainEncoder();
    }
}

void AudioRecorder::drainEncoder()
{
    if (enc_ == nullptr || pkt_ == nullptr || st_ == nullptr || fmt_ == nullptr) {
        return;
    }
    while (avcodec_receive_packet(enc_, pkt_) == 0) {
        pkt_->stream_index = st_->index;
        av_packet_rescale_ts(pkt_, enc_->time_base, st_->time_base);   // 采样数 → 毫秒
        // 主线程可能同时在写同一个 fmt_：writePacket 内部拿锁，这里不要自己加。
        if (!writePacket(fmt_, pkt_)) {
            writeFailed_ = true;
        }
        av_packet_unref(pkt_);
    }
}

void AudioRecorder::stop()
{
    running_ = false;
    if (thread_.joinable())
        thread_.join();

    if (enc_ != nullptr) {
        avcodec_send_frame(enc_, nullptr);
        drainEncoder();
    }

    cap_.reset();                    // Wasapi 析构里 Stop + Release + CoUninitialize
    av_packet_free(&pkt_);
    av_frame_free(&frame_);
    av_audio_fifo_free(fifo_);
    swr_free(&swr_);
    avcodec_free_context(&enc_);
}

AudioRecorder::AudioRecorder() = default;

AudioRecorder::~AudioRecorder()
{
    if (running_)
        stop();
}
