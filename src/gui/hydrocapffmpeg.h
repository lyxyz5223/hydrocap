#pragma once

/**
 * @file hydrocapffmpeg.h
 * @brief 进阶功能的进程内封装：字幕烧录、语音识别、配音混音。
 * @note 全部通过 libavfilter 等动态库在进程内完成，不再启动 ffmpeg.exe / ffprobe.exe。
 *       配音文本的语音合成仍使用 Windows 自带的 PowerShell 调用系统语音（不依赖 FFmpeg）。
 */

#include <QObject>
#include <QFutureWatcher>
#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <functional>
#include <memory>

#include "gui/hydrocapsubtitle.h"

class QTemporaryDir;

namespace hydrocap::gui {

class HydrocapFfmpegRunner final : public QObject {
    Q_OBJECT

public:
    explicit HydrocapFfmpegRunner(QObject* parent = nullptr);
    ~HydrocapFfmpegRunner() override;

    HydrocapFfmpegRunner(const HydrocapFfmpegRunner&) = delete;
    HydrocapFfmpegRunner& operator=(const HydrocapFfmpegRunner&) = delete;

    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] QString lastError() const;

    /** @brief 把字幕烧进画面，输出新文件。 */
    void burnSubtitles(const QString& inputPath, const QVector<HydrocapSubtitleCue>& cues,
                       const QString& outputPath);

    /** @brief 用 whisper 滤镜把音轨转写成 SRT。modelPath 必须是 ggml 模型文件。 */
    void transcribe(const QString& inputPath, const QString& modelPath, const QString& language,
                    const QString& outputSrtPath);

    /** @brief 用系统语音合成配音，并压到原音轨下面混音（原视频无音轨时直接挂配音）。 */
    void synthesizeVoiceover(const QString& inputPath, const QString& text,
                             const QString& outputPath, double originalVolume = 0.25);

    /** @brief 取消当前任务；finished(false, ..., "已取消") 会随后到达。 */
    void cancel();

signals:
    void started(const QString& description);
    /** @brief ok=false 时 error 是给用户看的中文原因；outputPath 在失败时为空。 */
    void finished(bool ok, const QString& outputPath, const QString& error);

private:
    struct TaskResult {
        bool ok{false};
        QString output;
        QString error;
    };

    void startWorker(const QString& description,
                     std::function<TaskResult(const std::shared_ptr<std::atomic_bool>&)> work);
    void finishWithError(const QString& message);

    QFutureWatcher<TaskResult>* m_watcher{nullptr};
    std::unique_ptr<QTemporaryDir> m_temp;
    std::shared_ptr<std::atomic_bool> m_cancel;
    bool m_running{false};
    QString m_lastError;
};

} // namespace hydrocap::gui
