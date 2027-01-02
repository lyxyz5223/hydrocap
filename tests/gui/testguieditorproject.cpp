#include "gui/hydrocapeditormodel.h"
#include "gui/hydrocapeditorwindow.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QImage>
#include <QMessageBox>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTimer>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace hydrocap::gui::editor {
namespace {

TEST(HydrocapEditorProjectIoTest, PreservesLegalScalesCameraSettingsAndKeyframesOnReopen)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString projectPath = dir.filePath(QStringLiteral("demo.hcap.json"));
    const QString mediaPath = dir.filePath(QStringLiteral("clip.mp4"));

    Project original;
    original.videoTracks = {QStringLiteral("主轨"), QStringLiteral("画中画")};
    original.tracks = {QStringLiteral("镜头轨"), QStringLiteral("文字轨")};
    original.nextAutoRun = 7;
    // 合法的 >8× 自动放大倍率（UI 范围 1..10×）不得在重开时被截断。
    original.autoZoom.zoom = 9.75;
    original.autoZoom.leadMs = 450;
    original.autoZoom.holdMs = 800;
    original.autoZoom.returnMs = 550;
    original.autoZoom.mergeMs = 420;
    original.autoZoom.mergeRadius = 0.08;

    Asset asset;
    asset.path = mediaPath;
    asset.length = 5000;
    asset.image = false;
    asset.audio = true;
    asset.videoSize = QSize(1920, 1080);

    Clip clip;
    clip.start = 250;
    clip.track = 1;
    clip.slices.append(Slice{asset, 500, 3000});
    original.clips.append(clip);

    // 1. 合法的 <1× 文字字号倍率（UI 范围 0.3..5×）与关键帧不得被改写为 1.0。
    Effect label = makeEffect(EffectKind::Label, 100, 1500);
    label.track = 1;
    label.text = QStringLiteral("小字标注");
    label.zoom = 0.5;
    putKey(label.channels[int(Property::Scale)], Keyframe{0, 0.35, Curve::Linear});
    putKey(label.channels[int(Property::Scale)], Keyframe{1000, 0.85, Curve::Smooth});
    original.effects.append(label);

    // 2. 合法的 >8× 放大效果（UI 范围 1..10×）且保留 holdSafeArea=true。
    Effect zoom = makeEffect(EffectKind::Zoom, 300, 2000);
    zoom.track = 0;
    zoom.zoom = 9.5;
    zoom.camera.holdSafeArea = true;
    original.effects.append(zoom);

    // 3. 合法的 10× 摄像机效果及关键帧（UI 范围 1..10×），保留 holdSafeArea=false 与贝塞尔关键帧。
    Effect camera = makeEffect(EffectKind::Camera, 2400, 1200);
    camera.track = 0;
    camera.zoom = 10.0;
    camera.manualFocus = QPointF(0.25, 0.75);
    camera.camera.mode = CameraMode::Follow;
    camera.camera.settleMs = 640;
    camera.camera.motionCurve = Curve::EaseOut;
    camera.camera.holdSafeArea = false;
    putKey(camera.channels[int(Property::Scale)],
           Keyframe{0, 1.5, Curve::Bezier, QPointF(0.2, 0.1), QPointF(0.8, 0.9)});
    putKey(camera.channels[int(Property::Scale)], Keyframe{900, 9.25, Curve::Hold});
    original.effects.append(camera);

    QString error;
    ASSERT_TRUE(saveProjectJson(original, mediaPath, projectPath, &error)) << error.toStdString();

    Project loaded;
    QString loadedOriginal;
    ASSERT_TRUE(loadProjectJson(projectPath, loaded, loadedOriginal, &error)) << error.toStdString();

    EXPECT_EQ(loadedOriginal, mediaPath);
    EXPECT_EQ(loaded.videoTracks, original.videoTracks);
    EXPECT_EQ(loaded.tracks, original.tracks);
    EXPECT_EQ(loaded.nextAutoRun, 7U);
    EXPECT_DOUBLE_EQ(loaded.autoZoom.zoom, 9.75);
    EXPECT_EQ(loaded.autoZoom.leadMs, 450);
    EXPECT_EQ(loaded.autoZoom.holdMs, 800);
    EXPECT_EQ(loaded.autoZoom.returnMs, 550);

    ASSERT_EQ(loaded.clips.size(), 1);
    EXPECT_EQ(loaded.clips[0].start, 250);
    EXPECT_EQ(loaded.clips[0].track, 1);
    ASSERT_EQ(loaded.clips[0].slices.size(), 1);
    EXPECT_EQ(loaded.clips[0].slices[0].asset.videoSize, QSize(1920, 1080));

    ASSERT_EQ(loaded.effects.size(), 3);
    EXPECT_EQ(loaded.effects[0].kind, EffectKind::Label);
    EXPECT_DOUBLE_EQ(loaded.effects[0].zoom, 0.5);
    ASSERT_EQ(loaded.effects[0].channels[int(Property::Scale)].size(), 2);
    EXPECT_DOUBLE_EQ(loaded.effects[0].channels[int(Property::Scale)][0].value, 0.35);
    EXPECT_DOUBLE_EQ(loaded.effects[0].channels[int(Property::Scale)][1].value, 0.85);

    EXPECT_EQ(loaded.effects[1].kind, EffectKind::Zoom);
    EXPECT_DOUBLE_EQ(loaded.effects[1].zoom, 9.5);
    EXPECT_TRUE(loaded.effects[1].camera.holdSafeArea);

    EXPECT_EQ(loaded.effects[2].kind, EffectKind::Camera);
    EXPECT_DOUBLE_EQ(loaded.effects[2].zoom, 10.0);
    EXPECT_FALSE(loaded.effects[2].camera.holdSafeArea);
    ASSERT_TRUE(loaded.effects[2].manualFocus.has_value());
    EXPECT_EQ(*loaded.effects[2].manualFocus, QPointF(0.25, 0.75));
    EXPECT_EQ(loaded.effects[2].camera.settleMs, 640);
    EXPECT_EQ(loaded.effects[2].camera.motionCurve, Curve::EaseOut);
    ASSERT_EQ(loaded.effects[2].channels[int(Property::Scale)].size(), 2);
    EXPECT_EQ(loaded.effects[2].channels[int(Property::Scale)][0].curve, Curve::Bezier);
    EXPECT_DOUBLE_EQ(loaded.effects[2].channels[int(Property::Scale)][1].value, 9.25);
    EXPECT_EQ(loaded.effects[2].channels[int(Property::Scale)][1].curve, Curve::Hold);
}

TEST(HydrocapEditorProjectIoTest, FailedOverwritePreservesExistingProjectFile)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString projectPath = dir.filePath(QStringLiteral("atomic.hcap.json"));

    Project original;
    original.tracks = {QStringLiteral("旧工程轨道")};
    original.autoZoom.zoom = 2.5;
    Effect oldLabel = makeEffect(EffectKind::Label, 0, 1000);
    oldLabel.text = QStringLiteral("旧内容");
    oldLabel.zoom = 0.6;
    original.effects.append(oldLabel);

    QString error;
    ASSERT_TRUE(saveProjectJson(original, QStringLiteral("old.mp4"), projectPath, &error))
        << error.toStdString();

    QFile beforeFile(projectPath);
    ASSERT_TRUE(beforeFile.open(QIODevice::ReadOnly));
    const QByteArray originalBytes = beforeFile.readAll();
    beforeFile.close();
    ASSERT_FALSE(originalBytes.isEmpty());

    // 构造覆盖保存目标：锁定已有工程文件阻止替换提交，验证失败时不会破坏旧工程。
    Project replacement;
    replacement.tracks = {QStringLiteral("新工程轨道")};
    replacement.autoZoom.zoom = 4.0;

#ifdef Q_OS_WIN
    const std::wstring widePath = QDir::toNativeSeparators(projectPath).toStdWString();
    const HANDLE lockHandle = CreateFileW(widePath.c_str(), GENERIC_READ, 0, nullptr,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(lockHandle, INVALID_HANDLE_VALUE);
#else
    ASSERT_TRUE(QFile::setPermissions(projectPath, QFileDevice::ReadOwner));
#endif

    QString overwriteError;
    const bool saved = saveProjectJson(replacement, QStringLiteral("new.mp4"), projectPath,
                                       &overwriteError);

#ifdef Q_OS_WIN
    CloseHandle(lockHandle);
#else
    (void)QFile::setPermissions(projectPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
#endif

    EXPECT_FALSE(saved) << "覆盖只读/被锁定工程文件时应失败";
    EXPECT_FALSE(overwriteError.isEmpty());

    QFile afterFile(projectPath);
    ASSERT_TRUE(afterFile.open(QIODevice::ReadOnly));
    const QByteArray afterBytes = afterFile.readAll();
    afterFile.close();
    EXPECT_EQ(afterBytes, originalBytes) << "覆盖保存失败时必须完整保留旧工程文件内容";

    Project reloaded;
    QString reloadedOriginal;
    ASSERT_TRUE(loadProjectJson(projectPath, reloaded, reloadedOriginal, &error))
        << error.toStdString();
    EXPECT_EQ(reloadedOriginal, QDir::cleanPath(dir.filePath(QStringLiteral("old.mp4"))));
    EXPECT_EQ(reloaded.tracks, original.tracks);
    ASSERT_EQ(reloaded.effects.size(), 1);
    EXPECT_EQ(reloaded.effects[0].text, QStringLiteral("旧内容"));
    EXPECT_DOUBLE_EQ(reloaded.effects[0].zoom, 0.6);
}

TEST(HydrocapEditorProjectIoTest, EditorWindowSavesAndReopensProjectFile)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString imagePath = dir.filePath(QStringLiteral("sample.png"));
    QImage sample(160, 90, QImage::Format_RGB32);
    sample.fill(QColor(80, 120, 160));
    ASSERT_TRUE(sample.save(imagePath));

    HydrocapEditorWindow editor;
    editor.openRecording(imagePath, dir.path());
    QApplication::processEvents();

    auto* addTrack = editor.findChild<QPushButton*>(QStringLiteral("editorAddTrack"));
    auto* saveBtn = editor.findChild<QPushButton*>(QStringLiteral("editorSaveProject"));
    auto* openBtn = editor.findChild<QPushButton*>(QStringLiteral("editorOpenProject"));
    ASSERT_TRUE(addTrack && saveBtn && openBtn);

    addTrack->click();
    QApplication::processEvents();

    const QString projectPath = dir.filePath(QStringLiteral("saved.hcap.json"));
    QString error;
    ASSERT_TRUE(editor.saveProjectToFile(projectPath, &error)) << error.toStdString();
    ASSERT_TRUE(QFile::exists(projectPath));

    HydrocapEditorWindow reopened;
    ASSERT_TRUE(reopened.openProjectFromFile(projectPath, &error)) << error.toStdString();
    QApplication::processEvents();

    Project verified;
    QString verifiedOriginal;
    ASSERT_TRUE(loadProjectJson(projectPath, verified, verifiedOriginal, &error))
        << error.toStdString();
    EXPECT_EQ(verified.tracks.size(), 2);
}

TEST(HydrocapEditorProjectIoTest, SaveDialogUsesTheActiveRecordingDraftPath)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString first = dir.filePath(QStringLiteral("first.png"));
    const QString second = dir.filePath(QStringLiteral("second.png"));
    QImage sample(160, 90, QImage::Format_RGB32);
    sample.fill(Qt::blue);
    ASSERT_TRUE(sample.save(first));
    ASSERT_TRUE(sample.save(second));

    HydrocapEditorWindow editor;
    editor.openRecording(first, dir.path());
    const QString firstProject = dir.filePath(QStringLiteral("custom-first.hcap.json"));
    QString error;
    ASSERT_TRUE(editor.saveProjectToFile(firstProject, &error)) << error.toStdString();
    auto* save = editor.findChild<QPushButton*>(QStringLiteral("editorSaveProject"));
    ASSERT_NE(save, nullptr);

    const auto suggestedPath = [&] {
        QString path;
        QTimer::singleShot(0, &editor, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (auto* chooser = qobject_cast<QFileDialog*>(dialog)) {
                path = chooser->selectedFiles().value(0);
            }
            if (dialog != nullptr) {
                dialog->reject();
            }
        });
        save->click();
        return path;
    };

    editor.openRecording(second, dir.path());
    EXPECT_EQ(suggestedPath(), dir.filePath(QStringLiteral("second.hcap.json")));
    editor.openRecording(first, dir.path());
    EXPECT_EQ(suggestedPath(), firstProject);
}

TEST(HydrocapEditorProjectIoTest, OpeningAnotherProjectCanKeepOrDiscardUnsavedEdits)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString firstFile = dir.filePath(QStringLiteral("first.hcap.json"));
    const QString secondFile = dir.filePath(QStringLiteral("second.hcap.json"));
    QString error;
    Project first;
    first.tracks = {QStringLiteral("第一工程")};
    Project second;
    second.tracks = {QStringLiteral("第二工程")};
    ASSERT_TRUE(saveProjectJson(first, {}, firstFile, &error)) << error.toStdString();
    ASSERT_TRUE(saveProjectJson(second, {}, secondFile, &error)) << error.toStdString();

    HydrocapEditorWindow editor;
    ASSERT_TRUE(editor.openProjectFromFile(firstFile, &error)) << error.toStdString();
    auto* addTrack = editor.findChild<QPushButton*>(QStringLiteral("editorAddTrack"));
    ASSERT_NE(addTrack, nullptr);
    addTrack->click();

    const auto answerNextPrompt = [&](QMessageBox::StandardButton answer) {
        QTimer::singleShot(0, &editor, [&editor, answer] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            auto* prompt = qobject_cast<QMessageBox*>(dialog);
            EXPECT_NE(prompt, nullptr);
            if (prompt != nullptr) {
                if (answer == QMessageBox::Save) {
                    QTimer::singleShot(0, &editor, [] {
                        auto* saveDialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                        auto* chooser = qobject_cast<QFileDialog*>(saveDialog);
                        EXPECT_NE(chooser, nullptr);
                        if (chooser != nullptr) {
                            chooser->setOption(QFileDialog::DontConfirmOverwrite);
                            saveDialog->accept();
                        } else if (saveDialog != nullptr) {
                            saveDialog->reject();
                        }
                    });
                }
                prompt->done(answer);
            } else if (dialog != nullptr) {
                dialog->reject();
            }
        });
    };

    answerNextPrompt(QMessageBox::Cancel);
    EXPECT_FALSE(editor.openProjectFromFile(secondFile, &error));
    EXPECT_TRUE(error.isEmpty());
    const QString keptFile = dir.filePath(QStringLiteral("kept.hcap.json"));
    ASSERT_TRUE(editor.saveProjectToFile(keptFile, &error)) << error.toStdString();
    Project kept;
    QString original;
    ASSERT_TRUE(loadProjectJson(keptFile, kept, original, &error)) << error.toStdString();
    ASSERT_EQ(kept.tracks.size(), 2);
    EXPECT_EQ(kept.tracks.front(), first.tracks.front());

    addTrack->click();
    answerNextPrompt(QMessageBox::Save);
    ASSERT_TRUE(editor.openProjectFromFile(keptFile, &error)) << error.toStdString();
    ASSERT_TRUE(editor.saveProjectToFile(keptFile, &error)) << error.toStdString();
    ASSERT_TRUE(loadProjectJson(keptFile, kept, original, &error)) << error.toStdString();
    EXPECT_EQ(kept.tracks.size(), 3);

    addTrack->click();
    answerNextPrompt(QMessageBox::Discard);
    ASSERT_TRUE(editor.openProjectFromFile(secondFile, &error)) << error.toStdString();
    const QString switchedFile = dir.filePath(QStringLiteral("switched.hcap.json"));
    ASSERT_TRUE(editor.saveProjectToFile(switchedFile, &error)) << error.toStdString();
    Project switched;
    ASSERT_TRUE(loadProjectJson(switchedFile, switched, original, &error)) << error.toStdString();
    EXPECT_EQ(switched.tracks, second.tracks);
}

} // namespace
} // namespace hydrocap::gui::editor
