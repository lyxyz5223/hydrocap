#pragma once

/**
 * @file wpsrecffmpeg.h
 * @brief 进阶功能的进程封装：字幕烧录、语音识别、配音混音。
 * @note 这几件事都交给外部 `ffmpeg.exe` 做：
 *       - 主程序只链接了 avformat/avcodec/avutil/swresample/swscale，没有 avfilter；
 *       - libass/whisper 都在 ffmpeg 的滤镜里，走进程比把 avfilter 和模型拖进安装包轻得多。
 *       所有参数都按单个 argv 传给 QProcess，不经过 shell，中文/空格路径不会被拆开。
 */

#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <memory>

class QProcess;
class QTemporaryDir;

namespace wpsrec::gui {

struct WpsRecSubtitleCue;

class WpsRecFfmpegRunner final : public QObject {
    Q_OBJECT

public:
    explicit WpsRecFfmpegRunner(QObject* parent = nullptr);
    ~WpsRecFfmpegRunner() override;

    WpsRecFfmpegRunner(const WpsRecFfmpegRunner&) = delete;
    WpsRecFfmpegRunner& operator=(const WpsRecFfmpegRunner&) = delete;

    /** @brief 按“环境变量 → 可执行文件同目录 → PATH”找 ffmpeg；找不到返回空。 */
    [[nodiscard]] static QString resolveFfmpegExecutable();

    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] QString lastError() const;

    /** @brief 把字幕烧进画面，输出新文件（-c:v libx264，音轨复制）。 */
    void burnSubtitles(const QString& inputPath, const QVector<WpsRecSubtitleCue>& cues,
                       const QString& outputPath);

    /** @brief 用 whisper 滤镜把音轨转写成 SRT。modelPath 必须是 ggml 模型文件。 */
    void transcribe(const QString& inputPath, const QString& modelPath, const QString& language,
                    const QString& outputSrtPath);

    /** @brief 用系统语音合成配音，并压到原音轨下面混音（原视频无音轨时直接挂配音）。 */
    void synthesizeVoiceover(const QString& inputPath, const QString& text,
                             const QString& outputPath, double originalVolume = 0.25);

    /** @brief 杀掉当前进程；finished(false, ..., "已取消") 会随后到达。 */
    void cancel();

signals:
    void started(const QString& description);
    /** @brief ok=false 时 error 是给用户看的中文原因；outputPath 在失败时为空。 */
    void finished(bool ok, const QString& outputPath, const QString& error);

private:
    enum class Task { None, Burn, Transcribe, Voiceover };

    void startFfmpeg(const QStringList& arguments, Task task, const QString& expectedOutput,
                     const QString& workDir);
    void startSpeech(const QString& inputPath, const QString& text, const QString& outputPath,
                     double originalVolume);
    void runMixStep(const QString& inputPath, const QString& wavPath, const QString& outputPath,
                    double originalVolume);
    void onProcessFinished(int exitCode, int status);
    void finishWithError(const QString& message);
    void finishWithSuccess(const QString& outputPath);

    QProcess* m_process{nullptr};
    std::unique_ptr<QTemporaryDir> m_temp;
    Task m_task{Task::None};
    QString m_expectedOutput;
    QString m_finalOutput;
    QString m_burnInput;
    double m_originalVolume{0.25};
    QString m_lastError;
    bool m_cancelled{false};
};

} // namespace wpsrec::gui
