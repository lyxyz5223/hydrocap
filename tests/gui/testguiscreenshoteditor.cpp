#include "gui/hydrocapannotation.h"
#include "gui/hydrocapscreenshoteditor.h"
#include "gui/hydrocapscreenshotpin.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QClipboard>
#include <QDir>
#include <QGuiApplication>
#include <QInputDialog>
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

void sendClick(QWidget& widget, QPoint pos)
{
    QMouseEvent press(QEvent::MouseButtonPress, pos, widget.mapToGlobal(pos),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(&widget, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, pos, widget.mapToGlobal(pos),
                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(&widget, &release);
}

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

void sendMove(QWidget& widget, QPoint pos)
{
    QMouseEvent move(QEvent::MouseMove, pos, widget.mapToGlobal(pos),
                     Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(&widget, &move);
}

void sendKey(QWidget& widget, int key, Qt::KeyboardModifiers mods = Qt::NoModifier)
{
    QKeyEvent event(QEvent::KeyPress, key, mods);
    QApplication::sendEvent(&widget, &event);
}

TEST(HydrocapScreenshotEditorTest, HoverSnapClickSelectsWindowAndDragOverridesSnap)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    auto* screen = QGuiApplication::primaryScreen();
    ASSERT_NE(screen, nullptr);

    QImage desktop(screen->size(), QImage::Format_RGB32);
    desktop.fill(QColor(240, 244, 248));

    HydrocapScreenshotEditor editor(
        *screen, desktop, dir.path(), [] { return HydrocapGrabbedFrame{}; });
    editor.show();

    const QRect windowCandidate(80, 90, 220, 140);
    editor.setWindowSnapRects({windowCandidate});

    sendMove(editor, QPoint(120, 130));
    sendClick(editor, QPoint(120, 130));
    EXPECT_EQ(editor.selectionRect(), windowCandidate);

    auto* regionMode = editor.findChild<QPushButton*>(QStringLiteral("screenshotRegionMode"));
    auto* fullMode = editor.findChild<QPushButton*>(QStringLiteral("screenshotFullMode"));
    ASSERT_NE(regionMode, nullptr);
    ASSERT_NE(fullMode, nullptr);
    fullMode->click();
    regionMode->click();
    EXPECT_TRUE(editor.selectionRect().isEmpty());

    sendMove(editor, QPoint(100, 100));
    sendDrag(editor, QPoint(100, 100), QPoint(200, 180));
    EXPECT_EQ(editor.selectionRect(), QRect(100, 100, 101, 81));
}

TEST(HydrocapScreenshotEditorTest, MagnifierReadsPixelColorAndKeyCCopiesHex)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    auto* screen = QGuiApplication::primaryScreen();
    ASSERT_NE(screen, nullptr);

    QImage desktop(screen->size(), QImage::Format_RGB32);
    desktop.fill(QColor(18, 52, 86));

    HydrocapScreenshotEditor editor(
        *screen, desktop, dir.path(), [] { return HydrocapGrabbedFrame{}; });
    editor.show();

    sendMove(editor, QPoint(60, 60));
    EXPECT_EQ(editor.hoveredColorHex(), QStringLiteral("#123456"));

    sendKey(editor, Qt::Key_C);
    EXPECT_EQ(QApplication::clipboard()->text(), QStringLiteral("#123456"));
}

TEST(HydrocapScreenshotEditorTest, EnterConfirmsTextInputWithoutClosingThenCopiesSelectionOnEnter)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    auto* screen = QGuiApplication::primaryScreen();
    ASSERT_NE(screen, nullptr);

    for (const auto key : {Qt::Key_Return, Qt::Key_Enter}) {
        const Qt::KeyboardModifiers mods =
            key == Qt::Key_Enter ? Qt::KeypadModifier : Qt::NoModifier;
        QImage desktop(screen->size(), QImage::Format_RGB32);
        desktop.fill(Qt::white);

        HydrocapScreenshotEditor editor(
            *screen, desktop, dir.path(), [] { return HydrocapGrabbedFrame{}; });
        editor.show();

        // 空选区时 Enter / Ctrl+C / Ctrl+S 不关闭编辑窗也不写文件。
        QApplication::clipboard()->clear();
        sendKey(editor, key, mods);
        EXPECT_TRUE(editor.isVisible());
        sendKey(editor, Qt::Key_S, Qt::ControlModifier);
        EXPECT_TRUE(editor.isVisible());
        EXPECT_TRUE(QDir(dir.path()).entryList({QStringLiteral("*.png")}, QDir::Files).isEmpty());

        // 框选区域并打开绘图工具栏中的文字工具。
        sendDrag(editor, QPoint(40, 40), QPoint(239, 179));
        auto* pen = editor.findChild<QPushButton*>(QStringLiteral("screenshotPen"));
        auto* drawing = editor.findChild<HydrocapAnnotationOverlay*>(
            QStringLiteral("screenshotDrawingCanvas"));
        auto* toolbar = editor.findChild<HydrocapAnnotationToolbar*>(
            QStringLiteral("screenshotDrawingToolbar"));
        ASSERT_TRUE(pen && drawing && toolbar);
        pen->click();

        auto* textButton = toolbar->findChild<QToolButton*>(QStringLiteral("annotationTextButton"));
        ASSERT_NE(textButton, nullptr);
        textButton->click();

        // 点击选区打开文字输入弹窗；在输入框按 Enter 应确认文字输入，但不关闭截图编辑器。
        sendClick(editor, QPoint(110, 100));
        auto* input = qobject_cast<QInputDialog*>(QApplication::activeModalWidget());
        ASSERT_NE(input, nullptr);
        auto* lineEdit = input->findChild<QLineEdit*>();
        ASSERT_NE(lineEdit, nullptr);
        lineEdit->setText(QStringLiteral("标注测试"));
        sendKey(*lineEdit, key, mods);
        QApplication::processEvents();

        EXPECT_EQ(QApplication::activeModalWidget(), nullptr);
        EXPECT_TRUE(editor.isVisible()) << "文字编辑按 Enter 确认后不应直接关闭截图编辑窗";
        ASSERT_EQ(drawing->strokeCount(), 1u);
        EXPECT_EQ(drawing->snapshot().front().text, QStringLiteral("标注测试"));

        // Ctrl+Z 撤销后重输一次再验证有选区时按 Enter 复制并关闭。
        sendKey(editor, Qt::Key_Z, Qt::ControlModifier);
        EXPECT_EQ(drawing->strokeCount(), 0u);

        sendClick(editor, QPoint(110, 100));
        input = qobject_cast<QInputDialog*>(QApplication::activeModalWidget());
        ASSERT_NE(input, nullptr);
        lineEdit = input->findChild<QLineEdit*>();
        ASSERT_NE(lineEdit, nullptr);
        lineEdit->setText(QStringLiteral("OK"));
        sendKey(*lineEdit, key, mods);
        QApplication::processEvents();
        ASSERT_EQ(drawing->strokeCount(), 1u);
        EXPECT_TRUE(editor.isVisible());

        // 退出文字输入后，有有效选区时按 Enter 应复制带标注图像并关闭窗口。
        sendKey(editor, key, mods);
        EXPECT_TRUE(editor.isHidden());
        EXPECT_EQ(editor.result(), QDialog::Accepted);

        const QImage copied = QApplication::clipboard()->image();
        ASSERT_EQ(copied.size(), QSize(200, 140));
        int nonWhite = 0;
        for (int y = 0; y < copied.height(); ++y) {
            for (int x = 0; x < copied.width(); ++x) {
                if (copied.pixelColor(x, y) != QColor(Qt::white)) {
                    ++nonWhite;
                }
            }
        }
        EXPECT_GT(nonWhite, 10);
    }
}

TEST(HydrocapScreenshotEditorTest, PinButtonEmitsPinRequestAndPinWindowSupportsZoomAndClose)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    auto* screen = QGuiApplication::primaryScreen();
    ASSERT_NE(screen, nullptr);

    QImage desktop(screen->size(), QImage::Format_RGB32);
    desktop.fill(QColor(25, 118, 210));

    HydrocapScreenshotEditor editor(
        *screen, desktop, dir.path(), [] { return HydrocapGrabbedFrame{}; });
    editor.show();

    QImage pinnedImage;
    QRect pinnedRect;
    QObject::connect(&editor, &HydrocapScreenshotEditor::pinRequested, &editor,
                     [&](const QImage& img, const QRect& rect) {
                         pinnedImage = img;
                         pinnedRect = rect;
                     });

    sendDrag(editor, QPoint(40, 50), QPoint(199, 149));
    auto* pinButton = editor.findChild<QPushButton*>(QStringLiteral("screenshotPin"));
    ASSERT_NE(pinButton, nullptr);
    EXPECT_TRUE(pinButton->isVisible());
    pinButton->click();

    EXPECT_EQ(editor.result(), QDialog::Accepted);
    ASSERT_FALSE(pinnedImage.isNull());
    EXPECT_EQ(pinnedRect.size(), QSize(160, 100));

    HydrocapScreenshotPin pin(pinnedImage, pinnedRect, dir.path());
    pin.show();
    EXPECT_DOUBLE_EQ(pin.zoomFactor(), 1.0);
    EXPECT_EQ(pin.size(), QSize(160, 100));

    // 滚轮放大与边界限制
    QWheelEvent wheelUp(QPointF(80, 50), pin.mapToGlobal(QPoint(80, 50)),
                        QPoint(0, 0), QPoint(0, 120),
                        Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    QApplication::sendEvent(&pin, &wheelUp);
    EXPECT_GT(pin.zoomFactor(), 1.0);
    EXPECT_GT(pin.width(), 160);

    pin.setZoomFactor(10.0);
    EXPECT_DOUBLE_EQ(pin.zoomFactor(), 4.0);
    pin.setZoomFactor(0.05);
    EXPECT_DOUBLE_EQ(pin.zoomFactor(), 0.25);

    // 切换自捕获排除、复制与保存 PNG
    pin.setExcludedFromCapture(true);
    EXPECT_TRUE(pin.isExcludedFromCapture());
    pin.copyImage();
    EXPECT_EQ(QApplication::clipboard()->image().size(), pinnedImage.size());
    pin.saveImage();
    EXPECT_EQ(QDir(dir.path()).entryList({QStringLiteral("*.png")}, QDir::Files).size(), 1);

    // Esc 关闭贴图并触发 closed 信号
    bool closedEmitted = false;
    QObject::connect(&pin, &HydrocapScreenshotPin::closed, &pin,
                     [&](HydrocapScreenshotPin* self) { closedEmitted = (self == &pin); });
    sendKey(pin, Qt::Key_Escape);
    EXPECT_TRUE(closedEmitted);
    EXPECT_FALSE(pin.isVisible());
}

} // namespace
} // namespace hydrocap::gui
