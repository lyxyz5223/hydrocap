#pragma once

/**
 * @file wpsrecsettings.h
 * @brief 参数面板的取值模型，以及"界面取值 → 录制配置"的唯一映射。
 *
 * 为什么单独拿出来而不是塞在窗口里：这张映射表是**能测的逻辑**——"选了系统回环就该把
 * loopback 置真、音源为 none 就该整条轨道关掉、区域没勾就不该写 regionEnabled"这类
 * 判断一旦写错，产物就是静音的、录错屏的，而界面上看起来一切正常。放在窗口的
 * `makeConfig()` 里，测试只能靠点按钮加截图去猜。
 *
 * 它不含任何 QWidget：窗口负责把控件值填进来，这里只负责翻译。
 */

#include "wpsrec/config/wpsrecrecordingconfig.h"

#include <QPoint>
#include <QRect>
#include <QString>

namespace wpsrec::gui {

/**
 * @brief 音源模式。
 * @note 需求里的 `mix`（麦克风 + 系统混音）**没有对应能力**：会话层对 `mix` 明确回
 *       NotSupported，所以这里不给这个选项，而不是给一个点了会失败的下拉项。
 */
enum class WpsRecAudioMode : int {
    None = 0,   /**< 不录声音。 */
    Microphone, /**< 麦克风 / 采集卡的输入。 */
    System,     /**< 系统回环（扬声器）。 */
};

/**
 * @brief 参数面板的全部取值。
 * @note 字段是公开的：它是值对象，窗口直接读写，测试直接构造。
 */
struct WpsRecRecordingSettings {
    /** 视频设备 id（`monitor:0` 这样）。空表示"主显示器"。 */
    QString videoDeviceId;

    /** 是否只录一块矩形。 */
    bool regionEnabled{false};

    /**
     * @brief 区域，**物理像素**、虚拟桌面坐标（左上角可以是负数）。
     * @note 与采集层同口径：`WpsRecVideoTrackConfig::regionX/Y` 直接喂给 `BitBlt`。
     */
    QRect region;

    /** 目标帧率。采集端按这个节奏抓，达不到就按实际值报 fps。 */
    int frameRate{30};

    /** 质量模式（CRF/CQ），大于 0 生效；等于 0 表示改用 bitrateKbps。 */
    int quality{23};

    /** 目标码率（kbps），quality 为 0 时才有意义；0 表示让编码器自选。 */
    int bitrateKbps{0};

    /** 画面里是否画鼠标指针。 */
    bool drawCursor{true};

    WpsRecAudioMode audioMode{WpsRecAudioMode::None};

    /** 音频设备 id；空表示默认设备。 */
    QString audioDeviceId;

    /** 软件增益，范围 [0,2]（会话层校验的就是这个区间）。 */
    double volume{1.0};

    /** 输出目录。 */
    QString directory;

    /** 文件名模板，占位符 `{date}` / `{time}` 由会话层替换。 */
    QString nameTemplate;

    /** 容器：`mp4` / `mkv`。 */
    QString container;

    /** 开始前倒计时秒数。**由入口自己做**：会话的 `countdown` 字段不生效。 */
    int countdownSeconds{0};

    /**
     * @brief 翻译成录制配置。
     * @return 可直接交给 `IWpsRecSessionFactory::create()` 的配置。
     * @note 不在这里做设备存在性检查——那是 `start()` 的事；这里只保证字段自洽，
     *       与 `config::validate()` 的口径一致（例如 region 宽高必须为正）。
     */
    [[nodiscard]] config::WpsRecRecordingConfig toConfig() const;
};

/**
 * @brief 默认文件名模板。
 * @return 形如 `wpsrec_{date}_{time}`。
 */
[[nodiscard]] QString defaultNameTemplate();

} // namespace wpsrec::gui
