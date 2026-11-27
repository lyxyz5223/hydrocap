#pragma once

/**
 * @file wpsrecplayerpage.h
 * @brief 录完之后的播放窗口：播放 / 暂停 / 拖动进度 / 倍速。
 *
 * 用 Qt Multimedia（`QMediaPlayer` + `QVideoWidget`）而不是自己接 FFmpeg 解码：
 * 这一页只需要"能把刚录的文件放出来"，是 GUI 的辅助功能；自己写解码等于在核心里
 * 再养一条播放器流水线，与录制链路的正确性无关。
 */

#include <QDialog>
#include <QUrl>

class QComboBox;
class QLabel;
class QMediaPlayer;
class QAudioOutput;
class QPushButton;
class QSlider;
class QVideoWidget;

namespace wpsrec::gui {

/**
 * @brief 播放器窗口。
 */
class WpsRecPlayerPage final : public QDialog {
    Q_OBJECT

public:
    /**
     * @brief 构造。
     * @param[in] parent Qt 父窗口。
     */
    explicit WpsRecPlayerPage(QWidget* parent = nullptr);

    /**
     * @brief 打开一个文件并开始播放。
     * @param[in] filePath 本地文件路径；不存在时弹提示并保持窗口打开。
     */
    void openFile(const QString& filePath);

protected:
    void closeEvent(QCloseEvent* event) override;

private:
    void togglePlay();
    void onDurationChanged(qint64 duration);
    void onPositionChanged(qint64 position);
    void onPlaybackStateChanged(int state);
    void seekTo(int value);

    QMediaPlayer* m_player{nullptr};   /**< 播放器。 */
    QAudioOutput* m_audio{nullptr};    /**< 音频出口（Qt6 必须显式挂一个）。 */
    QVideoWidget* m_video{nullptr};    /**< 视频画面。 */
    QSlider* m_positionSlider{nullptr}; /**< 进度条。 */
    QLabel* m_timeLabel{nullptr};      /**< `当前 / 总时长`。 */
    QPushButton* m_playButton{nullptr}; /**< 播放 / 暂停。 */
    QComboBox* m_speedCombo{nullptr};  /**< 倍速。 */
    QLabel* m_pathLabel{nullptr};      /**< 当前文件。 */

    bool m_userSeeking{false};         /**< 用户正在拖进度条，别让回调把滑块拽回去。 */
};

} // namespace wpsrec::gui
