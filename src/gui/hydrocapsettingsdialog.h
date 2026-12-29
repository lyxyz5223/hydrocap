#pragma once

/**
 * @file hydrocapsettingsdialog.h
 * @brief 独立的录制设置窗口。
 *
 * 主窗口的简洁模式只留"跟本次录制强相关"的几项；帧率、画质、音源、抓取/编码方式、
 * 输出模板这些东西放进这里。它编辑的是一份 `HydrocapRecordingSettings` 副本，
 * 点"确定"后由主窗口统一 apply + 落盘——设置窗口自己不写文件，避免两个写入口。
 */

#include "gui/hydrocapsettings.h"
#include "hydrocap/port/ihydrocapdeviceenumerator.h"

#include <QDialog>
#include <QElapsedTimer>
#include <QVector>

class QCheckBox;
class QComboBox;
class QLabel;
class QKeySequenceEdit;
class QLineEdit;
class QPushButton;
class QSlider;
class QSpinBox;
class QTimer;

namespace hydrocap::runtime {
struct HydrocapRuntime;
}

namespace hydrocap::gui {

class HydrocapResolutionRow;

/**
 * @brief 录制设置对话框。
 */
class HydrocapSettingsDialog final : public QDialog {
    Q_OBJECT

public:
    /**
     * @brief 构造并填入一份取值。
     * @param[in] runtime  组合根，只借它的设备枚举器填音频设备。
     * @param[in] settings 当前取值。
     * @param[in] parent   Qt 父对象。
     */
    HydrocapSettingsDialog(runtime::HydrocapRuntime& runtime,
                        const HydrocapRecordingSettings& settings,
                        QWidget* parent = nullptr);

    /**
     * @brief 取编辑后的取值。
     * @return 值对象；未点"确定"时调用方不该使用。
     */
    [[nodiscard]] HydrocapRecordingSettings settings() const;

    enum class Module { Microphone, SystemAudio, Camera, Cursor, Click };
    void showModule(Module module);
    void showGlobalSettings();

private:
    QCheckBox* m_inheritSources{nullptr};
    void buildUi();
    [[nodiscard]] HydrocapRecordingSettings collect() const;

    /** @brief 音源模式变化：按麦克风/回环重填设备列表。 */
    void onAudioModeChanged();

    /** @brief 按当前音源模式重填设备下拉。 */
    void refreshAudioDeviceList(const QString& preferredId = QString());

    /** @brief 选倒计时背景色并刷新色块。 */
    void chooseCountdownBackground();

    /** @brief 选光圈主色并刷新色块。 */
    void chooseClickColor();

    /** @brief 选光圈阴影色并刷新色块。 */
    void chooseClickShadowColor();
    void editClickColor(QColor& color, QPushButton* button, const QString& role);
    void updateClickPreview();

    runtime::HydrocapRuntime& m_runtime; /**< 设备枚举来源，不拥有。 */
    HydrocapRecordingSettings m_initial; /**< 构造时的取值；保留不在这里编辑的字段。 */
    QKeySequenceEdit* m_screenshotShortcut{nullptr};
    QKeySequenceEdit* m_recordingShortcut{nullptr};
    QKeySequenceEdit* m_inputActivityShortcut{nullptr};
    QVector<port::HydrocapDeviceInfo> m_audioDevices; /**< 枚举到的音频设备。 */

    HydrocapResolutionRow* m_resolution{nullptr};
    QComboBox* m_fpsCombo{nullptr};
    QComboBox* m_qualityCombo{nullptr};
    QSpinBox* m_bitrateSpin{nullptr};
    QSpinBox* m_queueMemorySpin{nullptr};
    QComboBox* m_countdownCombo{nullptr};
    QPushButton* m_countdownColorButton{nullptr};
    QColor m_countdownBackground;
    QComboBox* m_containerCombo{nullptr};
    QComboBox* m_minimizeCombo{nullptr};

    QComboBox* m_audioModeCombo{nullptr};
    QComboBox* m_audioDeviceCombo{nullptr};
    QComboBox* m_audioDevice2Combo{nullptr}; /**< 混音第二路（系统回环）设备。 */
    QSlider* m_volumeSlider{nullptr};
    QLabel* m_volumeLabel{nullptr};
    QCheckBox* m_cursorCheck{nullptr};

    QCheckBox* m_inputActivityCheck{nullptr};
    QCheckBox* m_closeToTrayCheck{nullptr};
    QCheckBox* m_clickHighlightCheck{nullptr};
    QCheckBox* m_clickOnScreenCheck{nullptr};
    QWidget* m_clickOptions{nullptr};
    QLabel* m_clickPreview{nullptr};
    QTimer* m_clickPreviewTimer{nullptr};
    QElapsedTimer m_clickPreviewClock;
    QSpinBox* m_clickRadiusSpin{nullptr};
    QSpinBox* m_clickWidthSpin{nullptr};
    QSpinBox* m_clickDurationSpin{nullptr};
    QPushButton* m_clickColorButton{nullptr};       /**< 光圈主色色块。 */
    QPushButton* m_clickShadowColorButton{nullptr}; /**< 光圈阴影色色块。 */
    QColor m_clickColor;                            /**< 主色（环本身）。 */
    QColor m_clickShadowColor;                      /**< 阴影色（衬在环背后）。 */
    QComboBox* m_backendCombo{nullptr};
    QComboBox* m_encoderCombo{nullptr};

    QCheckBox* m_cameraCheck{nullptr};
    QComboBox* m_cameraDeviceCombo{nullptr};
    QComboBox* m_cameraCornerCombo{nullptr};
    QSpinBox* m_cameraScaleSpin{nullptr};
    QCheckBox* m_cameraMirrorCheck{nullptr};
    QCheckBox* m_cameraPreviewCheck{nullptr};      /**< 录制时在屏幕上显示画中画。 */
    QCheckBox* m_cameraClickThroughCheck{nullptr}; /**< 画中画窗口鼠标穿透。 */

    QCheckBox* m_highBandCheck{nullptr}; /**< 实验：悬浮条压过任务栏。 */
    QCheckBox* m_previewSnappingCheck{nullptr};
    QCheckBox* m_previewOverlapSnappingCheck{nullptr};
    QComboBox* m_previewBackendCombo{nullptr}; /**< 主界面预览后端偏好。 */

    QLineEdit* m_directoryEdit{nullptr};
    QLineEdit* m_templateEdit{nullptr};
    QPushButton* m_browseButton{nullptr};
};

} // namespace hydrocap::gui
