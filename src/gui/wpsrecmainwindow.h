#pragma once

/**
 * @file wpsrecmainwindow.h
 * @brief 主窗口：B4 要求的四件事——开始录制、停止录制、录制计时、状态提示。
 *
 * 窗口里没有一行业务逻辑：配置怎么拼写在 `makeConfig()`，录制怎么走全在
 * `WpsRecSessionController`。这一层只负责"把状态画出来、把点击转出去"。
 */

#include "wpsrec/config/wpsrecrecordingconfig.h"
#include "wpsrec/port/iwpsrecsession.h"

#include <QMainWindow>
#include <QString>

class QCloseEvent;
class QLabel;
class QLineEdit;
class QPushButton;

namespace wpsrec::runtime {
struct WpsRecRuntime;
}

namespace wpsrec::gui {

class WpsRecSessionController;

/**
 * @brief 默认输出目录：`<视频库>/wpsrecorder`。
 * @return 目录路径；取不到视频库时退回用户主目录。
 * @note 启动时的 `.part` 扫描也用它，所以放在头里而不是窗口的匿名空间里——
 *       同一份"默认放哪儿"只能有一个定义。
 */
[[nodiscard]] QString defaultOutputDirectory();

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
     * @param[in] runtime 组合根，必须活过窗口。
     * @param[in] parent  Qt 父对象。
     */
    explicit WpsRecMainWindow(runtime::WpsRecRuntime& runtime, QWidget* parent = nullptr);

    ~WpsRecMainWindow() override;

protected:
    /**
     * @brief 关窗：正在录就先问一句，确认后同步收尾再退出。
     * @param[in,out] event 关闭事件。
     */
    void closeEvent(QCloseEvent* event) override;

private:
    void buildUi();
    void connectSignals();

    void startRecording();
    void stopRecording();
    void browseForDirectory();
    void openOutputFolder();

    void onStateChanged(port::WpsRecSessionState state);
    void onElapsed(qint64 milliseconds);
    void onMetrics(quint64 frames, quint64 droppedFrames, double fps, quint64 bytes);
    void onFinished(const QString& outputPath);
    void onFailed(const QString& message);

    /** @brief 按状态切换按钮可用性与状态灯。 */
    void applyState(port::WpsRecSessionState state);

    /** @brief 输出目录；界面上为空时返回 HOME 下的默认值。 */
    [[nodiscard]] QString outputDirectory() const;

    /** @brief 由界面上的取值拼一份录制配置。 */
    [[nodiscard]] config::WpsRecRecordingConfig makeConfig() const;

    WpsRecSessionController* m_controller{nullptr}; /**< 会话控制器，Qt 父子关系持有。 */

    QLineEdit* m_directoryEdit{nullptr};   /**< 输出目录。 */
    QPushButton* m_browseButton{nullptr};  /**< 选择目录。 */
    QPushButton* m_startButton{nullptr};   /**< 开始录制。 */
    QPushButton* m_stopButton{nullptr};    /**< 停止录制。 */
    QPushButton* m_openFolderButton{nullptr}; /**< 打开成品所在文件夹。 */
    QLabel* m_stateDot{nullptr};           /**< 状态灯。 */
    QLabel* m_stateText{nullptr};          /**< 状态文案。 */
    QLabel* m_elapsedLabel{nullptr};       /**< 计时。 */
    QLabel* m_metricsLabel{nullptr};       /**< 帧数 / 丢帧 / 体积 / 帧率。 */
    QLabel* m_resultLabel{nullptr};        /**< 成品路径。 */

    QString m_lastOutput;                  /**< 最近一次成功的产物路径。 */
    QString m_lastMetricsText;             /**< 最近一组统计文案，收尾结束后要恢复它。 */
    /**
     * @brief 已确认停止（点过"停止"）或录制已失败、但 finished / failed 还没到。
     *
     * 这期间控制器正在后台线程里收尾（join 采集线程、flush、换封装），录制锁还没放，
     * `start()` 会直接拒绝。所以它同时决定"开始"能不能点、关窗要不要再问一句。
     */
    bool m_teardownPending{false};
};

} // namespace wpsrec::gui
