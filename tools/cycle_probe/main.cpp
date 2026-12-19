// hydrocap_cycle_probe：在**同一个进程里**反复 start/stop 录制，逐轮报帧率。
//
// 为什么要有它：用户报的症状是「反复操作会导致累积下降」——单次录制测不出来，
// 必须让同一个进程连续开停，才能看出第 2 轮、第 5 轮、第 10 轮是否比第 1 轮慢。
// CLI 的 --record 每次都起新进程，物理上无法暴露这个症状。
//
// 用法：hydrocap_cycle_probe <轮数> <每轮秒数> <宽> <高> <fps> <hardware|software>
//
// 每轮都**新建**一个 session（不复用），与用户点一次「开始录制」再点「停止」同构。
// 输出一行 CSV，便于直接喂给脚本看趋势：
//   round,seconds,frames,fps,dropped
//
// 退出码：0 全部成功；1 有任一轮失败；2 命令行用错；3 环境不可用（首轮就起不来）。

#include "capture/hydrocapsteadyclock.h"
#include "capture/hydrocapwindowssourcefactory.h"
#include "codec/hydrocaplibavencoderfactory.h"
#include "mux/hydrocaplibavmuxerfactory.h"
#include "session/hydrocapdefaultsessionfactory.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

int main(int argc, char** argv)
{
    if (argc < 7) {
        std::fprintf(stderr,
                     "usage: hydrocap_cycle_probe <rounds> <seconds> <width> <height> <fps> "
                     "<hardware|software>\n");
        return 2;
    }
    const int rounds = std::atoi(argv[1]);
    const int seconds = std::atoi(argv[2]);
    const std::int32_t width = static_cast<std::int32_t>(std::atoi(argv[3]));
    const std::int32_t height = static_cast<std::int32_t>(std::atoi(argv[4]));
    const int fps = std::atoi(argv[5]);
    const std::string backend = argv[6];
    if (rounds <= 0 || seconds <= 0 || width <= 0 || height <= 0 || fps <= 0) {
        std::fprintf(stderr, "all numeric arguments must be positive\n");
        return 2;
    }

    auto clock = hydrocap::capture::createSteadyClock();
    auto sources = hydrocap::capture::createWin32SourceFactory(*clock);
    hydrocap::codec::HydrocapLibavEncoderFactory encoders;
    hydrocap::mux::HydrocapLibavMuxerFactory muxers;
    hydrocap::session::HydrocapDefaultSessionFactory factory{*sources, encoders, muxers};

    std::printf("round,seconds,frames,fps,dropped\n");

    for (int round = 1; round <= rounds; ++round) {
        hydrocap::config::HydrocapRecordingConfig config;
        config.video.enabled = true;
        config.video.drawCursor = false;
        config.video.format.width = width;
        config.video.format.height = height;
        config.video.format.frameRate = {fps, 1};
        config.video.encoder.zeroLatency = true;
        config.video.encoder.preference = backend == "software"
                                              ? hydrocap::port::HydrocapEncoderPreference::Software
                                              : hydrocap::port::HydrocapEncoderPreference::Hardware;
        config.audio.enabled = false;
        config.output.directory = ".";
        config.output.nameTemplate = "cycle";
        config.output.container = "mp4";
        config.output.fastStart = false;

        auto created = factory.create(config);
        if (!created.ok()) {
            std::fprintf(stderr, "round %d: cannot create the session: %s\n", round,
                         std::string(created.status().message()).c_str());
            return round == 1 ? 3 : 1;
        }
        auto session = std::move(created).value();

        const auto startedAt = std::chrono::steady_clock::now();
        const hydrocap::HydrocapStatus started = session->start();
        if (!started.ok()) {
            std::fprintf(stderr, "round %d: cannot start recording: %s\n", round,
                         std::string(started.message()).c_str());
            return round == 1 ? 3 : 1;
        }

        std::this_thread::sleep_for(std::chrono::seconds(seconds));

        // 统计要在 stop() 之前取：stop 之后会话进入完成态，实时统计不再更新。
        const hydrocap::port::HydrocapSessionStats live = session->stats();

        const auto stopped = session->stop();
        const double elapsed =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - startedAt).count();
        if (!stopped.ok()) {
            std::fprintf(stderr, "round %d: stop failed: %s\n", round,
                         std::string(stopped.status().message()).c_str());
            return 1;
        }

        // frames/fps 取实时统计里的"已写入容器的帧数"与"实际采集帧率"；
        // dropped 是下游阻塞丢弃的帧数——它非零说明瓶颈在下游而不是采集。
        std::printf("%d,%.2f,%llu,%.2f,%llu\n", round, elapsed,
                    static_cast<unsigned long long>(live.frameCount), live.fps,
                    static_cast<unsigned long long>(live.droppedFrames));
    }
    return 0;
}
