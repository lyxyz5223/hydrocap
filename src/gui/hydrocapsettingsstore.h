#pragma once

/**
 * @file hydrocapsettingsstore.h
 * @brief 参数面板取值的持久化：一份 INI 文件，读出来先做一次规整。
 *
 * 为什么单独一层而不是在窗口里直接 `QSettings`：
 *   * 读回来的值来自磁盘，用户可能手改过、可能是上一个版本写的（字段增删）、
 *     也可能是半截文件。窗口拿到这种值会 `setCurrentIndex(-1)`，界面上表现为
 *     "帧率那一栏变空白"，然后 `currentData()` 是无效 QVariant，点开始才报错。
 *     统一在 `sanitizeSettings()` 里处理成合法值，窗口只管往控件上填。
 *   * 路径可注入：测试用临时目录，不去动本机真正的配置文件。
 *
 * 存储口径：**只存参数面板里能改的项**。设备 id 也存，但设备可能已经拔掉，
 * 窗口恢复时按 id 找不到就退默认设备，不算错误。
 */

#include "gui/hydrocapsettings.h"

#include <QString>

namespace hydrocap::gui {

/**
 * @brief 默认输出目录：`<视频库>/hydrocap`。
 * @return 目录路径；取不到视频库时退回用户主目录。
 * @note 启动时的 `.part` 扫描与保存失败时的回退都用它。放在这一层而不是窗口里：
 *       "默认放哪儿"与"配置从哪儿读"是同一类事，且入口（薄 exe）也要用，测试链不进去。
 */
[[nodiscard]] QString defaultOutputDirectory();

/**
 * @brief 默认配置文件路径。
 * @return `<AppConfigLocation>/settings.ini`；取不到配置目录时退回
 *         `<用户主目录>/.hydrocap/settings.ini`。
 * @note 入口设的组织名 / 应用名是 `hydrocap` / `hydrocap`，所以 Windows 上的实际落点是
 *       `%LOCALAPPDATA%\hydrocap\hydrocap\settings.ini`（`AppConfigLocation` 已经包含这两层）。
 *       这里不再拼一次应用名，否则会变成 `...\hydrocap\hydrocap\settings.ini`。
 * @note 只算路径，不建目录——保存时由 `HydrocapSettingsStore::save()` 建。
 */
[[nodiscard]] QString defaultSettingsPath();

/**
 * @brief 启动时从配置文件读到的东西：取值 + 读失败的原因。
 * @note 由入口读一次（它还要拿 `settings.directory` 去扫上次留下的 `.part`），窗口只接收，
 *       不重复读盘：两次解析、两次 IO 不说，中间还有另一个进程写过文件的话，两处看到的
 *       就不是同一份值了。
 */
struct HydrocapLoadedSettings {
    HydrocapRecordingSettings settings; /**< 已规整的取值。 */
    QString error;                    /**< 读失败原因；空表示没出错（第一次启动也是空）。 */
};

/**
 * @brief 把一份取值规整成"界面与内核都接受"的形态。
 * @param[in] settings 原始取值（可能来自手改过的配置文件）。
 * @return 规整后的副本：枚举项落回默认、数值裁到控件范围、区域宽高为正且为偶数、
 *         空目录回退默认输出目录、空模板回退默认模板。
 * @note 下拉框只认几个固定值，所以这里的口径是"不认识就退回默认值"，不是"就近取整"：
 *       写坏成 7 fps 的人想表达什么无从判断，退回 30 比猜一个 15 或 24 更诚实。
 * @note 区域宽高按偶数处理：H.264 的 yuv420p 要求偶数尺寸，采集层不替调用方补边。
 */
[[nodiscard]] HydrocapRecordingSettings sanitizeSettings(HydrocapRecordingSettings settings);

/**
 * @brief 参数面板的读写入口。
 * @note 拷贝代价就是两个 `QString`，窗口按值持有即可。
 */
class HydrocapSettingsStore {
public:
    /**
     * @brief 构造。
     * @param[in] filePath 配置文件路径；空表示用 `defaultSettingsPath()`。
     */
    explicit HydrocapSettingsStore(QString filePath = QString(), QString group = QString());
    [[nodiscard]] bool hasSavedSettings() const;

    /**
     * @brief 读一次配置。
     * @return 规整后的取值；文件不存在、读失败或解析失败时返回全默认值（目录为默认输出目录）。
     * @note 不抛异常：读不出来是常态（第一次启动），调用方不该为此写分支。
     *       失败原因记在 `lastError()` 里，窗口可以把它显示在提示行。
     */
    [[nodiscard]] HydrocapRecordingSettings load();

    /**
     * @brief 写一次配置。
     * @param[in] settings 要保存的取值；内部会先 `sanitizeSettings()` 再写。
     * @return true 表示已落盘（`sync()` 之后状态正常）。
     * @note 保存失败不弹窗：录制本身不受影响，窗口把它写到提示行即可。
     */
    [[nodiscard]] bool save(const HydrocapRecordingSettings& settings);
    [[nodiscard]] bool save(const HydrocapRecordingSettings& settings,
                            const HydrocapRecordingSettings* inactiveSources);

    /** @brief 实际使用的配置文件路径。 */
    [[nodiscard]] QString path() const noexcept { return m_path; }

    /** @brief 最近一次 load() / save() 的失败原因；成功为空。 */
    [[nodiscard]] QString lastError() const noexcept { return m_lastError; }

private:
    QString m_path;      /**< 配置文件路径，构造时定下。 */
    QString m_group;
    QString m_lastError; /**< 最近一次失败的说明。 */
};

} // namespace hydrocap::gui
