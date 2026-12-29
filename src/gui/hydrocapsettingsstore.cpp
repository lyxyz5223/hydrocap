#include "gui/hydrocapsettingsstore.h"

#include "hydrocap/config/hydrocaprecordingconfig.h"
#include "gui/hydrocapwindowband.h"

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

namespace hydrocap::gui {
namespace {

/** @brief INI 里的组名。参数面板之外的东西不放进来。 */
constexpr const char* kGroup = "recording";

/** @brief 倒计时下拉框允许的值。 */
constexpr std::array<int, 4> kCountdowns{0, 3, 5, 10};

/**
 * @brief 这几条文案的翻译上下文。
 * @note `HydrocapSettingsStore` 不是 QObject，用 `QObject::tr` 会把文案塞进 `QObject`
 *       这个公共上下文里；而 `tr()` 只在 QObject 子类里才指向自己的上下文。
 */
constexpr const char* kContext = "HydrocapSettingsStore";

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
    return QDir(base).filePath(QStringLiteral("hydrocap"));
}

QString defaultSettingsPath()
{
    QString directory = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    if (directory.isEmpty()) {
        // 配置目录都取不到时不假装成功：退回主目录下的隐藏目录，至少是可写的。
        directory = QDir(QDir::homePath()).filePath(QStringLiteral(".hydrocap"));
    }
    return QDir(directory).filePath(QStringLiteral("settings.ini"));
}

HydrocapRecordingSettings sanitizeSettings(HydrocapRecordingSettings settings)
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
    // 颜色可能被手改配置写成空串/乱码；无效值退回默认，而不是画一块透明背景。
    if (!settings.countdownBackground.isValid()) {
        settings.countdownBackground = QColor(255, 255, 255);
    }
    settings.countdownBackground.setAlpha(255);
    // 光圈的两个颜色同理：拿出来是给渲染器当字节用的，无效值会让整圈变成黑或者透明。
    // alpha 一律按 255：光圈的不透明度由渲染器的 age 曲线决定，配置里再叠一层透明度
    // 等于两个衰减相乘，会让"看得见的时长"比用户设的短。
    if (!settings.clickHighlightColor.isValid()) {
        settings.clickHighlightColor = QColor(255, 255, 255);
    }
    settings.clickHighlightColor.setAlpha(255);
    if (!settings.clickHighlightShadowColor.isValid()) {
        settings.clickHighlightShadowColor = QColor(0, 0, 0);
    }
    settings.clickHighlightShadowColor.setAlpha(255);
    // 容器白名单不能在这层另抄一份：下拉框就是按 config::allContainers() 生成的，
    // 抄一份的后果是新增格式时两处要同时改，漏一处就"选了 avi、重开变回 mp4"，
    // 而且没有任何报错。唯一权威是容器能力表，这里只按它校验。
    if (config::findContainer(settings.container.toStdString()) == nullptr) {
        settings.container = QStringLiteral("mp4");
    }

    // 码率与增益按控件范围裁。码率下限取 500 而不是 0：0 在枚举里表示"让编码器自选"，
    // 那是 quality > 0 时的口径，不该从配置文件里冒出来。
    settings.bitrateKbps = std::clamp(settings.bitrateKbps, 500, 100000);
    // 0 表示不限制（帧数优先），上限 4 GB，避免手改配置写出一个荒唐值。
    settings.queueMemoryLimitMb = std::clamp(settings.queueMemoryLimitMb, 0, 4096);
    settings.volume = std::clamp(settings.volume, 0.0, 2.0);

    // 点击高亮：半径与时长按面板/配置允许的范围裁。0 会让光圈画不出来（渲染器直接跳过），
    // 从配置文件里冒出一个 0 就是"勾着高亮却什么都看不到"，所以裁到下限而不是当成关闭。
    settings.clickHighlightRadius = std::clamp(settings.clickHighlightRadius, 2, 400);
    settings.clickHighlightWidth = std::clamp(settings.clickHighlightWidth, 0,
                                              settings.clickHighlightRadius - 1);
    settings.clickHighlightDurationMs = std::clamp(settings.clickHighlightDurationMs, 50, 5000);

    const int audioMode = static_cast<int>(settings.audioMode);
    if (audioMode < static_cast<int>(HydrocapAudioMode::None)
        || audioMode > static_cast<int>(HydrocapAudioMode::Mix)) {
        settings.audioMode = HydrocapAudioMode::None;
    }

    const int encoderPreference = static_cast<int>(settings.encoderPreference);
    if (encoderPreference < static_cast<int>(port::HydrocapEncoderPreference::Auto)
        || encoderPreference > static_cast<int>(port::HydrocapEncoderPreference::Hardware)) {
        settings.encoderPreference = port::HydrocapEncoderPreference::Auto;
    }

    const int previewBackend = static_cast<int>(settings.previewBackend);
    if (previewBackend < static_cast<int>(HydrocapPreviewBackend::Gpu)
        || previewBackend > static_cast<int>(HydrocapPreviewBackend::QPainter)) {
        settings.previewBackend = HydrocapPreviewBackend::Gpu;
    }

    // 分辨率：要么原始（0,0），要么两个正偶数。单边为 0 / 奇数 / 越界一律退回原始，
    // 不替用户猜一个"最接近的合法值"——那会录出一个他没选过的尺寸。
    const bool resolutionValid = settings.resolutionWidth == 0 && settings.resolutionHeight == 0;
    const bool resolutionScaled = settings.resolutionWidth >= 160
        && settings.resolutionWidth <= 7680 && settings.resolutionHeight >= 120
        && settings.resolutionHeight <= 4320 && settings.resolutionWidth % 2 == 0
        && settings.resolutionHeight % 2 == 0;
    if (!resolutionValid && !resolutionScaled) {
        settings.resolutionWidth = g_defaultResolutionWidth;
        settings.resolutionHeight = g_defaultResolutionHeight;
    }

    const int minimizeMode = static_cast<int>(settings.minimizeMode);
    if (minimizeMode < static_cast<int>(HydrocapMinimizeMode::None)
        || minimizeMode > static_cast<int>(HydrocapMinimizeMode::Tray)) {
        settings.minimizeMode = HydrocapMinimizeMode::Tray;
    }

    // 摄像头画中画：角落是枚举，越界就回右下；比例与边距按合成器能接受的范围裁。
    // 比例下限留 0.05（再小就只剩几个像素），上限 0.8（不能把整块屏幕盖住）。
    const int cameraCorner = static_cast<int>(settings.cameraCorner);
    if (cameraCorner < static_cast<int>(HydrocapCameraCorner::BottomRight)
        || cameraCorner > static_cast<int>(HydrocapCameraCorner::TopLeft)) {
        settings.cameraCorner = HydrocapCameraCorner::BottomRight;
    }
    settings.cameraScale = std::clamp(settings.cameraScale, 0.05, 0.8);
    // 坏 ini 里可能是 NaN 或离谱值：夹到合法区间，别让画中画跑到画面外面或大到盖住整屏。
    settings.cameraRectX = std::clamp(settings.cameraRectX, -8.0, 8.0);
    settings.cameraRectY = std::clamp(settings.cameraRectY, -8.0, 8.0);
    settings.cameraRectWidth = std::clamp(settings.cameraRectWidth, 0.05, 1.0);
    settings.cameraMargin = std::clamp(settings.cameraMargin, 0.0, 0.2);
    settings.cameraDeviceId = settings.cameraDeviceId.trimmed();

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

    // 系统不支持 window band 时不能保留这个开关，否则设置对话框里会是灰色勾选。
    if (!isWindowBandSupported()) {
        settings.floatingBarHighBand = false;
    }

    return settings;
}

HydrocapSettingsStore::HydrocapSettingsStore(QString filePath, QString group)
    : m_path(filePath.isEmpty() ? defaultSettingsPath() : std::move(filePath))
{
    m_group = group.isEmpty() ? QLatin1String(kGroup) : std::move(group);
}

bool HydrocapSettingsStore::hasSavedSettings() const
{
    QSettings file(m_path, QSettings::IniFormat);
    file.beginGroup(m_group);
    return file.contains(QStringLiteral("advancedMode"));
}

HydrocapRecordingSettings HydrocapSettingsStore::load()
{
    m_lastError.clear();

    HydrocapRecordingSettings defaults;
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

    file.beginGroup(m_group);

    HydrocapRecordingSettings settings = defaults;
    settings.videoDeviceId = file.value(QStringLiteral("videoDeviceId"), settings.videoDeviceId).toString();
    settings.windowId = file.value(QStringLiteral("windowId"), settings.windowId).toString();
    settings.regionEnabled = file.value(QStringLiteral("regionEnabled"), settings.regionEnabled).toBool();
    settings.region = QRect(file.value(QStringLiteral("regionX"), 0).toInt(),
                            file.value(QStringLiteral("regionY"), 0).toInt(),
                            file.value(QStringLiteral("regionWidth"), 0).toInt(),
                            file.value(QStringLiteral("regionHeight"), 0).toInt());
    settings.regionFrameVisible =
        file.value(QStringLiteral("regionFrameVisible"), settings.regionFrameVisible).toBool();
    settings.frameRate = file.value(QStringLiteral("frameRate"), settings.frameRate).toInt();
    settings.resolutionWidth =
        file.value(QStringLiteral("resolutionWidth"), settings.resolutionWidth).toInt();
    settings.resolutionHeight =
        file.value(QStringLiteral("resolutionHeight"), settings.resolutionHeight).toInt();
    settings.quality = file.value(QStringLiteral("quality"), settings.quality).toInt();
    settings.bitrateKbps = file.value(QStringLiteral("bitrateKbps"), settings.bitrateKbps).toInt();
    settings.queueMemoryLimitMb =
        file.value(QStringLiteral("queueMemoryLimitMb"), settings.queueMemoryLimitMb).toInt();
    settings.drawCursor = file.value(QStringLiteral("drawCursor"), settings.drawCursor).toBool();
    // 抓取方式存枚举的整数值。读到不认识的数字（手改配置、旧版本写的）就退回"自动"，
    // 而不是把野值塞进枚举——那会让后续 switch 落到未定义分支。
    {
        const int stored = file
                               .value(QStringLiteral("captureBackend"),
                                      static_cast<int>(settings.captureBackend))
                               .toInt();
        switch (static_cast<config::HydrocapCaptureBackend>(stored)) {
        case config::HydrocapCaptureBackend::Auto:
        case config::HydrocapCaptureBackend::Gdi:
        case config::HydrocapCaptureBackend::Dxgi:
        case config::HydrocapCaptureBackend::Wgc:
            settings.captureBackend = static_cast<config::HydrocapCaptureBackend>(stored);
            break;
        default: settings.captureBackend = config::HydrocapCaptureBackend::Auto; break;
        }
    }
    // 编码后端偏好同样按整数存；不认识的数字退回"自动"，不把野值塞进枚举。
    {
        const int stored = file
                               .value(QStringLiteral("encoderPreference"),
                                      static_cast<int>(settings.encoderPreference))
                               .toInt();
        switch (static_cast<port::HydrocapEncoderPreference>(stored)) {
        case port::HydrocapEncoderPreference::Auto:
        case port::HydrocapEncoderPreference::Software:
        case port::HydrocapEncoderPreference::Hardware:
            settings.encoderPreference = static_cast<port::HydrocapEncoderPreference>(stored);
            break;
        default: settings.encoderPreference = port::HydrocapEncoderPreference::Auto; break;
        }
    }
    settings.recordInputActivity = file.value(QStringLiteral("recordInputActivity"), false).toBool();
    settings.clickHighlight =
        file.value(QStringLiteral("clickHighlight"), settings.clickHighlight).toBool();
    settings.showClickHighlightOnScreen = file.value(QStringLiteral("showClickHighlightOnScreen"),
        settings.showClickHighlightOnScreen).toBool();
    settings.clickHighlightRadius =
        file.value(QStringLiteral("clickHighlightRadius"), settings.clickHighlightRadius).toInt();
    settings.clickHighlightWidth =
        file.value(QStringLiteral("clickHighlightWidth"), settings.clickHighlightWidth).toInt();
    settings.clickHighlightDurationMs =
        file.value(QStringLiteral("clickHighlightDurationMs"), settings.clickHighlightDurationMs)
            .toInt();
    settings.clickHighlightColor =
        QColor(file.value(QStringLiteral("clickHighlightColor"), settings.clickHighlightColor.name())
                   .toString());
    settings.clickHighlightShadowColor = QColor(
        file.value(QStringLiteral("clickHighlightShadowColor"),
                   settings.clickHighlightShadowColor.name())
            .toString());
    settings.audioMode = static_cast<HydrocapAudioMode>(
        file.value(QStringLiteral("audioMode"), static_cast<int>(settings.audioMode)).toInt());
    settings.audioDeviceId = file.value(QStringLiteral("audioDeviceId"), settings.audioDeviceId).toString();
    settings.audioDeviceId2 =
        file.value(QStringLiteral("audioDeviceId2"), settings.audioDeviceId2).toString();
    settings.volume = file.value(QStringLiteral("volume"), settings.volume).toDouble();
    settings.directory = file.value(QStringLiteral("directory"), settings.directory).toString();
    settings.screenshotShortcut =
        file.value(QStringLiteral("screenshotShortcut"), settings.screenshotShortcut).toString();
    settings.recordingShortcut =
        file.value(QStringLiteral("recordingShortcut"), settings.recordingShortcut).toString();
    settings.inputActivityShortcut =
        file.value(QStringLiteral("inputActivityShortcut"), settings.inputActivityShortcut).toString();
    settings.nameTemplate = file.value(QStringLiteral("nameTemplate"), settings.nameTemplate).toString();
    settings.container = file.value(QStringLiteral("container"), settings.container).toString();
    settings.countdownSeconds =
        file.value(QStringLiteral("countdownSeconds"), settings.countdownSeconds).toInt();
    settings.countdownBackground =
        QColor(file.value(QStringLiteral("countdownBackground"),
                          settings.countdownBackground.name())
                   .toString());
    // 旧版本默认背景是深色 #1f2430，现在统一成白底黑字。只迁移旧默认值，
    // 用户自己选过的其他颜色保持不动。
    if (settings.countdownBackground.name().compare(QStringLiteral("#1f2430"),
                                                    Qt::CaseInsensitive)
        == 0) {
        settings.countdownBackground = QColor(255, 255, 255);
    }
    settings.minimizeMode = static_cast<HydrocapMinimizeMode>(
        file.value(QStringLiteral("minimizeMode"), static_cast<int>(settings.minimizeMode)).toInt());
    settings.closeToTray = file.value(QStringLiteral("closeToTray"), settings.closeToTray).toBool();
    settings.advancedMode =
        file.value(QStringLiteral("advancedMode"), settings.advancedMode).toBool();
    settings.inheritFullSources = file.value(QStringLiteral("inheritFullSources"), false).toBool();
    settings.fullSourceLayers = file.value(QStringLiteral("fullSourceLayers")).toStringList();
    settings.fullSourcePositions = file.value(QStringLiteral("fullSourcePositions")).toStringList();
    settings.fullSourceProperties = file.value(QStringLiteral("fullSourceProperties")).toStringList();
    settings.fullHiddenSources = file.value(QStringLiteral("fullHiddenSources")).toUInt();
    settings.fullLockedSources = file.value(QStringLiteral("fullLockedSources")).toUInt();
    const QRectF placement = file.value(QStringLiteral("fullScreenPlacement"),
                                       settings.fullScreenPlacement).toRectF();
    if (placement.width() >= 0.05 && placement.width() <= 1.0
        && placement.height() >= 0.05 && placement.height() <= 1.0
        && std::abs(placement.x()) <= 8.0 && std::abs(placement.y()) <= 8.0) {
        settings.fullScreenPlacement = placement;
    }
    settings.previewSnapping = file.value(QStringLiteral("previewSnapping"), true).toBool();
    settings.previewOverlapSnapping = file.value(QStringLiteral("previewOverlapSnapping"), false).toBool();
    const int previewBackend =
        file.value(QStringLiteral("previewBackend"), static_cast<int>(settings.previewBackend)).toInt();
    if (previewBackend >= static_cast<int>(HydrocapPreviewBackend::Gpu)
        && previewBackend <= static_cast<int>(HydrocapPreviewBackend::QPainter)) {
        settings.previewBackend = static_cast<HydrocapPreviewBackend>(previewBackend);
    }
    settings.fullDrawingEnabled = file.value(QStringLiteral("fullDrawingEnabled"), false).toBool();
    settings.fullDrawingStrokes = file.value(QStringLiteral("fullDrawingStrokes")).toStringList();
    settings.fullScreenEnabled = file.value(QStringLiteral("fullScreenEnabled"), true).toBool();
    settings.fullSourceOrder = file.value(QStringLiteral("fullSourceOrder")).toStringList();
    settings.floatingBarHighBand =
        file.value(QStringLiteral("floatingBarHighBand"), settings.floatingBarHighBand)
            .toBool();
    settings.cameraEnabled =
        file.value(QStringLiteral("cameraEnabled"), settings.cameraEnabled).toBool();
    settings.cameraDeviceId =
        file.value(QStringLiteral("cameraDeviceId"), settings.cameraDeviceId).toString();
    settings.cameraCorner = static_cast<HydrocapCameraCorner>(
        file.value(QStringLiteral("cameraCorner"), static_cast<int>(settings.cameraCorner)).toInt());
    settings.cameraScale =
        file.value(QStringLiteral("cameraScale"), settings.cameraScale).toDouble();
    settings.cameraMargin =
        file.value(QStringLiteral("cameraMargin"), settings.cameraMargin).toDouble();
    settings.cameraMirror =
        file.value(QStringLiteral("cameraMirror"), settings.cameraMirror).toBool();
    settings.cameraPreview =
        file.value(QStringLiteral("cameraPreview"), settings.cameraPreview).toBool();
    settings.cameraClickThrough =
        file.value(QStringLiteral("cameraClickThrough"), settings.cameraClickThrough).toBool();
    settings.cameraHasRect =
        file.value(QStringLiteral("cameraHasRect"), settings.cameraHasRect).toBool();
    settings.cameraRectX =
        file.value(QStringLiteral("cameraRectX"), settings.cameraRectX).toDouble();
    settings.cameraRectY =
        file.value(QStringLiteral("cameraRectY"), settings.cameraRectY).toDouble();
    settings.cameraRectWidth =
        file.value(QStringLiteral("cameraRectWidth"), settings.cameraRectWidth).toDouble();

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

static void writeSettings(QSettings& file, const QString& group,
                          const HydrocapRecordingSettings& normalized)
{
    file.beginGroup(group);
    file.setValue(QStringLiteral("videoDeviceId"), normalized.videoDeviceId);
    file.setValue(QStringLiteral("windowId"), normalized.windowId);
    file.setValue(QStringLiteral("regionEnabled"), normalized.regionEnabled);
    file.setValue(QStringLiteral("regionX"), normalized.region.x());
    file.setValue(QStringLiteral("regionY"), normalized.region.y());
    file.setValue(QStringLiteral("regionWidth"), normalized.region.width());
    file.setValue(QStringLiteral("regionHeight"), normalized.region.height());
    file.setValue(QStringLiteral("regionFrameVisible"), normalized.regionFrameVisible);
    file.setValue(QStringLiteral("frameRate"), normalized.frameRate);
    file.setValue(QStringLiteral("resolutionWidth"), normalized.resolutionWidth);
    file.setValue(QStringLiteral("resolutionHeight"), normalized.resolutionHeight);
    file.setValue(QStringLiteral("quality"), normalized.quality);
    file.setValue(QStringLiteral("bitrateKbps"), normalized.bitrateKbps);
    file.setValue(QStringLiteral("queueMemoryLimitMb"), normalized.queueMemoryLimitMb);
    file.setValue(QStringLiteral("drawCursor"), normalized.drawCursor);
    file.setValue(QStringLiteral("captureBackend"), static_cast<int>(normalized.captureBackend));
    file.setValue(QStringLiteral("encoderPreference"),
                  static_cast<int>(normalized.encoderPreference));
    file.setValue(QStringLiteral("previewBackend"), static_cast<int>(normalized.previewBackend));
    file.setValue(QStringLiteral("recordInputActivity"), normalized.recordInputActivity);
    file.setValue(QStringLiteral("clickHighlight"), normalized.clickHighlight);
    file.setValue(QStringLiteral("showClickHighlightOnScreen"), normalized.showClickHighlightOnScreen);
    file.setValue(QStringLiteral("clickHighlightRadius"), normalized.clickHighlightRadius);
    file.setValue(QStringLiteral("clickHighlightWidth"), normalized.clickHighlightWidth);
    file.setValue(QStringLiteral("clickHighlightDurationMs"), normalized.clickHighlightDurationMs);
    file.setValue(QStringLiteral("clickHighlightColor"),
                  normalized.clickHighlightColor.name(QColor::HexRgb));
    file.setValue(QStringLiteral("clickHighlightShadowColor"),
                  normalized.clickHighlightShadowColor.name(QColor::HexRgb));
    file.setValue(QStringLiteral("audioMode"), static_cast<int>(normalized.audioMode));
    file.setValue(QStringLiteral("audioDeviceId"), normalized.audioDeviceId);
    file.setValue(QStringLiteral("audioDeviceId2"), normalized.audioDeviceId2);
    file.setValue(QStringLiteral("volume"), normalized.volume);
    file.setValue(QStringLiteral("directory"), normalized.directory);
    file.setValue(QStringLiteral("screenshotShortcut"), normalized.screenshotShortcut);
    file.setValue(QStringLiteral("recordingShortcut"), normalized.recordingShortcut);
    file.setValue(QStringLiteral("inputActivityShortcut"), normalized.inputActivityShortcut);
    file.setValue(QStringLiteral("nameTemplate"), normalized.nameTemplate);
    file.setValue(QStringLiteral("container"), normalized.container);
    file.setValue(QStringLiteral("countdownSeconds"), normalized.countdownSeconds);
    file.setValue(QStringLiteral("countdownBackground"),
                  normalized.countdownBackground.name(QColor::HexRgb));
    file.setValue(QStringLiteral("minimizeMode"), static_cast<int>(normalized.minimizeMode));
    file.setValue(QStringLiteral("closeToTray"), normalized.closeToTray);
    file.setValue(QStringLiteral("advancedMode"), normalized.advancedMode);
    file.setValue(QStringLiteral("inheritFullSources"), normalized.inheritFullSources);
    file.setValue(QStringLiteral("fullSourceLayers"), normalized.fullSourceLayers);
    file.setValue(QStringLiteral("fullSourcePositions"), normalized.fullSourcePositions);
    file.setValue(QStringLiteral("fullSourceProperties"), normalized.fullSourceProperties);
    file.setValue(QStringLiteral("fullHiddenSources"), normalized.fullHiddenSources);
    file.setValue(QStringLiteral("fullLockedSources"), normalized.fullLockedSources);
    file.setValue(QStringLiteral("fullScreenPlacement"), normalized.fullScreenPlacement);
    file.setValue(QStringLiteral("previewSnapping"), normalized.previewSnapping);
    file.setValue(QStringLiteral("previewOverlapSnapping"), normalized.previewOverlapSnapping);
    file.setValue(QStringLiteral("fullDrawingEnabled"), normalized.fullDrawingEnabled);
    file.setValue(QStringLiteral("fullDrawingStrokes"), normalized.fullDrawingStrokes);
    file.setValue(QStringLiteral("fullScreenEnabled"), normalized.fullScreenEnabled);
    file.setValue(QStringLiteral("fullSourceOrder"), normalized.fullSourceOrder);
    file.setValue(QStringLiteral("floatingBarHighBand"), normalized.floatingBarHighBand);
    file.setValue(QStringLiteral("cameraEnabled"), normalized.cameraEnabled);
    file.setValue(QStringLiteral("cameraPreview"), normalized.cameraPreview);
    file.setValue(QStringLiteral("cameraClickThrough"), normalized.cameraClickThrough);
    file.setValue(QStringLiteral("cameraHasRect"), normalized.cameraHasRect);
    file.setValue(QStringLiteral("cameraRectX"), normalized.cameraRectX);
    file.setValue(QStringLiteral("cameraRectY"), normalized.cameraRectY);
    file.setValue(QStringLiteral("cameraRectWidth"), normalized.cameraRectWidth);
    file.setValue(QStringLiteral("cameraDeviceId"), normalized.cameraDeviceId);
    file.setValue(QStringLiteral("cameraCorner"), static_cast<int>(normalized.cameraCorner));
    file.setValue(QStringLiteral("cameraScale"), normalized.cameraScale);
    file.setValue(QStringLiteral("cameraMargin"), normalized.cameraMargin);
    file.setValue(QStringLiteral("cameraMirror"), normalized.cameraMirror);
    file.endGroup();
}

bool HydrocapSettingsStore::save(const HydrocapRecordingSettings& settings)
{
    return save(settings, nullptr);
}

bool HydrocapSettingsStore::save(const HydrocapRecordingSettings& settings,
                               const HydrocapRecordingSettings* inactiveSources)
{
    m_lastError.clear();

    const HydrocapRecordingSettings normalized = sanitizeSettings(settings);

    const QFileInfo info(m_path);
    const QDir directory = info.absoluteDir();
    if (!directory.exists() && !QDir().mkpath(directory.absolutePath())) {
        m_lastError = QCoreApplication::translate(kContext, "建不出配置目录：%1")
                          .arg(QDir::toNativeSeparators(directory.absolutePath()));
        return false;
    }

    QSettings file(m_path, QSettings::IniFormat);
    writeSettings(file, m_group, normalized);
    if (inactiveSources != nullptr) {
        auto inactive = sanitizeSettings(*inactiveSources);
        inactive.fullSourceLayers.clear();
        inactive.fullSourcePositions.clear();
        inactive.fullSourceProperties.clear();
        inactive.fullHiddenSources = 0;
        inactive.fullLockedSources = 0;
        inactive.fullScreenPlacement = QRectF(0, 0, 1, 1);
        inactive.fullDrawingEnabled = false;
        inactive.fullDrawingStrokes.clear();
        inactive.fullScreenEnabled = true;
        inactive.fullSourceOrder.clear();
        writeSettings(file, QStringLiteral("inactiveSources"), inactive);
    }
    file.sync();

    if (file.status() != QSettings::NoError) {
        m_lastError = QCoreApplication::translate(kContext, "配置文件写不进去：%1")
                          .arg(QDir::toNativeSeparators(m_path));
        return false;
    }
    return true;
}

} // namespace hydrocap::gui
