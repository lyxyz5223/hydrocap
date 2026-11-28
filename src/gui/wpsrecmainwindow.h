#pragma once

/**
 * @file wpsrecmainwindow.h
 * @brief 主窗口：录制目标、预览、参数面板、计时与状态、播放入口。
 *
 * 窗口里没有一行业务逻辑：界面取值怎么翻译成配置写在 `WpsRecRecordingSettings::toConfig()`
 * （可单测），录制怎么走全在 `WpsRecSessionController`。这一层只负责"把状态画出来、
 * 把点击转出去"。
 *
 * 三处与录制内核直接相关、必须留在这里的胶水：
 *   * 点"开始"后先自己把"正在准备…"画出来再调 `start()`——start 在 UI 线程同步跑，
 *     内核那条 Preparing 是排队事件，等它返回才会被处理；
 *   * 录制期间隐藏本窗口（否则它自己会进画面），由托盘与悬浮条负责操作；
 *   * 区域框选返回的是物理像素矩形，直接写进配置。
 */

#include "gui/wpsrecsettingsstore.h"
#include "capture/wpsrecclickhighlight.h"
#include "wpsrec/config/wpsrecrecordingconfig.h"
#include "wpsrec/port/iwpsrecdeviceenumerator.h"
#include "wpsrec/port/iwpsrecsession.h"

#include <QMainWindow>
#include <QRect>
#include <QString>
#include <QTimer>
#include <QVector>

#include <memory>

class QCheckBox;
class QCloseEvent;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSlider;
class QSpinBox;
class QSystemTrayIcon;

namespace wpsrec::capture {
class WpsRecMouseHook;
}

namespace wpsrec::runtime {
struct WpsRecRuntime;
}

namespace wpsrec::gui {

class WpsRecFloatingBar;
class WpsRecPlayerPage;
class WpsRecSessionController;
struct WpsRecRecordingSettings;

/**
 * @brief 冲突项处理提示里给出的那条命令行。
 * @param[in] directory 实际扫描的目录（窗口启动时扫的就是它）。
 * @return 形如 `wpsrecorder_cli --recover --rename --dir "D:\Videos\wpsrecorder"`。
 * @note `--dir` 必须写出来：`--recover` 不给 `--dir` 时默认是**当前工作目录**
 *       （`wpsrecliparser.h` 的 `recoveryDirectory{"."}`）。用户照着一条不含目录的命令敲，
 *       扫的是他打开终端时所在的地方，报告 `recovered=0`，那些 `.part` 还留在默认输出目录里。
 * @note 放在这里而不是入口的匿名空间里，同样是为了"只有一份定义"：窗口层测试要断言
 *       命令里带着目录，而 `wpsrecguimain.cpp` 是薄 exe，测试链不进去。
 */
[[nodiscard]] QString recoveryCommandHint(const QString& directory);

/**
 * @brief GUI 的唯一窗口。
 */
class WpsRecMainWindow final : public QMainWindow {
    Q_OBJECT

public:
    /**
     * @brief 构造并建好界面。
     * @param[in] runtime       组合根，必须活过窗口。
     * @param[in] settingsStore 参数持久化入口；按值持有，路径可注入（测试用临时目录）。
     * @param[in] loaded        入口已经读好的参数与读失败原因；窗口不再自己读盘。
     * @param[in] clickHotspot  点击热点表；入口先建它、再借给组合根接进采集源，最后交到这里
     *                          由窗口的鼠标钩子往里写。
     * @param[in] parent        Qt 父对象。
     * @note 读失败只写提示行，不弹窗——第一次启动本来就没有文件。
     * @note `clickHotspot` 必须活得比窗口长（入口里是栈上的局部对象，窗口析构之后才轮到它），
     *       而且它同时被采集线程读、被 UI 线程的钩子写——线程安全由表自己保证。
     */
    explicit WpsRecMainWindow(runtime::WpsRecRuntime& runtime, WpsRecSettingsStore settingsStore,
                              WpsRecLoadedSettings loaded,
                              capture::WpsRecClickHotspot& clickHotspot,
                              QWidget* parent = nullptr);

    ~WpsRecMainWindow() override;

protected:
    /**
     * @brief 关窗：正在录就先问一句，确认后同步收尾再退出。
     * @param[in,out] event 关闭事件。
     */
    void closeEvent(QCloseEvent* event) override;

private:
    void buildUi();
    void buildMenu();
    void buildTray();
    void connectSignals();

    /** @brief 重新枚举显示器与音频设备，尽量保留当前选择。 */
    void refreshDevices();

    /**
     * @brief 把一份取值填到控件上。
     * @param[in] settings 取值（已由 `WpsRecSettingsStore::load()` 规整过）。
     * @note 不含目标与音频设备：那两项要等设备列表枚举完，见 `restoreDeviceSelection()`。
     */
    void applySettings(const WpsRecRecordingSettings& settings);

    /**
     * @brief 按取值恢复录制目标与音频设备。
     * @param[in] settings 取值。
     * @note 设备 id 找不到（换过机器、拔掉了）就保持 `refreshDevices()` 选好的默认项，
     *       不报错——配置里存的是"上次用的那块屏"，不是"必须存在的设备"。
     */
    void restoreDeviceSelection(const WpsRecRecordingSettings& settings);

    /**
     * @brief 把当前面板取值写回配置文件。
     * @return true 表示已落盘。
     * @note 本函数不动提示行：写失败时由调用方决定怎么让人看见（录制开始前写提示行、
     *       关窗时弹一次框），否则提示行会被调用点后面的 `setHint()` 或窗口析构抹掉。
     */
    [[nodiscard]] bool persistSettings();

    /**
     * @brief 按当前音源模式重填设备下拉框。
     * @param[in] preferredId 想保留的设备 id，空表示选"系统默认"。
     */
    void refreshAudioDeviceList(const QString& preferredId = QString());

    /** @brief 目标变了：更新分辨率提示与预览。 */
    void onTargetChanged();

    /** @brief 区域模式变化（选了"自定义区域"或点了"选择区域"）。 */
    void chooseRegion();

    /**
     * @brief 选一个窗口来录（点"选窗口…"）。
     * @note 取当前前台窗口：这是一次显式操作，"点按钮时正对着谁"就是用户的意思。
     *       拿到之后把下拉框切到"窗口…"那一项并清掉区域，三选一互斥由这里保证。
     */
    void chooseWindow();

    /** @brief 用当前目标抓一帧，显示在预览区。 */
    void refreshPreview();

    /** @brief 抓一帧存成 PNG。 */
    void takeScreenshot();

    void startRecording();
    void stopRecording();
    void togglePause();
    void browseForDirectory();
    void openOutputFolder();
    void showPlayer();
    void openRecordingFromDisk();
    /** @brief 从托盘/悬浮条把窗口叫回来。 */
    void restoreWindow();

    /** @brief 建好悬浮条（构造时一次；只建不显示，桌面不会多出窗口）。 */
    void ensureFloatingBar();

    /**
     * @brief 把计时与暂停/继续外观同步到悬浮条。
     * @param[in] state 内核刚回调的状态。
     * @note 必须与窗口是否可见解耦：录制期间窗口是隐藏的，写进"可见才更新"的分支里，
     *       恢复录制那一跳就会被漏掉，悬浮条停在"已暂停"上。
     */
    void syncFloatingBar(port::WpsRecSessionState state);

    /** @brief 真正开始录制（倒计时结束后走到这里）。 */
    void beginRecording();

    /** @brief 倒计时每秒一跳。 */
    void tickCountdown();

    void onStateChanged(port::WpsRecSessionState state);
    void onElapsed(qint64 milliseconds);
    void onMetrics(quint64 frames, quint64 droppedFrames, double fps, quint64 bytes);
    void onFinished(const QString& outputPath);
    void onFailed(const QString& message);

    /** @brief 按状态切换按钮可用性与状态灯。 */
    void applyState(port::WpsRecSessionState state);

    /** @brief 更新"帧/丢帧/体积/帧率"那一行。 */
    void setMetricsText(const QString& text);

    /** @brief 在底部提示行写一句话（截图、预览失败之类的即时反馈）。 */
    void setHint(const QString& text);

    /** @brief 输出目录；界面上为空时返回 HOME 下的默认值。 */
    [[nodiscard]] QString outputDirectory() const;

    /** @brief 把界面上的取值收集成值对象。 */
    [[nodiscard]] WpsRecRecordingSettings collectSettings() const;

    /** @brief 由界面上的取值拼一份录制配置。 */
    [[nodiscard]] config::WpsRecRecordingConfig makeConfig() const;

    /** @brief 当前选择对应的视频轨道配置（预览与截图都用它）。 */
    [[nodiscard]] config::WpsRecVideoTrackConfig currentVideoTrack() const;

    /** @brief 更新分辨率提示（只读：采集端不支持缩放）。 */
    void updateResolutionHint();

    WpsRecSessionController* m_controller{nullptr}; /**< 会话控制器，Qt 父子关系持有。 */
    WpsRecFloatingBar* m_floatingBar{nullptr};      /**< 录制期间的悬浮条。 */
    WpsRecPlayerPage* m_playerPage{nullptr};        /**< 播放器窗口，第一次用时才建。 */
    QSystemTrayIcon* m_tray{nullptr};               /**< 托盘图标，系统没有托盘时为空。 */
    runtime::WpsRecRuntime& m_runtime;              /**< 组合根，不拥有；预览/截图与设备枚举都从它取。 */
    WpsRecSettingsStore m_settingsStore;            /**< 参数持久化；路径由入口给，测试用临时目录。 */

    QComboBox* m_targetCombo{nullptr};      /**< 录制目标：各显示器 + "自定义区域"。 */
    QComboBox* m_fpsCombo{nullptr};          /**< 帧率。 */
    QComboBox* m_qualityCombo{nullptr};      /**< 画质档 / 自定义码率。 */
    QSpinBox* m_bitrateSpin{nullptr};        /**< 自定义码率。 */
    QComboBox* m_audioModeCombo{nullptr};    /**< 音源：无 / 麦克风 / 系统声音。 */
    QComboBox* m_audioDeviceCombo{nullptr};  /**< 音源设备。 */
    QSlider* m_volumeSlider{nullptr};        /**< 增益 0~200%。 */
    QLabel* m_volumeLabel{nullptr};          /**< 增益读数。 */
    QCheckBox* m_cursorCheck{nullptr};       /**< 画面里是否画光标。 */
    QCheckBox* m_clickHighlightCheck{nullptr}; /**< 是否把点击画成光圈。 */
    QSpinBox* m_clickRadiusSpin{nullptr};    /**< 光圈直径（像素）。 */
    QSpinBox* m_clickDurationSpin{nullptr};  /**< 光圈持续时长（毫秒）。 */
    QComboBox* m_countdownCombo{nullptr};    /**< 倒计时秒数。 */
    QComboBox* m_containerCombo{nullptr};    /**< 容器 mp4 / mkv。 */
    QLineEdit* m_templateEdit{nullptr};      /**< 文件名模板。 */
    QLineEdit* m_directoryEdit{nullptr};     /**< 输出目录。 */

    QPushButton* m_browseButton{nullptr};    /**< 选择目录。 */
    QPushButton* m_regionButton{nullptr};    /**< 重新框选区域。 */
    QPushButton* m_windowButton{nullptr};    /**< 选窗口。 */
    QPushButton* m_refreshTargetsButton{nullptr}; /**< 重新枚举设备。 */
    QPushButton* m_previewButton{nullptr};   /**< 刷新预览。 */
    QPushButton* m_startButton{nullptr};     /**< 开始录制。 */
    QPushButton* m_pauseButton{nullptr};     /**< 暂停 / 继续。 */
    QPushButton* m_stopButton{nullptr};      /**< 停止录制。 */
    QPushButton* m_screenshotButton{nullptr}; /**< 截图。 */
    QPushButton* m_openFolderButton{nullptr}; /**< 打开成品所在文件夹。 */
    QPushButton* m_playButton{nullptr};      /**< 播放刚录好的文件。 */

    QLabel* m_previewLabel{nullptr};         /**< 预览区。 */
    QLabel* m_resolutionLabel{nullptr};      /**< 分辨率提示（只读）。 */
    QLabel* m_stateDot{nullptr};             /**< 状态灯。 */
    QLabel* m_stateText{nullptr};            /**< 状态文案。 */
    QLabel* m_elapsedLabel{nullptr};         /**< 计时。 */
    QLabel* m_metricsLabel{nullptr};         /**< 帧数 / 丢帧 / 体积 / 帧率。 */
    QLabel* m_resultLabel{nullptr};          /**< 成品路径。 */
    QLabel* m_hintLabel{nullptr};            /**< 即时提示（截图结果、预览失败等）。 */

    QTimer m_countdownTimer;                 /**< 倒计时节拍。 */
    int m_countdownLeft{0};                  /**< 还剩几秒。 */

    QVector<port::WpsRecDeviceInfo> m_videoDevices; /**< 显示器列表。 */
    QVector<port::WpsRecDeviceInfo> m_audioDevices; /**< 麦克风与回环设备。 */

    QRect m_region;                          /**< 自定义区域（物理像素）。 */
    bool m_regionMode{false};                /**< 目标是否是"自定义区域"。 */

    /**
     * @brief 要录的窗口句柄（十进制字符串，空表示不按窗口录）。
     * @note 与 `m_regionMode` 互斥；两者同时为假时按 `m_targetCombo` 选的那块屏录。
     *       存字符串而不是 HWND：它会进配置文件，而句柄跨进程重启就失效——所以恢复时
     *       只当线索，真正用之前由采集层 `IsWindow()` 复核，失效就明确报错而不是录错东西。
     */
    QString m_windowId;
    /**
     * @brief 正在批量重填目标下拉框。
     * @note 此时 `currentIndexChanged` 是"程序在写"，不是"用户在选"——不能因为重建列表
     *       就弹出区域框选（启动时那次 refreshDevices 会踩到）。
     */
    bool m_loadingTargets{false};

    QString m_lastOutput;                    /**< 最近一次成功的产物路径。 */
    QString m_lastMetricsText;               /**< 最近一组统计文案，收尾结束后要恢复它。 */
    bool m_hiddenByRecording{false};         /**< 窗口是因为录制而隐藏的，结束时该还原。 */

    /**
     * @brief 已确认停止（点过"停止"）或录制已失败、但 finished / failed 还没到。
     *
     * 这期间控制器正在后台线程里收尾（join 采集线程、flush、换封装），录制锁还没放，
     * `start()` 会直接拒绝。所以它同时决定"开始"能不能点、关窗要不要再问一句。
     */
    bool m_teardownPending{false};

    /** @brief 录制期间是否暂停，用于按钮文案与悬浮条。 */
    bool m_paused{false};

    /**
     * @brief 点击热点表（不拥有）与鼠标钩子。
     * @note 表由入口持有：采集源在 `createRuntime()` 时就要拿到它，那时窗口还不存在。
     *       钩子在这里挂/卸——回调必须有消息循环，UI 线程是唯一合适的地方。
     */
    capture::WpsRecClickHotspot& m_clickHotspot;
    std::unique_ptr<capture::WpsRecMouseHook> m_clickHook;
};

} // namespace wpsrec::gui
