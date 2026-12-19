#include "gui/hydrocapsubtitledialog.h"

#include "gui/hydrocapffmpeg.h"
#include "gui/hydrocapiconbutton.h"
#include "gui/hydrocapsubtitle.h"

#include "hydrocapcombobox.h"
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include "hydrocaperrornotice.h"
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QStringList>
#include <QTableWidget>
#include <QTabWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

namespace hydrocap::gui {
namespace {

QTableWidgetItem* makeTimestampItem(qint64 milliseconds)
{
    auto* item = new QTableWidgetItem(formatSrtTimestamp(milliseconds));
    item->setTextAlignment(Qt::AlignCenter);
    return item;
}

} // namespace

HydrocapSubtitleDialog::HydrocapSubtitleDialog(const QString& videoPath, QWidget* parent)
    : QDialog(parent)
    , m_videoPath(videoPath)
    , m_runner(new HydrocapFfmpegRunner(this))
{
    setObjectName(QStringLiteral("subtitleDialog"));
    setWindowTitle(tr("字幕与配音"));
    setMinimumSize(880, 640);
    resize(920, 680);

    connect(m_runner, &HydrocapFfmpegRunner::started, this, [this](const QString& text) {
        setBusy(true, text);
    });
    connect(m_runner, &HydrocapFfmpegRunner::finished, this,
            &HydrocapSubtitleDialog::showFinished);

    buildUi();
}

HydrocapSubtitleDialog::~HydrocapSubtitleDialog() = default;

void HydrocapSubtitleDialog::buildUi()
{
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(16, 16, 16, 12);
    root->setSpacing(10);

    auto* header = new QLabel(tr("视频：%1").arg(QFileInfo(m_videoPath).fileName()), this);
    header->setObjectName(QStringLiteral("subtitleVideoLabel"));
    header->setWordWrap(true);
    root->addWidget(header);

    m_tabs = new QTabWidget(this);
    m_tabs->setObjectName(QStringLiteral("subtitleTabs"));
    m_tabs->addTab(buildSubtitlePage(), tr("字幕"));
    m_tabs->addTab(buildTranscribePage(), tr("语音识别"));
    m_tabs->addTab(buildVoicePage(), tr("配音"));
    root->addWidget(m_tabs, 1);

    auto* footer = new QHBoxLayout();
    m_statusLabel = new QLabel(this);
    m_statusLabel->setObjectName(QStringLiteral("subtitleStatusLabel"));
    m_statusLabel->setWordWrap(true);
    m_progress = new QProgressBar(this);
    m_progress->setObjectName(QStringLiteral("subtitleProgress"));
    m_progress->setRange(0, 0);
    m_progress->setFixedWidth(120);
    m_progress->hide();
    footer->addWidget(m_statusLabel, 1);
    footer->addWidget(m_progress);

    auto* closeButton = new HydrocapFlatButton(tr("关闭"), this);
    closeButton->setObjectName(QStringLiteral("subtitleCloseButton"));
    connect(closeButton, &QPushButton::clicked, this, &QDialog::reject);
    footer->addWidget(closeButton);
    root->addLayout(footer);
}

QWidget* HydrocapSubtitleDialog::buildSubtitlePage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 10, 0, 0);
    layout->setSpacing(8);

    auto* hint = new QLabel(tr("时间格式 HH:MM:SS,mmm；双击单元格即可修改。空文本和零时长的条目在导出时会被跳过。"), page);
    hint->setWordWrap(true);
    hint->setStyleSheet(QStringLiteral("color:#666;"));
    layout->addWidget(hint);

    m_table = new QTableWidget(0, 3, page);
    m_table->setObjectName(QStringLiteral("subtitleTable"));
    m_table->setHorizontalHeaderLabels({tr("开始"), tr("结束"), tr("文字")});
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    m_table->verticalHeader()->setVisible(false);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    layout->addWidget(m_table, 1);

    auto* row = new QHBoxLayout();
    m_addButton = new HydrocapFlatButton(tr("添加字幕"), page);
    m_addButton->setObjectName(QStringLiteral("addCueButton"));
    m_removeButton = new HydrocapFlatButton(tr("删除选中"), page);
    m_removeButton->setObjectName(QStringLiteral("removeCueButton"));
    m_importButton = new HydrocapFlatButton(tr("导入 SRT…"), page);
    m_importButton->setObjectName(QStringLiteral("importSrtButton"));
    m_saveButton = new HydrocapFlatButton(tr("保存 SRT…"), page);
    m_saveButton->setObjectName(QStringLiteral("saveSrtButton"));
    m_burnButton = new HydrocapFlatButton(tr("导出带字幕的视频…"), page);
    m_burnButton->setObjectName(QStringLiteral("burnSubtitlesButton"));
    m_burnButton->setDefault(true);
    row->addWidget(m_addButton);
    row->addWidget(m_removeButton);
    row->addWidget(m_importButton);
    row->addWidget(m_saveButton);
    row->addStretch(1);
    row->addWidget(m_burnButton);
    layout->addLayout(row);

    connect(m_addButton, &QPushButton::clicked, this, &HydrocapSubtitleDialog::appendCue);
    connect(m_removeButton, &QPushButton::clicked, this, &HydrocapSubtitleDialog::removeSelectedCue);
    connect(m_importButton, &QPushButton::clicked, this, &HydrocapSubtitleDialog::importSrt);
    connect(m_saveButton, &QPushButton::clicked, this, &HydrocapSubtitleDialog::saveSrt);
    connect(m_burnButton, &QPushButton::clicked, this, &HydrocapSubtitleDialog::burnSubtitles);
    return page;
}

QWidget* HydrocapSubtitleDialog::buildTranscribePage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 10, 0, 0);
    layout->setSpacing(10);

    auto* form = new QFormLayout();
    form->setSpacing(8);

    auto* modelRow = new QHBoxLayout();
    m_modelEdit = new QLineEdit(page);
    m_modelEdit->setMinimumWidth(500);
    m_modelEdit->setObjectName(QStringLiteral("whisperModelEdit"));
    m_modelEdit->setPlaceholderText(tr("ggml-base.bin / ggml-small.bin 等 whisper.cpp 模型"));
    auto* browse = new HydrocapFlatButton(tr("浏览…"), page);
    browse->setObjectName(QStringLiteral("browseWhisperModelButton"));
    modelRow->addWidget(m_modelEdit, 1);
    modelRow->addWidget(browse);
    form->addRow(tr("模型文件"), modelRow);

    m_languageCombo = new HydrocapComboBox(page);
    m_languageCombo->setObjectName(QStringLiteral("whisperLanguageCombo"));
    m_languageCombo->addItem(tr("自动识别"), QStringLiteral("auto"));
    m_languageCombo->addItem(tr("中文"), QStringLiteral("zh"));
    m_languageCombo->addItem(tr("英文"), QStringLiteral("en"));
    form->addRow(tr("语言"), m_languageCombo);
    layout->addLayout(form);

    auto* note = new QLabel(
        tr("识别使用 ffmpeg 的 whisper 滤镜在本地完成，不会上传视频。模型需另行下载（whisper.cpp 的 ggml 文件），"
           "首次加载耗时较长。识别结果将写入“字幕”页，之后可逐条修改并烧录。"),
        page);
    note->setWordWrap(true);
    note->setStyleSheet(QStringLiteral("color:#666;"));
    layout->addWidget(note);

    auto* row = new QHBoxLayout();
    row->addStretch(1);
    m_transcribeButton = new HydrocapFlatButton(tr("开始识别"), page);
    m_transcribeButton->setObjectName(QStringLiteral("transcribeButton"));
    row->addWidget(m_transcribeButton);
    layout->addLayout(row);
    layout->addStretch(1);

    connect(browse, &QPushButton::clicked, this, [this] {
        const QString path = QFileDialog::getOpenFileName(
            this, tr("选择 whisper 模型"), m_modelEdit->text(),
            tr("Whisper 模型 (*.bin);;所有文件 (*)"));
        if (!path.isEmpty()) {
            m_modelEdit->setText(path);
        }
    });
    connect(m_transcribeButton, &QPushButton::clicked, this,
            &HydrocapSubtitleDialog::startTranscription);
    return page;
}

QWidget* HydrocapSubtitleDialog::buildVoicePage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 10, 0, 0);
    layout->setSpacing(10);

    auto* hint = new QLabel(tr("输入旁白文本，使用 Windows 自带的语音合成生成配音，再与原视频混音。"
                               "调低原声保留比例可突出旁白。"),
                            page);
    hint->setWordWrap(true);
    hint->setStyleSheet(QStringLiteral("color:#666;"));
    layout->addWidget(hint);

    m_voiceText = new QPlainTextEdit(page);
    m_voiceText->setObjectName(QStringLiteral("voiceTextEdit"));
    m_voiceText->setPlaceholderText(tr("在此输入配音文本…"));
    layout->addWidget(m_voiceText, 1);

    auto* row = new QHBoxLayout();
    auto* fillButton = new HydrocapFlatButton(tr("使用字幕文本"), page);
    fillButton->setObjectName(QStringLiteral("fillVoiceFromCuesButton"));
    auto* volumeLabel = new QLabel(tr("原声保留"), page);
    m_volumeSpin = new QDoubleSpinBox(page);
    m_volumeSpin->setObjectName(QStringLiteral("voiceOriginalVolumeSpin"));
    m_volumeSpin->setRange(0.0, 1.0);
    m_volumeSpin->setSingleStep(0.05);
    m_volumeSpin->setDecimals(2);
    m_volumeSpin->setValue(0.25);
    m_volumeSpin->setSuffix(tr(" 倍"));
    row->addWidget(fillButton);
    row->addWidget(volumeLabel);
    row->addWidget(m_volumeSpin);
    row->addStretch(1);
    m_voiceButton = new HydrocapFlatButton(tr("生成配音并导出…"), page);
    m_voiceButton->setObjectName(QStringLiteral("voiceoverButton"));
    row->addWidget(m_voiceButton);
    layout->addLayout(row);

    connect(fillButton, &QPushButton::clicked, this, &HydrocapSubtitleDialog::fillVoiceTextFromCues);
    connect(m_voiceButton, &QPushButton::clicked, this, &HydrocapSubtitleDialog::startVoiceover);
    return page;
}

QVector<HydrocapSubtitleCue> HydrocapSubtitleDialog::cues() const
{
    QVector<HydrocapSubtitleCue> result;
    if (m_table == nullptr) {
        return result;
    }
    for (int row = 0; row < m_table->rowCount(); ++row) {
        const QTableWidgetItem* startItem = m_table->item(row, 0);
        const QTableWidgetItem* endItem = m_table->item(row, 1);
        const QTableWidgetItem* textItem = m_table->item(row, 2);
        HydrocapSubtitleCue cue;
        cue.startMs = startItem != nullptr ? parseSrtTimestamp(startItem->text()) : -1;
        cue.endMs = endItem != nullptr ? parseSrtTimestamp(endItem->text()) : -1;
        cue.text = textItem != nullptr ? textItem->text() : QString();
        result.append(cue);
    }
    return result;
}

void HydrocapSubtitleDialog::setCues(const QVector<HydrocapSubtitleCue>& cues)
{
    if (m_table == nullptr) {
        return;
    }
    m_table->setRowCount(0);
    for (const auto& cue : cues) {
        const int row = m_table->rowCount();
        m_table->insertRow(row);
        m_table->setItem(row, 0, makeTimestampItem(cue.startMs));
        m_table->setItem(row, 1, makeTimestampItem(cue.endMs));
        m_table->setItem(row, 2, new QTableWidgetItem(cue.text));
    }
}

void HydrocapSubtitleDialog::appendCue()
{
    qint64 start = 0;
    if (m_table->rowCount() > 0) {
        const auto existing = cues();
        if (!existing.isEmpty()) {
            start = std::max<qint64>(0, existing.last().endMs);
        }
    }
    const int row = m_table->rowCount();
    m_table->insertRow(row);
    m_table->setItem(row, 0, makeTimestampItem(start));
    m_table->setItem(row, 1, makeTimestampItem(start + 2000));
    m_table->setItem(row, 2, new QTableWidgetItem(tr("新字幕")));
    m_table->setCurrentCell(row, 2);
    m_table->editItem(m_table->item(row, 2));
}

void HydrocapSubtitleDialog::removeSelectedCue()
{
    QVector<int> rows;
    const auto selected = m_table->selectionModel()->selectedRows();
    for (const auto& index : selected) {
        rows.append(index.row());
    }
    std::sort(rows.begin(), rows.end(), std::greater<int>());
    for (const int row : rows) {
        m_table->removeRow(row);
    }
    if (rows.isEmpty() && m_table->currentRow() >= 0) {
        m_table->removeRow(m_table->currentRow());
    }
}

void HydrocapSubtitleDialog::importSrt()
{
    const QString path = QFileDialog::getOpenFileName(
        this, tr("导入字幕"), QFileInfo(m_videoPath).absolutePath(),
        tr("SubRip 字幕 (*.srt);;所有文件 (*)"));
    if (path.isEmpty()) {
        return;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        showErrorNotice(this, tr("导入失败"), tr("无法读取文件：%1").arg(path));
        return;
    }
    QString error;
    const auto parsed = parseSrt(QString::fromUtf8(file.readAll()), &error);
    if (parsed.isEmpty()) {
        showErrorNotice(this, tr("导入失败"), error);
        return;
    }
    setCues(parsed);
    m_statusLabel->setText(tr("已导入 %1 条字幕。").arg(parsed.size()));
}

void HydrocapSubtitleDialog::saveSrt()
{
    const auto list = cues();
    const QString problem = validateSubtitles(list);
    if (!problem.isEmpty()) {
        showErrorNotice(this, tr("暂无法保存"), problem);
        return;
    }
    QString path = QFileDialog::getSaveFileName(
        this, tr("保存字幕"), suggestedOutput(QString(), QStringLiteral("srt")),
        tr("SubRip 字幕 (*.srt)"));
    if (path.isEmpty()) {
        return;
    }
    if (QFileInfo(path).suffix().isEmpty()) {
        path += QStringLiteral(".srt");
    }
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        showErrorNotice(this, tr("保存失败"), tr("无法写入文件：%1").arg(path));
        return;
    }
    file.write(renderSrt(list).toUtf8());
    m_statusLabel->setText(tr("字幕已保存：%1").arg(path));
}

void HydrocapSubtitleDialog::burnSubtitles()
{
    const auto list = cues();
    const QString problem = validateSubtitles(list);
    if (!problem.isEmpty()) {
        showErrorNotice(this, tr("无法导出带字幕的视频"), problem);
        return;
    }
    QString path = QFileDialog::getSaveFileName(
        this, tr("导出带字幕的视频"), suggestedOutput(tr("_字幕"), QStringLiteral("mp4")),
        tr("MP4 视频 (*.mp4);;所有文件 (*)"));
    if (path.isEmpty()) {
        return;
    }
    if (QFileInfo(path).suffix().isEmpty()) {
        path += QStringLiteral(".mp4");
    }
    if (QFileInfo(path) == QFileInfo(m_videoPath)) {
        showErrorNotice(this, tr("不能覆盖原视频"), tr("请更换文件名。"));
        return;
    }
    m_action = Action::Burn;
    m_runner->burnSubtitles(m_videoPath, list, path);
}

void HydrocapSubtitleDialog::startTranscription()
{
    const QString model = m_modelEdit->text().trimmed();
    if (model.isEmpty()) {
        showErrorNotice(this, tr("缺少模型"), tr("请先选择 whisper.cpp 的 ggml 模型文件。"));
        return;
    }
    if (!QFileInfo::exists(model)) {
        showErrorNotice(this, tr("找不到模型"), model);
        return;
    }
    QString path = QFileDialog::getSaveFileName(
        this, tr("识别结果保存到"), suggestedOutput(tr("_识别"), QStringLiteral("srt")),
        tr("SubRip 字幕 (*.srt)"));
    if (path.isEmpty()) {
        return;
    }
    if (QFileInfo(path).suffix().isEmpty()) {
        path += QStringLiteral(".srt");
    }
    m_action = Action::Transcribe;
    m_runner->transcribe(m_videoPath, model,
                         m_languageCombo->currentData().toString(), path);
}

void HydrocapSubtitleDialog::startVoiceover()
{
    const QString text = m_voiceText->toPlainText().trimmed();
    if (text.isEmpty()) {
        showErrorNotice(this, tr("未输入文本"), tr("请先输入旁白文本。"));
        return;
    }
    QString path = QFileDialog::getSaveFileName(
        this, tr("导出配音视频"), suggestedOutput(tr("_配音"), QStringLiteral("mp4")),
        tr("MP4 视频 (*.mp4);;所有文件 (*)"));
    if (path.isEmpty()) {
        return;
    }
    if (QFileInfo(path).suffix().isEmpty()) {
        path += QStringLiteral(".mp4");
    }
    if (QFileInfo(path) == QFileInfo(m_videoPath)) {
        showErrorNotice(this, tr("不能覆盖原视频"), tr("请更换文件名。"));
        return;
    }
    m_action = Action::Voiceover;
    m_runner->synthesizeVoiceover(m_videoPath, text, path, m_volumeSpin->value());
}

void HydrocapSubtitleDialog::fillVoiceTextFromCues()
{
    QStringList lines;
    for (const auto& cue : cues()) {
        const QString text = cue.text.trimmed();
        if (!text.isEmpty()) {
            lines.append(text);
        }
    }
    if (lines.isEmpty()) {
        m_statusLabel->setText(tr("字幕页暂无文字。"));
        return;
    }
    m_voiceText->setPlainText(lines.join(QLatin1Char('\n')));
}

void HydrocapSubtitleDialog::setBusy(bool busy, const QString& text)
{
    if (!text.isEmpty()) {
        m_statusLabel->setText(text);
    }
    m_progress->setVisible(busy);
    m_addButton->setEnabled(!busy);
    m_removeButton->setEnabled(!busy);
    m_importButton->setEnabled(!busy);
    m_saveButton->setEnabled(!busy);
    m_burnButton->setEnabled(!busy);
    m_transcribeButton->setEnabled(!busy);
    m_voiceButton->setEnabled(!busy);
    m_table->setEnabled(!busy);
}

void HydrocapSubtitleDialog::showFinished(bool ok, const QString& outputPath,
                                        const QString& error)
{
    setBusy(false);
    if (!ok) {
        if (error != tr("已取消")) {
            m_statusLabel->setText(error);
            showErrorNotice(this, tr("未完成"), error);
        } else {
            m_statusLabel->setText(tr("已取消。"));
        }
        return;
    }

    if (m_action == Action::Transcribe) {
        QFile file(outputPath);
        if (file.open(QIODevice::ReadOnly)) {
            QString parseError;
            const auto parsed = parseSrt(QString::fromUtf8(file.readAll()), &parseError);
            if (!parsed.isEmpty()) {
                setCues(parsed);
                m_tabs->setCurrentIndex(0);
                m_statusLabel->setText(tr("已识别 %1 条字幕。可在字幕页修改并导出。").arg(parsed.size()));
                return;
            }
        }
        m_statusLabel->setText(tr("识别结果已写入 %1，但读回字幕失败。").arg(outputPath));
        showErrorNotice(this, tr("读取字幕失败"), m_statusLabel->text());
        return;
    }

    m_statusLabel->setText(tr("已导出：%1").arg(outputPath));
    QMessageBox box(QMessageBox::Information, tr("完成"),
                    tr("文件已生成：\n%1").arg(outputPath), QMessageBox::Ok, this);
    QPushButton* openFolder = box.addButton(tr("打开所在文件夹"), QMessageBox::ActionRole);
    box.exec();
    if (box.clickedButton() == openFolder) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(outputPath).absolutePath()));
    }
}

QString HydrocapSubtitleDialog::suggestedOutput(const QString& suffix,
                                              const QString& extension) const
{
    const QFileInfo info(m_videoPath);
    return info.absoluteDir().filePath(info.completeBaseName() + suffix + QLatin1Char('.')
                                       + extension);
}

void HydrocapSubtitleDialog::reject()
{
    if (m_runner->isRunning()) {
        const auto answer = QMessageBox::question(
            this, tr("正在处理"), tr("任务尚未完成，确定取消并关闭吗？"));
        if (answer != QMessageBox::Yes) {
            return;
        }
        m_runner->cancel();
    }
    QDialog::reject();
}

} // namespace hydrocap::gui
