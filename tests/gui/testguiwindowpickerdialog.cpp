#include "gui/hydrocapwindowpickerdialog.h"
#include "gui/hydrocapwindowpickeroverlay.h"
#include "gui/hydrocapwindowcandidates.h"
#include "gui/hydrocapscreengeometry.h"

#include <gtest/gtest.h>

#include <QApplication>
#include <QCheckBox>
#include <QCoreApplication>
#include <QImage>
#include <QListWidget>
#include <QMouseEvent>
#include <QPushButton>
#include <QScreen>

namespace hydrocap::gui {
namespace {

TEST(HydrocapWindowPickerTest, VisibilityDetectsCompleteCoverageAndHiddenWindows)
{
    if (QGuiApplication::platformName() != QStringLiteral("windows")) {
        GTEST_SKIP() << "Requires native Windows window ordering";
    }
    const auto area = QGuiApplication::primaryScreen()->availableGeometry();
    QWidget target(nullptr, Qt::Window | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
    target.setGeometry(QRect(area.center(), QSize(160, 100)));
    target.show();
    target.raise();
    QCoreApplication::processEvents();
    const auto handle = static_cast<quintptr>(target.winId());
    ASSERT_TRUE(hasVisibleWindowArea(handle));

    QWidget cover(nullptr, target.windowFlags());
    cover.setGeometry(target.geometry().adjusted(-10, -10, 10, 10));
    cover.show();
    cover.raise();
    QCoreApplication::processEvents();
    EXPECT_FALSE(hasVisibleWindowArea(handle));

    cover.hide();
    EXPECT_TRUE(hasVisibleWindowArea(handle));
    target.hide();
    EXPECT_FALSE(hasVisibleWindowArea(handle));
}

TEST(HydrocapWindowPickerTest, RequiresAnExplicitSelection)
{
    HydrocapWindowPickerDialog dialog;
    auto* list = dialog.findChild<QListWidget*>(QStringLiteral("windowPickerList"));
    auto* ok = dialog.findChild<QPushButton*>(QStringLiteral("windowPickerOkButton"));
    ASSERT_NE(list, nullptr);
    ASSERT_NE(ok, nullptr);

    // 刚打开没有选中项，确认按钮必须禁用——不能一打开就替用户选一个。
    EXPECT_FALSE(ok->isEnabled());
    EXPECT_EQ(dialog.selectedHandle(), 0u);

    // 有可选的真实窗口时，选中一项才允许确认。
    if (list->count() > 0 && list->item(0)->flags().testFlag(Qt::ItemIsEnabled)) {
        list->setCurrentRow(0);
        EXPECT_TRUE(ok->isEnabled());
        EXPECT_NE(dialog.selectedHandle(), 0u);
    }

    dialog.reload();
    EXPECT_FALSE(ok->isEnabled());
    EXPECT_EQ(dialog.selectedHandle(), 0u);
}

TEST(HydrocapWindowPickerTest, ClickPickButtonAsksForTheScreenOverlay)
{
    HydrocapWindowPickerDialog dialog;
    auto* button = dialog.findChild<QPushButton*>(QStringLiteral("windowPickerClickPickButton"));
    ASSERT_NE(button, nullptr);

    bool requested = false;
    QObject::connect(&dialog, &HydrocapWindowPickerDialog::clickPickRequested, &dialog,
                     [&requested] { requested = true; });
    button->click();
    EXPECT_TRUE(requested) << "列表里的「点击选择…」应请求主窗口打开屏幕点选浮层";
}

TEST(HydrocapWindowPickerTest, HideCurrentCheckboxLivesInTheListAndEmits)
{
    HydrocapWindowPickerDialog dialog;
    auto* check = dialog.findChild<QCheckBox*>(QStringLiteral("windowPickerHideCurrentCheck"));
    ASSERT_NE(check, nullptr) << "隐藏本程序应该在窗口列表里";
    EXPECT_FALSE(check->isChecked());

    bool emitted = false;
    bool value = false;
    QObject::connect(&dialog, &HydrocapWindowPickerDialog::hideCurrentChanged, &dialog,
                     [&](bool hide) {
                         emitted = true;
                         value = hide;
                     });
    check->setChecked(true);
    EXPECT_TRUE(emitted);
    EXPECT_TRUE(value);
    EXPECT_TRUE(dialog.hideCurrentWindow());

    dialog.setHideCurrentWindow(false);
    EXPECT_FALSE(dialog.hideCurrentWindow());
}

TEST(HydrocapWindowPickerTest, OverlayShowsFullScreenAndCancelsWithoutSelection)
{
    HydrocapWindowPickerOverlay overlay({});
    overlay.show();
    QCoreApplication::processEvents();
    EXPECT_TRUE(overlay.isVisible());
    EXPECT_EQ(overlay.selectedHandle(), 0u) << "没点任何窗口时不应有选择";

    // 高亮区必须不是全透明：分层窗口里 alpha=0 的像素会被 Windows 鼠标穿透，
    // 用户点下去会点到目标窗口而不是浮层。把鼠标移到一个真实候选窗口上，再抓浮层
    // 图像检查该点 alpha。
    const QVector<HydrocapScreenMap> maps = screenMaps();
    bool checked = false;
    for (const HydrocapWindowCandidate& candidate : enumerateWindowCandidates()) {
        if (candidate.minimized) {
            continue;
        }
        const QRect logical = physicalToLogical(candidate.physicalRect, maps);
        if (logical.isEmpty() || !overlay.geometry().contains(logical.center())) {
            continue;
        }
        const QPoint local = logical.center() - overlay.geometry().topLeft();
        QMouseEvent move(QEvent::MouseMove, QPointF(local), QPointF(logical.center()),
                         Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(&overlay, &move);
        QCoreApplication::processEvents();

        const QImage image = overlay.grab().toImage();
        if (!image.isNull() && image.rect().contains(local)) {
            EXPECT_GT(image.pixelColor(local).alpha(), 0)
                << "高亮区不能全透明，否则会鼠标穿透，点选永远点不上";
            checked = true;
        }
        break;
    }
    if (!checked) {
        GTEST_SKIP() << "当前桌面没有可框选的候选窗口（或不在浮层范围内）";
    }

    overlay.reject();
    EXPECT_FALSE(overlay.isVisible());
}

} // namespace
} // namespace hydrocap::gui
