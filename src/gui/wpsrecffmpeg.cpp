#include "gui/wpsrecffmpeg.h"

#include "gui/wpsrecsubtitle.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTextStream>

#include <algorithm>

namespace wpsrec::gui {
namespace {

QString quotedError(const QString& stderrText, const QString& fallback)
{
    QString text = stderrText.trimmed();
    if (text.isEmpty()) {
        return fallback;
    }
    // ffmpeg 的 error 日志通常就一两行，取最后几行足够定位问题。
    const QStringList lines = text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    const int first = static_cast<int>(std::max<qsizetype>(0, lines.size() - 4));
    text = lines.mid(first).join(QLatin1Char('\n')).trimmed();
    return text.isEmpty() ? fallback : text;
}

/** @brief 滤镜参数里的 Windows 路径：正斜杠 + 转义冒号，避免被当成选项分隔符。 */
QString escapeFilterPath(QString path)
{
    path = QDir::fromNativeSeparators(path);
    path.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
    path.replace(QLatin1Char(':'), QStringLiteral("\\:"));
    path.replace(QLatin1Char('\''), QStringLiteral("\\'"));
    return path;
}

bool looksLikeMp4(const QString& path)
{
    const QString suffix = QFileInfo(path).suffix().toLower();
    return suffix == QStringLiteral("mp4") || suffix == QStringLiteral("mov");
}

/**
 * @brief 挑一个当前 ffmpeg 真正带得动的 H.264 编码器。
 *
 * 发行版差异很大：官方 gyan 构建带 libx264，这个共享包却只有 libopenh264 与
 * MediaFoundation。写死 libx264 会在后一种机器上直接失败，所以先问一次 `-encoders`。
 */
QStringList burnVideoEncoderArguments(const QString& ffmpeg)
{
    static QString cachedFor;
    static QStringList cached;
    if (!cached.isEmpty() && cachedFor == ffmpeg) {
        return cached;
    }

    QProcess probe;
    probe.start(ffmpeg, {QStringLiteral("-hide_banner"), QStringLiteral("-encoders")});
    probe.waitForFinished(8000);
    const QString encoders = QString::fromLocal8Bit(probe.readAllStandardOutput());
    if (encoders.contains(QStringLiteral("libx264"))) {
        cached = {QStringLiteral("-c:v"), QStringLiteral("libx264"), QStringLiteral("-preset"),
                  QStringLiteral("veryfast"), QStringLiteral("-crf"), QStringLiteral("20")};
    } else if (encoders.contains(QStringLiteral("h264_mf"))) {
        cached = {QStringLiteral("-c:v"), QStringLiteral("h264_mf"), QStringLiteral("-b:v"),
                  QStringLiteral("8M")};
    } else if (encoders.contains(QStringLiteral("libopenh264"))) {
        cached = {QStringLiteral("-c:v"), QStringLiteral("libopenh264"), QStringLiteral("-b:v"),
                  QStringLiteral("8M")};
    } else {
        // 最后兜底：MPEG-4 part 2 几乎所有构建都有，画质差一点但总比导不出来好。
        cached = {QStringLiteral("-c:v"), QStringLiteral("mpeg4"), QStringLiteral("-q:v"),
                  QStringLiteral("3")};
    }
    cachedFor = ffmpeg;
    return cached;
}

} // namespace

WpsRecFfmpegRunner::WpsRecFfmpegRunner(QObject* parent)
    : QObject(parent)
    , m_process(new QProcess(this))
{
    m_process->setProcessChannelMode(QProcess::SeparateChannels);
    connect(m_process, &QProcess::finished, this, &WpsRecFfmpegRunner::onProcessFinished);
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            finishWithError(tr("无法启动 ffmpeg：%1").arg(m_process->errorString()));
        }
    });
}

WpsRecFfmpegRunner::~WpsRecFfmpegRunner()
{
    if (m_process->state() != QProcess::NotRunning) {
        m_process->kill();
        m_process->waitForFinished(2000);
    }
}

QString WpsRecFfmpegRunner::resolveFfmpegExecutable()
{
    const QString fromEnv = qEnvironmentVariable("WPSREC_FFMPEG_EXE");
    if (!fromEnv.isEmpty() && QFileInfo::exists(fromEnv)) {
        return QDir::cleanPath(fromEnv);
    }
    const QString besideExe =
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("ffmpeg.exe"));
    if (QFileInfo::exists(besideExe)) {
        return besideExe;
    }
    return QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
}

bool WpsRecFfmpegRunner::isRunning() const noexcept
{
    return m_process->state() != QProcess::NotRunning;
}

QString WpsRecFfmpegRunner::lastError() const
{
    return m_lastError;
}

void WpsRecFfmpegRunner::burnSubtitles(const QString& inputPath,
                                       const QVector<WpsRecSubtitleCue>& cues,
                                       const QString& outputPath)
{
    if (isRunning()) {
        return;
    }
    if (!QFileInfo::exists(inputPath)) {
        emit finished(false, {}, tr("未找到输入文件：%1").arg(inputPath));
        return;
    }
    const QString problem = validateSubtitles(cues);
    if (!problem.isEmpty()) {
        emit finished(false, {}, problem);
        return;
    }
    const QString ffmpeg = resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        emit finished(false, {}, tr("未找到 ffmpeg.exe。请将其放入程序目录，或设置 WPSREC_FFMPEG_EXE。"));
        return;
    }

    m_lastError.clear();
    m_cancelled = false;
    m_burnInput = inputPath;
    m_expectedOutput = outputPath;
    m_temp = std::make_unique<QTemporaryDir>();
    if (!m_temp->isValid()) {
        finishWithError(tr("无法创建临时目录"));
        return;
    }
    QFile srt(QDir(m_temp->path()).filePath(QStringLiteral("subtitles.srt")));
    if (!srt.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        finishWithError(tr("无法写入临时字幕文件"));
        return;
    }
    srt.write(renderSrt(cues).toUtf8());
    srt.close();

    QStringList args{
        QStringLiteral("-y"),
        QStringLiteral("-hide_banner"),
        QStringLiteral("-nostdin"),
        QStringLiteral("-i"),
        inputPath,
        QStringLiteral("-vf"),
        QStringLiteral("subtitles=subtitles.srt:force_style='FontName=Microsoft YaHei,"
                       "FontSize=20,PrimaryColour=&H00FFFFFF,OutlineColour=&H80000000,"
                       "BorderStyle=1,Outline=2,Shadow=0,MarginV=24'"),
        QStringLiteral("-map"),
        QStringLiteral("0:v:0"),
        QStringLiteral("-map"),
        QStringLiteral("0:a?"),
    };
    args += burnVideoEncoderArguments(ffmpeg);
    args << QStringLiteral("-pix_fmt") << QStringLiteral("yuv420p") << QStringLiteral("-c:a")
         << QStringLiteral("copy");
    if (looksLikeMp4(outputPath)) {
        args << QStringLiteral("-movflags") << QStringLiteral("+faststart");
    }
    args << outputPath;

    m_task = Task::Burn;
    emit started(tr("正在烧录字幕…"));
    startFfmpeg(args, Task::Burn, outputPath, m_temp->path());
}

void WpsRecFfmpegRunner::transcribe(const QString& inputPath, const QString& modelPath,
                                    const QString& language, const QString& outputSrtPath)
{
    if (isRunning()) {
        return;
    }
    if (!QFileInfo::exists(inputPath)) {
        emit finished(false, {}, tr("未找到输入文件：%1").arg(inputPath));
        return;
    }
    if (!QFileInfo::exists(modelPath)) {
        emit finished(false, {}, tr("未找到 whisper 模型文件：%1").arg(modelPath));
        return;
    }
    const QString ffmpeg = resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        emit finished(false, {}, tr("未找到 ffmpeg.exe。请将其放入程序目录，或设置 WPSREC_FFMPEG_EXE。"));
        return;
    }

    m_lastError.clear();
    m_cancelled = false;
    m_expectedOutput = outputSrtPath;
    m_finalOutput = outputSrtPath;
    m_temp = std::make_unique<QTemporaryDir>();
    if (!m_temp->isValid()) {
        finishWithError(tr("无法创建临时目录"));
        return;
    }
    const QString tempSrt = QDir(m_temp->path()).filePath(QStringLiteral("transcript.srt"));

    QString lang = language.trimmed();
    if (lang.isEmpty()) {
        lang = QStringLiteral("auto");
    }
    // 统一走 CPU：ffmpeg 的 whisper 在 Vulkan 后端上会因显存不足直接异常退出，
    // 而普通录屏机器的显卡/驱动差异很大，不能把识别成功押在 GPU 上。
    const QString filter =
        QStringLiteral("whisper=model='%1':language=%2:destination=transcript.srt:format=srt:"
                       "use_gpu=false")
            .arg(escapeFilterPath(modelPath), lang);

    QStringList args{
        QStringLiteral("-y"),
        QStringLiteral("-hide_banner"),
        QStringLiteral("-nostdin"),
        QStringLiteral("-i"),
        inputPath,
        QStringLiteral("-vn"),
        QStringLiteral("-af"),
        filter,
        QStringLiteral("-f"),
        QStringLiteral("null"),
        QStringLiteral("-"),
    };

    // ffmpeg 写的 transcript.srt 在临时目录里；成功后再复制到用户选的位置。
    m_task = Task::Transcribe;
    emit started(tr("正在识别语音，首次加载模型耗时较长…"));
    startFfmpeg(args, Task::Transcribe, tempSrt, m_temp->path());
}

void WpsRecFfmpegRunner::synthesizeVoiceover(const QString& inputPath, const QString& text,
                                             const QString& outputPath, double originalVolume)
{
    if (isRunning()) {
        return;
    }
    if (!QFileInfo::exists(inputPath)) {
        emit finished(false, {}, tr("未找到输入文件：%1").arg(inputPath));
        return;
    }
    if (text.trimmed().isEmpty()) {
        emit finished(false, {}, tr("请先输入配音文本"));
        return;
    }
    m_originalVolume = std::clamp(originalVolume, 0.0, 1.0);
    startSpeech(inputPath, text, outputPath, m_originalVolume);
}

void WpsRecFfmpegRunner::startSpeech(const QString& inputPath, const QString& text,
                                     const QString& outputPath, double originalVolume)
{
    m_lastError.clear();
    m_cancelled = false;
    m_burnInput = inputPath;
    m_expectedOutput = outputPath;
    m_originalVolume = originalVolume;
    m_temp = std::make_unique<QTemporaryDir>();
    if (!m_temp->isValid()) {
        finishWithError(tr("无法创建临时目录"));
        return;
    }

    const QString textPath = QDir(m_temp->path()).filePath(QStringLiteral("voice.txt"));
    QFile textFile(textPath);
    if (!textFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        finishWithError(tr("无法写入临时文本文件"));
        return;
    }
    textFile.write(text.toUtf8());
    textFile.close();

    const QString scriptPath = QDir(m_temp->path()).filePath(QStringLiteral("speak.ps1"));
    QFile script(scriptPath);
    if (!script.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        finishWithError(tr("无法写入临时语音脚本"));
        return;
    }
    const QByteArray ps = QByteArrayLiteral(
        "param([string]$TextPath, [string]$WavPath)\n"
        "Add-Type -AssemblyName System.Speech\n"
        "$text = [System.IO.File]::ReadAllText($TextPath, [System.Text.Encoding]::UTF8)\n"
        "$synth = New-Object System.Speech.Synthesis.SpeechSynthesizer\n"
        "$synth.SetOutputToWaveFile($WavPath)\n"
        "$synth.Speak($text)\n"
        "$synth.Dispose()\n");
    script.write(ps);
    script.close();

    const QString powershell = QStandardPaths::findExecutable(QStringLiteral("powershell.exe"));
    if (powershell.isEmpty()) {
        finishWithError(tr("找不到 Windows PowerShell，无法调用系统语音"));
        return;
    }
    const QString wavPath = QDir(m_temp->path()).filePath(QStringLiteral("voice.wav"));
    m_task = Task::Voiceover;
    emit started(tr("正在合成配音…"));
    m_process->setProgram(powershell);
    m_process->setArguments({QStringLiteral("-NoProfile"), QStringLiteral("-ExecutionPolicy"),
                             QStringLiteral("Bypass"), QStringLiteral("-File"), scriptPath,
                             QStringLiteral("-TextPath"), textPath, QStringLiteral("-WavPath"),
                             wavPath});
    m_process->setWorkingDirectory(m_temp->path());
    m_process->start();
}

void WpsRecFfmpegRunner::runMixStep(const QString& inputPath, const QString& wavPath,
                                    const QString& outputPath, double originalVolume)
{
    const QString ffmpeg = resolveFfmpegExecutable();
    if (ffmpeg.isEmpty()) {
        finishWithError(tr("未找到 ffmpeg.exe。请将其放入程序目录，或设置 WPSREC_FFMPEG_EXE。"));
        return;
    }
    const QString ffprobe = QStandardPaths::findExecutable(
        QStringLiteral("ffprobe"),
        {QFileInfo(ffmpeg).absolutePath()});
    bool hasAudio = true;
    if (!ffprobe.isEmpty()) {
        QProcess probe;
        probe.start(ffprobe, {QStringLiteral("-v"), QStringLiteral("error"),
                              QStringLiteral("-select_streams"), QStringLiteral("a"),
                              QStringLiteral("-show_entries"), QStringLiteral("stream=index"),
                              QStringLiteral("-of"), QStringLiteral("csv=p=0"), inputPath});
        probe.waitForFinished(8000);
        hasAudio = !probe.readAllStandardOutput().trimmed().isEmpty();
    }

    QStringList args{
        QStringLiteral("-y"),
        QStringLiteral("-hide_banner"),
        QStringLiteral("-nostdin"),
        QStringLiteral("-i"),
        inputPath,
        QStringLiteral("-i"),
        wavPath,
        QStringLiteral("-map"),
        QStringLiteral("0:v:0"),
    };
    if (hasAudio) {
        const QString bg = QString::number(originalVolume, 'f', 3);
        args << QStringLiteral("-filter_complex")
             << QStringLiteral("[0:a]volume=%1[bg];[1:a]volume=1.0[voice];"
                               "[bg][voice]amix=inputs=2:duration=first:dropout_transition=0[a]")
                    .arg(bg)
             << QStringLiteral("-map") << QStringLiteral("[a]");
    } else {
        args << QStringLiteral("-map") << QStringLiteral("1:a:0");
    }
    args << QStringLiteral("-c:v") << QStringLiteral("copy") << QStringLiteral("-c:a")
         << QStringLiteral("aac") << QStringLiteral("-b:a") << QStringLiteral("192k")
         << QStringLiteral("-shortest");
    if (looksLikeMp4(outputPath)) {
        args << QStringLiteral("-movflags") << QStringLiteral("+faststart");
    }
    args << outputPath;

    m_task = Task::Voiceover;
    m_expectedOutput = outputPath;
    emit started(tr("正在将配音混入视频…"));
    startFfmpeg(args, Task::Voiceover, outputPath, m_temp->path());
}

void WpsRecFfmpegRunner::startFfmpeg(const QStringList& arguments, Task task,
                                     const QString& expectedOutput, const QString& workDir)
{
    m_task = task;
    m_expectedOutput = expectedOutput;
    m_process->setProgram(resolveFfmpegExecutable());
    m_process->setArguments(arguments);
    m_process->setWorkingDirectory(workDir);
    m_process->start();
}

void WpsRecFfmpegRunner::onProcessFinished(int exitCode, int status)
{
    if (m_task == Task::None) {
        return;
    }

    if (m_cancelled) {
        finishWithError(tr("已取消"));
        return;
    }
    if (status == QProcess::CrashExit) {
        finishWithError(quotedError(QString::fromLocal8Bit(m_process->readAllStandardError()),
                                    tr("ffmpeg 异常退出")));
        return;
    }

    if (m_task == Task::Voiceover && m_temp != nullptr
        && m_process->program().endsWith(QStringLiteral("powershell.exe"), Qt::CaseInsensitive)) {
        const QString wav = QDir(m_temp->path()).filePath(QStringLiteral("voice.wav"));
        if (exitCode != 0 || QFileInfo(wav).size() <= 44) {
            finishWithError(quotedError(QString::fromLocal8Bit(m_process->readAllStandardError()),
                                        tr("系统语音未生成有效的 WAV 文件")));
            return;
        }
        runMixStep(m_burnInput, wav, m_expectedOutput, m_originalVolume);
        return;
    }

    if (exitCode != 0) {
        finishWithError(quotedError(QString::fromLocal8Bit(m_process->readAllStandardError()),
                                    tr("ffmpeg 退出码 %1").arg(exitCode)));
        return;
    }

    if (m_task == Task::Transcribe) {
        const QString finalPath = m_finalOutput;
        const QString tempSrt = m_temp ? QDir(m_temp->path()).filePath(QStringLiteral("transcript.srt"))
                                       : QString();
        if (tempSrt.isEmpty() || !QFileInfo::exists(tempSrt) || QFileInfo(tempSrt).size() == 0) {
            finishWithError(tr("识别已完成，但未生成字幕文件。请检查音轨与模型设置。"));
            return;
        }
        QFile::remove(finalPath);
        if (!QFile::copy(tempSrt, finalPath)) {
            finishWithError(tr("无法写入识别结果：%1").arg(finalPath));
            return;
        }
        finishWithSuccess(finalPath);
        return;
    }

    if (!QFileInfo::exists(m_expectedOutput) || QFileInfo(m_expectedOutput).size() == 0) {
        finishWithError(tr("ffmpeg 未生成输出文件"));
        return;
    }
    finishWithSuccess(m_expectedOutput);
}

void WpsRecFfmpegRunner::finishWithError(const QString& message)
{
    m_task = Task::None;
    m_lastError = message;
    m_temp.reset();
    emit finished(false, {}, message);
}

void WpsRecFfmpegRunner::finishWithSuccess(const QString& outputPath)
{
    m_task = Task::None;
    m_lastError.clear();
    m_temp.reset();
    emit finished(true, outputPath, {});
}

void WpsRecFfmpegRunner::cancel()
{
    if (m_process->state() == QProcess::NotRunning) {
        return;
    }
    m_cancelled = true;
    m_process->kill();
}

} // namespace wpsrec::gui
