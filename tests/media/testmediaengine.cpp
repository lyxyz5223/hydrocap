// 进程内媒体引擎（src/media/hydrocapmediaengine.*）的测试。
//
// 素材不落库：用 HydrocapMediaExportSession 现场编码一个小 MP4（libopenh264 + AAC），
// 再用 HydrocapMediaDecoder 读回来；音频则直接回读产物里的 AAC 轨。

#include "media/hydrocapmediaengine.h"

#include <gtest/gtest.h>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace media = hydrocap::media;

namespace {

/** @brief 每次用例一个独立临时目录，析构时整棵删掉。 */
class HydrocapTempDir final {
public:
    HydrocapTempDir()
    {
        static int counter = 0;
        ++counter;
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        m_path = fs::temp_directory_path()
               / ("hydrocap_media_" + std::to_string(static_cast<long long>(ticks)) + "_"
                  + std::to_string(counter));
        std::error_code error;
        fs::remove_all(m_path, error);
        fs::create_directories(m_path);
    }

    ~HydrocapTempDir()
    {
        std::error_code error;
        fs::remove_all(m_path, error);
    }

    HydrocapTempDir(const HydrocapTempDir&) = delete;
    HydrocapTempDir& operator=(const HydrocapTempDir&) = delete;

    [[nodiscard]] fs::path file(const char* name) const { return m_path / name; }

private:
    fs::path m_path;
};

/** @brief 一帧纯色 BGRA；相邻帧颜色不同，便于分辨读回来的到底是哪一帧。 */
media::HydrocapBgraFrame coloredFrame(int width, int height, int index)
{
    media::HydrocapBgraFrame frame;
    frame.width = width;
    frame.height = height;
    frame.pixels.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
    const int phase = index % 3;
    const std::uint8_t r = phase == 0 ? 255 : 0;
    const std::uint8_t g = phase == 1 ? 255 : 0;
    const std::uint8_t b = phase == 2 ? 255 : 0;
    for (size_t offset = 0; offset + 3 < frame.pixels.size(); offset += 4) {
        frame.pixels[offset] = b;
        frame.pixels[offset + 1] = g;
        frame.pixels[offset + 2] = r;
        frame.pixels[offset + 3] = 255;
    }
    return frame;
}

/** @brief 用导出会话现场编码一个 MP4；audioSlices 为空就是一条静音轨。 */
bool writeVideo(const std::string& path, int width, int height, int fps, int frames,
                const std::vector<media::HydrocapAudioSlice>& audioSlices = {})
{
    media::HydrocapMediaExportSession session;
    std::string error;
    if (!session.open(path, media::HydrocapExportFormat::Mp4, width, height, fps, audioSlices,
                      &error)) {
        ADD_FAILURE() << "导出会话打开失败: " << error;
        return false;
    }
    for (int i = 0; i < frames; ++i) {
        if (!session.writeFrame(coloredFrame(width, height, i), &error)) {
            ADD_FAILURE() << "第 " << i << " 帧写入失败: " << error;
            session.abort();
            return false;
        }
    }
    if (!session.finish(&error)) {
        ADD_FAILURE() << "导出会话收尾失败: " << error;
        return false;
    }
    return true;
}

/** @brief 写一个 48 kHz / 16 bit / 立体声的正弦 WAV。 */
bool writeToneWav(const fs::path& path, int frames, double frequency, double amplitude)
{
    const int rate = 48000;
    const int channels = 2;
    std::vector<std::int16_t> pcm(static_cast<size_t>(frames) * channels);
    for (int i = 0; i < frames; ++i) {
        const auto value = static_cast<std::int16_t>(
            std::lround(amplitude * 32767.0 * std::sin(2.0 * 3.14159265358979323846
                                                       * frequency * i / rate)));
        pcm[static_cast<size_t>(i) * 2] = value;
        pcm[static_cast<size_t>(i) * 2 + 1] = value;
    }
    const std::uint32_t dataBytes = static_cast<std::uint32_t>(pcm.size() * sizeof(std::int16_t));
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        return false;
    }
    auto put32 = [&out](std::uint32_t value) {
        const char bytes[4] = {static_cast<char>(value & 0xff), static_cast<char>((value >> 8) & 0xff),
                               static_cast<char>((value >> 16) & 0xff),
                               static_cast<char>((value >> 24) & 0xff)};
        out.write(bytes, 4);
    };
    auto put16 = [&out](std::uint16_t value) {
        const char bytes[2] = {static_cast<char>(value & 0xff), static_cast<char>((value >> 8) & 0xff)};
        out.write(bytes, 2);
    };
    out.write("RIFF", 4);
    put32(36 + dataBytes);
    out.write("WAVE", 4);
    out.write("fmt ", 4);
    put32(16);
    put16(1);
    put16(static_cast<std::uint16_t>(channels));
    put32(static_cast<std::uint32_t>(rate));
    put32(static_cast<std::uint32_t>(rate * channels * 2));
    put16(static_cast<std::uint16_t>(channels * 2));
    put16(16);
    out.write("data", 4);
    put32(dataBytes);
    out.write(reinterpret_cast<const char*>(pcm.data()), static_cast<std::streamsize>(dataBytes));
    return out.good();
}

/** @brief 用 FFmpeg 把文件里的第一条音轨完整解码成 48 kHz 立体声 S16（含冲刷）。 */
std::vector<std::int16_t> decodeAudio(const std::string& path)
{
    std::vector<std::int16_t> pcm; // 交织 L,R
    AVFormatContext* format = nullptr;
    if (avformat_open_input(&format, path.c_str(), nullptr, nullptr) < 0 || format == nullptr) {
        return pcm;
    }
    if (avformat_find_stream_info(format, nullptr) < 0) {
        avformat_close_input(&format);
        return pcm;
    }
    const int index = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (index < 0) {
        avformat_close_input(&format);
        return pcm;
    }
    const AVCodec* codec = avcodec_find_decoder(format->streams[index]->codecpar->codec_id);
    AVCodecContext* context = codec != nullptr ? avcodec_alloc_context3(codec) : nullptr;
    if (context == nullptr || avcodec_parameters_to_context(context, format->streams[index]->codecpar) < 0
        || avcodec_open2(context, codec, nullptr) < 0) {
        avcodec_free_context(&context);
        avformat_close_input(&format);
        return pcm;
    }
    AVChannelLayout stereo{};
    av_channel_layout_default(&stereo, 2);
    SwrContext* swr = nullptr;
    if (swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_S16, 48000, &context->ch_layout,
                            context->sample_fmt, context->sample_rate, 0, nullptr) < 0
        || swr_init(swr) < 0) {
        swr_free(&swr);
        av_channel_layout_uninit(&stereo);
        avcodec_free_context(&context);
        avformat_close_input(&format);
        return pcm;
    }
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    const auto drain = [&]() {
        while (avcodec_receive_frame(context, frame) >= 0) {
            const int capacity = static_cast<int>(av_rescale_rnd(
                swr_get_delay(swr, context->sample_rate) + frame->nb_samples, 48000,
                context->sample_rate, AV_ROUND_UP));
            std::vector<std::int16_t> chunk(static_cast<size_t>(std::max(1, capacity)) * 2);
            std::uint8_t* output[1] = {reinterpret_cast<std::uint8_t*>(chunk.data())};
            const int converted = swr_convert(swr, output, capacity,
                                              const_cast<const std::uint8_t**>(frame->extended_data),
                                              frame->nb_samples);
            if (converted > 0) {
                pcm.insert(pcm.end(), chunk.begin(),
                           chunk.begin() + static_cast<std::ptrdiff_t>(converted) * 2);
            }
            av_frame_unref(frame);
        }
    };
    while (packet != nullptr && av_read_frame(format, packet) >= 0) {
        if (packet->stream_index == index && avcodec_send_packet(context, packet) >= 0) {
            drain();
        }
        av_packet_unref(packet);
    }
    if (avcodec_send_packet(context, nullptr) >= 0) {
        drain();
    }
    av_packet_free(&packet);
    av_frame_free(&frame);
    swr_free(&swr);
    av_channel_layout_uninit(&stereo);
    avcodec_free_context(&context);
    avformat_close_input(&format);
    return pcm;
}

/** @brief 解复用层面的视频轨信息，用来断言“封装出来的时长”而不是只看画面。 */
struct VideoTrackInfo {
    double streamDuration{-1.0};
    double averageFps{0.0};
    int packets{0};
    int zeroDurationPackets{0};
    double lastPacketEnd{-1.0};
};

VideoTrackInfo inspectVideoTrack(const std::string& path)
{
    VideoTrackInfo info;
    AVFormatContext* format = nullptr;
    if (avformat_open_input(&format, path.c_str(), nullptr, nullptr) < 0 || format == nullptr) {
        return info;
    }
    if (avformat_find_stream_info(format, nullptr) < 0) {
        avformat_close_input(&format);
        return info;
    }
    const int index = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (index >= 0) {
        const AVStream* stream = format->streams[index];
        const AVRational timeBase = stream->time_base;
        if (stream->duration != AV_NOPTS_VALUE && stream->duration > 0) {
            info.streamDuration = stream->duration * av_q2d(timeBase);
        }
        if (stream->avg_frame_rate.num > 0 && stream->avg_frame_rate.den > 0) {
            info.averageFps = av_q2d(stream->avg_frame_rate);
        }
        AVPacket* packet = av_packet_alloc();
        while (packet != nullptr && av_read_frame(format, packet) >= 0) {
            if (packet->stream_index == index) {
                ++info.packets;
                if (packet->duration <= 0) {
                    ++info.zeroDurationPackets;
                }
                const int64_t pts = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
                if (pts != AV_NOPTS_VALUE) {
                    const double end =
                        (pts + std::max<int64_t>(0, packet->duration)) * av_q2d(timeBase);
                    info.lastPacketEnd = std::max(info.lastPacketEnd, end);
                }
            }
            av_packet_unref(packet);
        }
        av_packet_free(&packet);
    }
    avformat_close_input(&format);
    return info;
}

/**
 * @brief 只拷视频流，按 durationsMs 重写每个包的 pts/dts/duration（改造成 VFR，或让末帧特别长）。
 *
 * 源文件必须是每包一帧的 CFR MP4（writeVideo 的产物）。重封装不重新编码，颜色信息不变。
 */
bool remuxVideoWithDurations(const std::string& source, const std::string& destination,
                             const std::vector<int>& durationsMs)
{
    AVFormatContext* input = nullptr;
    AVFormatContext* output = nullptr;
    AVPacket* packet = nullptr;
    bool ok = false;
    if (avformat_open_input(&input, source.c_str(), nullptr, nullptr) == 0 && input != nullptr
        && avformat_find_stream_info(input, nullptr) >= 0) {
        const int inputIndex =
            av_find_best_stream(input, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (inputIndex >= 0
            && avformat_alloc_output_context2(&output, nullptr, "mp4", destination.c_str()) >= 0
            && output != nullptr) {
            AVStream* outputStream = avformat_new_stream(output, nullptr);
            if (outputStream != nullptr
                && avcodec_parameters_copy(outputStream->codecpar,
                                           input->streams[inputIndex]->codecpar) >= 0) {
                outputStream->codecpar->codec_tag = 0;
                outputStream->time_base = AVRational{1, 1000};
                if (avio_open(&output->pb, destination.c_str(), AVIO_FLAG_WRITE) >= 0
                    && avformat_write_header(output, nullptr) >= 0) {
                    // 写头之后 MP4 封装器会把流时基换成自己的刻度（例如 1/10240），
                    // 包里的 pts/duration 必须按新的 time_base 换算。
                    const AVRational writeBase = outputStream->time_base;
                    packet = av_packet_alloc();
                    ok = packet != nullptr;
                    size_t next = 0;
                    int64_t timestampMs = 0;
                    while (ok && av_read_frame(input, packet) >= 0) {
                        if (packet->stream_index == inputIndex) {
                            if (next >= durationsMs.size()) {
                                ok = false;
                            } else {
                                packet->stream_index = outputStream->index;
                                packet->pts = av_rescale_q(timestampMs, AVRational{1, 1000}, writeBase);
                                packet->dts = packet->pts;
                                packet->duration =
                                    av_rescale_q(durationsMs[next], AVRational{1, 1000}, writeBase);
                                packet->pos = -1;
                                timestampMs += durationsMs[next];
                                ++next;
                                if (av_write_frame(output, packet) < 0) {
                                    ok = false;
                                }
                            }
                        }
                        av_packet_unref(packet);
                    }
                    if (ok && next != durationsMs.size()) {
                        ok = false;
                    }
                    if (ok && av_write_trailer(output) < 0) {
                        ok = false;
                    }
                }
            }
        }
    }
    if (packet != nullptr) {
        av_packet_free(&packet);
    }
    if (output != nullptr) {
        if (output->pb != nullptr) {
            avio_closep(&output->pb);
        }
        avformat_free_context(output);
    }
    if (input != nullptr) {
        avformat_close_input(&input);
    }
    return ok;
}

} // namespace

/**
 * @brief 最后一帧之后必须报告 End，而不是把最后一帧当成新帧无限重复。
 *
 * 修复前：只要出过一帧，haveCurrent 就一直是 true，read() 永远返回 Frame，
 * ReadResult::End 实际不可达，导出超长片段会静默定格在最后一帧。
 */
TEST(HydrocapMediaDecoderTest, StopsWithEndAfterTheLastFrame)
{
    HydrocapTempDir dir;
    const std::string source = dir.file("ten.mp4").string();
    ASSERT_TRUE(writeVideo(source, 64, 48, 10, 10));

    media::HydrocapMediaDecoder decoder;
    std::string error;
    ASSERT_TRUE(decoder.open(source, 64, 48, 10, 0.0, &error)) << error;

    int frames = 0;
    media::HydrocapBgraFrame frame;
    while (frames < 50) {
        const auto result = decoder.read(frame, &error);
        if (result == media::HydrocapMediaDecoder::ReadResult::Error) {
            FAIL() << "解码失败: " << error;
        }
        if (result == media::HydrocapMediaDecoder::ReadResult::End) {
            break;
        }
        ASSERT_EQ(frame.width, 64);
        ASSERT_EQ(frame.height, 48);
        ASSERT_EQ(frame.pixels.size(), static_cast<size_t>(64) * 48 * 4);
        ++frames;
    }
    EXPECT_EQ(frames, 10) << "10 fps × 1 s 的素材应恰好给出 10 帧";

    // End 之后再读仍然是 End（不要求传 error）。
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(decoder.read(frame, nullptr), media::HydrocapMediaDecoder::ReadResult::End);
    }
}

/**
 * @brief 输出帧率是素材两倍时，每帧只在它自己的显示时段内被重复，过后返回 End。
 */
TEST(HydrocapMediaDecoderTest, HoldsAFrameOnlyForItsDisplayInterval)
{
    HydrocapTempDir dir;
    const std::string source = dir.file("ten.mp4").string();
    ASSERT_TRUE(writeVideo(source, 64, 48, 10, 10));

    media::HydrocapMediaDecoder decoder;
    std::string error;
    ASSERT_TRUE(decoder.open(source, 64, 48, 20, 0.0, &error)) << error;

    std::vector<media::HydrocapBgraFrame> frames;
    while (frames.size() < 60) {
        media::HydrocapBgraFrame frame;
        const auto result = decoder.read(frame, &error);
        if (result == media::HydrocapMediaDecoder::ReadResult::Error) {
            FAIL() << "解码失败: " << error;
        }
        if (result == media::HydrocapMediaDecoder::ReadResult::End) {
            break;
        }
        frames.push_back(std::move(frame));
    }
    ASSERT_EQ(frames.size(), 20u) << "10 帧 @10 fps 按 20 fps 读应得 20 帧";

    // 每两个输出帧来自同一张源帧：像素逐字节相同；相邻的源帧（下下张）不同。
    for (size_t i = 0; i + 1 < frames.size(); i += 2) {
        EXPECT_EQ(frames[i].pixels, frames[i + 1].pixels) << "第 " << i << " 对";
    }
    EXPECT_NE(frames[0].pixels, frames[2].pixels);
    EXPECT_NE(frames[2].pixels, frames[4].pixels);
}

/** @brief close() 之后再 open() 仍能完整解码（close 不能把还活着的东西放坏）。 */
TEST(HydrocapMediaDecoderTest, CloseThenReopenDecodesAgain)
{
    HydrocapTempDir dir;
    const std::string source = dir.file("ten.mp4").string();
    ASSERT_TRUE(writeVideo(source, 64, 48, 10, 10));

    media::HydrocapMediaDecoder decoder;
    std::string error;
    ASSERT_TRUE(decoder.open(source, 64, 48, 10, 0.0, &error)) << error;
    media::HydrocapBgraFrame frame;
    ASSERT_EQ(decoder.read(frame, &error), media::HydrocapMediaDecoder::ReadResult::Frame);
    decoder.close();
    EXPECT_EQ(decoder.read(frame, &error), media::HydrocapMediaDecoder::ReadResult::End)
        << "closed 解码器没有可给的帧（实现里是空指针早退，不应崩溃）";

    for (int round = 0; round < 2; ++round) {
        ASSERT_TRUE(decoder.open(source, 64, 48, 10, 0.0, &error)) << error;
        int frames = 0;
        while (decoder.read(frame, &error) == media::HydrocapMediaDecoder::ReadResult::Frame) {
            ++frames;
        }
        EXPECT_EQ(frames, 10) << "第 " << round << " 次重开";
    }
}

/**
 * @brief 带音频切片的导出：1 s 的 48 kHz 正弦 WAV 切 [0, 1 s] 写进 MP4，回读应几乎整段有声。
 *
 * 这一条走的是导出会话的音频路径（AudioSliceReader 解码 WAV → 重采样 → AAC 编码 → 封装）。
 */
TEST(HydrocapMediaExportTest, WritesAudioSliceFromWav)
{
    HydrocapTempDir dir;
    const fs::path wav = dir.file("tone.wav");
    ASSERT_TRUE(writeToneWav(wav, 48000, 440.0, 0.5));
    const std::string video = dir.file("tone.mp4").string();
    ASSERT_TRUE(writeVideo(video, 64, 48, 10, 10,
                           {media::HydrocapAudioSlice{wav.string(), 0.0, 1.0}}));

    const std::vector<std::int16_t> pcm = decodeAudio(video);
    const size_t frames = pcm.size() / 2;
    ASSERT_GE(frames, 47000u) << "1 s 的 48 kHz 音轨应接近 48000 个采样";
    ASSERT_LE(frames, 51200u) << "音频不应比视频长出太多";

    // 末段 0.1 s 的均方根：有正弦就有声，尾段被静音补掉的话这里会是 0。
    const size_t tailFrames = std::min<size_t>(frames, 4800);
    double sum = 0.0;
    for (size_t i = frames - tailFrames; i < frames; ++i) {
        const double value = pcm[i * 2] / 32768.0;
        sum += value * value;
    }
    const double rms = std::sqrt(sum / static_cast<double>(tailFrames));
    EXPECT_GT(rms, 0.05) << "音源末尾不应是静音（音频切片尾段丢了）";
}

/**
 * @brief 导出的视频轨必须把每帧时长写进封装，轨道时长要包含最后一帧的 0.1 s。
 *
 * 修复前 libopenh264 的包没有 duration，MP4 轨道被记成 0.9 s，末帧还会被标 discard。
 */
TEST(HydrocapMediaExportTest, RecordsFullVideoTrackDuration)
{
    HydrocapTempDir dir;
    const std::string video = dir.file("ten.mp4").string();
    ASSERT_TRUE(writeVideo(video, 64, 48, 10, 10));

    const VideoTrackInfo info = inspectVideoTrack(video);
    EXPECT_EQ(info.packets, 10);
    EXPECT_EQ(info.zeroDurationPackets, 0) << "每个视频包都应带正的 duration";
    EXPECT_NEAR(info.streamDuration, 1.0, 0.05)
        << "10 帧 @10 fps 的轨道时长应为 1 s，不能少最后一帧的 0.1 s";
    EXPECT_NEAR(info.lastPacketEnd, 1.0, 0.05) << "最后一个包的结束时刻应为 1 s";
}

/**
 * @brief 可变帧率、末帧特别长时，末帧要按容器记录的时长保持，而不是按平均帧率估算。
 *
 * 造一个 10 帧的视频：前 9 帧各 0.1 s，最后一帧 0.6 s（总长 1.5 s）。
 * 10 帧 / 1.5 s 的平均帧率是 6.67 fps，旧实现用 1/inputFps=0.15 s 作为末帧时长，
 * 输出到 1.1 s 就报 End（约 11 帧）。正确结果应是 0.0~1.4 s 共 15 帧，末 6 帧都是
 * 源第 10 帧，且与源第 9 帧（第 9 个输出）不同。
 */
TEST(HydrocapMediaDecoderTest, HoldsLastFrameForItsContainerDuration)
{
    HydrocapTempDir dir;
    const std::string source = dir.file("cfr.mp4").string();
    const std::string vfr = dir.file("vfr.mp4").string();
    ASSERT_TRUE(writeVideo(source, 64, 48, 10, 10));
    std::vector<int> durations(10, 100);
    durations.back() = 600;
    ASSERT_TRUE(remuxVideoWithDurations(source, vfr, durations));
    const VideoTrackInfo info = inspectVideoTrack(vfr);
    ASSERT_EQ(info.packets, 10);
    ASSERT_NEAR(info.streamDuration, 1.5, 0.05) << "构造的 VFR 轨道时长应为 1.5 s";

    media::HydrocapMediaDecoder decoder;
    std::string error;
    ASSERT_TRUE(decoder.open(vfr, 64, 48, 10, 0.0, &error)) << error;
    std::vector<media::HydrocapBgraFrame> frames;
    while (frames.size() < 60) {
        media::HydrocapBgraFrame frame;
        const auto result = decoder.read(frame, &error);
        if (result == media::HydrocapMediaDecoder::ReadResult::Error) {
            FAIL() << "解码失败: " << error;
        }
        if (result == media::HydrocapMediaDecoder::ReadResult::End) {
            break;
        }
        frames.push_back(std::move(frame));
    }
    ASSERT_EQ(frames.size(), 15u)
        << "按 10 fps 读 1.5 s 的视频应得 15 帧（末帧保持到容器时长结束），平均帧率 " << info.averageFps;
    ASSERT_NE(frames[8].pixels, frames[9].pixels) << "第 9 帧应不同于最后一帧（第 8 个输出）";
    for (size_t i = 9; i < frames.size(); ++i) {
        EXPECT_EQ(frames[i].pixels, frames[9].pixels) << "第 " << i << " 帧应仍是最后一帧";
    }
}

/**
 * @brief 音频分片的素材本身又是压缩音频（带解码延迟的 AAC）时，切片尾段不能变成静音。
 */
TEST(HydrocapMediaExportTest, KeepsAudioTailWhenSliceSourceIsCompressed)
{
    HydrocapTempDir dir;
    const fs::path wav = dir.file("tone.wav");
    ASSERT_TRUE(writeToneWav(wav, 48000, 440.0, 0.5));
    const std::string compressed = dir.file("compressed.mp4").string();
    ASSERT_TRUE(writeVideo(compressed, 64, 48, 10, 10,
                           {media::HydrocapAudioSlice{wav.string(), 0.0, 1.0}}));
    const std::string finalVideo = dir.file("final.mp4").string();
    ASSERT_TRUE(writeVideo(finalVideo, 64, 48, 10, 10,
                           {media::HydrocapAudioSlice{compressed, 0.0, 1.0}}));

    const std::vector<std::int16_t> pcm = decodeAudio(finalVideo);
    const size_t frames = pcm.size() / 2;
    ASSERT_GE(frames, 47000u);
    ASSERT_LE(frames, 51200u);
    const size_t tailFrames = std::min<size_t>(frames, 4800);
    double sum = 0.0;
    for (size_t i = frames - tailFrames; i < frames; ++i) {
        const double value = pcm[i * 2] / 32768.0;
        sum += value * value;
    }
    const double rms = std::sqrt(sum / static_cast<double>(tailFrames));
    EXPECT_GT(rms, 0.05) << "压缩音频素材的切片尾段被静音补掉了";
}
