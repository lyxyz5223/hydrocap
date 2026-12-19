#pragma once

/**
 * @file hydrocapsubtitledialog.h
 * @brief 播放器里的“字幕与配音”对话框：A4 字幕编辑/烧录、A5 语音识别、A6 配音。
 */

#include <QDialog>
#include <QVector>

class QLabel;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QTableWidget;
class QLineEdit;
class QComboBox;
class QDoubleSpinBox;
class QTabWidget;

namespace hydrocap::gui {

struct HydrocapSubtitleCue;
class HydrocapFfmpegRunner;

class HydrocapSubtitleDialog final : public QDialog {
    Q_OBJECT

public:
    explicit HydrocapSubtitleDialog(const QString& videoPath, QWidget* parent = nullptr);
    ~HydrocapSubtitleDialog() override;

    HydrocapSubtitleDialog(const HydrocapSubtitleDialog&) = delete;
    HydrocapSubtitleDialog& operator=(const HydrocapSubtitleDialog&) = delete;

    /** @brief 当前表格里的字幕（测试和调用方都可以读）。 */
    [[nodiscard]] QVector<HydrocapSubtitleCue> cues() const;
    void setCues(const QVector<HydrocapSubtitleCue>& cues);

protected:
    void reject() override;

private:
    enum class Action { None, Burn, Transcribe, Voiceover };

    void buildUi();
    QWidget* buildSubtitlePage();
    QWidget* buildTranscribePage();
    QWidget* buildVoicePage();
    void appendCue();
    void removeSelectedCue();
    void importSrt();
    void saveSrt();
    void burnSubtitles();
    void startTranscription();
    void startVoiceover();
    void fillVoiceTextFromCues();
    void setBusy(bool busy, const QString& text = {});
    void showFinished(bool ok, const QString& outputPath, const QString& error);
    [[nodiscard]] QString suggestedOutput(const QString& suffix, const QString& extension) const;

    QString m_videoPath;
    QTabWidget* m_tabs{nullptr};
    QTableWidget* m_table{nullptr};
    QLineEdit* m_modelEdit{nullptr};
    QComboBox* m_languageCombo{nullptr};
    QPlainTextEdit* m_voiceText{nullptr};
    QDoubleSpinBox* m_volumeSpin{nullptr};
    QLabel* m_statusLabel{nullptr};
    QProgressBar* m_progress{nullptr};
    QPushButton* m_addButton{nullptr};
    QPushButton* m_removeButton{nullptr};
    QPushButton* m_importButton{nullptr};
    QPushButton* m_saveButton{nullptr};
    QPushButton* m_burnButton{nullptr};
    QPushButton* m_transcribeButton{nullptr};
    QPushButton* m_voiceButton{nullptr};
    HydrocapFfmpegRunner* m_runner{nullptr};
    Action m_action{Action::None};
};

} // namespace hydrocap::gui
