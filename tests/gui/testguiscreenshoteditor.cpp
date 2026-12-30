/**
 * @file testguiscreenshoteditor.cpp
 * @brief QQ 风格截图编辑器（多工具标注、撤销重做、吸附、取色）与贴图窗口单元测试。
 */

#include "guieventpump.h"

#include "gui/hydrocapscreenshoteditor.h"
#include "gui/hydrocapscreenshotpin.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QClipboard>
#include <QDir>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPushButton>
#include <QScreen>
#include <QTemporaryDir>
#include <QToolButton>
#include <QWheelEvent>

namespace hydrocap::gui {
namespace {

void sendDrag(QWidget& widget, QPoint start, QPoint end)
{
    QMouseEvent press(QEvent::MouseButtonPress, start, widget.mapToGlobal(start),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(&widget, &press);
    QMouseEvent move(QEvent::MouseMove, end, widget.mapToGlobal(end),
                     Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(&widget, &move);
    QMouseEvent release(QEvent::MouseButtonRelease, end, widget.mapToGlobal(end),
                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(&widget, &release);
}

TEST(HydrocapScreenshotEditorTest, SupportsAllAnnotationToolsUndoRedoAndColorPicker)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    auto* screen = QGuiApplication::primaryScreen();
    ASSERT_NE(screen, nullptr);

    QImage desktop(screen->size(), QImage::Format_RGB32);
    desktop.fill(QColor(240, 240, 240));
    // 在左上区域绘一块纯蓝色，用于验证取色与马赛克。
    for (int y = 90; y < 140; ++y) {
        for (int x = 60; x < 110; ++x) {
            desktop.setPixelColor(x, y, QColor(18, 52, 86));
        }
    }

    HydrocapScreenshotEditor editor(*screen, desktop, dir.path(),
                                    [] { return HydrocapGrabbedFrame{}; });
    editor.show();
    test::pumpEvents();

    // 悬停取色并按 C 复制 HEX。
    QMouseEvent hover(QEvent::MouseMove, QPoint(80, 110), editor.mapToGlobal(QPoint(80, 110)),
                      Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(&editor, &hover);
    EXPECT_EQ(editor.hoveredPixelColor(QPoint(80, 110)), QColor(18, 52, 86));
    EXPECT_EQ(editor.hoveredColorHex(), QStringLiteral("#123456"));

    QKeyEvent copyHex(QEvent::KeyPress, Qt::Key_C, Qt::NoModifier, QStringLiteral("c"));
    QApplication::sendEvent(&editor, &copyHex);
    EXPECT_EQ(QApplication::clipboard()->text(), QStringLiteral("#123456"));

    // 拖拽框选区域。
    sendDrag(editor, {40, 70}, {239, 219});
    const QImage baseImage = editor.editedImage();
    ASSERT_EQ(baseImage.size(), QSize(200, 150));

    auto* rectBtn = editor.findChild<QPushButton*>(QStringLiteral("screenshotRect"));
    auto* ellipseBtn = editor.findChild<QPushButton*>(QStringLiteral("screenshotEllipse"));
    auto* arrowBtn = editor.findChild<QPushButton*>(QStringLiteral("screenshotArrow"));
    auto* highlighterBtn = editor.findChild<QPushButton*>(QStringLiteral("screenshotHighlighter"));
    auto* mosaicBtn = editor.findChild<QPushButton*>(QStringLiteral("screenshotMosaic"));
    auto* textBtn = editor.findChild<QPushButton*>(QStringLiteral("screenshotText"));
    auto* undoBtn = editor.findChild<QPushButton*>(QStringLiteral("screenshotUndo"));
    auto* redoBtn = editor.findChild<QPushButton*>(QStringLiteral("screenshotRedo"));
    ASSERT_TRUE(rectBtn && ellipseBtn && arrowBtn && highlighterBtn && mosaicBtn && textBtn
                && undoBtn && redoBtn);

    // 1. 矩形
    rectBtn->click();
    EXPECT_EQ(editor.activeTool(), HydrocapScreenshotTool::Rectangle);
    sendDrag(editor, {60, 90}, {120, 140});
    EXPECT_EQ(editor.annotationCount(), 1);
    const QImage afterRect = editor.editedImage();
    EXPECT_NE(afterRect, baseImage);

    // 2. 椭圆 + 切换颜色
    ellipseBtn->click();
    if (auto* blueSwatch = editor.findChild<QToolButton*>(QStringLiteral("screenshotColor3"))) {
        blueSwatch->click();
    }
    sendDrag(editor, {130, 90}, {190, 140});
    EXPECT_EQ(editor.annotationCount(), 2);

    // 3. 箭头
    arrowBtn->click();
    sendDrag(editor, {60, 160}, {180, 180});
    EXPECT_EQ(editor.annotationCount(), 3);

    // 4. 荧光笔
    highlighterBtn->click();
    sendDrag(editor, {60, 195}, {160, 195});
    EXPECT_EQ(editor.annotationCount(), 4);

    // 5. 马赛克
    mosaicBtn->click();
    sendDrag(editor, {95, 100}, {125, 120});
    EXPECT_EQ(editor.annotationCount(), 5);

    // 6. 文字标注
    textBtn->click();
    QMouseEvent textClick(QEvent::MouseButtonPress, QPoint(70, 170),
                          editor.mapToGlobal(QPoint(70, 170)), Qt::LeftButton, Qt::LeftButton,
                          Qt::NoModifier);
    QApplication::sendEvent(&editor, &textClick);
    auto* textInput = editor.findChild<QLineEdit*>(QStringLiteral("screenshotTextInput"));
    ASSERT_NE(textInput, nullptr);
    ASSERT_TRUE(textInput->isVisible());
    textInput->setText(QStringLiteral("Hydrocap"));
    QKeyEvent enterKey(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(textInput, &enterKey);
    EXPECT_EQ(editor.annotationCount(), 6);

    const QImage fullAnnotated = editor.editedImage();
    EXPECT_NE(fullAnnotated, afterRect);

    // 撤销与重做（按钮 + 快捷键）。
    EXPECT_TRUE(editor.canUndo());
    EXPECT_FALSE(editor.canRedo());
    undoBtn->click();
    EXPECT_EQ(editor.annotationCount(), 5);
    EXPECT_TRUE(editor.canRedo());

    QKeyEvent redoKey(QEvent::KeyPress, Qt::Key_Y, Qt::ControlModifier);
    QApplication::sendEvent(&editor, &redoKey);
    EXPECT_EQ(editor.annotationCount(), 6);
    EXPECT_EQ(editor.editedImage(), fullAnnotated);

    QKeyEvent undoKey(QEvent::KeyPress, Qt::Key_Z, Qt::ControlModifier);
    QApplication::sendEvent(&editor, &undoKey);
    EXPECT_EQ(editor.annotationCount(), 5);
}

TEST(HydrocapScreenshotEditorTest, WindowHoverSnapAndPinSignalWork)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    auto* screen = QGuiApplication::primaryScreen();
    ASSERT_NE(screen, nullptr);

    QImage desktop(screen->size(), QImage::Format_RGB32);
    desktop.fill(QColor(25, 35, 45));
    HydrocapScreenshotEditor editor(*screen, desktop, dir.path(),
                                    [] { return HydrocapGrabbedFrame{}; });
    editor.setWindowSnapRects({QRect(100, 120, 180, 110)});
    editor.show();
    test::pumpEvents();

    // 移动到候选窗口内部并单击吸附。
    const QPoint inside(150, 160);
    QMouseEvent move(QEvent::MouseMove, inside, editor.mapToGlobal(inside),
                     Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(&editor, &move);
    sendDrag(editor, inside, inside);
    EXPECT_EQ(editor.editedImage().size(), QSize(180, 110));

    QImage pinnedImage;
    QRect pinnedRect;
    QObject::connect(&editor, &HydrocapScreenshotEditor::pinRequested,
                     [&](QImage image, QRect rect) {
                         pinnedImage = std::move(image);
                         pinnedRect = rect;
                     });
    auto* pinBtn = editor.findChild<QPushButton*>(QStringLiteral("screenshotPin"));
    ASSERT_NE(pinBtn, nullptr);
    pinBtn->click();
    EXPECT_EQ(pinnedImage.size(), QSize(180, 110));
    EXPECT_EQ(pinnedRect.size(), QSize(180, 110));
}

TEST(HydrocapScreenshotPinTest, SupportsZoomCopySaveCaptureAffinityAndClose)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QImage sample(120, 80, QImage::Format_RGB32);
    sample.fill(QColor(40, 120, 200));

    HydrocapScreenshotPin pin(sample, QRect(50, 60, 120, 80), dir.path());
    bool closedEmitted = false;
    QObject::connect(&pin, &HydrocapScreenshotPin::closed, [&] { closedEmitted = true; });
    pin.show();
    test::pumpEvents();

    EXPECT_DOUBLE_EQ(pin.zoomFactor(), 1.0);
    pin.setZoomFactor(1.5);
    EXPECT_DOUBLE_EQ(pin.zoomFactor(), 1.5);
    EXPECT_EQ(pin.size(), QSize(180, 120));

    // 边界钳制
    pin.setZoomFactor(10.0);
    EXPECT_DOUBLE_EQ(pin.zoomFactor(), 4.0);
    pin.setZoomFactor(0.05);
    EXPECT_DOUBLE_EQ(pin.zoomFactor(), 0.25);

    // 录制隐藏开关
    EXPECT_FALSE(pin.isExcludedFromCapture());
    pin.setExcludedFromCapture(true);
    EXPECT_TRUE(pin.isExcludedFromCapture());

    // 复制与保存 PNG
    pin.copyImage();
    EXPECT_EQ(QApplication::clipboard()->image().size(), QSize(120, 80));
    pin.saveImage();
    const auto files = QDir(dir.path()).entryList({QStringLiteral("*.png")}, QDir::Files);
    EXPECT_EQ(files.size(), 1);

    // Esc 关闭贴图
    QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(&pin, &esc);
    EXPECT_TRUE(closedEmitted);
}

} // namespace
} // namespace hydrocap::gui
