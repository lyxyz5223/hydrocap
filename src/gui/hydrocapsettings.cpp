#include "gui/hydrocapsettings.h"

#include <QStringList>

#include <algorithm>

namespace hydrocap::gui {

namespace {

/**
 * @brief 把 0~255 的通道值收进 `std::uint8_t`。
 * @param[in] channel Qt 给的整数通道值。
 * @return 收进 `[0, 255]` 之后的字节。
 * @note `QColor` 允许超出 0~255 的通道值（HDR 风格），直接窄化会截断成任意字节；
 *       这里按惯例夹住，跟半径、时长的处理同一种态度：任何输入都产出合法配置。
 */
std::uint8_t clampChannel(int channel) noexcept
{
    return static_cast<std::uint8_t>(std::clamp(channel, 0, 255));
}

} // namespace

int qualityLevelForCrf(int quality)
{
    const auto found = std::find(g_qualityLevels.begin(), g_qualityLevels.end(), quality);
    if (found == g_qualityLevels.end()) {
        return g_customQualityLevel;
    }
    return static_cast<int>(found - g_qualityLevels.begin());
}

bool isKnownQualityCrf(int quality)
{
    return std::find(g_qualityLevels.begin(), g_qualityLevels.end(), quality) != g_qualityLevels.end();
}

QString defaultNameTemplate()
{
    // 与会话层的替换规则一致：{date} / {time} 两个占位符。窗口把它填进输入框，
    // 用户可以改成任意模板，改错了也只会得到一个奇怪的文件名，不影响录制。
    return QStringLiteral("hydrocap_{date}_{time}");
}

config::HydrocapRecordingConfig HydrocapRecordingSettings::toConfig() const
{
    config::HydrocapRecordingConfig config;

    // ── 视频 ──────────────────────────────────────────────────────────
    config.video.enabled = true;
    config.video.drawCursor = drawCursor;
    config.video.captureBackend = captureBackend;

    // 三个目标（窗口 / 区域 / 显示器）在这里就收敛成一个，不指望窗口层保证组合正确。
    // 优先级与采集工厂一致：窗口 > 区域 > 显示器。
    //
    // 早先这里只清 videoDeviceId、把"不要同时填两个"的约定写在注释里交给窗口层，
    // 结果窗口层漏了一条：先框区域再选窗口，两者一起进了配置。工厂按窗口录、画面是对的，
    // 但配置文件自相矛盾，下次启动按窗口恢复时把区域丢掉，用户看到的和上次不是一回事。
    // 值对象的职责正是"任何输入下都自洽"，所以这条规则放在这里，窗口层只负责填原始值。
    const bool windowMode = !windowId.isEmpty();
    const bool regionMode = !windowMode && regionEnabled && region.width() > 0
                            && region.height() > 0;

    config.video.windowId = windowMode ? windowId.toStdString() : std::string{};
    // 被更高优先级的目标压住时，低优先级的那份不留痕迹：留着一个 width/height 只会让
    // 读配置的人以为"这里也生效"。
    config.video.deviceId = (windowMode || regionMode) ? std::string{} : videoDeviceId.toStdString();
    config.video.clickHighlight = clickHighlight;
    config.video.clickHighlightRadius =
        static_cast<std::uint32_t>(std::clamp(clickHighlightRadius, 2, 400));
    config.video.clickHighlightWidth =
        static_cast<std::uint32_t>(std::clamp(clickHighlightWidth, 0, 399));
    config.video.clickHighlightDurationMs =
        static_cast<std::uint32_t>(std::clamp(clickHighlightDurationMs, 50, 5000));
    config.video.clickHighlightRed = clampChannel(clickHighlightColor.red());
    config.video.clickHighlightGreen = clampChannel(clickHighlightColor.green());
    config.video.clickHighlightBlue = clampChannel(clickHighlightColor.blue());
    config.video.clickHighlightShadowRed = clampChannel(clickHighlightShadowColor.red());
    config.video.clickHighlightShadowGreen = clampChannel(clickHighlightShadowColor.green());
    config.video.clickHighlightShadowBlue = clampChannel(clickHighlightShadowColor.blue());

    // 区域：只有没被窗口压住、且尺寸有效时才写。勾了区域却拖出一个 0 宽高的框时按
    // "没有区域"处理，采集层回落到 deviceId 所指显示器的整屏——值对象在任何输入下都要
    // 自洽，不能拼出一个必然被 validate() 拒掉的配置。
    config.video.regionEnabled = regionMode;
    if (config.video.regionEnabled) {
        config.video.regionX = region.x();
        config.video.regionY = region.y();
        config.video.regionWidth = region.width();
        config.video.regionHeight = region.height();
    }

    // 帧率下限保护：0 或负数会让 HydrocapRational 无效，validate() 会拦，但界面在
    // 下拉里本来就只给合法值，这里再兜一次免得手改配置时踩空。
    const int fps = frameRate > 0 ? frameRate : g_defaultFrameRate;
    config.video.format.frameRate = media::HydrocapRational{fps, 1};

    // 分辨率：0/0 = 采集原始尺寸。两者都必须为正且为偶数（4:2:0 要求），否则按原始处理——
    // 值对象在任何输入下都要自洽，不能拼出一个 validate() 会拒的配置。
    const bool scaled = resolutionWidth > 0 && resolutionHeight > 0
        && resolutionWidth % 2 == 0 && resolutionHeight % 2 == 0;
    config.video.format.width = scaled ? resolutionWidth : 0;
    config.video.format.height = scaled ? resolutionHeight : 0;
    config.video.queueMemoryLimitBytes =
        queueMemoryLimitMb > 0
            ? static_cast<std::uint64_t>(queueMemoryLimitMb) * 1024ull * 1024ull
            : 0ull;

    config.video.encoder.quality = quality > 0 ? quality : 0;
    config.video.encoder.bitrateKbps =
        config.video.encoder.quality > 0 ? 0u : static_cast<std::uint32_t>(std::max(bitrateKbps, 0));
    config.video.encoder.preset = "veryfast";
    config.video.encoder.zeroLatency = true;
    config.video.encoder.preference = encoderPreference;

    // ── 音频 ──────────────────────────────────────────────────────────
    // 关掉就是整条轨道关掉：会话对 audio.enabled 的口径是"不静默退化"，留一个
    // 看起来该有声的默认只会产出无声文件。
    config.audio.enabled = audioMode != HydrocapAudioMode::None;
    // 混音时 `audio` 是第一路（麦克风），第二路系统回环在 audioMixWith 里；
    // 方向不能对调：validate() 只认"一路输入 + 一路回环"。
    config.audio.loopback = audioMode == HydrocapAudioMode::System;
    config.audio.deviceId = audioDeviceId.toStdString();
    config.audio.volume = std::clamp(volume, 0.0, 2.0);

    if (audioMode == HydrocapAudioMode::Mix) {
        config::HydrocapAudioTrackConfig second{};
        second.enabled = true;
        second.loopback = true;
        second.deviceId = audioDeviceId2.toStdString();
        // 第二路的增益跟第一路同源：面板只有一个滑条，两路分开放会让"我调小了怎么
        // 声音还这么大"变成默认体验。
        second.volume = config.audio.volume;
        // format 留默认（48 kHz / 立体声 / s16）：混音器本来就把输出钉成这个格式，
        // 而 validate() 要求两路 format.valid()，默认值正好是合法的。
        second.codecId = config.audio.codecId; // 下面按容器落定时会统一覆盖
        config.audioMixWith = second;
    }

    // ── 输出 ──────────────────────────────────────────────────────────
    config.output.directory = std::filesystem::path(directory.toStdWString());
    config.output.nameTemplate =
        nameTemplate.trimmed().isEmpty() ? defaultNameTemplate().toStdString()
                                         : nameTemplate.trimmed().toStdString();
    // 容器直接采用界面上的取值，只做一次合法性兜底（读配置时可能带进野值）。
    config.output.container = config::findContainer(container.toStdString()) != nullptr
                                  ? container.toStdString()
                                  : std::string{"mp4"};
    config.output.fastStart = true;

    // countdown 只放在这里供入口自己用；会话层的同名字段不生效（见配置文件注释）。
    config.countdown = std::chrono::seconds{std::max(countdownSeconds, 0)};

    // ── 按容器落定编码与轨道 ──────────────────────────────────────────────
    // 必须在这里做，不能留给封装层：程序化调用者（GUI、以后的插件）选 avi + 音频时，
    // 若等到写文件才发现"avi 装不了 aac"，用户已经录完一大段了。放在 toConfig() 里，
    // 任何入口拿到的配置都是自洽的。
    const config::HydrocapContainerProfile* profile = config::findContainer(config.output.container);
    if (profile != nullptr) {
        if (!profile->acceptsVideo) {
            // 纯音频容器（wav）：关视频，否则 validate() 会拒。
            config.video.enabled = false;
        } else if (config.video.codecId.empty() && profile->videoCodecs != nullptr
                   && profile->videoCodecs[0] != nullptr) {
            config.video.codecId = profile->videoCodecs[0];
        }
        if (config.audio.enabled) {
            std::string rejected;
            const std::string resolved =
                config::resolveAudioCodecForContainer(*profile, config.audio.codecId, rejected);
            config.audio.codecId = resolved;
            if (config.audioMixWith) {
                config.audioMixWith->codecId = resolved;
            }
        }
    }

    return config;
}

} // namespace hydrocap::gui
