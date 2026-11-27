// 录制模块 Demo：全屏 / 区域 + 系统声音，写成一个 MP4
//
//   record_demo                       → 全屏录 10 秒
//   record_demo 100 100 1280 720      → 只录这块区域
//
// 开头对齐的关键在 ⑤⑥ 两步：先把音频跑起来，等它真的出数据了，再把那一刻定为时间轴零点。

#include "recorder.h"

#include <QGuiApplication>
#include <QScreen>
#include <QElapsedTimer>
#include <QThread>
#include <QDebug>

#include <atomic>
#include <cstdlib>

namespace {

// 预热上限：回环设备正常 100~300 ms 就出第一包。等不到就是设备没在放声音、
// 或者根本没有回环端点——不能让主流程无限挂在这儿。
constexpr int kWarmupLimitMs = 3000;

} // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);

    // ① 选采集源：全屏 = 空矩形；区域 = 框选出来的矩形
    QRect region;
    if (argc == 5)
        region = QRect(atoi(argv[1]), atoi(argv[2]), atoi(argv[3]), atoi(argv[4]));

    QScreen *screen = QGuiApplication::primaryScreen();
    if (screen == nullptr) {
        qCritical() << "no primary screen";
        return 1;
    }

    // ② 抓一帧定编码尺寸（高 DPI 下物理像素 ≠ 逻辑像素），H.264 要偶数
    QImage probe = grabFrame(screen, region);
    int w = probe.width()  & ~1;
    int h = probe.height() & ~1;
    if (w <= 0 || h <= 0) {
        qCritical() << "the capture region is empty" << probe.size();
        return 1;
    }

    // ③ 建容器 + 挂两条流
    AVFormatContext *fmt = createMp4(QStringLiteral("out.mp4"));
    if (fmt == nullptr) {
        qCritical() << "cannot create out.mp4";
        return 2;
    }

    VideoRecorder video;
    if (!video.attach(fmt, w, h, 30, 23)) {
        qCritical() << "cannot open the H.264 encoder";
        finishMp4(fmt);
        return 2;
    }

    AudioRecorder audio;
    if (!audio.attach(fmt, 48000, 2)) {
        qCritical() << "cannot open the AAC encoder";
        video.close();
        finishMp4(fmt);
        return 2;
    }

    if (!startMp4(fmt)) {          // 流都建完才能写头
        qCritical() << "cannot write the mp4 header";
        audio.stop();
        video.close();
        finishMp4(fmt);
        return 2;
    }

    // ④ 预热：先让音频跑起来。打开回环设备 + 等第一包数据要 100~300ms，
    //    这段时间如果已经在录画面，声音就会比画面晚一大截
    if (!audio.start()) {
        qCritical() << "no loopback audio device (or it refused to start)";
        video.close();
        finishMp4(fmt);
        return 3;
    }

    // ⑤ 等音频真的出数据（不是等固定时长，不同机器快慢不一样），但有上限
    QElapsedTimer warmup;
    warmup.start();
    while (!audio.ready() && warmup.elapsed() < kWarmupLimitMs)
        QThread::msleep(5);

    if (!audio.ready()) {
        qCritical() << "no audio packets within" << kWarmupLimitMs << "ms; is anything playing?";
        audio.stop();
        video.close();
        finishMp4(fmt);
        return 3;
    }

    // ⑥ 现在才定零点：音频早就跑起来了，早于这一刻的采样会在 feed() 里被丢掉，
    //    所以文件里音频的第 0 毫秒 = 开始录的那一刻，开头没有空档
    recT0.store(nowMs(), std::memory_order_relaxed);

    // ⑦ 采集循环
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 10000) {
        video.writeFrame(grabFrame(screen, region));   // pts = 抓帧时刻 - recT0
        if (video.failed() || audio.failed())
            break;                                     // 写盘已经失败，再采也是白采
        QThread::msleep(33);                           // 约 30fps，抖动由 pts 兜住
    }

    // ⑧ 收尾：先停采集，再冲刷编码器，最后写 trailer
    audio.stop();
    video.close();
    finishMp4(fmt);

    // 写盘失败时文件是残缺的，别用 0 蒙过去（以前这两处返回值根本没看）。
    if (video.failed() || audio.failed()) {
        qCritical() << "some packets could not be written; out.mp4 is incomplete";
        return 4;
    }

    qInfo() << "recorded" << w << "x" << h << "-> out.mp4";
    return 0;
}
