#include "gui/wpsrecsettingsstore.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QRect>
#include <QSettings>
#include <QStandardPaths>

#include <algorithm>
#include <array>
#include <cstddef>
#include <utility>

namespace wpsrec::gui {
namespace {

/** @brief INI 里的组名。参数面板之外的东西不放进来。 */
constexpr const char* kGroup = "recording";

/** @brief 倒计时下拉框允许的值。 */
constexpr std::array<int, 4> kCountdowns{0, 3, 5, 10};

/**
 * @brief 这几条文案的翻译上下文。
 * @note `WpsRecSettingsStore` 不是 QObject，用 `QObject::tr` 会把文案塞进 `QObject`
 *       这个公共上下文里；而 `tr()` 只在 QObject 子类里才指向自己的上下文。
 */
constexpr const char* kContext = "WpsRecSettingsStore";

/**
 * @brief 值是否在允许列表里。
 * @param[in] values 允许列表。
 * @param[in] value  待查值。
 * @return true 表示认识这个值。
 */
template <std::size_t N>
[[nodiscard]] bool isKnown(const std::array<int, N>& values, int value)
{
    return std::find(values.begin(), values.end(), value) != values.end();
}

} // namespace

QString defaultOutputDirectory()
{
    QString base = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    if (base.isEmpty()) {
        base = QDir::homePath();
    }
    return QDir(base).filePath(QStringLiteral("wpsrecorder"));
}

QString defaultSettingsPath()
{
    QString directory = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    if (directory.isEmpty()) {
        // 配置目录都取不到时不假装成功：退回主目录下的隐藏目录，至少是可写的。
        directory = QDir(QDir::homePath()).filePath(QStringLiteral(".wpsrecorder"));
    }
    return QDir(directory).filePath(QStringLiteral("settings.ini"));
}

WpsRecRecordingSettings sanitizeSettings(WpsRecRecordingSettings settings)
{
    if (!isKnown(g_frameRates, settings.frameRate)) {
        settings.frameRate = g_defaultFrameRate;
    }
    if (!isKnownQualityCrf(settings.quality)) {
        settings.quality = g_qualityLevels[g_defaultQualityLevel];
    }
    if (!isKnown(kCountdowns, settings.countdownSeconds)) {
        settings.countdownSeconds = 0;
    }
    if (settings.container != QStringLiteral("mp4") && settings.container != QStringLiteral("mkv")) {
        settings.container = QStringLiteral("mp4");
    }

    // 码率与增益按控件范围裁。码率下限取 500 而不是 0：0 在枚举里表示"让编码器自选"，
    // 那是 quality > 0 时的口径，不该从配置文件里冒出来。
    settings.bitrateKbps = std::clamp(settings.bitrateKbps, 500, 100000);
    settings.volume = std::clamp(settings.volume, 0.0, 2.0);

    // 点击高亮：半径与时长按面板/配置允许的范围裁。0 会让光圈画不出来（渲染器直接跳过），
    // 从配置文件里冒出一个 0 就是"勾着高亮却什么都看不到"，所以裁到下限而不是当成关闭。
    settings.clickHighlightRadius = std::clamp(settings.clickHighlightRadius, 2, 400);
    settings.clickHighlightDurationMs = std::clamp(settings.clickHighlightDurationMs, 50, 5000);

    const int audioMode = static_cast<int>(settings.audioMode);
    if (audioMode < static_cast<int>(WpsRecAudioMode::None)
        || audioMode > static_cast<int>(WpsRecAudioMode::System)) {
        settings.audioMode = WpsRecAudioMode::None;
    }

    settings.nameTemplate = settings.nameTemplate.trimmed();
    if (settings.nameTemplate.isEmpty()) {
        settings.nameTemplate = defaultNameTemplate();
    }

    settings.directory = settings.directory.trimmed();
    if (settings.directory.isEmpty()) {
        settings.directory = defaultOutputDirectory();
    }

    // 目标互斥：窗口、区域、显示器只能剩一个。窗口优先级最高（与采集工厂同序），
    // 所以 windowId 非空时把区域关掉——否则配置文件里会同时写着两个目标，下次启动
    // 先按窗口恢复、区域被丢掉，用户看到的和上次存的不是一回事。
    settings.windowId = settings.windowId.trimmed();
    if (!settings.windowId.isEmpty()) {
        settings.regionEnabled = false;
        settings.region = QRect();
    }

    // 区域：宽高必须是正偶数（H.264 的 yuv420p 要求偶数尺寸，采集层不替调用方补边）。
    // 向下取偶；取完不足 2 像素就当作"没有区域"，而不是留一个必然被 validate() 拒掉的矩形。
    if (settings.regionEnabled) {
        const int width = settings.region.width() & ~1;
        const int height = settings.region.height() & ~1;
        if (width < 2 || height < 2) {
            settings.regionEnabled = false;
            settings.region = QRect();
        } else {
            settings.region = QRect(settings.region.x(), settings.region.y(), width, height);
        }
    } else {
        // 关掉区域时不保留上一个矩形：留着它只会让"下次打开时以为自己还在录那块"。
        settings.region = QRect();
    }

    return settings;
}

WpsRecSettingsStore::WpsRecSettingsStore(QString filePath)
    : m_path(filePath.isEmpty() ? defaultSettingsPath() : std::move(filePath))
{
}

WpsRecRecordingSettings WpsRecSettingsStore::load()
{
    m_lastError.clear();

    WpsRecRecordingSettings defaults;
    defaults.directory = defaultOutputDirectory();
    // 与参数面板的初值一致：码率输入框的范围是 [500, 100000]，初值 6000。
    // 用值对象自己的 0（"让编码器自选"）会让首次打开时输入框被夹到下限 500，
    // 用户切到"自定义码率"看到的就是一个不该出现的 500。
    defaults.bitrateKbps = g_defaultBitrateKbps;

    const QFileInfo info(m_path);
    if (!info.exists() || !info.isFile()) {
        // 第一次启动：不是错误，不写 lastError。
        return sanitizeSettings(defaults);
    }

    QSettings file(m_path, QSettings::IniFormat);
    if (file.status() != QSettings::NoError) {
        m_lastError = QCoreApplication::translate(kContext, "配置文件读不出来：%1")
                          .arg(QDir::toNativeSeparators(m_path));
        return sanitizeSettings(defaults);
    }

    file.beginGroup(QLatin1String(kGroup));

    WpsRecRecordingSettings settings = defaults;
    settings.videoDeviceId = file.value(QStringLiteral("videoDeviceId"), settings.videoDeviceId).toString();
    settings.windowId = file.value(QStringLiteral("windowId"), settings.windowId).toString();
    settings.regionEnabled = file.value(QStringLiteral("regionEnabled"), settings.regionEnabled).toBool();
    settings.region = QRect(file.value(QStringLiteral("regionX"), 0).toInt(),
                            file.value(QStringLiteral("regionY"), 0).toInt(),
                            file.value(QStringLiteral("regionWidth"), 0).toInt(),
                            file.value(QStringLiteral("regionHeight"), 0).toInt());
    settings.frameRate = file.value(QStringLiteral("frameRate"), settings.frameRate).toInt();
    settings.quality = file.value(QStringLiteral("quality"), settings.quality).toInt();
    settings.bitrateKbps = file.value(QStringLiteral("bitrateKbps"), settings.bitrateKbps).toInt();
    settings.drawCursor = file.value(QStringLiteral("drawCursor"), settings.drawCursor).toBool();
    settings.clickHighlight =
        file.value(QStringLiteral("clickHighlight"), settings.clickHighlight).toBool();
    settings.clickHighlightRadius =
        file.value(QStringLiteral("clickHighlightRadius"), settings.clickHighlightRadius).toInt();
    settings.clickHighlightDurationMs =
        file.value(QStringLiteral("clickHighlightDurationMs"), settings.clickHighlightDurationMs)
            .toInt();
    settings.audioMode = static_cast<WpsRecAudioMode>(
        file.value(QStringLiteral("audioMode"), static_cast<int>(settings.audioMode)).toInt());
    settings.audioDeviceId = file.value(QStringLiteral("audioDeviceId"), settings.audioDeviceId).toString();
    settings.volume = file.value(QStringLiteral("volume"), settings.volume).toDouble();
    settings.directory = file.value(QStringLiteral("directory"), settings.directory).toString();
    settings.nameTemplate = file.value(QStringLiteral("nameTemplate"), settings.nameTemplate).toString();
    settings.container = file.value(QStringLiteral("container"), settings.container).toString();
    settings.countdownSeconds =
        file.value(QStringLiteral("countdownSeconds"), settings.countdownSeconds).toInt();

    file.endGroup();

    // 读的过程中才发现坏（例如文件是二进制）时，整份按默认处理：半份可用配置比明确
    // 回到默认更容易让人踩坑——用户改过一个字段，界面上却混着他没改过的旧值。
    if (file.status() != QSettings::NoError) {
        m_lastError = QCoreApplication::translate(kContext, "配置文件内容无法解析：%1")
                          .arg(QDir::toNativeSeparators(m_path));
        return sanitizeSettings(defaults);
    }

    return sanitizeSettings(settings);
}

bool WpsRecSettingsStore::save(const WpsRecRecordingSettings& settings)
{
    m_lastError.clear();

    const WpsRecRecordingSettings normalized = sanitizeSettings(settings);

    const QFileInfo info(m_path);
    const QDir directory = info.absoluteDir();
    if (!directory.exists() && !QDir().mkpath(directory.absolutePath())) {
        m_lastError = QCoreApplication::translate(kContext, "建不出配置目录：%1")
                          .arg(QDir::toNativeSeparators(directory.absolutePath()));
        return false;
    }

    QSettings file(m_path, QSettings::IniFormat);
    file.beginGroup(QLatin1String(kGroup));
    file.setValue(QStringLiteral("videoDeviceId"), normalized.videoDeviceId);
    file.setValue(QStringLiteral("windowId"), normalized.windowId);
    file.setValue(QStringLiteral("regionEnabled"), normalized.regionEnabled);
    file.setValue(QStringLiteral("regionX"), normalized.region.x());
    file.setValue(QStringLiteral("regionY"), normalized.region.y());
    file.setValue(QStringLiteral("regionWidth"), normalized.region.width());
    file.setValue(QStringLiteral("regionHeight"), normalized.region.height());
    file.setValue(QStringLiteral("frameRate"), normalized.frameRate);
    file.setValue(QStringLiteral("quality"), normalized.quality);
    file.setValue(QStringLiteral("bitrateKbps"), normalized.bitrateKbps);
    file.setValue(QStringLiteral("drawCursor"), normalized.drawCursor);
    file.setValue(QStringLiteral("clickHighlight"), normalized.clickHighlight);
    file.setValue(QStringLiteral("clickHighlightRadius"), normalized.clickHighlightRadius);
    file.setValue(QStringLiteral("clickHighlightDurationMs"), normalized.clickHighlightDurationMs);
    file.setValue(QStringLiteral("audioMode"), static_cast<int>(normalized.audioMode));
    file.setValue(QStringLiteral("audioDeviceId"), normalized.audioDeviceId);
    file.setValue(QStringLiteral("volume"), normalized.volume);
    file.setValue(QStringLiteral("directory"), normalized.directory);
    file.setValue(QStringLiteral("nameTemplate"), normalized.nameTemplate);
    file.setValue(QStringLiteral("container"), normalized.container);
    file.setValue(QStringLiteral("countdownSeconds"), normalized.countdownSeconds);
    file.endGroup();
    file.sync();

    if (file.status() != QSettings::NoError) {
        m_lastError = QCoreApplication::translate(kContext, "配置文件写不进去：%1")
                          .arg(QDir::toNativeSeparators(m_path));
        return false;
    }
    return true;
}

} // namespace wpsrec::gui
