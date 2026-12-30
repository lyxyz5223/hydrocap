/**
 * @file testguieditormodel.cpp
 * @brief 剪辑器模块化后的数据模型、撤销/重做栈、.hcap.json 工程持久化、自定义帧率导出与字幕入口测试。
 */

#include "guieventpump.h"

#include "gui/hydrocapeditorexport.h"
#include "gui/hydrocapeditormodel.h"
#include "gui/hydrocapeditorwindow.h"
#include "gui/hydrocapsubtitledialog.h"
#include "media/hydrocapmediaengine.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QDir>
#include <QFileInfo>
#include <QImage>
#include <QListWidget>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTimer>

#include <atomic>

namespace hydrocap::gui {
namespace {

using namespace hydrocap::gui::editor;

TEST(HydrocapEditorHistoryTest, UndoRedoDeduplicatesAndClearsRedoBranch)
{
    HydrocapEditorHistory history(4);
    Project project;
    project.videoTracks = {QStringLiteral("视频 1")};
    project.tracks = {QStringLiteral("效果 1")};
    history.reset(captureSnapshot(project));

    EXPECT_FALSE(history.canUndo());
    EXPECT_FALSE(history.canRedo());
    // 相同快照不入栈
    EXPECT_FALSE(history.commit(captureSnapshot(project)));
    EXPECT_FALSE(history.canUndo());

    // 连续变更 3 步
    project.tracks.append(QStringLiteral("效果 2"));
    EXPECT_TRUE(history.commit(captureSnapshot(project)));
    project.tracks.append(QStringLiteral("效果 3"));
    EXPECT_TRUE(history.commit(captureSnapshot(project)));
    project.tracks.append(QStringLiteral("效果 4"));
    EXPECT_TRUE(history.commit(captureSnapshot(project)));

    EXPECT_EQ(history.undoCount(), 3);
    EXPECT_EQ(history.redoCount(), 0);

    ProjectSnapshot restored;
    ASSERT_TRUE(history.undo(restored));
    EXPECT_EQ(restored.tracks.size(), 3);
    ASSERT_TRUE(history.undo(restored));
    EXPECT_EQ(restored.tracks.size(), 2);
    EXPECT_EQ(history.redoCount(), 2);

    // 重做一步
    ASSERT_TRUE(history.redo(restored));
    EXPECT_EQ(restored.tracks.size(), 3);

    // 在撤销分支上提交新修改会清空 redo（当前栈为 [S0, S1, S2, 新分支]，可撤销 3 步）
    applySnapshot(project, restored);
    project.tracks.append(QStringLiteral("新分支"));
    EXPECT_TRUE(history.commit(captureSnapshot(project)));
    EXPECT_FALSE(history.canRedo());
    EXPECT_EQ(history.undoCount(), 3);
}

TEST(HydrocapEditorProjectIoTest, SavesAndLoadsProjectWithClipsEffectsAndKeyframes)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString projectPath = dir.filePath(QStringLiteral("demo.hcap.json"));

    Project original;
    original.videoTracks = {QStringLiteral("主轨"), QStringLiteral("画中画")};
    original.tracks = {QStringLiteral("镜头轨"), QStringLiteral("标注轨")};
    original.nextAutoRun = 7;
    original.autoZoom.zoom = 2.25;
    original.autoZoom.holdMs = 800;

    Asset asset;
    asset.path = dir.filePath(QStringLiteral("clip.mp4"));
    asset.length = 5000;
    asset.image = false;
    asset.audio = true;
    asset.videoSize = QSize(1920, 1080);
    asset.fps = 60;

    Clip clip;
    clip.start = 250;
    clip.track = 1;
    clip.slices.append(Slice{asset, 500, 3000});
    original.clips.append(clip);

    Effect effect = makeEffect(EffectKind::Camera, 300, 2000);
    effect.track = 1;
    effect.zoom = 2.4;
    effect.text = QStringLiteral("重点说明");
    effect.manualFocus = QPointF(0.25, 0.75);
    effect.camera.mode = CameraMode::Follow;
    effect.camera.settleMs = 640;
    effect.camera.motionCurve = Curve::EaseOut;
    putKey(effect.channels[int(Property::Scale)],
           Keyframe{0, 1.5, Curve::Bezier, QPointF(0.2, 0.1), QPointF(0.8, 0.9)});
    putKey(effect.channels[int(Property::Scale)], Keyframe{1000, 2.4, Curve::Hold});
    original.effects.append(effect);

    QString error;
    ASSERT_TRUE(saveProjectJson(original, asset.path, projectPath, &error))
        << error.toStdString();

    Project loaded;
    QString loadedOriginal;
    ASSERT_TRUE(loadProjectJson(projectPath, loaded, loadedOriginal, &error))
        << error.toStdString();

    EXPECT_EQ(loadedOriginal, asset.path);
    EXPECT_EQ(loaded.videoTracks, original.videoTracks);
    EXPECT_EQ(loaded.tracks, original.tracks);
    EXPECT_EQ(loaded.nextAutoRun, 7U);
    EXPECT_DOUBLE_EQ(loaded.autoZoom.zoom, 2.25);
    EXPECT_EQ(loaded.autoZoom.holdMs, 800);
    ASSERT_EQ(loaded.clips.size(), 1);
    EXPECT_EQ(loaded.clips[0].start, 250);
    EXPECT_EQ(loaded.clips[0].track, 1);
    ASSERT_EQ(loaded.clips[0].slices.size(), 1);
    EXPECT_EQ(loaded.clips[0].slices[0].asset.fps, 60);
    EXPECT_EQ(loaded.clips[0].slices[0].asset.videoSize, QSize(1920, 1080));
    ASSERT_EQ(loaded.effects.size(), 1);
    EXPECT_EQ(loaded.effects[0].kind, EffectKind::Camera);
    EXPECT_EQ(loaded.effects[0].text, QStringLiteral("重点说明"));
    ASSERT_TRUE(loaded.effects[0].manualFocus.has_value());
    EXPECT_EQ(*loaded.effects[0].manualFocus, QPointF(0.25, 0.75));
    EXPECT_EQ(loaded.effects[0].camera.settleMs, 640);
    EXPECT_EQ(loaded.effects[0].camera.motionCurve, Curve::EaseOut);
    ASSERT_EQ(loaded.effects[0].channels[int(Property::Scale)].size(), 2);
    EXPECT_EQ(loaded.effects[0].channels[int(Property::Scale)][0].curve, Curve::Bezier);
    EXPECT_EQ(loaded.effects[0].channels[int(Property::Scale)][1].curve, Curve::Hold);
    EXPECT_TRUE(sameProjectSnapshot(captureSnapshot(original), captureSnapshot(loaded)));
}

TEST(HydrocapEditorExportTest, ExportsAt60FpsWithCustomOptions)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    const QString imagePath = dir.filePath(QStringLiteral("frame.png"));
    QImage sample(160, 120, QImage::Format_RGB32);
    sample.fill(QColor(30, 90, 160));
    ASSERT_TRUE(sample.save(imagePath));

    Asset asset = inspectAsset(imagePath, false);
    ASSERT_TRUE(asset.image);

    Project project;
    Clip clip;
    clip.start = 0;
    clip.track = 0;
    clip.slices.append(Slice{asset, 0, 1000});
    project.clips.append(clip);

    const QString outPath = dir.filePath(QStringLiteral("export60.mp4"));
    ExportRequest request;
    request.project = project;
    request.start = 0;
    request.end = 1000;
    request.path = outPath;
    request.size = QSize(160, 120);
    request.fps = 60;
    request.options.quality = media::HydrocapExportQuality::High;
    request.options.encoder = media::HydrocapExportEncoder::Software;

    std::atomic_bool cancelled{false};
    std::atomic_int progress{0};
    const QString err = exportProject(request, cancelled, progress);
    ASSERT_TRUE(err.isEmpty()) << err.toStdString();
    ASSERT_TRUE(QFileInfo::exists(outPath));

    media::HydrocapMediaProbe probe{};
    std::string probeErr;
    ASSERT_TRUE(media::HydrocapMediaEngine::probe(outPath.toStdString(), probe, &probeErr))
        << probeErr;
    EXPECT_TRUE(probe.hasVideo);
    EXPECT_EQ(probe.fps, 60);
    EXPECT_NEAR(probe.durationSeconds, 1.0, 0.12);
}

TEST(HydrocapEditorWindowUpgradeTest, SupportsUndoRedoProjectPersistenceAndSubtitleTrigger)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString imagePath = dir.filePath(QStringLiteral("clip.png"));
    QImage sample(160, 120, QImage::Format_RGB32);
    sample.fill(QColor(40, 100, 180));
    ASSERT_TRUE(sample.save(imagePath));

    HydrocapEditorWindow editor;
    editor.openRecording(imagePath, dir.path());
    test::pumpEvents();

    auto* undoBtn = editor.findChild<QPushButton*>(QStringLiteral("editorUndo"));
    auto* redoBtn = editor.findChild<QPushButton*>(QStringLiteral("editorRedo"));
    auto* saveBtn = editor.findChild<QPushButton*>(QStringLiteral("editorSaveProject"));
    auto* openBtn = editor.findChild<QPushButton*>(QStringLiteral("editorOpenProject"));
    auto* subtitleBtn = editor.findChild<QPushButton*>(QStringLiteral("editorSubtitles"));
    auto* addTrackBtn = editor.findChild<QPushButton*>(QStringLiteral("editorAddTrack"));
    ASSERT_TRUE(undoBtn && redoBtn && saveBtn && openBtn && subtitleBtn && addTrackBtn);

    EXPECT_FALSE(editor.canUndo());
    EXPECT_FALSE(undoBtn->isEnabled());

    // 添加一条效果轨道，触发 Undo 节点。
    addTrackBtn->click();
    test::pumpEvents();
    EXPECT_TRUE(editor.canUndo());
    EXPECT_TRUE(undoBtn->isEnabled());
    EXPECT_FALSE(editor.canRedo());

    // 撤销后可重做。
    undoBtn->click();
    test::pumpEvents();
    EXPECT_FALSE(editor.canUndo());
    EXPECT_TRUE(editor.canRedo());
    EXPECT_TRUE(redoBtn->isEnabled());

    // 重做恢复。
    redoBtn->click();
    test::pumpEvents();
    EXPECT_TRUE(editor.canUndo());
    EXPECT_FALSE(editor.canRedo());

    // 工程保存与重新加载。
    const QString hcapPath = dir.filePath(QStringLiteral("saved.hcap.json"));
    QString ioError;
    ASSERT_TRUE(editor.saveProjectToFile(hcapPath, &ioError)) << ioError.toStdString();
    ASSERT_TRUE(QFileInfo::exists(hcapPath));
    ASSERT_TRUE(editor.openProjectFromFile(hcapPath, &ioError)) << ioError.toStdString();
    EXPECT_FALSE(editor.canUndo());

    // 字幕与配音对话框按钮点击打开 HydrocapSubtitleDialog。
    bool dialogOpened = false;
    QTimer closeModal;
    closeModal.setInterval(20);
    QObject::connect(&closeModal, &QTimer::timeout, &editor, [&] {
        if (auto* dlg = qobject_cast<HydrocapSubtitleDialog*>(QApplication::activeModalWidget())) {
            dialogOpened = true;
            dlg->close();
        }
    });
    closeModal.start();
    subtitleBtn->click();
    closeModal.stop();
    EXPECT_TRUE(dialogOpened);
}

} // namespace
} // namespace hydrocap::gui
