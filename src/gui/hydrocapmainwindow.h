#pragma once

/**
 * @file hydrocapmainwindow.h
 * @brief 主窗口：录制目标、预览、参数面板、计时与状态、播放入口。
 *
 * 窗口里没有一行业务逻辑：界面取值怎么翻译成配置写在 `HydrocapRecordingSettings::toConfig()`
 * （可单测），录制怎么走全在 `HydrocapSessionController`。这一层只负责"把状态画出来、
 * 把点击转出去"。
 *
 * 三处与录制内核直接相关、必须留在这里的胶水：
 *   * 点"开始"后先自己把"正在准备…"画出来再调 `start()`——start 在 UI 线程同步跑，
 *     内核那条 Preparing 是排队事件，等它返回才会被处理；
 *   * 录制期间隐藏本窗口（否则它自己会进画面），由托盘与悬浮条负责操作；
 *   * 区域框选返回的是物理像素矩形，直接写进配置。
 */

#include "gui/hydrocapcamera.h"
#include "gui/hydrocapannotation.h"
#include "gui/hydrocapprocessorchain.h"
#include "gui/hydrocapsettingsstore.h"
#include "gui/hydrocappipwindow.h"
#include "capture/hydrocapclickhighlight.h"
#include "hydrocap/config/hydrocaprecordingconfig.h"
#include "hydrocap/media/hydrocapvideoframe.h"
#include "hydrocap/port/ihydrocapdeviceenumerator.h"
#include "hydrocap/port/ihydrocapmediasource.h"
#include "hydrocap/port/ihydrocapsession.h"

#include <QColor>
#include <QImage>
#include <QList>
#include <QMainWindow>
#include <QPointer>
#include <QRect>
#include <QString>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QStringList>
#include <QTimer>
#include <QVector>

#include <memory>
#include <optional>

class QAction;
class QCheckBox;
class QCloseEvent;
class QComboBox;
class QEvent;
class QFormLayout;
class QDialog;
class QHBoxLayout;
class QLabel;
class QLineEdit;
class QMouseEvent;
class QPushButton;
class QScrollArea;
class QSlider;
class QSpinBox;
class QDockWidget;
class QListWidget;
class QListWidgetItem;
class QVBoxLayout;
class QShowEvent;
class QSystemTrayIcon;
class QToolButton;
template <typename T>
class QFutureWatcher;

namespace hydrocap::capture {
class HydrocapMouseHook;
}

namespace hydrocap::runtime {
struct HydrocapRuntime;
}

namespace hydrocap::gui {

class HydrocapClickOverlay;

struct HydrocapGrabbedFrame;

class HydrocapFloatingBar;
class HydrocapFloatingSurface;
class HydrocapPlayerPage;
class HydrocapScreenshotPin;
class HydrocapSessionController;
class HydrocapResolutionRow;
class HydrocapCountdownOverlay;
class HydrocapRegionFrameOverlay;
struct HydrocapRecordingSettings;

/**
 * @brief 冲突项处理提示里给出的那条命令行。
 * @param[in] directory 实际扫描的目录（窗口启动时扫的就是它）。
 * @return 形如 `hydrocap_cli --recover --rename --dir "D:\Videos\hydrocap"`。
 * @note `--dir` 必须写出来：`--recover` 不给 `--dir` 时默认是**当前工作目录**
 *       （`hydrocapliparser.h` 的 `recoveryDirectory{"."}`）。用户照着一条不含目录的命令敲，
 *       扫的是他打开终端时所在的地方，报告 `recovered=0`，那些 `.part` 还留在默认输出目录里。
 * @note 放在这里而不是入口的匿名空间里，同样是为了"只有一份定义"：窗口层测试要断言
 *       命令里带着目录，而 `hydrocapguimain.cpp` 是薄 exe，测试链不进去。
 */
[[nodiscard]] QString recoveryCommandHint(const QString& directory);

/**
 * @brief GUI 的唯一窗口。
 */
class HydrocapMainWindow final : public QMainWindow {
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
    explicit HydrocapMainWindow(runtime::HydrocapRuntime& runtime, HydrocapSettingsStore settingsStore,
                              HydrocapLoadedSettings loaded,
                              capture::HydrocapClickHotspot& clickHotspot,
                              QWidget* parent = nullptr);

    ~HydrocapMainWindow() override;

protected:
    /**
     * @brief 关窗：默认隐藏到托盘（可配置）；真正退出且正在录时先确认。
     * @param[in,out] event 关闭事件。
     */
    void closeEvent(QCloseEvent* event) override;

    /** @brief 窗口显示后补一次预览（构造时还没有可见尺寸，抓不了）。 */
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void changeEvent(QEvent* event) override;
    bool nativeEvent(const QByteArray& eventType, void* message, qintptr* result) override;

    /** @brief 预览标签尺寸变化时重新缩放缓存图（窗口拉大/缩小预览不糊不空）。 */
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    friend class HydrocapCameraPreviewTestAccess;

    /** @brief 录制模式：整屏（某台显示器）/ 区域 / 窗口。 */
    enum class CaptureMode {
        Monitor, /**< 整屏：当前下拉选中的那台显示器。 */
        Region,  /**< 自定义区域；必须先点"选择"框一次。 */
        Window,  /**< 指定窗口；必须先点"选择"选一个。 */
    };
    /** @brief 快捷键录制工具栏选中的目标方式。 */
    enum class HotkeyRecordMode { Full, Region, Window, CurrentConfig };

    void buildUi();
    void buildMenu();
    void buildTray();
    bool registerCaptureShortcuts(const QString& screenshot, const QString& recording,
                                  const QString& inputActivity,
                                  bool initial = false);
    void showQuickCaptureBar(bool recording);
    void showIndependentScreenshot();
    void connectSignals();

    /** @brief 重新枚举显示器与音频设备，尽量保留当前选择。 */
    void refreshDevices();

    /**
     * @brief 把一份取值填到控件上。
     * @param[in] settings 取值（已由 `HydrocapSettingsStore::load()` 规整过）。
     * @note 不含目标与音频设备：那两项要等设备列表枚举完，见 `restoreDeviceSelection()`。
     */
    void applySettings(const HydrocapRecordingSettings& settings);

    /**
     * @brief 按取值恢复录制目标与音频设备。
     * @param[in] settings 取值。
     * @note 设备 id 找不到（换过机器、拔掉了）就保持 `refreshDevices()` 选好的默认项，
     *       不报错——配置里存的是"上次用的那块屏"，不是"必须存在的设备"。
     */
    void restoreDeviceSelection(const HydrocapRecordingSettings& settings);

    /**
     * @brief 把当前面板取值写回配置文件。
     * @return true 表示已落盘。
     * @note 本函数不动提示行：写失败时由调用方决定怎么让人看见（见
     *       `showSaveFailure()`），否则提示行会被调用点后面的 `setHint()` 或窗口析构抹掉。
     */
    [[nodiscard]] bool persistSettings();

    /**
     * @brief 保存配置失败时同时写提示行并弹框。
     * @param[in] title 弹框标题，例如「参数未能保存」「设置未能保存」。
     * @note 只写提示行不够：用户可能正在看录制区域，或者提示行被后续状态覆盖，
     *       看起来就像程序没反应。弹框是同步的，关掉后录制仍按已生效的参数继续。
     */
    void showSaveFailure(const QString& title);

    /**
     * @brief 按当前音源模式重填设备下拉框。
     * @param[in] preferredId 想保留的设备 id，空表示选"系统默认"。
     */
    void refreshAudioDeviceList(const QString& preferredId = QString());

    /** @brief 录制模式变了：只更新状态/按钮/提示，**不主动弹选择器**。 */
    void onTargetChanged();

    /** @brief "选择"按钮：按当前录制模式去框区域或选窗口。 */
    void chooseTarget();

    /** @brief 框选录制区域（区域模式）。 */
    void chooseRegion();

    /**
     * @brief 选一个窗口来录（窗口模式）。
     * @note 取当前前台窗口：这是一次显式操作，"点按钮时正对着谁"就是用户的意思。
     *       拿到之后把下拉框切到"窗口"那一项并清掉区域。
     */
    void chooseWindow();
    [[nodiscard]] quintptr pickCaptureWindow();

    /** @brief 按当前录制模式刷新"选择"按钮的文案/图标/可用性。 */
    void updateTargetModeUi();

    /** @brief 按当前模式/目标/开关同步录制范围提示框的显隐与位置。 */
    void syncRegionFrame();
    /** @brief 返回当前正在使用的窗口目标句柄；非窗口目标返回 0。 */
    [[nodiscard]] quintptr activeTargetWindowHandle() const;
    /** @brief 按当前状态决定是否需要监听目标窗口的位置变化。 */
    void refreshTargetWindowWatch();
    /** @brief 把窗口移动事件合并到一次刷新，避免拖动时每个事件都重排窗口。 */
    void scheduleTargetFollow();
    /** @brief 让范围框、倒计时、录制工具栏与标注层跟上目标窗口的新位置。 */
    void followTargetGeometry();
    [[nodiscard]] QRect mainTargetRect() const;
    [[nodiscard]] QRect hotkeyTargetRect(HotkeyRecordMode mode) const;
    [[nodiscard]] bool hotkeyTargetReady(HotkeyRecordMode mode) const;
    void chooseHotkeyRegion();
    void chooseHotkeyWindow();
    void clearHotkeyOverride();

    /** @brief 预览显示节拍，从采集源读取最新可用帧。 */
    void refreshPreview();
    void presentLatestPreviewFrame(bool recording, bool animateClicks = false);
    void stopPreviewCapture();
    bool previewIsVisible() const;
    void setPreviewInterval(int milliseconds);

    /** @brief 来源配置改变后重新启动预览，合并连续变化。 */
    void schedulePreviewRefresh();

    /** @brief 异步抓一帧存成 PNG；录制中直接取录制链路上的最近一帧。 */
    void takeScreenshot();

    /** @brief 后台截图完成：回到界面线程更新提示。 */
    void onScreenshotFinished();

    /** @brief 后台截图的产物：保存路径或错误文案。 */
    struct ScreenshotOutcome {
        QString path;
        QString error;
    };

    /** @brief 开/关画笔标注：显示覆盖层与工具条，并把笔画接进录制帧。 */
    void toggleAnnotation(bool enabled);

    /** @brief 让覆盖层与工具条贴住当前录制目标；窗口模式下还会跟着窗口走。 */
    void placeAnnotationWindows();

    /** @brief 保持“录制工具栏 > 绘制工具栏 > 标注画布”的窗口层次。 */
    void raiseOverlayStack();

    /** @brief 把主窗口保存的画笔设置同步到覆盖层与工具条。 */
    void syncAnnotationToolbar();

    /** @brief 按设置同步所有可见截图/录屏浮层的 window band。 */
    void syncCaptureWindowBand();

    /** @brief 创建置顶截图贴图窗口并纳入生命周期管理。 */
    void createScreenshotPin(const QImage& image, const QRect& screenRect);

    /** @brief 关闭全部已打开的置顶截图贴图窗口。 */
    void closeAllScreenshotPins();

    /** @brief 按当前活跃贴图数量更新托盘「关闭全部贴图」动作状态。 */
    void updateClosePinsAction();

    void startRecording();
    void stopRecording();
    void togglePause();
    /** @brief 主按钮：没在录时开始；正在录/倒计时时停止。 */
    void onPrimaryButtonClicked();

    /** @brief 主按钮在"开始录制 / 停止"两种外观间切换。 */
    void setPrimaryStopMode(bool stop);
    void browseForDirectory();
    void openOutputFolder();
    void openSettings();
    /** @brief 切换简洁/高级模式并落盘。 */
    void setAdvancedMode(bool advanced);
    void switchProfile(bool advanced);
    void applySourceProfile(const HydrocapRecordingSettings& settings);
    /** @brief 打开录制历史（左侧列表 + 右侧播放器）；选中后播放。 */
    void showRecordingList();
    /** @brief 从主菜单进入剪辑页：有选中录制时带入，没有选中时打开空项目。 */
    void openEditor();
    void openRecordingFromDisk();
    void openRecording(const QString& file);
    /** @brief 从托盘/悬浮条把窗口叫回来。 */
    void restoreWindow();

    /** @brief 建好悬浮条（构造时一次；只建不显示，桌面不会多出窗口）。 */
    void ensureFloatingBar();

    /**
     * @brief 把悬浮条放到录制区域水平居中、区域内部靠上的位置。
     * @note 悬浮条是独立顶层窗口（不挂在主窗口下），所以主窗口最小化/隐藏不会把它收走；
     *       显示前先按当前录制区域摆好，避免它落在上次拖动的位置或屏幕角落。
     */
    void placeFloatingBarInTarget();

    /**
     * @brief 把计时与暂停/继续外观同步到悬浮条。
     * @param[in] state 内核刚回调的状态。
     * @note 必须与窗口是否可见解耦：录制期间窗口是隐藏的，写进"可见才更新"的分支里，
     *       恢复录制那一跳就会被漏掉，悬浮条停在"已暂停"上。
     */
    void syncFloatingBar(port::HydrocapSessionState state);

    /**
     * @brief 在后台线程准备设备、编码器与封装器，完成后回到 UI 线程继续。
     * @note prepare 可能打开摄像头/硬件编码器，耗时没有可靠上界；放在 UI 线程里会把
     *       窗口卡成"未响应"。后台只跑准备，开始录制仍在 UI 线程完成。
     */
    void startPreparing();

    /** @brief 后台 prepare 完成：失败复位，成功进入倒计时或立即开始。 */
    void onPrepareFinished();

    /**
     * @brief 用户从菜单/托盘请求退出：关窗，并在窗口隐藏时也真正结束进程。
     * @note 主窗口隐藏（录制时最小化到托盘）时 QWidget::close() 不会触发
     *       lastWindowClosed，必须由这里显式退出事件循环。
     */
    void quitApplication();

    /** @brief prepare 成功后的公共收尾：清零计时、收窗口、倒计时/立即开始。 */
    void continueAfterPrepare();

    /** @brief 真正开始录制（倒计时结束后走到这里，调用前必须已经 prepare 成功）。 */
    void beginRecording();

    /** @brief 按"开始时"设置把主窗口最小化/隐藏/排除出捕获。 */
    void enterRecordingWindowState();

    /** @brief 保存结束后恢复窗口（取消最小化、清 WDA、从托盘叫回）。 */
    void restoreWindowAfterRecording();

    /**
     * @brief 点"停止"当下就把主窗口放回用户面前，不等保存结束。
     * @note 不清 `WDA_EXCLUDEFROMCAPTURE`：采集线程可能还没 join 完，此刻让窗口可被
     *       捕获，保存前最后几帧会把刚冒出来的主窗口录进画面里。
     */
    void bringWindowBackForSaving();

    /** @brief 倒计时叠加层要对准的矩形（逻辑坐标）。 */
    [[nodiscard]] QRect countdownTargetRect() const;

    /** @brief 倒计时每秒一跳。 */
    void tickCountdown();

    /**
     * @brief 用 `SetWinEventHook` 盯着窗口目标的位置变化。
     * @note 窗口被拖动/缩放时，范围框、倒计时、悬浮条都必须跟着走；只在窗口目标
     *       存在且需要显示时才挂。用进程外钩子而不是轮询：窗口移动是用户动作，
     *       事件到了才重算，不会每 100ms 空转一次。
     */
    void startCountdownWindowWatch();

    /** @brief 摘掉窗口位置钩子；幂等，倒计时结束/取消/关窗都走这里。 */
    void stopCountdownWindowWatch();

    /**
     * @brief 收到目标窗口的位置变化事件后，安排一次跟随刷新。
     * @param[in] window 事件里的 HWND（按整数传，头文件不引入 windows.h）。
     * @note 由 WinEvent 回调通过元对象系统排队调用，保证落在 GUI 线程。
     */
    Q_INVOKABLE void onCountdownWindowMoved(qulonglong window);

    void onStateChanged(port::HydrocapSessionState state);
    void onElapsed(qint64 milliseconds);
    void onMetrics(quint64 frames, quint64 droppedFrames, double fps, quint64 bytes);
    void onFinished(const QString& outputPath);
    void onFailed(const QString& message);

    /** @brief 按状态切换按钮可用性与状态灯。 */
    void applyState(port::HydrocapSessionState state);

    /** @brief 更新"帧/丢帧/体积/帧率"那一行。 */
    void setMetricsText(const QString& text);

    /** @brief 在底部提示行写一句话（截图、预览失败之类的即时反馈）。 */
    void setHint(const QString& text);

    /** @brief 输出目录；界面上为空时返回 HOME 下的默认值。 */
    [[nodiscard]] QString outputDirectory() const;

    /** @brief 把界面上的取值收集成值对象。 */
    [[nodiscard]] HydrocapRecordingSettings collectSettings() const;

    /** @brief 由界面上的取值拼一份录制配置。 */
    [[nodiscard]] config::HydrocapRecordingConfig makeConfig() const;

    /** @brief 当前选择对应的视频轨道配置（预览与截图都用它）。 */
    [[nodiscard]] config::HydrocapVideoTrackConfig currentVideoTrack() const;

    /** @brief 创建画中画合成器对象但不打开设备；prepare 前用它把处理器放进配置。 */
    void ensureCameraOverlay();

    /** @brief 按当前设置启动画中画合成器；不可用时只提示，不阻断录制。 */
    [[nodiscard]] bool startCameraOverlay();

    /** 按当前设置建立/销毁屏幕上的画中画预览窗口。 */
    void syncPipWindow();

    /** 预览窗口被拖动/缩放后，把归一化位置写回画中画参数并持久化。 */
    void onPipGeometryEdited();

    /** @brief 停止并释放摄像头；重复调用安全。 */
    void stopCameraOverlay();

    /** @brief 更新分辨率提示（只读：采集端不支持缩放）。 */
    void updateResolutionHint();

    HydrocapSessionController* m_controller{nullptr}; /**< 会话控制器，Qt 父子关系持有。 */
    HydrocapFloatingBar* m_floatingBar{nullptr};      /**< 录制期间的悬浮条。 */
    std::unique_ptr<HydrocapFloatingSurface> m_quickCaptureBar;
    std::unique_ptr<QDialog> m_independentScreenshot;
    QString m_screenshotShortcut;
    QString m_recordingShortcut;
    QString m_inputActivityShortcut{QStringLiteral("Ctrl+Shift+F12")};
    HydrocapPlayerPage* m_playerPage{nullptr};        /**< 播放器窗口，第一次用时才建。 */
    QSystemTrayIcon* m_tray{nullptr};               /**< 托盘图标，系统没有托盘时为空。 */
    runtime::HydrocapRuntime& m_runtime;              /**< 组合根，不拥有；预览/截图与设备枚举都从它取。 */
    HydrocapSettingsStore m_settingsStore;            /**< 参数持久化；路径由入口给，测试用临时目录。 */
    HydrocapRecordingSettings m_inactiveSources;
    bool m_inheritFullSources{false};
    QHBoxLayout* m_sourceRow{nullptr};

    QComboBox* m_targetCombo{nullptr};      /**< 录制目标：各显示器 + "自定义区域"。 */
    HydrocapResolutionRow* m_resolutionRow{nullptr}; /**< 录制分辨率预设/自定义。 */
    QFormLayout* m_paramsForm{nullptr};     /**< 参数面板表单；简洁模式按行隐藏。 */
    QHBoxLayout* m_volumeRow{nullptr};      /**< 增益行（简洁模式隐藏）。 */
    QHBoxLayout* m_clickRow{nullptr};       /**< 光圈半径/时长行（简洁模式隐藏）。 */
    QHBoxLayout* m_directoryRow{nullptr};   /**< 保存目录行（简洁模式隐藏）。 */
    QComboBox* m_fpsCombo{nullptr};          /**< 帧率。 */
    QComboBox* m_qualityCombo{nullptr};      /**< 画质档 / 自定义码率。 */
    QSpinBox* m_bitrateSpin{nullptr};        /**< 自定义码率。 */
    /** 待编码队列内存上限（MB），0 = 不限制；主窗口没有控件，值来自设置对话框。 */
    int m_queueMemoryLimitMb{0};
    QComboBox* m_audioModeCombo{nullptr};    /**< 音源：无 / 麦克风 / 系统声音 / 两者混音。 */
    QComboBox* m_audioDeviceCombo{nullptr};  /**< 音源设备；混音时是麦克风那一路。 */
    QComboBox* m_audioDevice2Combo{nullptr}; /**< 混音第二路（系统回环）设备；非混音时隐藏。 */
    QSlider* m_volumeSlider{nullptr};        /**< 增益 0~200%。 */
    QLabel* m_volumeLabel{nullptr};          /**< 增益读数。 */
    QCheckBox* m_cursorCheck{nullptr};       /**< 画面里是否画光标。 */
    QCheckBox* m_regionFrameCheck{nullptr};  /**< 是否显示录制区域提示框。 */
    QComboBox* m_backendCombo{nullptr};      /**< 抓取方式：自动 / GDI / DXGI。 */
    QComboBox* m_encoderCombo{nullptr};      /**< 编码方式：自动 / 软件 / 硬件。 */
    QCheckBox* m_clickHighlightCheck{nullptr}; /**< 是否把点击画成光圈。 */
    QSpinBox* m_clickRadiusSpin{nullptr};    /**< 光圈外圈半径（像素）。 */
    QSpinBox* m_clickDurationSpin{nullptr};  /**< 光圈持续时长（毫秒）。 */
    QPushButton* m_clickColorButton{nullptr};       /**< 光圈主色色块。 */
    QPushButton* m_clickShadowColorButton{nullptr}; /**< 光圈阴影色色块。 */
    QColor m_clickColor;                            /**< 主色（环本身）。 */
    QColor m_clickShadowColor;                      /**< 阴影色（衬在环背后）。 */
    QComboBox* m_countdownCombo{nullptr};    /**< 倒计时秒数。 */
    QComboBox* m_containerCombo{nullptr};    /**< 容器 mp4 / mkv。 */
    QLineEdit* m_templateEdit{nullptr};      /**< 文件名模板。 */
    QLineEdit* m_directoryEdit{nullptr};     /**< 输出目录。 */

    QPushButton* m_browseButton{nullptr};    /**< 选择目录。 */
    QPushButton* m_selectButton{nullptr};    /**< "选择"：按模式框区域或选窗口。 */
    QPushButton* m_refreshTargetsButton{nullptr}; /**< 重新枚举设备。 */
    QPushButton* m_startButton{nullptr};     /**< 开始 / 停止（录制中变成停止）。 */
    QPushButton* m_pauseButton{nullptr};     /**< 暂停 / 继续；只在录制/暂停时显示。 */
    QPushButton* m_screenshotButton{nullptr}; /**< 截图。 */
    QFutureWatcher<ScreenshotOutcome>* m_screenshotWatcher{nullptr};
    bool m_screenshotInFlight{false};
    QFutureWatcher<QString>* m_prepareWatcher{nullptr};
    bool m_prepareInFlight{false};
    bool m_quitAfterPrepare{false};
    QVBoxLayout* m_workspaceLayout{nullptr};
    QDockWidget* m_sourcesDock{nullptr};
    struct SourceLayer;
    enum class SourceKind { Screen, Microphone, SystemAudio, Camera, Cursor, Click, Text, Image, Drawing };
    bool sourceHidden(SourceKind kind, qsizetype layer = -1) const;
    bool sourceLocked(SourceKind kind, qsizetype layer = -1) const;
    bool sourceKindHidden(SourceKind kind) const;
    QString sourceKindKey(SourceKind kind) const;
    SourceKind sourceKindFromKey(const QString& key, bool* ok = nullptr) const;
    QString sourceDefaultName(SourceKind kind) const;
    bool sourceIsLayerKind(SourceKind kind) const;
    void setSourceState(SourceKind kind, qsizetype layer, bool lock, bool enabled,
                        bool commit = true);
    QListWidgetItem* selectedSourceItem() const;
    QList<std::pair<SourceKind, qsizetype>> selectedSources() const;
    void removeSource(SourceKind kind, qsizetype layer);
    void updateSourceActions();
    HydrocapRecordingSettings effectiveRecordingSettings() const;
    void applySourceInputEffects(config::HydrocapVideoTrackConfig& video, const SourceLayer* screen) const;
    void refreshSourceList();
    void addSource(SourceKind kind, qsizetype layerIndex = -1);
    void editSelectedSource();
    void editScreenSource();
    void openSettingsPage(std::optional<SourceKind> source);
    void removeSelectedSource();
    struct SourceSpec {
        SourceKind kind;
        qsizetype layer;
    };
    [[nodiscard]] QList<SourceSpec> sourceSpecs() const;
    [[nodiscard]] QStringList sourceOrderTokens() const;
    void loadSourceOrder(const QStringList& tokens);
    void reconcileSourceOrder();
    void selectSourceSpec(const SourceSpec& spec);
    void moveSourceRow(int from, int to);
    [[nodiscard]] bool sourceBaseEnabled(SourceKind kind) const;
    QList<HydrocapSourceLayerVisual> sourceLayerVisuals() const;
    HydrocapSourceLayerVisual sourceVisual(const SourceLayer& layer) const;
    static QJsonObject screenTarget(const config::HydrocapVideoTrackConfig& video);
    static void applyScreenTarget(config::HydrocapVideoTrackConfig& video, const QJsonObject& target);
    bool screenSourceMatchesInput(const SourceLayer& layer) const;
    const SourceLayer* screenInputLayer() const;
    void migrateScreenSource();
    void migrateInputEffectBindings();
    void syncPreviewLayers();
    void selectPreviewLayer(qsizetype index);
    void selectPreviewSource(SourceKind kind);
    SourceKind selectedPreviewSource() const;
    void showPreviewSourceMenu(SourceKind kind, const QPoint& globalPosition);
    bool handlePreviewBoxDrag(const QMouseEvent& event);
    bool startGroupDrag(const QPointF& point, int handle = -1);
    bool handleGroupDrag(const QMouseEvent& event);
    void showPreviewLayerMenu(qsizetype index, const QPoint& globalPosition);
    void editLayerPlacement(qsizetype index);
    void savePreviewLayers();
    void ensurePreviewDrawing();
    void setPreviewDrawingEditing(bool editing);
    void syncPreviewDrawingGeometry();
    void syncPreviewDrawingToolbar();
    void migrateCameraSource();
    void migrateLegacySourceRows();
    bool recordingClickEnabled() const;
    void syncCameraSources(bool fullSources) const;
    HydrocapCameraOptions cameraSourceOptions(const SourceLayer& layer) const;
    bool applyCameraLayerPlacement(qsizetype index, const QRectF& bounds, const QRectF& canvas);
    class ScreenSourceFeed;
    void editScreenLayer(qsizetype index);
    void refreshScreenSources(bool enabled);
    void stopScreenSources();
    std::vector<std::pair<qsizetype, std::shared_ptr<ScreenSourceFeed>>> m_screenSources;
    bool m_screenSourcesDirty{true};
    bool startCameraSources(bool primary);
    void refreshPreviewCamera();
    void stopPreviewCamera();
    void stopExtraCameraSources();
    bool handlePreviewPointer(QEvent* event);
    QListWidget* m_sourcesList{nullptr};
    QPushButton* m_editSourceButton{nullptr};
    QPushButton* m_removeSourceButton{nullptr};
    quint32 m_hiddenSources{0};
    quint32 m_lockedSources{0};
    struct SourceLayer {
        QString name;
        QImage image;
        SourceKind kind;
        QString value;
        std::optional<QPointF> position;
        qreal scale{1.0};
        qreal rotation{0.0};
        QString fontFamily;
        QColor textColor{Qt::white};
        bool bold{false};
        bool textBackground{true};
        bool hidden{false};
        bool locked{false};
        HydrocapSourceAppearance appearance;
        bool drawingLocked{false};
        QString id;
    };
    QJsonObject sourceLayerConfig(const SourceLayer& layer) const;
    SourceLayer makeExtraSource(SourceKind kind) const;
    void editExtraSource(qsizetype layerIndex);
    qsizetype m_drawingEditLayer{-1};
    QStringList m_savedPrimaryDrawing;
    QList<SourceLayer> m_sourceLayers;
    mutable std::optional<config::HydrocapCanvasPlacement> m_recordingCapturePlacement;
    mutable std::function<bool(int, int)> m_recordingCaptureVisible;
    bool m_screenSourceEnabled{true};
    QList<SourceSpec> m_sourceOrder;
    int m_dragSourceRow{-1};
    bool m_sourcesVisible{true};
    QScrollArea* m_paramsScroll{nullptr};
    QDialog* m_screenSourceEditor{nullptr};
    QPushButton* m_openFolderButton{nullptr}; /**< 打开保存目录；不依赖是否已有成品。 */
    QPushButton* m_settingsButton{nullptr};  /**< 打开设置窗口。 */
    QPushButton* m_recordingListButton{nullptr}; /**< 打开录制历史。 */
    QPushButton* m_editorButton{nullptr};        /**< 打开剪辑窗口。 */
    QToolButton* m_modeButton{nullptr};      /**< 简洁/高级模式切换。 */

    QWidget* m_previewBox{nullptr};
    HydrocapCountdownOverlay* m_countdownOverlay{nullptr}; /**< 录制区域上的倒计时。 */
    HydrocapRegionFrameOverlay* m_regionFrameOverlay{nullptr}; /**< 录制范围提示框。 */
    bool m_regionFrameVisible{true};                      /**< 是否显示录制范围提示框。 */
    QColor m_countdownBackground{255, 255, 255};        /**< 倒计时叠层背景色（默认白色）。 */

    class PreviewCanvas;
    PreviewCanvas* m_previewLabel{nullptr};
    qsizetype m_dragLayer{-1};
    enum class LayerDragMode { Move, Resize, Rotate };
    LayerDragMode m_layerDragMode{LayerDragMode::Move};
    QPointF m_layerDragOffset;
    QRectF m_layerDragStartBounds;
    QPointF m_layerDragAnchor;
    QPointF m_layerDragStartPoint;
    qreal m_layerDragStartScale{1.0};
    qreal m_layerDragStartRotation{0.0};
    bool m_layerDragChanged{false};
    struct PreviewBoxDrag {
        SourceKind source;
        QRectF bounds;
        QPointF press;
        int corner{-1};
        bool changed{false};
        std::vector<HydrocapAnnotationStroke> strokes;
        qsizetype layer{-1};
    };
    std::optional<PreviewBoxDrag> m_previewBoxDrag;
    struct GroupDragItem {
        SourceKind kind;
        qsizetype layer;
        QRectF bounds;
        qreal scale{1.0};
        qreal rotation{0.0};
    };
    struct GroupDrag {
        QList<GroupDragItem> items;
        QPointF press;
        QRectF bounds;
        int handle{-1};
        std::vector<HydrocapAnnotationStroke> strokes;
        bool changed{false};
    };
    std::optional<GroupDrag> m_groupDrag;
    QRectF m_screenPlacement{0, 0, 1, 1};
    bool m_previewSnapping{true};
    bool m_previewOverlapSnapping{false};
    HydrocapPreviewBackend m_previewBackend{HydrocapPreviewBackend::Gpu};
    std::optional<media::HydrocapVideoFrame> m_lastPreviewFrame;
    QElapsedTimer m_previewVisibilityClock;
    bool m_previewVisible{false};
    QTimer* m_previewRefreshTimer{nullptr};
    QFutureWatcher<HydrocapGrabbedFrame>* m_previewWatcher{nullptr};
    class PreviewFrameSink;
    std::unique_ptr<port::IHydrocapVideoSource> m_previewSource;
    std::unique_ptr<PreviewFrameSink> m_previewTap;
    bool m_previewInFlight{false};
    quint64 m_previewRevision{0};
    quint64 m_previewJobRevision{0};
    bool m_previewJobShowsRecording{false};
    QSize m_previewJobSourceSize;
    bool m_previewDrawingEnabled{false};
    bool m_previewDrawingEditing{false};
    HydrocapAnnotationOverlay* m_previewDrawing{nullptr};
    HydrocapAnnotationToolbar* m_previewDrawingToolbar{nullptr};
    bool m_previewDrawingToolbarPositioned{false};
    bool m_previewCameraActive{false};
    bool m_previewCameraAttempted{false};
    QLabel* m_resolutionLabel{nullptr};      /**< 分辨率提示（只读）。 */
    QLabel* m_stateDot{nullptr};             /**< 状态灯。 */
    QLabel* m_stateText{nullptr};            /**< 状态文案。 */
    QLabel* m_elapsedLabel{nullptr};         /**< 计时。 */
    QLabel* m_metricsLabel{nullptr};         /**< 帧数 / 丢帧 / 体积 / 帧率。 */
    bool m_recordInputActivity{false};
    QLabel* m_hintLabel{nullptr};            /**< 即时提示（截图结果、预览失败等）。 */

    QTimer m_countdownTimer;                 /**< 倒计时刷新节拍。 */
    QTimer m_targetFollowTimer;              /**< 目标窗口移动事件的合并刷新定时器。 */
    QElapsedTimer m_countdownClock;          /**< 倒计时起点；按真实经过时间算剩余秒数。 */
    int m_countdownTotal{0};                 /**< 本次倒计时总秒数。 */
    int m_countdownLeft{0};                  /**< 还剩几秒。 */
    quintptr m_countdownWindowHook{0};       /**< 窗口位置 WinEvent 钩子。 */
    quintptr m_countdownWatchedWindow{0};    /**< 当前钩子盯着的窗口句柄。 */

    QVector<port::HydrocapDeviceInfo> m_videoDevices; /**< 显示器列表。 */
    QVector<port::HydrocapDeviceInfo> m_audioDevices; /**< 麦克风与回环设备。 */

    QRect m_region;                          /**< 自定义区域（物理像素）。 */
    CaptureMode m_captureMode{CaptureMode::Monitor}; /**< 当前录制模式。 */

    /**
     * @brief 要录的窗口句柄（十进制字符串，空表示窗口模式下还没选）。
     * @note 只在窗口模式下有意义；区域/整屏模式下为空。存字符串而不是 HWND：
     *       它会进配置文件，而句柄跨进程重启就失效——所以恢复时只当线索，
     *       真正用之前由 `IsWindow()` 复核，失效就明确要求重选。
     */
    QString m_windowId;
    /**
     * @brief 正在批量重填目标下拉框。
     * @note 此时 `currentIndexChanged` 是"程序在写"，不是"用户在选"——不能因为重建列表
     *       就弹提示，更不能弹选择器（启动时那次 refreshDevices 会踩到）。
     */
    bool m_loadingTargets{false};

    QString m_lastOutput;                    /**< 最近一次成功的产物路径。 */
    QString m_lastMetricsText;               /**< 最近一组统计文案，保存结束后要恢复它。 */
    bool m_hiddenByRecording{false};         /**< 窗口是因为录制而隐藏的，结束时该还原。 */
    /**
     * @brief 本次录制是否已经执行过"收起窗口 + 显示悬浮条"。
     * @note 倒计时开始前就收窗口，beginRecording() 不能再收一次：重复调用会把用户
     *       刚拖动过的悬浮条重新摆回目标区域，也会让 minimize-to-tray 多走一次 hide()。
     */
    bool m_recordingWindowStateEntered{false};
    bool m_floatingBarUserPositioned{false}; /**< 本次录制用户手动拖过悬浮条，不再自动跟随。 */
    bool m_excludedFromCapture{false};       /**< "不最小化"模式下给窗口加了 WDA，保存要清掉。 */
    HydrocapMinimizeMode m_minimizeMode{HydrocapMinimizeMode::Tray}; /**< 开始时窗口去向。 */
    bool m_advancedMode{false};              /**< 当前是否高级模式；默认简洁。 */
    bool m_floatingBarHighBand{false};       /**< 截图/录屏浮层使用更高的 window band；字段名沿用旧设置键。 */

    /**
     * @brief 摄像头画中画合成器，第一次启用时创建。
     * @note 存 shared_ptr：`makeConfig()` 会把它放进配置，会话在录制期间也持有一份。
     *       窗口始终持有同一个对象，用来在开始/停止时开关设备。
     */
    std::shared_ptr<HydrocapCameraOverlay> m_camera;
    struct ExtraCamera {
        std::shared_ptr<HydrocapCameraOverlay> overlay;
        qsizetype layer{-1};
        QString deviceId;
        HydrocapCameraOptions options{};
    };
    mutable std::vector<ExtraCamera> m_extraCameras;
    QHash<QString, std::shared_ptr<HydrocapCameraOverlay>> m_cameraCaptures;
    bool m_previewCameraSourcesDirty{true};
    bool m_editingSources{false};
    bool m_cameraEnabled{false};          /**< 是否启用画中画。 */
    QString m_cameraDeviceId;             /**< 摄像头设备 id；空为默认。 */
    HydrocapCameraOptions m_cameraOptions{}; /**< 位置/大小/镜像。 */
    double m_cameraMargin{0.02};           /**< 边距比例，设置里可改但主窗口没有控件。 */

    /** 录制时浮在屏幕上的画中画预览；\cameraPreview\ 打开时才有。 */
    HydrocapPipWindow* m_pipWindow{nullptr};

    /** 预览窗口的穿透状态（穿透后只能从设置里关掉）。 */
    bool m_cameraClickThrough{false};

    /** 是否在屏幕上显示画中画预览（设置项）。 */
    bool m_cameraPreview{false};

    /** @brief 画笔标注覆盖层；第一次打开标注时才创建。 */
    std::shared_ptr<HydrocapAnnotationOverlay> m_annotation;
    /** @brief 标注工具条；与覆盖层同生命周期，独立顶层窗口，层次低于录制悬浮条。 */
    HydrocapAnnotationToolbar* m_annotationToolbar{nullptr};
    /** @brief 窗口录制时每 200ms 把标注层贴回窗口客户区。 */
    QTimer* m_annotationFollowTimer{nullptr};
    HydrocapAnnotationTool m_annotationTool{HydrocapAnnotationTool::Pen};
    QColor m_annotationColor{255, 82, 82};
    int m_annotationWidth{6};
    bool m_annotationActive{false};
    /** @brief 把画中画、标注、截帧取样串成一个处理器交给会话；每次开始录制重建。 */
    mutable std::shared_ptr<HydrocapVideoProcessorChain> m_processorChain;
    /** @brief 录制链路上的最近一帧，截图用它而不是再开一个采集源。 */
    mutable std::shared_ptr<HydrocapFrameTap> m_frameTap;

    /**
     * @brief 已确认停止（点过"停止"）或录制已失败、但 finished / failed 还没到。
     *
     * 这期间控制器正在后台线程里保存（join 采集线程、flush、换封装），录制锁还没放，
     * `start()` 会直接拒绝。所以它同时决定"开始"能不能点、关窗要不要再问一句。
     */
    bool m_teardownPending{false};
    HotkeyRecordMode m_hotkeyRecordMode{HotkeyRecordMode::Full};
    QRect m_hotkeyRegion;          /**< 快捷键录屏区域的物理坐标。 */
    QString m_hotkeyWindowId;      /**< 快捷键录屏窗口句柄。 */
    int m_hotkeyScreenIndex{0};    /**< 快捷键全屏录制的显示器序号。 */
    bool m_hotkeyOverrideActive{false}; /**< 本次快捷键录制使用独立目标/非完整配置。 */
    bool m_quickBarStartPending{false}; /**< 当前这次 startRecording 是否由快捷键工具栏发起。 */
    bool m_hotkeyBarRecording{false};   /**< 正在录制/准备中的这一轮由快捷键工具栏发起。 */
    bool m_quitRequested{false};   /**< 显式退出，关闭按钮不再隐藏到托盘。 */
    bool m_closeToTray{true};      /**< 点击关闭按钮时隐藏到托盘。 */

    /** @brief 录制期间是否暂停，用于按钮文案与悬浮条。 */
    bool m_paused{false};

    /**
     * @brief 点击热点表（不拥有）与鼠标钩子。
     * @note 表由入口持有：采集源在 `createRuntime()` 时就要拿到它，那时窗口还不存在。
     *       钩子在这里挂/卸——回调必须有消息循环，UI 线程是唯一合适的地方。
     */
    capture::HydrocapClickHotspot& m_clickHotspot;
    std::unique_ptr<capture::HydrocapMouseHook> m_previewClickHook;
    std::unique_ptr<capture::HydrocapMouseHook> m_clickHook;
    std::unique_ptr<HydrocapClickOverlay> m_clickOverlay;
    QList<QPointer<HydrocapScreenshotPin>> m_screenshotPins;
    QAction* m_trayClosePinsAction{nullptr};
    bool m_showClickHighlightOnScreen{false};
    int m_clickHighlightWidth{0};
};

} // namespace hydrocap::gui
