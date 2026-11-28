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
    config.video.deviceId = videoDeviceId.toStdString();
    config.video.drawCursor = drawCursor;

    // 区域只在"勾了且尺寸有效"时才写。勾了却没选、或者拖出一个 0 宽高的框时，这里按
    // "没有区域"处理，采集层会回落到 deviceId 所指显示器的整屏。
    // 这是有意的：值对象在任何输入下都要自洽（不能拼出一个必然被 validate() 拒掉的配置），
    // 而 GUI 的流程也走不到这种组合——选"自定义区域"后取消框选会退回整屏并清掉区域模式。
    // 代价是：真有调用方把"勾了区域 + 空矩形"传进来，它会静默录整屏。要防的是这一层，
    // 不是在 toConfig() 里报错。
    config.video.regionEnabled = regionEnabled && region.width() > 0 && region.height() > 0;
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

    config.video.encoder.quality = quality > 0 ? quality : 0;
    config.video.encoder.bitrateKbps =
        config.video.encoder.quality > 0 ? 0u : static_cast<std::uint32_t>(std::max(bitrateKbps, 0));
    config.video.encoder.preset = "veryfast";
    config.video.encoder.zeroLatency = true;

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
    config.output.container = container == QStringLiteral("mkv") ? "mkv" : "mp4";
    config.output.fastStart = true;

    // countdown 只放在这里供入口自己用；会话层的同名字段不生效（见配置文件注释）。
    config.countdown = std::chrono::seconds{std::max(countdownSeconds, 0)};

    return config;
}

} // namespace wpsrec::gui
