#include "gui/wpsrecsettings.h"

#include <QStringList>

#include <algorithm>

namespace wpsrec::gui {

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
    return QStringLiteral("wpsrec_{date}_{time}");
}

config::WpsRecRecordingConfig WpsRecRecordingSettings::toConfig() const
{
    config::WpsRecRecordingConfig config;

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
    config.video.clickHighlightDurationMs =
        static_cast<std::uint32_t>(std::clamp(clickHighlightDurationMs, 50, 5000));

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

    // 帧率下限保护：0 或负数会让 WpsRecRational 无效，validate() 会拦，但界面在
    // 下拉里本来就只给合法值，这里再兜一次免得手改配置时踩空。
    const int fps = frameRate > 0 ? frameRate : g_defaultFrameRate;
    config.video.format.frameRate = media::WpsRecRational{fps, 1};

    // 分辨率：面板上没有这个下拉（目标由窗口/区域/显示器决定），这里写 0/0 表示
    // "用采集到的原生尺寸"。写死成别的数会让会话层插一个缩放处理器，把用户框的区域
    // 再缩一遍——那正是别人看代码时最容易误判的一处。
    config.video.format.width = 0;
    config.video.format.height = 0;

    // 分辨率：0/0 = 采集原始尺寸。两者都必须为正且为偶数（4:2:0 要求），否则按原始处理——
    // 值对象在任何输入下都要自洽，不能拼出一个 validate() 会拒的配置。
    const bool scaled = resolutionWidth > 0 && resolutionHeight > 0
        && resolutionWidth % 2 == 0 && resolutionHeight % 2 == 0;
    config.video.format.width = scaled ? resolutionWidth : 0;
    config.video.format.height = scaled ? resolutionHeight : 0;

    config.video.encoder.quality = quality > 0 ? quality : 0;
    config.video.encoder.bitrateKbps =
        config.video.encoder.quality > 0 ? 0u : static_cast<std::uint32_t>(std::max(bitrateKbps, 0));
    config.video.encoder.preset = "veryfast";
    config.video.encoder.zeroLatency = true;
    config.video.encoder.preference = encoderPreference;

    // ── 音频 ──────────────────────────────────────────────────────────
    // 关掉就是整条轨道关掉：会话对 audio.enabled 的口径是"不静默退化"，留一个
    // 看起来该有声的默认只会产出无声文件。
    config.audio.enabled = audioMode != WpsRecAudioMode::None;
    config.audio.loopback = audioMode == WpsRecAudioMode::System;
    config.audio.deviceId = audioDeviceId.toStdString();
    config.audio.volume = std::clamp(volume, 0.0, 2.0);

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
    const config::WpsRecContainerProfile* profile = config::findContainer(config.output.container);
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

} // namespace wpsrec::gui
