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

#include <algorithm>
#include <array>

namespace wpsrec::gui {

/**
 * @brief 画质档位表：**下拉框序号就是这个数组的下标**，值是编码器的 CRF；`0` 表示"自定义码率"。
 *
 * 这张表是唯一来源：窗口用它建下拉项、正查（序号 → CRF）与反查（CRF → 序号），
 * store 用它判断配置里读回来的 CRF 认不认识。加一档只改这里——
 * 以前这三处各写一份，漏改一处不报错，只会静默变成"界面写标准、实际写 CRF 28"。
 */
inline constexpr std::array<int, 4> g_qualityLevels{18, 23, 28, 0};

/** @brief "标准"档在表里的下标：读入不认识的 CRF 时落回它，也是面板初值。 */
inline constexpr int g_defaultQualityLevel = 1;

/** @brief "自定义码率"档在表里的下标：选中它时码率输入框才可用。 */
inline constexpr int g_customQualityLevel = 3;

static_assert(g_customQualityLevel == static_cast<int>(g_qualityLevels.size()) - 1,
              "自定义码率必须是档位表的最后一项");
static_assert(g_defaultQualityLevel >= 0 && g_defaultQualityLevel < g_customQualityLevel,
              "默认档必须是表里的固定 CRF 档，不能是自定义码率");

/**
 * @brief 帧率下拉框的候选值；窗口按这个顺序建项，store 用它判断配置里读回来的帧率认不认识。
 * @note 默认帧率记的是**值**（`g_defaultFrameRate`），不是"第几项"：插一个 120 fps 进去，
 *       所有序号都往后挪，写死的序号不会报错，只会把 30 悄悄换成别的帧率。
 */
inline constexpr std::array<int, 5> g_frameRates{15, 24, 25, 30, 60};

/** @brief 默认帧率（fps）：面板初值、配置缺项、非法值回退、`toConfig()` 兜底都用它。 */
inline constexpr int g_defaultFrameRate = 30;

static_assert(std::find(g_frameRates.begin(), g_frameRates.end(), g_defaultFrameRate)
                  != g_frameRates.end(),
              "默认帧率必须在帧率表里，否则下拉框会停在 -1 上，那一栏是空白");

/** @brief 码率输入框的初值（kbps）；首次启动与"配置文件不存在"都用它。 */
inline constexpr int g_defaultBitrateKbps = 6000;

/**
 * @brief CRF → 下拉框序号。
 * @param[in] quality 配置里存的 CRF。
 * @return 表里没有的 CRF 返回 `g_customQualityLevel`。正常情况下走不到：`sanitizeSettings()`
 *         已经把不认识的 CRF 改成标准档了。
 */
[[nodiscard]] int qualityLevelForCrf(int quality);

/**
 * @brief CRF 是否是表里的某一档。
 * @param[in] quality 待查的 CRF。
 * @return true 表示认识这个值。
 */
[[nodiscard]] bool isKnownQualityCrf(int quality);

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

    /**
     * @brief 只录这个窗口（十六进制 `HWND` 字符串）；空表示不按窗口录。
     * @note 与 `regionEnabled` / `videoDeviceId` 互斥：非空时以它为准。
     */
    QString windowId;

    /** 是否只录一块矩形。 */
    bool regionEnabled{false};

    /**
     * @brief 区域，**物理像素**、虚拟桌面坐标（左上角可以是负数）。
     * @note 与采集层同口径：`WpsRecVideoTrackConfig::regionX/Y` 直接喂给 `BitBlt`。
     */
    QRect region;

    /** 目标帧率。采集端按这个节奏抓，达不到就按实际值报 fps。 */
    int frameRate{g_defaultFrameRate};

    /** 质量模式（CRF/CQ），大于 0 生效；等于 0 表示改用 bitrateKbps。 */
    int quality{g_qualityLevels[g_defaultQualityLevel]};

    /** 目标码率（kbps），quality 为 0 时才有意义；0 表示让编码器自选。 */
    int bitrateKbps{0};

    /** 画面里是否画鼠标指针。 */
    bool drawCursor{true};

    /** 是否把点击画成光圈录进画面（FR-B6-5）。 */
    bool clickHighlight{false};

    /** 光圈外圈半径（像素）。 */
    int clickHighlightRadius{36};

    /** 光圈从出现到消失的时长（毫秒）。 */
    int clickHighlightDurationMs{500};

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
