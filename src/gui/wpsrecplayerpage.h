#pragma once

/**
 * @file wpsrecplayerpage.h
 * @brief 录完之后的播放窗口：播放 / 暂停 / 拖动进度 / 音量 / 倍速 / 全屏。
 *
 * 用 Qt Multimedia（`QMediaPlayer` + `QVideoWidget`）而不是自己接 FFmpeg 解码：
 * 这一页只需要"能把刚录的文件放出来"，是 GUI 的辅助功能；自己写解码等于在核心里
 * 再养一条播放器流水线，与录制链路的正确性无关。
 *
 * 键盘：空格播放/暂停、F11 切全屏、Esc 退出全屏（不在全屏时 Esc 仍是关窗）。画面
 * 双击同样切全屏。按钮与倍速下拉一律 `NoFocus`，否则空格会去点"最后用过的那个按钮"，
 * 或者被下拉框当成"展开列表"吃掉。**代价是倍速只能用鼠标改**（键盘换不了）——空格
 * 是主要操作，先保住它。
 *
 * 关窗时"停播放 + 放掉媒体"写在 `done()` 里，不是只写 `closeEvent()`：Esc 走的是
 * `QDialog::keyPressEvent` 的 `reject()` 分支，而 Qt 6.3 起 `QDialogPrivate::close()`
 * 会临时装一个 `CloseEventEater` 把 `QCloseEvent` 吃掉，只写在 `closeEvent()` 里的话
 * 这条路上根本不会被调用（症状是窗口没了声音还在放）。`closeEvent()` 也留着——
 * **从未显示过**的窗口 `close()` 只发 `QCloseEvent`、不经过 `done()`（实测
 * closeEvents=1、dones=0），那种情形只有它能兜住。
 */

#include <QDialog>
#include <QMargins>
#include <QUrl>

class QComboBox;
class QHBoxLayout;
class QKeyEvent;
class QLabel;
class QListWidget;
class QListWidgetItem;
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

    /**
     * @brief 设置左侧录制历史要扫描的目录。
     * @param[in] directory 输出目录；空表示不扫描。
     */
    void setRecordingsDirectory(const QString& directory);

    /**
     * @brief 只打开播放器并显示左侧列表，不自动播放。
     * @note 主界面的「录制历史」按钮走这里；列表和播放器在同一个窗口里，播放不会关列表。
     */
    void showRecordingList();

    /** @brief 当前正在播放/最后打开的文件；没有时为空。 */
    [[nodiscard]] QString currentFilePath() const;

    /**
     * @brief 关掉对话框时收尾：停播放并放掉媒体。
     * @param[in] result `QDialog::Accepted` 或 `QDialog::Rejected`。
     *
     * 基类是 public slot，覆盖也留在 public——挪到 protected 会悄悄把对外可见性收窄。
     */
    void done(int result) override;

protected:
    void closeEvent(QCloseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void releasePlayback();
    void reloadPlaylist();
    void selectCurrentInPlaylist();
    void togglePlay();
    void toggleFullscreen();
    void toggleMute();
    void onVolumeChanged(int percent);
    void onDurationChanged(qint64 duration);
    void onPositionChanged(qint64 position);
    void onPlaybackStateChanged(int state);
    void seekTo(int value);

    QMediaPlayer* m_player{nullptr};   /**< 播放器。 */
    QAudioOutput* m_audio{nullptr};    /**< 音频出口（Qt6 必须显式挂一个）。 */
    QWidget* m_videoArea{nullptr};     /**< 纯黑画面容器；全屏时铺满，不露窗口白底。 */
    QVideoWidget* m_video{nullptr};    /**< 视频画面。 */
    QSlider* m_positionSlider{nullptr}; /**< 进度条。 */
    QLabel* m_timeLabel{nullptr};      /**< `当前 / 总时长`。 */
    QPushButton* m_playButton{nullptr}; /**< 播放 / 暂停。 */
    QSlider* m_volumeSlider{nullptr};  /**< 音量，0–100。 */
    QPushButton* m_muteButton{nullptr}; /**< 静音 / 取消静音，文案跟着音量走。 */
    QComboBox* m_speedCombo{nullptr};  /**< 倍速。 */
    QPushButton* m_fullscreenButton{nullptr}; /**< 全屏。 */
    QLabel* m_pathLabel{nullptr};      /**< 当前文件。 */
    QWidget* m_controlsBar{nullptr};   /**< 底部控件条；全屏时整条隐藏。 */
    QHBoxLayout* m_contentLayout{nullptr}; /**< 左列表 + 右播放区；全屏时去掉间距。 */
    QMargins m_normalMargins;          /**< 全屏前的页面边距，退出全屏时恢复。 */
    int m_normalContentSpacing{0};     /**< 全屏前的左右栏间距。 */

    QWidget* m_playlistPanel{nullptr}; /**< 左侧录制历史面板；全屏时隐藏。 */
    QListWidget* m_playlist{nullptr};  /**< 目录里的录制文件。 */
    QPushButton* m_refreshPlaylistButton{nullptr}; /**< 重扫目录。 */
    QString m_recordingsDirectory;     /**< 列表扫描的目录。 */
    QString m_currentFile;             /**< 当前文件，用于在列表里选中。 */

    bool m_userSeeking{false};         /**< 用户正在拖进度条，别让回调把滑块拽回去。 */
    int m_volumeBeforeMute{100};       /**< 静音前的音量百分比，取消静音时恢复它。 */
    bool m_wasMaximized{false};        /**< 进全屏前是不是最大化；全屏时问不出来，得记着。 */
};

} // namespace wpsrec::gui
