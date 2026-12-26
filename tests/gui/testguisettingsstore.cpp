/**
 * @file testguisettingsstore.cpp
 * @brief 参数持久化：读写往返、缺失文件、手改坏的值如何落回默认。
 *
 * 这一层的价值在"读回来的东西能不能直接用"：配置文件是用户能拿记事本打开的，
 * 也可能是上一个版本写的。窗口拿到 `currentIndex == -1` 不会报错，只会在界面上留一栏
 * 空白、在点开始时给一个和界面无关的失败——所以坏值必须在这里被规整掉。
 *
 * 一律用临时目录：这些用例不该碰本机真正的 `settings.ini`。
 */

#include "gui/hydrocapsettingsstore.h"
#include "gui/hydrocapwindowband.h"

#include "hydrocap/config/hydrocaprecordingconfig.h"

#include <QDir>
#include <QFile>
#include <QRect>
#include <QStandardPaths>
#include <QString>
#include <QTemporaryDir>

#include <gtest/gtest.h>

#include <memory>
#include <string>

namespace {

using hydrocap::gui::defaultNameTemplate;
using hydrocap::gui::defaultOutputDirectory;
using hydrocap::gui::sanitizeSettings;
using hydrocap::gui::HydrocapAudioMode;
using hydrocap::gui::HydrocapCameraCorner;
using hydrocap::gui::HydrocapMinimizeMode;
using hydrocap::gui::HydrocapPreviewBackend;
using hydrocap::gui::HydrocapRecordingSettings;
using hydrocap::gui::HydrocapSettingsStore;

/**
 * @brief 一个临时配置文件路径；目录随对象析构删掉。
 */
class TempSettingsFile {
public:
    TempSettingsFile()
        : m_path(m_dir.filePath(QStringLiteral("settings.ini")))
    {
        EXPECT_TRUE(m_dir.isValid()) << "建不出临时目录";
    }

    [[nodiscard]] QString path() const noexcept { return m_path; }

    /** @brief 用原始文本覆盖配置文件（模拟手改 / 旧版本写的文件）。 */
    void writeRaw(const QByteArray& bytes) const
    {
        QFile file(m_path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(file.write(bytes), bytes.size());
    }

private:
    QTemporaryDir m_dir;
    QString m_path;
};

/** @brief 造一份"每一项都不是默认值"的取值，用来做往返比对。 */
HydrocapRecordingSettings customSettings()
{
    HydrocapRecordingSettings settings;
    settings.videoDeviceId = QStringLiteral("monitor:1");
    settings.regionEnabled = true;
    settings.region = QRect(-1600, 120, 800, 600);
    settings.regionFrameVisible = false;
    settings.frameRate = 60;
    settings.quality = 0; // 自定义码率
    settings.bitrateKbps = 9000;
    settings.queueMemoryLimitMb = 512;
    settings.drawCursor = false;
    // 混音是枚举里最大的那一档：它能不能原样落盘/读回，直接证明 sanitize 的上界没错位。
    settings.audioMode = HydrocapAudioMode::Mix;
    settings.audioDeviceId = QStringLiteral("{0.0.1.00000000}.{mic}");
    settings.audioDeviceId2 = QStringLiteral("{0.0.0.00000000}.{speaker}");
    settings.volume = 1.5;
    settings.directory = QStringLiteral("D:/recordings");
    settings.nameTemplate = QStringLiteral("demo_{date}");
    settings.container = QStringLiteral("mkv");
    settings.countdownSeconds = 5;
    settings.countdownBackground = QColor(90, 40, 70);
    // 光圈的两道颜色也要真落盘：它们是一对，任何一个没存下来，重启后光圈都会只剩单色，
    // 在背景同色时整圈消失。
    settings.clickHighlight = true;
    settings.clickHighlightRadius = 48;
    settings.clickHighlightWidth = 9;
    settings.showClickHighlightOnScreen = true;
    settings.clickHighlightDurationMs = 750;
    settings.clickHighlightColor = QColor(10, 220, 30);
    settings.clickHighlightShadowColor = QColor(70, 80, 90);
    settings.resolutionWidth = 1920;
    settings.resolutionHeight = 1080;
    settings.minimizeMode = HydrocapMinimizeMode::Taskbar;
    settings.advancedMode = true;
    // 系统不支持 band 时 sanitize 会强制关掉，往返比对也应按最终值来。
    settings.floatingBarHighBand = hydrocap::gui::isWindowBandSupported();
    // 显式选一个非默认值：RoundTrip 才能证明这个字段真的落盘/读回了。
    settings.encoderPreference = hydrocap::port::HydrocapEncoderPreference::Software;
    settings.previewBackend = HydrocapPreviewBackend::QPainter;
    settings.cameraEnabled = true;
    settings.cameraDeviceId = QStringLiteral("camera-xyz");
    settings.cameraCorner = HydrocapCameraCorner::TopLeft;
    settings.cameraScale = 0.35;
    settings.cameraMargin = 0.04;
    settings.cameraMirror = false;
    settings.cameraPreview = true;
    settings.cameraClickThrough = true;
    settings.cameraHasRect = true;
    settings.cameraRectX = 0.125;
    settings.cameraRectY = 0.25;
    settings.cameraRectWidth = 0.4;
    return settings;
}

/** @brief 逐字段比对两份取值，失败时给出字段名。 */
void expectSame(const HydrocapRecordingSettings& actual, const HydrocapRecordingSettings& expected)
{
    EXPECT_EQ(actual.videoDeviceId, expected.videoDeviceId) << "videoDeviceId";
    EXPECT_EQ(actual.regionEnabled, expected.regionEnabled) << "regionEnabled";
    EXPECT_EQ(actual.region, expected.region) << "region";
    EXPECT_EQ(actual.regionFrameVisible, expected.regionFrameVisible) << "regionFrameVisible";
    EXPECT_EQ(actual.frameRate, expected.frameRate) << "frameRate";
    EXPECT_EQ(actual.quality, expected.quality) << "quality";
    EXPECT_EQ(actual.bitrateKbps, expected.bitrateKbps) << "bitrateKbps";
    EXPECT_EQ(actual.queueMemoryLimitMb, expected.queueMemoryLimitMb) << "queueMemoryLimitMb";
    EXPECT_EQ(actual.drawCursor, expected.drawCursor) << "drawCursor";
    EXPECT_EQ(actual.audioMode, expected.audioMode) << "audioMode";
    EXPECT_EQ(actual.audioDeviceId, expected.audioDeviceId) << "audioDeviceId";
    EXPECT_EQ(actual.audioDeviceId2, expected.audioDeviceId2) << "audioDeviceId2";
    EXPECT_DOUBLE_EQ(actual.volume, expected.volume) << "volume";
    EXPECT_EQ(actual.directory, expected.directory) << "directory";
    EXPECT_EQ(actual.nameTemplate, expected.nameTemplate) << "nameTemplate";
    EXPECT_EQ(actual.container, expected.container) << "container";
    EXPECT_EQ(actual.countdownSeconds, expected.countdownSeconds) << "countdownSeconds";
    EXPECT_EQ(actual.countdownBackground, expected.countdownBackground) << "countdownBackground";
    EXPECT_EQ(actual.clickHighlight, expected.clickHighlight) << "clickHighlight";
    EXPECT_EQ(actual.clickHighlightRadius, expected.clickHighlightRadius) << "clickHighlightRadius";
    EXPECT_EQ(actual.clickHighlightWidth, expected.clickHighlightWidth);
    EXPECT_EQ(actual.showClickHighlightOnScreen, expected.showClickHighlightOnScreen);
    EXPECT_EQ(actual.clickHighlightDurationMs, expected.clickHighlightDurationMs)
        << "clickHighlightDurationMs";
    EXPECT_EQ(actual.clickHighlightColor, expected.clickHighlightColor) << "clickHighlightColor";
    EXPECT_EQ(actual.clickHighlightShadowColor, expected.clickHighlightShadowColor)
        << "clickHighlightShadowColor";
    EXPECT_EQ(actual.encoderPreference, expected.encoderPreference) << "encoderPreference";
    EXPECT_EQ(actual.previewBackend, expected.previewBackend) << "previewBackend";
    EXPECT_EQ(actual.resolutionWidth, expected.resolutionWidth) << "resolutionWidth";
    EXPECT_EQ(actual.resolutionHeight, expected.resolutionHeight) << "resolutionHeight";
    EXPECT_EQ(actual.minimizeMode, expected.minimizeMode) << "minimizeMode";
    EXPECT_EQ(actual.advancedMode, expected.advancedMode) << "advancedMode";
    EXPECT_EQ(actual.floatingBarHighBand, expected.floatingBarHighBand)
        << "floatingBarHighBand";
    EXPECT_EQ(actual.cameraEnabled, expected.cameraEnabled) << "cameraEnabled";
    EXPECT_EQ(actual.cameraDeviceId, expected.cameraDeviceId) << "cameraDeviceId";
    EXPECT_EQ(actual.cameraCorner, expected.cameraCorner) << "cameraCorner";
    EXPECT_DOUBLE_EQ(actual.cameraScale, expected.cameraScale) << "cameraScale";
    EXPECT_DOUBLE_EQ(actual.cameraMargin, expected.cameraMargin) << "cameraMargin";
    EXPECT_EQ(actual.cameraMirror, expected.cameraMirror) << "cameraMirror";
    EXPECT_EQ(actual.cameraPreview, expected.cameraPreview) << "cameraPreview";
    EXPECT_EQ(actual.cameraClickThrough, expected.cameraClickThrough) << "cameraClickThrough";
    EXPECT_EQ(actual.cameraHasRect, expected.cameraHasRect) << "cameraHasRect";
    EXPECT_DOUBLE_EQ(actual.cameraRectX, expected.cameraRectX) << "cameraRectX";
    EXPECT_DOUBLE_EQ(actual.cameraRectY, expected.cameraRectY) << "cameraRectY";
    EXPECT_DOUBLE_EQ(actual.cameraRectWidth, expected.cameraRectWidth) << "cameraRectWidth";
}

// ── 读写 ──────────────────────────────────────────────────────────────

TEST(HydrocapSettingsStoreTest, RoundTripKeepsEveryPanelValue)
{
    TempSettingsFile file;
    HydrocapSettingsStore store(file.path());

    HydrocapRecordingSettings written = customSettings();
    written.screenshotShortcut.clear();
    written.recordingShortcut = QStringLiteral("Ctrl+Shift+F8");
    ASSERT_TRUE(store.save(written)) << store.lastError().toStdString();
    EXPECT_TRUE(store.lastError().isEmpty());

    // 新开一个 store，确保读的是磁盘而不是内存里那份。
    HydrocapSettingsStore reloaded(file.path());
    const HydrocapRecordingSettings read = reloaded.load();
    EXPECT_TRUE(reloaded.lastError().isEmpty());
    expectSame(read, written);
    EXPECT_EQ(read.screenshotShortcut, written.screenshotShortcut);
    EXPECT_EQ(read.recordingShortcut, written.recordingShortcut);
}

TEST(HydrocapSettingsStoreTest, DefaultPathAddsNothingToAppConfigLocation)
{
    // Windows 上 `AppConfigLocation` 已经含 <组织>\<应用> 两层；实测落点是
    // `%LOCALAPPDATA%\hydrocap\hydrocap\settings.ini`。这里钉住"只加一个文件名"：
    // 再拼一次应用名会落到 `...\hydrocap\hydrocap\`，而 README 与 docs 写的是前者。
    const QString configDirectory =
        QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    if (configDirectory.isEmpty()) {
        GTEST_SKIP() << "这个环境下取不到 AppConfigLocation";
    }

    EXPECT_EQ(hydrocap::gui::defaultSettingsPath(),
              QDir(configDirectory).filePath(QStringLiteral("settings.ini")));
}

TEST(HydrocapSettingsStoreTest, MissingFileYieldsDefaults)
{
    TempSettingsFile file;
    HydrocapSettingsStore store(file.path());

    const HydrocapRecordingSettings settings = store.load();

    // 第一次启动不是错误：提示行不该出现"读不出来"。
    EXPECT_TRUE(store.lastError().isEmpty());
    EXPECT_EQ(settings.directory, defaultOutputDirectory());
    EXPECT_EQ(settings.frameRate, 30);
    EXPECT_EQ(settings.quality, 23);
    // 面板上码率输入框的初值，不是值对象的 0（0 表示"让编码器自选"）。
    EXPECT_EQ(settings.bitrateKbps, 6000);
    EXPECT_EQ(settings.queueMemoryLimitMb, 0) << "默认不限制队列内存，帧数优先";
    EXPECT_EQ(settings.countdownSeconds, 0);
    EXPECT_EQ(settings.container, QStringLiteral("mp4"));
    EXPECT_EQ(settings.nameTemplate, defaultNameTemplate());
    EXPECT_DOUBLE_EQ(settings.volume, 1.0);
    EXPECT_TRUE(settings.drawCursor);
    EXPECT_FALSE(settings.regionEnabled);
    EXPECT_EQ(settings.audioMode, HydrocapAudioMode::None);
}

TEST(HydrocapSettingsStoreTest, SaveCreatesMissingDirectories)
{
    QTemporaryDir root;
    ASSERT_TRUE(root.isValid());

    // 父目录也不存在：保存时要一路建出来，而不是失败。
    const QString path = QDir(root.path()).filePath(QStringLiteral("a/b/settings.ini"));
    HydrocapSettingsStore store(path);

    ASSERT_TRUE(store.save(customSettings())) << store.lastError().toStdString();
    EXPECT_TRUE(QFile::exists(path));
}

TEST(HydrocapSettingsStoreTest, SaveFailsWhenTheParentCannotBeCreated)
{
    QTemporaryDir root;
    ASSERT_TRUE(root.isValid());

    // 拿一个普通文件当"配置目录"：`mkpath` 在"父级是文件"时必然失败，比赌一个不存在的
    // 盘符可靠（盘符可能被 SUBST / 网络映射占着）。这条分支与 %LOCALAPPDATA% 写不进去
    // 是同一个：保存失败必须留下原因，窗口才有的可显示。
    const QString blockerPath = QDir(root.path()).filePath(QStringLiteral("blocked"));
    {
        QFile blocker(blockerPath);
        ASSERT_TRUE(blocker.open(QIODevice::WriteOnly));
        ASSERT_EQ(blocker.write("x", 1), 1);
    }

    HydrocapSettingsStore store(QDir(blockerPath).filePath(QStringLiteral("settings.ini")));
    EXPECT_FALSE(store.save(customSettings()));
    EXPECT_FALSE(store.lastError().isEmpty()) << "失败必须留下原因";
}

TEST(HydrocapSettingsStoreTest, SaveFailsWhenTheFileIsReadOnly)
{
    TempSettingsFile file;
    HydrocapSettingsStore store(file.path());
    ASSERT_TRUE(store.save(customSettings())) << store.lastError().toStdString();

    // 只读文件（Windows 上就是那条只读属性）：写入被拒绝时要报出来，而不是默默失败。
    ASSERT_TRUE(QFile::setPermissions(file.path(),
                                      QFileDevice::ReadOwner | QFileDevice::ReadUser));

    HydrocapRecordingSettings changed = customSettings();
    changed.frameRate = 15; // 与文件里现有的 60 不同
    const bool saved = store.save(changed);

    // 先把权限还原，否则临时目录析构时删不掉这个文件。
    QFile::setPermissions(file.path(), QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                           | QFileDevice::ReadUser | QFileDevice::WriteUser);

    EXPECT_FALSE(saved);
    EXPECT_FALSE(store.lastError().isEmpty()) << "写不进去要留下原因";
    // 只钉这一层的语义：报失败 + 有原因。盘上内容不断言——实测这条分支里 QSettings
    // 仍旧把值写进去了，只是 sync() 报了错，那是它自己的行为，不是这里的契约。
}

TEST(HydrocapSettingsStoreTest, UnparsableFileFallsBackToDefaultsAndSaysSo)
{
    TempSettingsFile file;
    // 文件在、但半截就断了（写盘时进程被杀会留下这种）：节头都没闭合。QSettings 会报
    // 解析失败，这时不能拿半份配置去填界面，也不能装作是"第一次启动"。
    file.writeRaw(QByteArrayLiteral("[recording\nframeRate=60\n"));

    HydrocapSettingsStore store(file.path());
    const HydrocapRecordingSettings settings = store.load();

    EXPECT_FALSE(store.lastError().isEmpty()) << "读不出来要让人知道，不能装作是第一次启动";
    EXPECT_EQ(settings.frameRate, 30);
    EXPECT_EQ(settings.quality, 23);
    EXPECT_EQ(settings.directory, defaultOutputDirectory());
}

TEST(HydrocapSettingsStoreTest, SavedFileIsReadableIni)
{
    TempSettingsFile file;
    HydrocapSettingsStore store(file.path());
    ASSERT_TRUE(store.save(customSettings()));

    QFile raw(file.path());
    ASSERT_TRUE(raw.open(QIODevice::ReadOnly));
    const QString text = QString::fromUtf8(raw.readAll());

    // 键名与组名是文件格式的契约：改名字等于让用户手改过的文件静默失效。
    // 只断言"是 INI、有这两个键"，不钉死空格与顺序（那是 QSettings 的实现细节）。
    EXPECT_TRUE(text.contains(QStringLiteral("[recording]")));
    EXPECT_TRUE(text.contains(QStringLiteral("frameRate")));
    EXPECT_TRUE(text.contains(QStringLiteral("container")));
}

// ── 坏值 ──────────────────────────────────────────────────────────────

TEST(HydrocapSettingsStoreTest, HandEditedValuesAreSanitizedOnLoad)
{
    TempSettingsFile file;
    // 用户拿着记事本改的：下拉框里没有的选项、越界的数值、空目录与空模板。
    file.writeRaw(QByteArrayLiteral(
        "[recording]\n"
        "frameRate=7\n"
        "quality=99\n"
        "bitrateKbps=1\n"
        "queueMemoryLimitMb=99999\n"
        "volume=9.5\n"
        "countdownSeconds=7\n"
        "countdownBackground=not-a-color\n"
        "clickHighlightColor=not-a-color\n"
        "clickHighlightShadowColor=\n"
        "container=webm\n"
        "audioMode=42\n"
        "encoderPreference=42\n"
        "resolutionWidth=1921\n"
        "resolutionHeight=1080\n"
        "minimizeMode=99\n"
        "nameTemplate=   \n"
        "directory=\n"));

    HydrocapSettingsStore store(file.path());
    const HydrocapRecordingSettings settings = store.load();

    EXPECT_EQ(settings.frameRate, 30);   // 不认识就退回默认，不猜"最接近的合法值"
    EXPECT_EQ(settings.quality, 23);
    EXPECT_EQ(settings.bitrateKbps, 500); // 裁到控件下限
    EXPECT_EQ(settings.queueMemoryLimitMb, 4096); // 裁到上限
    EXPECT_DOUBLE_EQ(settings.volume, 2.0);
    EXPECT_EQ(settings.countdownSeconds, 0);
    EXPECT_EQ(settings.countdownBackground, QColor(255, 255, 255))
        << "无效颜色退回默认背景色";
    EXPECT_EQ(settings.clickHighlightColor, QColor(255, 255, 255))
        << "手改坏的白色主色退回默认白，不能留成无效 QColor";
    EXPECT_EQ(settings.clickHighlightShadowColor, QColor(0, 0, 0))
        << "空值退回默认黑阴影";
    EXPECT_EQ(settings.container, QStringLiteral("mp4"));
    EXPECT_EQ(settings.audioMode, HydrocapAudioMode::None);
    EXPECT_EQ(settings.encoderPreference, hydrocap::port::HydrocapEncoderPreference::Auto)
        << "不认识的编码方式退回自动，不把野值塞进枚举";
    // 1921 是奇数：整个分辨率退回"原始"，不替用户猜一个 1920。
    EXPECT_EQ(settings.resolutionWidth, 0);
    EXPECT_EQ(settings.resolutionHeight, 0);
    EXPECT_EQ(settings.minimizeMode, HydrocapMinimizeMode::Tray);
    EXPECT_EQ(settings.nameTemplate, defaultNameTemplate());
    EXPECT_EQ(settings.directory, defaultOutputDirectory());
}

TEST(HydrocapSettingsStoreTest, SanitizeKeepsEvenResolutionAndRejectsInvalidMinimize)
{
    HydrocapRecordingSettings settings;
    settings.resolutionWidth = 1920;
    settings.resolutionHeight = 1080;
    EXPECT_EQ(sanitizeSettings(settings).resolutionWidth, 1920);
    EXPECT_EQ(sanitizeSettings(settings).resolutionHeight, 1080);

    settings.resolutionWidth = 1921;
    const auto odd = sanitizeSettings(settings);
    EXPECT_EQ(odd.resolutionWidth, 0) << "奇数宽不合法";
    EXPECT_EQ(odd.resolutionHeight, 0);

    settings.resolutionWidth = 1920;
    settings.resolutionHeight = 0;
    const auto half = sanitizeSettings(settings);
    EXPECT_EQ(half.resolutionWidth, 0) << "单边为 0 时按原始处理";
    EXPECT_EQ(half.resolutionHeight, 0);

    settings.resolutionHeight = 1080;
    settings.minimizeMode = static_cast<HydrocapMinimizeMode>(99);
    EXPECT_EQ(sanitizeSettings(settings).minimizeMode, HydrocapMinimizeMode::Tray);
}

TEST(HydrocapSettingsStoreTest, SanitizeAcceptsMixButNotValuesPastIt)
{
    HydrocapRecordingSettings settings;
    settings.audioMode = HydrocapAudioMode::Mix;
    // 混音是最大的一档：它必须能活过 sanitize，否则用户选了混音、重开变回"不录声音"。
    EXPECT_EQ(sanitizeSettings(settings).audioMode, HydrocapAudioMode::Mix);

    settings.audioMode = static_cast<HydrocapAudioMode>(4);
    EXPECT_EQ(sanitizeSettings(settings).audioMode, HydrocapAudioMode::None)
        << "越界值只能退回不录声音，不能夹到最近的一档";
}

TEST(HydrocapSettingsStoreTest, SanitizeAcceptsPreviewBackendEnumAndRejectsUnknown)
{
    HydrocapRecordingSettings settings;
    EXPECT_EQ(settings.previewBackend, HydrocapPreviewBackend::Gpu) << "默认优先GPU";

    settings.previewBackend = HydrocapPreviewBackend::QPainter;
    EXPECT_EQ(sanitizeSettings(settings).previewBackend, HydrocapPreviewBackend::QPainter);

    settings.previewBackend = static_cast<HydrocapPreviewBackend>(3);
    EXPECT_EQ(sanitizeSettings(settings).previewBackend, HydrocapPreviewBackend::Gpu)
        << "未知后端不能夹到别的有效档位";
}

TEST(HydrocapSettingsStoreTest, OddRegionIsMadeEvenAndKeepsNegativeOrigin)
{
    TempSettingsFile file;
    file.writeRaw(QByteArrayLiteral(
        "[recording]\n"
        "regionEnabled=true\n"
        "regionX=-1920\n"
        "regionY=-100\n"
        "regionWidth=801\n"
        "regionHeight=601\n"));

    HydrocapSettingsStore store(file.path());
    const HydrocapRecordingSettings settings = store.load();

    // H.264 的 yuv420p 要求偶数尺寸；采集层不替调用方补边。
    EXPECT_TRUE(settings.regionEnabled);
    EXPECT_EQ(settings.region, QRect(-1920, -100, 800, 600));
}

TEST(HydrocapSettingsStoreTest, DegenerateRegionIsTreatedAsNoRegion)
{
    TempSettingsFile file;
    file.writeRaw(QByteArrayLiteral(
        "[recording]\n"
        "regionEnabled=true\n"
        "regionWidth=1\n"
        "regionHeight=600\n"));

    HydrocapSettingsStore store(file.path());
    const HydrocapRecordingSettings settings = store.load();

    // 1 像素宽取偶后是 0，不能留一个必然被 validate() 拒掉的矩形。
    EXPECT_FALSE(settings.regionEnabled);
    EXPECT_TRUE(settings.region.isEmpty());
}

TEST(HydrocapSettingsStoreTest, SaveAlsoNormalizesWhatItWrites)
{
    TempSettingsFile file;
    HydrocapSettingsStore store(file.path());

    HydrocapRecordingSettings bogus;
    bogus.directory = QStringLiteral("D:/tmp");
    bogus.frameRate = 7;
    bogus.volume = 9.0;
    bogus.container = QStringLiteral("webm");
    ASSERT_TRUE(store.save(bogus));

    HydrocapSettingsStore reloaded(file.path());
    const HydrocapRecordingSettings settings = reloaded.load();
    EXPECT_EQ(settings.frameRate, 30);
    EXPECT_DOUBLE_EQ(settings.volume, 2.0);
    EXPECT_EQ(settings.container, QStringLiteral("mp4"));
}

TEST(HydrocapSettingsStoreTest, EveryOfferedContainerSurvivesSaveAndLoad)
{
    // 回归：主窗口与设置对话框的下拉都按 config::allContainers() 生成，所以列出的每一种
    // 容器都必须存得下来、读回来还是它自己。旧实现的白名单只写了 mp4/mkv，选
    // avi/flv/wav/mov 保存后重开会静默变回 mp4——本次就是这条用例抓的。
    TempSettingsFile file;
    const hydrocap::config::HydrocapContainerProfile* const* item =
        hydrocap::config::allContainers();
    ASSERT_NE(*item, nullptr) << "容器表不该是空的";

    for (; *item != nullptr; ++item) {
        HydrocapSettingsStore store(file.path());
        HydrocapRecordingSettings settings;
        settings.container = QString::fromUtf8((*item)->name);

        ASSERT_TRUE(store.save(settings)) << (*item)->name;

        HydrocapSettingsStore reloaded(file.path());
        EXPECT_EQ(reloaded.load().container, settings.container)
            << "容器 " << (*item)->name << " 存进去之后读回来变了样";
    }
}

TEST(HydrocapSettingsStoreTest, SanitizeDoesNotKeepRegionWhileItIsOff)
{
    // 值对象层面的直接断言：区域关掉时不该把上一个矩形留在配置里，
    // 否则"下次启动还在录那块"的错觉只会来自这份残留。
    HydrocapRecordingSettings settings;
    settings.regionEnabled = false;
    settings.region = QRect(10, 10, 640, 480);

    const HydrocapRecordingSettings normalized = sanitizeSettings(settings);
    EXPECT_FALSE(normalized.regionEnabled);
    EXPECT_TRUE(normalized.region.isEmpty());
}

TEST(HydrocapSettingsStoreTest, SanitizeDropsRegionWhenAWindowIsSet)
{
    // 配置文件可能被手改过，也可能来自旧版本。窗口与区域同时开着是自相矛盾的：
    // 采集按窗口走、文件却写着两个目标，下次启动先恢复窗口、区域被丢掉。
    HydrocapRecordingSettings settings;
    settings.windowId = QStringLiteral("196717");
    settings.regionEnabled = true;
    settings.region = QRect(10, 10, 640, 480);

    const HydrocapRecordingSettings normalized = sanitizeSettings(settings);
    EXPECT_EQ(normalized.windowId, QStringLiteral("196717")) << "窗口本身要留着";
    EXPECT_FALSE(normalized.regionEnabled) << "有窗口就不该再留着区域";
    EXPECT_TRUE(normalized.region.isEmpty());
}

TEST(HydrocapSettingsStoreTest, SanitizeTrimsWindowId)
{
    // 配置文件里带空格的 id 解析不出来，但错在"前后空格"这件事应当在这里就被吸收掉，
    // 而不是让用户看到"窗口已经关了"。
    HydrocapRecordingSettings settings;
    settings.windowId = QStringLiteral("  196717  ");

    EXPECT_EQ(sanitizeSettings(settings).windowId, QStringLiteral("196717"));
}

TEST(HydrocapSettingsStoreTest, SanitizeKeepsRegionWhenThereIsNoWindow)
{
    // 反向：没有窗口时区域必须原样留着——别把上面那条清理写成"永远清区域"。
    HydrocapRecordingSettings settings;
    settings.windowId.clear();
    settings.regionEnabled = true;
    settings.region = QRect(10, 10, 640, 480);

    const HydrocapRecordingSettings normalized = sanitizeSettings(settings);
    EXPECT_TRUE(normalized.regionEnabled);
    EXPECT_EQ(normalized.region, QRect(10, 10, 640, 480));
}

TEST(HydrocapSettingsStoreTest, SanitizeClampsTheCameraOverlay)
{
    HydrocapRecordingSettings settings;
    settings.cameraCorner = static_cast<HydrocapCameraCorner>(99);
    settings.cameraRectX = 40.0;
    settings.cameraRectY = -20.0;
    settings.cameraRectWidth = 9.0;
    settings.cameraScale = 4.0;
    settings.cameraMargin = -1.0;
    settings.cameraDeviceId = QStringLiteral("  camera-1  ");

    const HydrocapRecordingSettings normalized = sanitizeSettings(settings);
    // 越界的角落落回右下（默认），比例/边距按合成器能接受的边界裁，id 去空格。
    EXPECT_EQ(normalized.cameraCorner, HydrocapCameraCorner::BottomRight);
    EXPECT_DOUBLE_EQ(normalized.cameraScale, 0.8);
    EXPECT_DOUBLE_EQ(normalized.cameraRectX, 8.0);
    EXPECT_DOUBLE_EQ(normalized.cameraRectY, -8.0);
    EXPECT_DOUBLE_EQ(normalized.cameraRectWidth, 0.8);
    EXPECT_DOUBLE_EQ(normalized.cameraMargin, 0.0);
    EXPECT_EQ(normalized.cameraDeviceId, QStringLiteral("camera-1"));

    settings.cameraCorner = HydrocapCameraCorner::TopRight;
    settings.cameraScale = 0.001;
    const HydrocapRecordingSettings tiny = sanitizeSettings(settings);
    EXPECT_EQ(tiny.cameraCorner, HydrocapCameraCorner::TopRight);
    EXPECT_DOUBLE_EQ(tiny.cameraScale, 0.05);
}

} // namespace
