// hydrocap_record_probe：最小录制程序，只为验证 AC-22（强杀后 `.part` 仍可播）。
//
//   用法：hydrocap_record_probe <输出目录> <秒数>
//
// 它刻意什么都不做：不解析额外参数、不打进度、不装 Ctrl+C 处理。测试会启动它、
// 等一小会儿直接 TerminateProcess，然后检查它留下的 `.part`。
// 在这里加"优雅退出"的代码是**反效果**——真被强杀的进程没有机会走析构，
// 那正是这条验收要模拟的事；工具里多一条正常收尾路径，测试反而验不到想验的东西。
//
// 参数给 30 秒是常态：测试在 1 秒多就把它杀了。秒数只是"没人来杀时别永远挂着"的兜底。
//
// 退出码是**给测试读的契约**，别随手改：
//   0  没人来杀，正常录完并收尾成功；
//   1  录制已经跑起来之后失败（stop 失败）——测试必须当缺陷报红；
//   2  命令行用错——测试自己写错了参数；
//   3  环境不可用：会话创建不出来或 start() 失败（没有桌面会话、抓屏/编码器起不来）。
//      只有这一个码允许测试跳过：把它和"真失败"混成一个码，回归就会被伪装成 SKIP。

#include "capture/hydrocapsteadyclock.h"
#include "capture/hydrocapwindowssourcefactory.h"
#include "codec/hydrocaplibavencoderfactory.h"
#include "mux/hydrocaplibavmuxerfactory.h"
#include "session/hydrocapdefaultsessionfactory.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

int main(int argc, char** argv)
{
    if (argc < 3) {
        std::fprintf(stderr, "usage: hydrocap_record_probe <output-directory> <seconds>\n");
        return 2;
    }

    const std::string directory = argv[1];
    const int seconds = std::atoi(argv[2]);
    if (seconds <= 0) {
        std::fprintf(stderr, "seconds must be positive\n");
        return 2;
    }

    auto clock = hydrocap::capture::createSteadyClock();
    auto sources = hydrocap::capture::createWin32SourceFactory(*clock);
    hydrocap::codec::HydrocapLibavEncoderFactory encoders;
    hydrocap::mux::HydrocapLibavMuxerFactory muxers;
    hydrocap::session::HydrocapDefaultSessionFactory factory{*sources, encoders, muxers};

    hydrocap::config::HydrocapRecordingConfig config;
    config.video.enabled = true;
    config.video.drawCursor = false;
    // 30 fps 是"看得见的写入速度"：太慢的话 1 秒时 `.part` 里可能一个包都没有，
    // 那就分不清"收尾没跑"和"根本没录到东西"。
    config.video.format.frameRate = {30, 1};
    config.video.encoder.zeroLatency = true;
    // 不带音频：音频要有可用设备，测试机上不一定有；这条验收只关心视频包有没有落盘。
    config.audio.enabled = false;
    config.output.directory = directory;
    config.output.nameTemplate = "probe";
    config.output.container = "mp4";
    config.output.fastStart = true;

    auto created = factory.create(config);
    if (!created.ok()) {
        std::fprintf(stderr, "cannot create the session: %s\n",
                     std::string(created.status().message()).c_str());
        return 3;
    }
    auto session = std::move(created).value();

    const hydrocap::HydrocapStatus started = session->start();
    if (!started.ok()) {
        std::fprintf(stderr, "cannot start recording: %s\n",
                     std::string(started.message()).c_str());
        return 3;
    }
    // 让测试有稳定的窗口来杀：start 返回时首帧已经处理过，但写盘需要一点时间才成形。
    std::this_thread::sleep_for(std::chrono::seconds(seconds));

    // 没人来杀就正常收尾，退出码告诉调用方这次有没有成功。
    const auto stopped = session->stop();
    return stopped.ok() ? 0 : 1;
}
