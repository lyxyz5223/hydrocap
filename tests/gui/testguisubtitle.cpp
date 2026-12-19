#include "gui/hydrocapffmpeg.h"
#include "gui/hydrocapsubtitle.h"
#include "hydrocaptestffmpeg.h"
#include "gui/hydrocapsubtitledialog.h"

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QString>
#include <QTemporaryDir>
#include <QTimer>

#include <functional>

namespace hydrocap::gui {
namespace {

struct RunResult {
    bool done{false};
    bool ok{false};
    QString error;
};

RunResult runAndWait(HydrocapFfmpegRunner& runner, const std::function<void()>& start,
                     int timeoutMs)
{
    RunResult result;
    QEventLoop loop;
    QObject::connect(&runner, &HydrocapFfmpegRunner::finished, &loop,
                     [&](bool success, const QString&, const QString& message) {
                         result.done = true;
                         result.ok = success;
                         result.error = message;
                         loop.quit();
                     });
    QTimer::singleShot(timeoutMs, &loop, &QEventLoop::quit);
    start();
    loop.exec();
    return result;
}

TEST(SubtitleFormatting, RoundTripsMilliseconds)
{
    EXPECT_EQ(formatSrtTimestamp(0), QStringLiteral("00:00:00,000"));
    EXPECT_EQ(formatSrtTimestamp(3723004), QStringLiteral("01:02:03,004"));
    EXPECT_EQ(parseSrtTimestamp(QStringLiteral("01:02:03,004")), 3723004);
    EXPECT_EQ(parseSrtTimestamp(QStringLiteral("00:00:01.5")), 1500);
    EXPECT_EQ(parseSrtTimestamp(QStringLiteral("bad")), -1);
    EXPECT_EQ(formatSrtTimestamp(-50), QStringLiteral("00:00:00,000"));
}

TEST(SubtitleParsing, AcceptsBomAndCrlfWithoutIndices)
{
    const QString text = QString::fromUtf8(
        "\xEF\xBB\xBF"
        "00:00:01,000 --> 00:00:02,500\r\n"
        "第一句\r\n"
        "\r\n"
        "2\r\n"
        "00:00:03,000 --> 00:00:04,000\r\n"
        "第二句\r\n"
        "第三行\r\n");
    QString error;
    const auto cues = parseSrt(text, &error);
    ASSERT_EQ(cues.size(), 2u) << error.toStdString();
    EXPECT_EQ(cues[0].startMs, 1000);
    EXPECT_EQ(cues[0].endMs, 2500);
    EXPECT_EQ(cues[0].text, QStringLiteral("第一句"));
    EXPECT_EQ(cues[1].text, QStringLiteral("第二句\n第三行"));
}

TEST(SubtitleParsing, ReportsGarbageInsteadOfSilentlyReturningNothing)
{
    QString error;
    const auto cues = parseSrt(QStringLiteral("这不是字幕"), &error);
    EXPECT_TRUE(cues.isEmpty());
    EXPECT_FALSE(error.isEmpty());
}

TEST(SubtitleRendering, SkipsEmptyAndReversedCuesAndRenumbers)
{
    const QVector<HydrocapSubtitleCue> cues{
        {0, 1000, QStringLiteral("一")},
        {1000, 900, QStringLiteral("倒着的")},
        {1200, 2000, QStringLiteral("   ")},
        {2000, 3000, QStringLiteral("二")},
    };
    const QString srt = renderSrt(cues);
    EXPECT_TRUE(srt.startsWith(QStringLiteral("1\n00:00:00,000 --> 00:00:01,000\n一\n\n")));
    EXPECT_TRUE(srt.contains(QStringLiteral("2\n00:00:02,000 --> 00:00:03,000\n二")));
    EXPECT_FALSE(srt.contains(QStringLiteral("倒着的")));
}

TEST(SubtitleValidation, RejectsEmptyAndZeroLength)
{
    EXPECT_FALSE(validateSubtitles({}).isEmpty());
    EXPECT_FALSE(validateSubtitles({{0, 1000, QStringLiteral(" ")}}).isEmpty());
    EXPECT_FALSE(validateSubtitles({{1000, 1000, QStringLiteral("x")}}).isEmpty());
    EXPECT_TRUE(validateSubtitles({{0, 1000, QStringLiteral("x")}}).isEmpty());
}

TEST(SubtitleDialog, TableRoundTripsCues)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    HydrocapSubtitleDialog dialog(dir.filePath(QStringLiteral("demo.mp4")));
    dialog.setCues({{0, 1000, QStringLiteral("第一句")},
                    {1500, 3200, QStringLiteral("第二句")}});
    const auto cues = dialog.cues();
    ASSERT_EQ(cues.size(), 2u);
    EXPECT_EQ(cues[0].startMs, 0);
    EXPECT_EQ(cues[1].endMs, 3200);
    EXPECT_EQ(cues[1].text, QStringLiteral("第二句"));
}

TEST(FfmpegRunner, SynthesizesVoiceoverWhenEnabled)
{
    if (qEnvironmentVariableIsEmpty("HYDROCAP_TEST_TTS")) {
        GTEST_SKIP() << "设置 HYDROCAP_TEST_TTS=1 才跑系统语音集成测试";
    }
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg 不在 PATH 上";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString input = dir.filePath(QStringLiteral("voice-input.mp4"));
    const QString output = dir.filePath(QStringLiteral("voice-output.mp4"));
    QProcess make;
    make.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-hide_banner"),
                        QStringLiteral("-loglevel"), QStringLiteral("error"),
                        QStringLiteral("-f"), QStringLiteral("lavfi"),
                        QStringLiteral("-i"), QStringLiteral("color=c=black:s=320x240:d=2"),
                        QStringLiteral("-f"), QStringLiteral("lavfi"),
                        QStringLiteral("-i"), QStringLiteral("anullsrc=r=44100:cl=stereo"),
                        QStringLiteral("-t"), QStringLiteral("2"),
                        QStringLiteral("-c:v"), QStringLiteral("mpeg4"),
                        QStringLiteral("-q:v"), QStringLiteral("5"), QStringLiteral("-c:a"),
                        QStringLiteral("aac"), input});
    ASSERT_TRUE(make.waitForFinished(30000));
    ASSERT_EQ(make.exitCode(), 0) << make.readAllStandardError().toStdString();

    HydrocapFfmpegRunner runner;
    bool done = false;
    bool ok = false;
    QString error;
    QEventLoop loop;
    QObject::connect(&runner, &HydrocapFfmpegRunner::finished, &loop,
                     [&](bool success, const QString&, const QString& message) {
                         done = true;
                         ok = success;
                         error = message;
                         loop.quit();
                     });
    QTimer::singleShot(120000, &loop, &QEventLoop::quit);
    runner.synthesizeVoiceover(input, QStringLiteral("Hello, this is a voiceover test."), output,
                               0.2);
    loop.exec();
    ASSERT_TRUE(done) << "配音超时";
    EXPECT_TRUE(ok) << error.toStdString();
    EXPECT_TRUE(QFileInfo::exists(output));
    EXPECT_GT(QFileInfo(output).size(), 0);
}

TEST(FfmpegRunner, TranscribesSpeechWhenAModelIsProvided)
{
    const QString model = qEnvironmentVariable("HYDROCAP_WHISPER_MODEL");
    if (model.isEmpty() || !QFileInfo::exists(model)) {
        GTEST_SKIP() << "设置 HYDROCAP_WHISPER_MODEL 指向 ggml 模型才跑识别集成测试";
    }
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg 不在 PATH 上";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString silent = dir.filePath(QStringLiteral("silent.mp4"));
    const QString voiced = dir.filePath(QStringLiteral("voiced.mp4"));
    const QString srt = dir.filePath(QStringLiteral("recognized.srt"));
    QProcess make;
    make.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-hide_banner"),
                        QStringLiteral("-loglevel"), QStringLiteral("error"),
                        QStringLiteral("-f"), QStringLiteral("lavfi"),
                        QStringLiteral("-i"), QStringLiteral("color=c=black:s=320x240:d=3"),
                        QStringLiteral("-f"), QStringLiteral("lavfi"),
                        QStringLiteral("-i"), QStringLiteral("anullsrc=r=44100:cl=stereo"),
                        QStringLiteral("-t"), QStringLiteral("3"),
                        QStringLiteral("-c:v"), QStringLiteral("mpeg4"),
                        QStringLiteral("-q:v"), QStringLiteral("5"), QStringLiteral("-c:a"),
                        QStringLiteral("aac"), silent});
    ASSERT_TRUE(make.waitForFinished(30000));
    ASSERT_EQ(make.exitCode(), 0) << make.readAllStandardError().toStdString();

    HydrocapFfmpegRunner runner;
    const RunResult voice = runAndWait(
        runner,
        [&] {
            runner.synthesizeVoiceover(silent, QStringLiteral("Hello world, this is a test."),
                                       voiced, 0.1);
        },
        120000);
    ASSERT_TRUE(voice.done) << "配音超时";
    ASSERT_TRUE(voice.ok) << voice.error.toStdString();

    const RunResult recognized = runAndWait(
        runner, [&] { runner.transcribe(voiced, model, QStringLiteral("en"), srt); }, 300000);
    ASSERT_TRUE(recognized.done) << "识别超时";
    ASSERT_TRUE(recognized.ok) << recognized.error.toStdString();
    EXPECT_TRUE(QFileInfo::exists(srt));
    QString parseError;
    const auto cues = parseSrt(QString::fromUtf8([&] {
                                   QFile file(srt);
                                   file.open(QIODevice::ReadOnly);
                                   return file.readAll();
                               }()),
                               &parseError);
    EXPECT_FALSE(cues.isEmpty()) << parseError.toStdString();
}

TEST(FfmpegRunner, BurnsSubtitlesIntoANewFile)
{
    const QString ffmpeg = ::hydrocap::test::resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        GTEST_SKIP() << "ffmpeg 不在 PATH 上，跳过烧录集成测试";
    }
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString input = dir.filePath(QStringLiteral("输入 视频.mp4"));
    const QString output = dir.filePath(QStringLiteral("输出 视频.mp4"));
    QProcess make;
    make.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-hide_banner"),
                        QStringLiteral("-loglevel"), QStringLiteral("error"),
                        QStringLiteral("-f"), QStringLiteral("lavfi"),
                        QStringLiteral("-i"), QStringLiteral("color=c=navy:s=320x240:d=1"),
                        QStringLiteral("-f"), QStringLiteral("lavfi"),
                        QStringLiteral("-i"), QStringLiteral("anullsrc=r=44100:cl=stereo"),
                        QStringLiteral("-t"), QStringLiteral("1"),
                        QStringLiteral("-c:v"), QStringLiteral("mpeg4"),
                        QStringLiteral("-q:v"), QStringLiteral("5"),
                        QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"),
                        QStringLiteral("-c:a"), QStringLiteral("aac"), input});
    ASSERT_TRUE(make.waitForFinished(30000)) << make.errorString().toStdString();
    ASSERT_EQ(make.exitCode(), 0) << make.readAllStandardError().toStdString();
    ASSERT_TRUE(QFileInfo::exists(input));

    HydrocapFfmpegRunner runner;
    bool done = false;
    bool ok = false;
    QString error;
    QEventLoop loop;
    QObject::connect(&runner, &HydrocapFfmpegRunner::finished, &loop,
                     [&](bool success, const QString&, const QString& message) {
                         done = true;
                         ok = success;
                         error = message;
                         loop.quit();
                     });
    QTimer::singleShot(60000, &loop, &QEventLoop::quit);
    runner.burnSubtitles(input, {{0, 900, QStringLiteral("测试字幕")}}, output);
    loop.exec();
    ASSERT_TRUE(done) << "烧录超时";
    EXPECT_TRUE(ok) << error.toStdString();
    EXPECT_TRUE(error.isEmpty());
    EXPECT_TRUE(QFileInfo::exists(output));
    EXPECT_GT(QFileInfo(output).size(), 0);
}

} // namespace
} // namespace hydrocap::gui
