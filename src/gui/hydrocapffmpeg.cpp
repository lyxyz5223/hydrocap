/**
 * @file hydrocapffmpeg.cpp
 * @brief 进阶功能的进程内实现：字幕烧录/语音识别/配音混音都调用 HydrocapMediaEngine（libavfilter），
 *        不启动 ffmpeg.exe。配音文本的语音合成仍使用 Windows 自带的 PowerShell 系统语音。
 */

#include "gui/hydrocapffmpeg.h"

#include "gui/hydrocapsubtitle.h"
#include "media/hydrocapmediaengine.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtConcurrent>

#include <atomic>
#include <memory>
#include <string>
#include <utility>

namespace hydrocap::gui {

namespace {

QString engineErrorText(const std::string& error, const QString& fallback)
{
    if (error.empty()) {
        return fallback;
    }
    return QString::fromUtf8(error.c_str());
}

const char* const kSubtitleForceStyle =
    "FontName=Microsoft YaHei,FontSize=20,PrimaryColour=&H00FFFFFF,"
    "OutlineColour=&H80000000,BorderStyle=1,Outline=2,Shadow=0,MarginV=24";

QString kSpeechScript = QStringLiteral(
    "param([string]$TextPath, [string]$WavPath)\n"
    "$ErrorActionPreference = 'Stop'\n"
    "Add-Type -AssemblyName System.Speech\n"
    "$text = [System.IO.File]::ReadAllText($TextPath, [System.Text.Encoding]::UTF8)\n"
    "$synth = New-Object System.Speech.Synthesis.SpeechSynthesizer\n"
    "$synth.SetOutputToWaveFile($WavPath)\n"
    "$synth.Speak($text)\n"
    "$synth.Dispose()\n");

} // namespace

HydrocapFfmpegRunner::HydrocapFfmpegRunner(QObject* parent) : QObject(parent)
{
    m_watcher = new QFutureWatcher<TaskResult>(this);
    QObject::connect(m_watcher, &QFutureWatcher<TaskResult>::finished, this, [this] {
        m_running = false;
        m_temp.reset();
        const TaskResult result = m_watcher->result();
        if (!result.ok) {
            m_lastError = result.error;
        }
        emit finished(result.ok, result.output, result.error);
    });
}

HydrocapFfmpegRunner::~HydrocapFfmpegRunner()
{
    if (m_cancel) {
        m_cancel->store(true);
    }
    if (m_watcher != nullptr) {
        QObject::disconnect(m_watcher, nullptr, this, nullptr);
        if (m_watcher->isRunning()) {
            m_watcher->waitForFinished();
        }
    }
}

bool HydrocapFfmpegRunner::isRunning() const noexcept
{
    return m_running;
}

QString HydrocapFfmpegRunner::lastError() const
{
    return m_lastError;
}

void HydrocapFfmpegRunner::finishWithError(const QString& message)
{
    m_lastError = message;
    emit finished(false, QString(), message);
}

void HydrocapFfmpegRunner::startWorker(
    const QString& description,
    std::function<TaskResult(const std::shared_ptr<std::atomic_bool>&)> work)
{
    if (m_running) {
        finishWithError(QStringLiteral("已有任务正在进行，请稍候。"));
        return;
    }
    m_running = true;
    m_lastError.clear();
    m_cancel = std::make_shared<std::atomic_bool>(false);
    emit started(description);
    const std::shared_ptr<std::atomic_bool> cancel = m_cancel;
    m_watcher->setFuture(QtConcurrent::run(
        [cancel, work = std::move(work)] { return work(cancel); }));
}

void HydrocapFfmpegRunner::burnSubtitles(const QString& inputPath,
                                       const QVector<HydrocapSubtitleCue>& cues,
                                       const QString& outputPath)
{
    if (m_running) {
        finishWithError(QStringLiteral("已有任务正在进行，请稍候。"));
        return;
    }
    if (inputPath.isEmpty() || !QFileInfo::exists(inputPath)) {
        finishWithError(QStringLiteral("找不到要处理的视频文件。"));
        return;
    }
    const QString validation = validateSubtitles(cues);
    if (!validation.isEmpty()) {
        finishWithError(validation);
        return;
    }
    m_temp = std::make_unique<QTemporaryDir>();
    if (!m_temp->isValid()) {
        finishWithError(QStringLiteral("无法创建临时目录。"));
        return;
    }
    const QString srtPath = m_temp->filePath(QStringLiteral("subtitles.srt"));
    QFile srtFile(srtPath);
    if (!srtFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        finishWithError(QStringLiteral("无法写入字幕临时文件。"));
        return;
    }
    srtFile.write(renderSrt(cues).toUtf8());
    srtFile.close();

    const QString output = outputPath;
    startWorker(QStringLiteral("正在烧录字幕…"),
                [inputPath, srtPath, output](const std::shared_ptr<std::atomic_bool>& cancel) {
                    TaskResult result;
                    std::string error;
                    const bool ok = media::HydrocapMediaEngine::burnSubtitles(
                        inputPath.toStdString(), srtPath.toStdString(), kSubtitleForceStyle,
                        output.toStdString(),
                        [cancel] { return cancel->load(std::memory_order_relaxed); }, &error);
                    if (!ok) {
                        result.error =
                            QStringLiteral("字幕烧录失败：") +
                            engineErrorText(error, QStringLiteral("未知错误。"));
                        return result;
                    }
                    if (!QFileInfo::exists(output) || QFileInfo(output).size() <= 0) {
                        result.error = QStringLiteral("字幕烧录失败：没有生成输出文件。");
                        return result;
                    }
                    result.ok = true;
                    result.output = output;
                    return result;
                });
}

void HydrocapFfmpegRunner::transcribe(const QString& inputPath, const QString& modelPath,
                                    const QString& language, const QString& outputSrtPath)
{
    if (m_running) {
        finishWithError(QStringLiteral("已有任务正在进行，请稍候。"));
        return;
    }
    if (inputPath.isEmpty() || !QFileInfo::exists(inputPath)) {
        finishWithError(QStringLiteral("找不到要识别的音视频文件。"));
        return;
    }
    if (modelPath.isEmpty() || !QFileInfo::exists(modelPath)) {
        finishWithError(QStringLiteral("找不到 Whisper 模型文件，请先在设置里下载模型。"));
        return;
    }
    if (outputSrtPath.isEmpty()) {
        finishWithError(QStringLiteral("没有指定字幕输出路径。"));
        return;
    }
    const QString model = modelPath;
    const QString lang = language.trimmed().isEmpty() ? QStringLiteral("auto") : language.trimmed();
    const QString output = outputSrtPath;
    startWorker(QStringLiteral("正在识别语音，首次加载模型耗时较长…"),
                [inputPath, model, lang, output](const std::shared_ptr<std::atomic_bool>& cancel) {
                    TaskResult result;
                    std::string error;
                    const bool ok = media::HydrocapMediaEngine::transcribe(
                        inputPath.toStdString(), model.toStdString(), lang.toStdString(),
                        output.toStdString(),
                        [cancel] { return cancel->load(std::memory_order_relaxed); }, &error);
                    if (!ok) {
                        result.error =
                            QStringLiteral("语音识别失败：") +
                            engineErrorText(error, QStringLiteral("未知错误。"));
                        return result;
                    }
                    if (!QFileInfo::exists(output) || QFileInfo(output).size() <= 0) {
                        result.error = QStringLiteral(
                            "识别已完成，但未生成字幕文件。请检查音轨与模型设置。");
                        return result;
                    }
                    result.ok = true;
                    result.output = output;
                    return result;
                });
}

void HydrocapFfmpegRunner::synthesizeVoiceover(const QString& inputPath, const QString& text,
                                             const QString& outputPath, double originalVolume)
{
    if (m_running) {
        finishWithError(QStringLiteral("已有任务正在进行，请稍候。"));
        return;
    }
    if (inputPath.isEmpty() || !QFileInfo::exists(inputPath)) {
        finishWithError(QStringLiteral("找不到要配音的视频文件。"));
        return;
    }
    if (text.trimmed().isEmpty()) {
        finishWithError(QStringLiteral("配音文本为空。"));
        return;
    }
    if (outputPath.isEmpty()) {
        finishWithError(QStringLiteral("没有指定输出路径。"));
        return;
    }
    m_temp = std::make_unique<QTemporaryDir>();
    if (!m_temp->isValid()) {
        finishWithError(QStringLiteral("无法创建临时目录。"));
        return;
    }
    const QString textPath = m_temp->filePath(QStringLiteral("voice.txt"));
    const QString scriptPath = m_temp->filePath(QStringLiteral("speak.ps1"));
    const QString wavPath = m_temp->filePath(QStringLiteral("voice.wav"));
    {
        QFile textFile(textPath);
        if (!textFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            finishWithError(QStringLiteral("无法写入配音临时文本。"));
            return;
        }
        textFile.write(text.toUtf8());
        textFile.close();
        QFile scriptFile(scriptPath);
        if (!scriptFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            finishWithError(QStringLiteral("无法写入配音临时脚本。"));
            return;
        }
        scriptFile.write(kSpeechScript.toUtf8());
        scriptFile.close();
    }

    const QString input = inputPath;
    const QString output = outputPath;
    const double volume = originalVolume;
    startWorker(QStringLiteral("正在合成配音…"),
                [input, output, volume, textPath, scriptPath, wavPath](
                    const std::shared_ptr<std::atomic_bool>& cancel) {
                    TaskResult result;
                    const QString powershell =
                        QStandardPaths::findExecutable(QStringLiteral("powershell.exe"));
                    if (powershell.isEmpty()) {
                        result.error = QStringLiteral("找不到 Windows PowerShell，无法进行系统语音合成。");
                        return result;
                    }
                    QProcess shell;
                    shell.start(powershell, {QStringLiteral("-NoProfile"),
                                             QStringLiteral("-ExecutionPolicy"),
                                             QStringLiteral("Bypass"),
                                             QStringLiteral("-File"), scriptPath,
                                             QStringLiteral("-TextPath"), textPath,
                                             QStringLiteral("-WavPath"), wavPath});
                    if (!shell.waitForStarted(5000)) {
                        result.error = QStringLiteral("无法启动 Windows PowerShell 进行系统语音合成。");
                        return result;
                    }
                    while (!shell.waitForFinished(100)) {
                        if (cancel->load(std::memory_order_relaxed)) {
                            shell.kill();
                            shell.waitForFinished(2000);
                            result.error = QStringLiteral("已取消。");
                            return result;
                        }
                    }
                    if (shell.exitStatus() != QProcess::NormalExit || shell.exitCode() != 0 ||
                        !QFileInfo::exists(wavPath) || QFileInfo(wavPath).size() <= 44) {
                        const QString detail =
                            QString::fromLocal8Bit(shell.readAllStandardError()).trimmed();
                        result.error = QStringLiteral("系统语音未生成有效的 WAV 文件。") +
                                       (detail.isEmpty() ? QString()
                                                         : QStringLiteral(" ") + detail);
                        return result;
                    }
                    std::string error;
                    const bool ok = media::HydrocapMediaEngine::synthesizeVoiceover(
                        input.toStdString(), wavPath.toStdString(), output.toStdString(), volume,
                        [cancel] { return cancel->load(std::memory_order_relaxed); }, &error);
                    if (!ok) {
                        result.error =
                            QStringLiteral("配音混音失败：") +
                            engineErrorText(error, QStringLiteral("未知错误。"));
                        return result;
                    }
                    if (!QFileInfo::exists(output) || QFileInfo(output).size() <= 0) {
                        result.error = QStringLiteral("配音混音失败：没有生成输出文件。");
                        return result;
                    }
                    result.ok = true;
                    result.output = output;
                    return result;
                });
}

void HydrocapFfmpegRunner::cancel()
{
    if (m_running && m_cancel) {
        m_cancel->store(true);
    }
}

} // namespace hydrocap::gui
