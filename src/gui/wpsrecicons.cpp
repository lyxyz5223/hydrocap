#include "gui/wpsrecicons.h"

#include <QByteArray>
#include <QFile>
#include <QHash>
#include <QMutex>
#include <QPainter>
#include <QPixmap>
#include <QSvgRenderer>

#include <mutex>

namespace wpsrec::gui {
namespace {

/**
 * @brief 资源初始化。
 * @note `wpsrec_gui` 是静态库：qrc 生成的对象只有在被引用时才会被链接进来。
 *       在第一次取图标时显式初始化一次，避免"测试里图标全是空、exe 里正常"这种
 *       只在某个链接组合下出现的怪现象。
 */
void ensureResources()
{
    static std::once_flag once;
    std::call_once(once, [] { Q_INIT_RESOURCE(wpsrecicons); });
}

/**
 * @brief 图标缓存。
 * @note 键是 "名字#颜色"。窗口、悬浮条、测试会反复取同一批图标，渲染一次就够；
 *       缓存本身加锁，因为测试可能在多个窗口里并发构造。
 */
QHash<QString, QIcon>& iconCache()
{
    static QHash<QString, QIcon> cache;
    return cache;
}

QMutex& iconCacheMutex()
{
    static QMutex mutex;
    return mutex;
}

} // namespace

const char* iconName(WpsRecIcon which) noexcept
{
    switch (which) {
    case WpsRecIcon::Play: return "play";
    case WpsRecIcon::Pause: return "pause";
    case WpsRecIcon::Stop: return "stop";
    case WpsRecIcon::Record: return "record";
    case WpsRecIcon::Settings: return "settings";
    case WpsRecIcon::Video: return "video";
    case WpsRecIcon::Crop: return "crop";
    case WpsRecIcon::Resolution: return "resolution";
    case WpsRecIcon::Timer: return "timer";
    case WpsRecIcon::List: return "list";
    case WpsRecIcon::Folder: return "folder";
    case WpsRecIcon::Camera: return "camera";
    case WpsRecIcon::Pen: return "pen";
    case WpsRecIcon::Highlighter: return "highlighter";
    case WpsRecIcon::Rectangle: return "rectangle";
    case WpsRecIcon::Arrow: return "arrow";
    case WpsRecIcon::Eraser: return "eraser";
    case WpsRecIcon::Undo: return "undo";
    case WpsRecIcon::Grip: return "grip";
    case WpsRecIcon::Refresh: return "refresh";
    case WpsRecIcon::Expand: return "expand";
    case WpsRecIcon::Minimize: return "minimize";
    case WpsRecIcon::Eye: return "eye";
    case WpsRecIcon::Close: return "close";
    case WpsRecIcon::Trash: return "trash";
    case WpsRecIcon::Volume: return "volume";
    case WpsRecIcon::VolumeMute: return "volume_mute";
    }
    return "unknown";
}

QIcon icon(WpsRecIcon which, const QColor& color)
{
    ensureResources();

    const QString name = QString::fromLatin1(iconName(which));
    const QString key = name + QLatin1Char('#') + color.name(QColor::HexRgb);
    {
        const QMutexLocker locker(&iconCacheMutex());
        const auto found = iconCache().constFind(key);
        if (found != iconCache().constEnd()) {
            return found.value();
        }
    }

    QFile file(QStringLiteral(":/icons/%1.svg").arg(name));
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    QByteArray data = file.readAll();
    data.replace("{{color}}", color.name(QColor::HexRgb).toLatin1());

    QSvgRenderer renderer(data);
    if (!renderer.isValid()) {
        return {};
    }

    QIcon result;
    // 多给几个尺寸：16 用于工具按钮、24/32 用于主按钮、48 给高 DPI。
    for (const int size : {16, 20, 24, 32, 48}) {
        QPixmap pixmap(size, size);
        pixmap.fill(Qt::transparent);
        QPainter painter(&pixmap);
        painter.setRenderHint(QPainter::Antialiasing, true);
        renderer.render(&painter);
        painter.end();
        result.addPixmap(pixmap);
    }

    const QMutexLocker locker(&iconCacheMutex());
    iconCache().insert(key, result);
    return result;
}

} // namespace wpsrec::gui
