#include "gui/hydrocapicons.h"

#include <QApplication>
#include <QByteArray>
#include <QFile>
#include <QHash>
#include <QIconEngine>
#include <QMutex>
#include <QPainter>
#include <QPixmap>
#include <QPixmapCache>
#include <QStyle>
#include <QStyleOption>
#include <QSvgRenderer>

#include <mutex>
#include <utility>

namespace hydrocap::gui {
namespace {

class SvgIconEngine final : public QIconEngine
{
public:
    SvgIconEngine(QString key, QByteArray svg) : m_key(std::move(key)), m_svg(std::move(svg)) {}

    QIconEngine* clone() const override { return new SvgIconEngine(m_key, m_svg); }

    void paint(QPainter* painter, const QRect& rect, QIcon::Mode mode, QIcon::State state) override
    {
        const qreal scale = painter->device()->devicePixelRatioF();
        painter->drawPixmap(rect, scaledPixmapForSize(rect.size() * scale, mode, state, scale));
    }

    QPixmap pixmap(const QSize& size, QIcon::Mode mode, QIcon::State state) override
    {
        return scaledPixmapForSize(size, mode, state, 1.0);
    }

    QPixmap scaledPixmap(const QSize& size, QIcon::Mode mode, QIcon::State state, qreal scale) override
    {
        // Qt 6.2–6.7 passes physical pixels here. Qt 6.8+ passes logical pixels.
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
        return scaledPixmapForSize(size * scale, mode, state, scale);
#else
        return scaledPixmapForSize(size, mode, state, scale);
#endif
    }

private:
    QPixmap scaledPixmapForSize(const QSize& pixels, QIcon::Mode mode, QIcon::State, qreal scale)
    {
        if (pixels.isEmpty()) {
            return {};
        }
        const QString cacheKey = QStringLiteral("hydrocap.svg/%1/%2x%3")
                                     .arg(m_key).arg(pixels.width()).arg(pixels.height());
        QPixmap result;
        if (!QPixmapCache::find(cacheKey, &result)) {
            result = QPixmap(pixels);
            result.fill(Qt::transparent);
            QPainter painter(&result);
            painter.setRenderHint(QPainter::Antialiasing);
            QSvgRenderer renderer(m_svg);
            renderer.render(&painter, QRectF(QPointF(), QSizeF(pixels)));
            painter.end();
            QPixmapCache::insert(cacheKey, result);
        }
        if (mode == QIcon::Disabled) {
            // 半透明淡化比各平台 generatedIconPixmap 的灰化更统一，浅色/深色底都看得清。
            QPixmap faded(pixels);
            faded.fill(Qt::transparent);
            QPainter fadePainter(&faded);
            fadePainter.setOpacity(0.35);
            fadePainter.drawPixmap(QPointF(), result);
            fadePainter.end();
            result = faded;
        } else if (mode != QIcon::Normal && qobject_cast<QApplication*>(QCoreApplication::instance())) {
            QStyleOption option;
            option.palette = QApplication::palette();
            result = QApplication::style()->generatedIconPixmap(mode, result, &option);
        }
        result.setDevicePixelRatio(scale);
        return result;
    }

    QString m_key;
    QByteArray m_svg;
};

/**
 * @brief 资源初始化。
 * @note `hydrocap_gui` 是静态库：qrc 生成的对象只有在被引用时才会被链接进来。
 *       在第一次取图标时显式初始化一次，避免"测试里图标全是空、exe 里正常"这种
 *       只在某个链接组合下出现的怪现象。
 * @note 程序图标是另一个 qrc（`hydrocapappicon`，独立文件、独立前缀），所以必须逐个
 *       初始化：`Q_INIT_RESOURCE(hydrocapicons)` 只认一个资源名，漏掉的那个会安静地
 *       取不到——表现为 exe 的窗口图标是空的，而工具栏图标一切正常。
 */
void ensureResources()
{
    static std::once_flag once;
    std::call_once(once, [] {
        Q_INIT_RESOURCE(hydrocapicons);
        Q_INIT_RESOURCE(hydrocapappicon);
    });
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

/**
 * @brief 程序图标在缓存里的键。
 * @note 与普通图标的键（"名字#颜色"）不冲突：程序图标不吃颜色，而且前面那个 `#`
 *       已经规定成"名字与颜色"的分隔符了，这里不能再借同一个形状。
 */
QString appIconKey()
{
    return QStringLiteral(":appicon");
}

} // namespace

const char* iconName(HydrocapIcon which) noexcept
{
    switch (which) {
    case HydrocapIcon::Play: return "play";
    case HydrocapIcon::Pause: return "pause";
    case HydrocapIcon::Stop: return "stop";
    case HydrocapIcon::Record: return "record";
    case HydrocapIcon::Settings: return "settings";
    case HydrocapIcon::Video: return "video";
    case HydrocapIcon::Crop: return "crop";
    case HydrocapIcon::Resolution: return "resolution";
    case HydrocapIcon::Timer: return "timer";
    case HydrocapIcon::List: return "list";
    case HydrocapIcon::Folder: return "folder";
    case HydrocapIcon::Camera: return "camera";
    case HydrocapIcon::Pen: return "pen";
    case HydrocapIcon::Highlighter: return "highlighter";
    case HydrocapIcon::Rectangle: return "rectangle";
    case HydrocapIcon::Arrow: return "arrow";
    case HydrocapIcon::Number: return "number";
    case HydrocapIcon::Text: return "text";
    case HydrocapIcon::Eraser: return "eraser";
    case HydrocapIcon::Undo: return "undo";
    case HydrocapIcon::Grip: return "grip";
    case HydrocapIcon::Refresh: return "refresh";
    case HydrocapIcon::Expand: return "expand";
    case HydrocapIcon::Minimize: return "minimize";
    case HydrocapIcon::ChevronDown: return "chevron-down";
    case HydrocapIcon::ChevronUp: return "chevron-up";
    case HydrocapIcon::Eye: return "eye";
    case HydrocapIcon::EyeOpen: return "eye-open";
    case HydrocapIcon::EyeOff: return "eye-off";
    case HydrocapIcon::Lock: return "lock";
    case HydrocapIcon::Unlock: return "lock-slash";
    case HydrocapIcon::Close: return "close";
    case HydrocapIcon::Trash: return "trash";
    case HydrocapIcon::Volume: return "volume";
    case HydrocapIcon::VolumeMute: return "volume_mute";
    case HydrocapIcon::Scissors: return "scissors";
    case HydrocapIcon::Download: return "download";
    case HydrocapIcon::FolderOpen: return "folder-open";
    case HydrocapIcon::Rewind: return "rewind";
    case HydrocapIcon::FastForward: return "fast-forward";
    case HydrocapIcon::Cursor: return "mouse-pointer-2";
    case HydrocapIcon::ListVideo: return "list-video";
    case HydrocapIcon::VideoTrackPlus: return "video-track-plus";
    case HydrocapIcon::ListPlus: return "list-plus";
    case HydrocapIcon::ScissorsDashed: return "scissors-line-dashed";
    case HydrocapIcon::Merge: return "merge";
    case HydrocapIcon::RangeStart: return "arrow-left-to-line";
    case HydrocapIcon::RangeEnd: return "arrow-right-to-line";
    case HydrocapIcon::Warning: return "triangle-alert";
    case HydrocapIcon::Monitor: return "monitor";
    case HydrocapIcon::AppWindow: return "app-window";
    case HydrocapIcon::RecordStop: return "record-stop";
    case HydrocapIcon::Copy: return "copy";
    }
    return "unknown";
}

QIcon icon(HydrocapIcon which, const QColor& color)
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

    const QIcon result(new SvgIconEngine(key, std::move(data)));

    const QMutexLocker locker(&iconCacheMutex());
    iconCache().insert(key, result);
    return result;
}

QIcon appIcon()
{
    ensureResources();

    {
        const QMutexLocker locker(&iconCacheMutex());
        const auto found = iconCache().constFind(appIconKey());
        if (found != iconCache().constEnd()) {
            return found.value();
        }
    }

    QPixmap pixmap(QStringLiteral(":/appicon/hydrocapappicon.png"));
    if (pixmap.isNull()) {
        return {};
    }

    // 只放 256 这一张：QIcon 会按控件要的尺寸平滑缩小，16/24/32/48 全都从它来。
    // 资源里若再塞七张位图，仓库变重、还得跟着重画，收益只有缩小时的那一点点锐度。
    QIcon result(pixmap);

    const QMutexLocker locker(&iconCacheMutex());
    iconCache().insert(appIconKey(), result);
    return result;
}

} // namespace hydrocap::gui
