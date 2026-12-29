#pragma once

/**
 * @file hydrocapsettings.h
 * @brief 参数面板的取值模型，以及"界面取值 → 录制配置"的唯一映射。
 *
 * 为什么单独拿出来而不是塞在窗口里：这张映射表是**能测的逻辑**——"选了系统回环就该把
 * loopback 置真、音源为 none 就该整条轨道关掉、区域没勾就不该写 regionEnabled"这类
 * 判断一旦写错，产物就是静音的、录错屏的，而界面上看起来一切正常。放在窗口的
 * `makeConfig()` 里，测试只能靠点按钮加截图去猜。
 *
 * 它不含任何 QWidget：窗口负责把控件值填进来，这里只负责翻译。
 */

#include "gui/hydrocapcamera.h"
#include "hydrocap/config/hydrocaprecordingconfig.h"

#include <QColor>
#include <QPoint>
#include <QRect>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <array>

namespace hydrocap::gui {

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
 * @brief 录制分辨率预设。
 * @note `width == 0 && height == 0` 表示"采集原始尺寸"，不是"0 像素"。
 *       采集端按原始像素抓，会话层按这里的宽高插入缩放；两者都不改采集区域。
 */
struct HydrocapResolutionPreset {
    int width;      /**< 目标宽（像素）；0 表示原始。 */
    int height;     /**< 目标高（像素）；0 表示原始。 */
    const char* label; /**< 下拉框文案（交给窗口的 tr()）。 */
};

/** @brief 分辨率下拉的候选；第一条固定是"原始"。 */
inline constexpr std::array<HydrocapResolutionPreset, 5> g_resolutionPresets{{
    {0, 0, "原始分辨率"},
    {1280, 720, "1280 × 720"},
    {1920, 1080, "1920 × 1080"},
    {2560, 1440, "2560 × 1440"},
    {3840, 2160, "3840 × 2160"},
}};

/** @brief 默认分辨率：原始尺寸。 */
inline constexpr int g_defaultResolutionWidth = 0;
inline constexpr int g_defaultResolutionHeight = 0;

/**
 * @brief 录制开始时主窗口的去向。
 * @note 录制期间窗口若留在屏幕上会被录进去；`Tray` 是原来的行为（隐藏 + 托盘图标），
 *       `Taskbar` 最小化到任务栏，`None` 保持窗口但用 WDA 排除出捕获。
 */
enum class HydrocapMinimizeMode : int {
    None = 0,  /**< 不自动最小化（窗口仍会被排除出捕获）。 */
    Taskbar,   /**< 最小化到任务栏。 */
    Tray,      /**< 隐藏到托盘（默认，和旧行为一致）。 */
};

/**
 * @brief 主界面预览的渲染后端偏好。
 * @note GPU = D3D11，失败时依次回退 CPU、QPainter；CPU 失败时回退 QPainter；
 *       QPainter 直接使用旧的逐图层绘制路径。
 */
enum class HydrocapPreviewBackend : int {
    Gpu = 0,  /**< 优先 D3D11（GPU），默认。 */
    Cpu,      /**< 优先 CPU 软件渲染。 */
    QPainter, /**< 兼容模式：只用 QPainter。 */
};

/** @brief 最小化方式的名字（存盘/日志用）。 */
[[nodiscard]] constexpr const char* minimizeModeName(HydrocapMinimizeMode mode) noexcept
{
    switch (mode) {
    case HydrocapMinimizeMode::None: return "none";
    case HydrocapMinimizeMode::Taskbar: return "taskbar";
    case HydrocapMinimizeMode::Tray: break;
    }
    return "tray";
}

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
 * @note `Mix` 对应需求 FR-B3-3：两路同时采、在会话里相加成**一条**音轨
 *       （`HydrocapRecordingConfig::audioMixWith` + `HydrocapLibavAudioMixer`）。
 *       两路的方向是固定的——主路麦克风、第二路系统回环，因为 `config::validate()`
 *       要求一路输入一路回环，两路同向既没意义也会抢同一台设备。
 */
enum class HydrocapAudioMode : int {
    None = 0,   /**< 不录声音。 */
    Microphone, /**< 麦克风 / 采集卡的输入。 */
    System,     /**< 系统回环（扬声器）。 */
    Mix,        /**< 麦克风 + 系统回环，混成一条音轨。 */
};

/**
 * @brief 参数面板的全部取值。
 * @note 字段是公开的：它是值对象，窗口直接读写，测试直接构造。
 */
struct HydrocapRecordingSettings {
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
     * @note 与采集层同口径：`HydrocapVideoTrackConfig::regionX/Y` 直接喂给 `BitBlt`。
     */
    QRect region;

    /**
     * @brief 是否在屏幕上显示录制范围提示框（整屏、区域、窗口录制都出现）。
     * @note 提示框排除出画面捕获，不会被录进视频。
     */
    bool regionFrameVisible{true};

    /** 目标帧率。采集端按这个节奏抓，达不到就按实际值报 fps。 */
    int frameRate{g_defaultFrameRate};

    /**
     * @brief 输出分辨率；`0,0` 表示采集原始尺寸。
     * @note 只影响编码/缩放，不改采集区域：区域仍是物理像素那一块。
     */
    int resolutionWidth{g_defaultResolutionWidth};
    int resolutionHeight{g_defaultResolutionHeight};

    /** 质量模式（CRF/CQ），大于 0 生效；等于 0 表示改用 bitrateKbps。 */
    int quality{g_qualityLevels[g_defaultQualityLevel]};

    /** 目标码率（kbps），quality 为 0 时才有意义；0 表示让编码器自选。 */
    int bitrateKbps{0};

    /**
     * @brief 待编码帧队列的内存上限（MB）；0 表示不限制，只按帧数（最多 12 帧）。
     * @note 这是录制性能选项，不改变成片参数。默认 0，优先保证帧数。
     */
    int queueMemoryLimitMb{0};

    /** 画面里是否画鼠标指针。 */
    bool drawCursor{true};

    /**
     * @brief 抓取方式：自动 / GDI / DXGI。
     * @note 两种后端并存，不是替换：DXGI 快得多，但在远程桌面、无 WDDM 的虚拟机、
     *       受保护内容上会失败；GDI 慢但几乎处处可用。默认"自动"= 优先 DXGI 失败回落。
     *       显式选 DXGI 而环境不支持时会报错，不会悄悄换成 GDI。
     */
    config::HydrocapCaptureBackend captureBackend{config::HydrocapCaptureBackend::Auto};

    /**
     * @brief 视频编码后端偏好：自动 / 软件 / 硬件。
     * @note 自动保持"30fps 软件优先（启动快）、60fps 硬件优先"；显式选择软件/硬件时
     *       用不了会报错，不静默换到另一类。
     */
    port::HydrocapEncoderPreference encoderPreference{port::HydrocapEncoderPreference::Auto};

    /** 是否把点击画成光圈录进画面（FR-B6-5）。 */
    bool clickHighlight{false};
    bool recordInputActivity{false};
    bool showClickHighlightOnScreen{false};

    /** 光圈外圈半径（像素）。 */
    int clickHighlightRadius{36};
    int clickHighlightWidth{0};

    /** 光圈从出现到消失的时长（毫秒）。 */
    int clickHighlightDurationMs{500};

    /**
     * @brief 光圈主色：环本身。
     * @note 默认白。白色在浅色文档上会糊掉，所以真正让它可辨认的是下面那个阴影色——
     *       两个颜色是一对，只改一个等于把可以互相遮挡的对比放弃掉一半。
     */
    QColor clickHighlightColor{255, 255, 255};

    /**
     * @brief 光圈柔边颜色，用于衬托主色。
     */
    QColor clickHighlightShadowColor{0, 0, 0};

    HydrocapAudioMode audioMode{HydrocapAudioMode::None};

    /**
     * @brief 第一路音频设备 id；空表示默认设备。
     * @note 混音时这一路**固定是麦克风**（回环那一侧在 `audioDeviceId2`）。
     */
    QString audioDeviceId;

    /**
     * @brief 混音第二路（系统回环）的设备 id；空表示默认系统输出。
     * @note 只有 `audioMode == Mix` 时才读它：其它模式下留着值也不会被翻译进配置，
     *       这样"切回单路再切回来"还能记住上次选的扬声器。
     */
    QString audioDeviceId2;

    /**
     * @brief 软件增益，范围 [0,2]（会话层校验的就是这个区间）。
     * @note 混音时两路用同一个增益：面板上只有一个滑条，两路各调要再加一组控件，
     *       在"先能用"和"控得细"之间选了前者。
     */
    double volume{1.0};

    /** 输出目录。 */
    QString directory;
    QString screenshotShortcut{QStringLiteral("Ctrl+Shift+F9")};
    QString recordingShortcut{QStringLiteral("Ctrl+Shift+F10")};
    QString inputActivityShortcut{QStringLiteral("Ctrl+Shift+F12")};

    /** 文件名模板，占位符 `{date}` / `{time}` 由会话层替换。 */
    QString nameTemplate;

    /** 容器：`mp4` / `mkv`。 */
    QString container;

    /** 开始前倒计时秒数。**由入口自己做**：会话的 `countdown` 字段不生效。 */
    int countdownSeconds{0};

    /**
     * @brief 倒计时浮层的背景色。
     * @note 只存 RGB；绘制时统一加半透明，避免用户选的颜色把数字“压”得看不见。
     *       默认深蓝灰，在浅色桌面和深色桌面都能托住白色数字。
     */
    QColor countdownBackground{255, 255, 255};

    /** 开始录制时主窗口的去向。 */
    HydrocapMinimizeMode minimizeMode{HydrocapMinimizeMode::Tray};
    /** 点击主窗口关闭按钮时隐藏到托盘；显式“退出”仍真正退出。 */
    bool closeToTray{true};

    /** true 表示上次退出时处于高级模式；下次打开按它恢复（默认简洁）。 */
    bool advancedMode{false};
    bool inheritFullSources{false};
    QStringList fullSourceLayers; // Alternating layer type and text or image path.
    QStringList fullSourcePositions; // Normalized x,y per layer. Empty entries use automatic placement.
    QStringList fullSourceProperties; // Transform and text appearance per layer.
    quint32 fullHiddenSources{0};
    quint32 fullLockedSources{0};
    QRectF fullScreenPlacement{0, 0, 1, 1};
    bool previewSnapping{true};
    bool previewOverlapSnapping{false};
    /** 主界面预览的渲染后端偏好；不可用时自动回退。 */
    HydrocapPreviewBackend previewBackend{HydrocapPreviewBackend::Gpu};
    bool fullDrawingEnabled{false};
    QStringList fullDrawingStrokes;
    /** 屏幕采集基础源是否启用（移除后为 false，仍保留副本图层）。 */
    bool fullScreenEnabled{true};
    /** 高级模式来源列表的顺序（越靠前图层越靠底），元素格式 "base:<kind>" 或 "layer:<kind>:<序号>"。 */
    QStringList fullSourceOrder;

    /// 实验功能：尝试用 Windows window band 把截图/录屏相关工具条和录制范围框放到任务栏之上。
    bool floatingBarHighBand{false};

    /** 是否把摄像头画面叠进录制画面（FR-A2）。 */
    bool cameraEnabled{false};

    /**
     * @brief 摄像头设备 id；空表示系统默认摄像头。
     * @note 用 Qt 的设备 id，与采集/编码设备 id 不是同一套命名空间。
     */
    QString cameraDeviceId;

    /** 画中画所在角落。 */
    HydrocapCameraCorner cameraCorner{HydrocapCameraCorner::BottomRight};

    /** 画中画宽度占最终画面的比例，范围 0.05 ~ 0.8。 */
    double cameraScale{0.22};

    /** 画中画边距占画面短边的比例，范围 0 ~ 0.2。 */
    double cameraMargin{0.02};

    /** 是否左右镜像摄像头画面。 */
    bool cameraMirror{true};

    /**
     * @brief 录制时是否在屏幕上显示画中画预览窗口。
     *
     * 与 `cameraEnabled` 分开是为了让用户能选：要画中画进成片、但不想屏幕上多一块
     * 挡住内容时，关掉预览即可。预览只在 `cameraEnabled` 为真时出现——没有画面可显示。
     */
    bool cameraPreview{false};

    /** 画中画预览窗口是否鼠标穿透（穿透后它不接收鼠标，也不挡下面的窗口）。 */
    bool cameraClickThrough{false};

    /**
     * @brief 是否使用自定义画中画位置（录制时拖动/缩放过预览窗口）。
     * @note 为 false 时按 `cameraCorner` + `cameraScale` + `cameraMargin` 摆放。
     */
    bool cameraHasRect{false};

    /** 自定义画中画左边距 / 成片宽度，0 ~ 1。 */
    double cameraRectX{0.0};

    /** 自定义画中画上边距 / 成片高度，0 ~ 1。 */
    double cameraRectY{0.0};

    /** 自定义画中画宽度 / 成片宽度，0.05 ~ 0.8。 */
    double cameraRectWidth{0.3};

    /**
     * @brief 翻译成录制配置。
     * @return 可直接交给 `IHydrocapSessionFactory::create()` 的配置。
     * @note 不在这里做设备存在性检查——那是 `start()` 的事；这里只保证字段自洽，
     *       与 `config::validate()` 的口径一致（例如 region 宽高必须为正）。
     */
    [[nodiscard]] config::HydrocapRecordingConfig toConfig() const;
};

/**
 * @brief 默认文件名模板。
 * @return 形如 `hydrocap_{date}_{time}`。
 */
[[nodiscard]] QString defaultNameTemplate();

} // namespace hydrocap::gui
