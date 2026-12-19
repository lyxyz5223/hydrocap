#include "gui/hydrocapicons.h"

#include <gtest/gtest.h>

namespace hydrocap::gui {
namespace {

TEST(HydrocapIconsTest, EveryIconRenders)
{
    // 资源编进静态库时最怕"测试里全空、exe 里正常"；逐个取一遍，空图标会让按钮只剩文字。
    for (const HydrocapIcon which :
         {HydrocapIcon::Play, HydrocapIcon::Pause, HydrocapIcon::Stop, HydrocapIcon::Record,
          HydrocapIcon::Settings, HydrocapIcon::Video, HydrocapIcon::Crop, HydrocapIcon::Resolution,
          HydrocapIcon::Timer, HydrocapIcon::List, HydrocapIcon::Folder, HydrocapIcon::Camera,
          HydrocapIcon::Refresh, HydrocapIcon::Expand, HydrocapIcon::Minimize,
          HydrocapIcon::ChevronDown, HydrocapIcon::ChevronUp, HydrocapIcon::Eye,
          HydrocapIcon::Close, HydrocapIcon::Trash, HydrocapIcon::Scissors, HydrocapIcon::Download,
          HydrocapIcon::FolderOpen, HydrocapIcon::Rewind, HydrocapIcon::FastForward, HydrocapIcon::Cursor,
          HydrocapIcon::ListVideo, HydrocapIcon::VideoTrackPlus, HydrocapIcon::ListPlus,
          HydrocapIcon::ScissorsDashed, HydrocapIcon::Merge, HydrocapIcon::RangeStart,
          HydrocapIcon::RangeEnd, HydrocapIcon::Warning, HydrocapIcon::RecordStop}) {
        EXPECT_FALSE(icon(which).isNull()) << iconName(which);
    }
}

TEST(HydrocapIconsTest, ColorChangesTheRenderedPixmap)
{
    const QIcon dark = icon(HydrocapIcon::Record, QColor(0x33, 0x33, 0x33));
    const QIcon red = icon(HydrocapIcon::Record, QColor(0xe5, 0x39, 0x35));
    ASSERT_FALSE(dark.isNull());
    ASSERT_FALSE(red.isNull());
    const QImage darkImage = dark.pixmap(24, 24).toImage();
    const QImage redImage = red.pixmap(24, 24).toImage();
    EXPECT_NE(darkImage, redImage) << "两份颜色应渲染出不同像素";
}

TEST(HydrocapIconsTest, RendersAtTheRequestedDevicePixelRatio)
{
    const auto glyph = icon(HydrocapIcon::Record);
    for (const qreal scale : {1.25, 1.5, 2.0}) {
        const QSize extent(60, 60);
        const QPixmap image = glyph.pixmap(extent, scale);
        EXPECT_EQ(image.size(), extent * scale);
        EXPECT_DOUBLE_EQ(image.devicePixelRatio(), scale);
    }
}

TEST(HydrocapIconsTest, AppIconIsNotTheGenericOne)
{
    // 程序图标（窗口图标 / 任务栏）来自另一个 qrc；漏了 Q_INIT_RESOURCE 或者改了前缀，
    // 这里就是空图标——窗口会退回系统默认图标，而工具栏图标看着一切正常，很难发现。
    const QIcon app = appIcon();
    ASSERT_FALSE(app.isNull()) << "assets/hydrocapappicon.png 没编进来";
    const QImage image = app.pixmap(32, 32).toImage();
    ASSERT_FALSE(image.isNull());
    // 四角必须是透明的：图标是圆角方块，不是把整张画布填满的位图。
    EXPECT_EQ(image.pixelColor(0, 0).alpha(), 0) << "图标四角应透明";
}

} // namespace
} // namespace hydrocap::gui
