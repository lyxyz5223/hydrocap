#pragma once

#include "hydrocap/port/ihydrocaptranscoder.h"
#include "hydrocap/port/ihydrocapfactories.h"

#include <QDialog>
#include <QList>
#include <QMargins>
#include <QString>
#include <QStringList>

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>

class QAudioOutput;
class QComboBox;
class QHBoxLayout;
class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QMediaPlayer;
class QPushButton;
class QSlider;
class QSpinBox;
class QTabWidget;
class QTimer;
class QVBoxLayout;
class QVideoWidget;

namespace hydrocap::gui {

class HydrocapSubtitleDialog;
class HydrocapEditTimeline;
class HydrocapEditorWindow;

/** @brief 录制列表播放器与独立剪辑窗口共用的媒体控制界面。 */
class HydrocapPlayerPage : public QDialog {
    Q_OBJECT

public:
    explicit HydrocapPlayerPage(QWidget* parent = nullptr, bool editor = false);
    ~HydrocapPlayerPage() override;

    // 返回录制文件所在目录：录制历史是按这个目录扫出来的；当前打开的文件不在这个目录
    // 里时（从"打开录制…"选了别处的文件），列表会换成该文件所在的目录。
    /** @brief 设置录制历史要扫描的目录（只影响列表，不动当前播放源）。 */
    void setRecordingsDirectory(const QString& directory);
    /** @brief 只把历史列表调出来，不打开新文件。 */
    void showRecordingList();
    /** @brief 当前打开的文件路径；没打开时为空。 */
    [[nodiscard]] QString currentFilePath() const;

    /** @brief 打开一个录制文件：切播放源、按需切换历史目录、把剪辑刀口复位。 */
    void openFile(const QString& filePath);

    // 主窗口在拿到运行时后把剪辑后端接进来：空指针表示"没有剪辑能力"，剪辑入口保持
    // 禁用（不能裁剪），而不是留着按钮点了才报错。传 nullptr 也会把已展开的面板收回。
    /** @brief 注入剪辑后端；nullptr 表示本机没有剪辑能力，入口随之禁用。 */
    void setPostProcessFactory(port::IHydrocapPostProcessFactory* factory);
    /** @brief 在独立窗口中剪辑列表选中的录制。 */
    void showEditPanel();

protected:
    void keyPressEvent(QKeyEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    // Esc 在对话框里走 reject()，不经过 closeEvent()，所以释放播放器要挂在这两处。
    void done(int result) override;

private:
    friend struct HydrocapPlayerPageTestAccess;

    enum class EditJob { None, Trim, Split, Join };

    /**
     * @brief 转码进度 → 界面进度。工作线程只写两个原子量（百分比与取消位），
     *        轮询在 `onEditPoll()` 里读，界面控件只在主线程碰。
     */
    struct HydrocapTrimObserver final : port::IHydrocapProgressObserver {
        HydrocapTrimObserver(std::atomic<double>& progress, std::atomic<bool>& cancel);

        void onProgress(double fraction) override;
        [[nodiscard]] bool cancelled() const override;

    private:
        std::atomic<double>& m_progress;
        std::atomic<bool>& m_cancel;
    };

    void loadInputEvents();
    void refreshFocusTrack();
    const bool m_editorMode;
    HydrocapEditorWindow* m_editorWindow{nullptr};
    HydrocapEditTimeline* m_timeline{nullptr};
    QListWidget* m_clickEvents{nullptr};
    QListWidget* m_focusEvents{nullptr};
    std::vector<port::HydrocapClickFocus> m_clickFocus;
    /** @brief 把两个刀口框（以及拆分切点框）的量程对齐到媒体时长；0 表示"未知"，不覆盖。 */
    void applyTrimRange(qint64 duration);
    void useCurrentPositionAsBegin();
    void useCurrentPositionAsEnd();

    // 拆分：切点列表按升序保存，[0, 切点..., 末尾] 两两成段。
    void useCurrentPositionAsSplitPoint();
    void addSplitPoint();
    void removeSelectedSplitPoint();
    void clearSplitPoints();
    [[nodiscard]] QList<qint64> splitPoints() const;
    void updateSplitPreview();
    void startSplitExport();

    // 合并：清单顺序即拼接顺序。
    void addCurrentFileToJoin();
    void addSelectedRecordingsToJoin();
    void addToJoinList(const QString& filePath);
    void removeSelectedJoinItem();
    void moveJoinItem(int delta);
    void updateJoinOutputDefault();
    [[nodiscard]] QStringList joinSegments() const;
    void startJoinExport();

    // 三个导出入口共用的 Job 生命周期。
    void startEditJob(EditJob job, std::function<void(port::IHydrocapProgressObserver&)> task);
    void onEditPoll();
    void cancelEditJob();
    void finishEditJob();
    void finishTrimResult();
    void finishSplitOrJoinResult(EditJob job);
    void setEditStatusText(const QString& text);
    void setEditControlsEnabled(bool enabled);
    /** @brief 取消工作线程并 join；幂等，析构/关窗/收尾都会调。 */
    void stopEditThread();
    /**
     * @brief 不等结果、就地收掉当前 job：取消并 join，再把 job 状态、状态栏与控件复位到空闲。
     * @note 关窗时用。页面被主窗口反复复用，只停线程而不复位的话，`m_editJob` 会一直停在
     *       Trim/Split/Join 上，控件永远保持禁用，轮询定时器也已经停了，没有第二次机会。
     */
    void abortEditJob();
    void startTrimExport();

    void reloadPlaylist();
    void selectCurrentInPlaylist();

    /** @brief 停播放、放源；closeEvent() 与 done() 共用，靠 `stopEditThread()` 幂等。 */
    void releasePlayback();
    void togglePlay();
    void toggleFullscreen();
    void toggleMute();
    void onVolumeChanged(int percent);
    void onDurationChanged(qint64 duration);
    void onPositionChanged(qint64 position);
    void onPlaybackStateChanged(int state);
    void seekTo(int value);

    QMediaPlayer* m_player{nullptr};
    QAudioOutput* m_audio{nullptr};
    QVideoWidget* m_video{nullptr};
    QWidget* m_videoArea{nullptr};
    QLabel* m_pathLabel{nullptr};
    QSlider* m_positionSlider{nullptr};
    QLabel* m_timeLabel{nullptr};
    QPushButton* m_playButton{nullptr};
    QSlider* m_volumeSlider{nullptr};
    QPushButton* m_muteButton{nullptr};
    QComboBox* m_speedCombo{nullptr};
    QPushButton* m_fullscreenButton{nullptr};

    // 全屏开关前的窗口状态：全屏时 isMaximized() 恒为 false，不记的话退出全屏会掉尺寸。
    bool m_wasMaximized{false};
    QMargins m_normalMargins;
    int m_normalContentSpacing{0};

    QString m_currentFile;
    QString m_recordingsDirectory;
    // 拖动滑块期间不让 positionChanged 回写，否则滑块会被播放位置拽回去。
    bool m_userSeeking{false};
    // 最近一次非 0 音量：静音就是拖到 0，取消静音要能回到原来的响度。
    int m_volumeBeforeMute{100};
    // 程序自己在改刀口（换文件、时长变化）时不要反推进度条。
    bool m_syncingTrimRange{false};

    // ---- 播放历史 ----------------------------------------------------
    QWidget* m_playlistPanel{nullptr};
    QListWidget* m_playlist{nullptr};
    QPushButton* m_refreshPlaylistButton{nullptr};

    // ---- 剪辑面板 ----------------------------------------------------
    QWidget* m_editPanel{nullptr};
    QTabWidget* m_editTabs{nullptr};
    QPushButton* m_editToggleButton{nullptr};

    QSpinBox* m_trimBeginSpin{nullptr};
    QSpinBox* m_trimEndSpin{nullptr};
    QPushButton* m_trimUseBeginButton{nullptr};
    QPushButton* m_trimUseEndButton{nullptr};
    QPushButton* m_trimExportButton{nullptr};
    QLabel* m_trimStatusLabel{nullptr};

    QSpinBox* m_splitPointSpin{nullptr};
    QPushButton* m_splitAddButton{nullptr};
    QPushButton* m_splitUsePositionButton{nullptr};
    QPushButton* m_splitRemoveButton{nullptr};
    QPushButton* m_splitClearButton{nullptr};
    QListWidget* m_splitList{nullptr};
    QLabel* m_splitPreviewLabel{nullptr};
    QPushButton* m_splitExportButton{nullptr};
    QLabel* m_splitStatusLabel{nullptr};

    QListWidget* m_joinList{nullptr};
    QPushButton* m_joinAddCurrentButton{nullptr};
    QPushButton* m_joinAddSelectedButton{nullptr};
    QPushButton* m_joinRemoveButton{nullptr};
    QPushButton* m_joinUpButton{nullptr};
    QPushButton* m_joinDownButton{nullptr};
    QLineEdit* m_joinOutputEdit{nullptr};
    QPushButton* m_joinExportButton{nullptr};
    QLabel* m_joinStatusLabel{nullptr};
    // 用户手动改过输出名之后，换清单不再覆盖它。
    bool m_joinOutputAuto{true};

    // 剪辑后端由主窗口注入；空表示"无剪辑能力"。
    port::IHydrocapPostProcessFactory* m_postProcessFactory{nullptr};

    // 一个 job 一个线程：转码器/拼接器都是同步阻塞的，放主线程会把界面冻住。
    EditJob m_editJob{EditJob::None};
    std::thread m_editThread;
    std::atomic<bool> m_editCancel{false};
    std::atomic<bool> m_editFinished{false};
    std::atomic<double> m_editProgress{0.0};
    // 由工作线程写、主线程 join 之后读，不需要锁。
    HydrocapStatus m_editResult;
    QStringList m_editOutputs;
    std::function<void(port::IHydrocapProgressObserver&)> m_editTask;

    // 轮询而不是让转码器回调直接刷界面：回调在 worker 线程上，碰 QWidget 是跨线程调用。
    QTimer* m_editPollTimer{nullptr};

    // 控件条与内容行单独留指针：全屏时要整条隐藏、把边距收成 0，直接铺在 root 上的
    // 布局藏不掉。
    QWidget* m_controlsBar{nullptr};
    QHBoxLayout* m_contentLayout{nullptr};
};

} // namespace hydrocap::gui
