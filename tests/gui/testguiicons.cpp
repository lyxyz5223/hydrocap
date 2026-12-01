#include "gui/wpsrecicons.h"

#include <gtest/gtest.h>

namespace wpsrec::gui {
namespace {

TEST(WpsRecIconsTest, EveryIconRenders)
{
    // 资源编进静态库时最怕"测试里全空、exe 里正常"；逐个取一遍，空图标会让按钮只剩文字。
    for (const WpsRecIcon which :
         {WpsRecIcon::Play, WpsRecIcon::Pause, WpsRecIcon::Stop, WpsRecIcon::Record,
          WpsRecIcon::Settings, WpsRecIcon::Video, WpsRecIcon::Crop, WpsRecIcon::Resolution,
          WpsRecIcon::Timer, WpsRecIcon::List, WpsRecIcon::Folder, WpsRecIcon::Camera,
          WpsRecIcon::Refresh, WpsRecIcon::Expand, WpsRecIcon::Minimize, WpsRecIcon::Eye,
          WpsRecIcon::Close, WpsRecIcon::Trash}) {
        EXPECT_FALSE(icon(which).isNull()) << iconName(which);
    }
}

TEST(WpsRecIconsTest, ColorChangesTheRenderedPixmap)
{
    const QIcon dark = icon(WpsRecIcon::Record, QColor(0x33, 0x33, 0x33));
    const QIcon red = icon(WpsRecIcon::Record, QColor(0xe5, 0x39, 0x35));
    ASSERT_FALSE(dark.isNull());
    ASSERT_FALSE(red.isNull());
    const QImage darkImage = dark.pixmap(24, 24).toImage();
    const QImage redImage = red.pixmap(24, 24).toImage();
    EXPECT_NE(darkImage, redImage) << "两份颜色应渲染出不同像素";
}

} // namespace
} // namespace wpsrec::gui
