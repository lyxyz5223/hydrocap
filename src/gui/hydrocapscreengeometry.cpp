#include "gui/hydrocapscreengeometry.h"

#include <QGuiApplication>
#include <QScreen>

#include <windows.h>

#include <string>
#include <vector>

namespace hydrocap::gui {
namespace {

/**
 * @brief 一块显示器的物理矩形与设备名。
 */
struct HydrocapMonitorRect {
    RECT rect{};      /**< 物理像素的虚拟桌面坐标。 */
    std::string name; /**< 形如 `\\.\DISPLAY1`。 */
};

/**
 * @brief 枚举全部显示器。
 * @return 物理矩形列表，顺序为系统枚举顺序。
 */
std::vector<HydrocapMonitorRect> enumerateMonitors()
{
    struct Collect {
        std::vector<HydrocapMonitorRect>* out{nullptr};
    };

    std::vector<HydrocapMonitorRect> monitors;
    Collect collect;
    collect.out = &monitors;

    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR monitor, HDC, LPRECT, LPARAM param) -> BOOL {
            auto* state = reinterpret_cast<Collect*>(param);
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            if (GetMonitorInfoW(monitor, &info) == FALSE) {
                return TRUE;
            }
            HydrocapMonitorRect entry;
            entry.rect = info.rcMonitor;
            const int length = static_cast<int>(wcslen(info.szDevice));
            entry.name.assign(info.szDevice, info.szDevice + length);
            state->out->push_back(std::move(entry));
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&collect));

    return monitors;
}

} // namespace

QVector<HydrocapScreenMap> screenMaps()
{
    const std::vector<HydrocapMonitorRect> monitors = enumerateMonitors();

    QVector<HydrocapScreenMap> maps;
    const auto screens = QGuiApplication::screens();
    maps.reserve(screens.size());

    for (QScreen* screen : screens) {
        HydrocapScreenMap map;
        map.logical = screen->geometry();

        // 名字对得上就是精确解：Qt 在 Windows 上把 QScreen 实现成一块 monitor，
        // 名字直接取 szDevice。
        const std::string wanted = screen->name().toStdString();
        for (const HydrocapMonitorRect& monitor : monitors) {
            if (monitor.name == wanted) {
                map.physical = QRect(monitor.rect.left, monitor.rect.top,
                                     monitor.rect.right - monitor.rect.left,
                                     monitor.rect.bottom - monitor.rect.top);
                break;
            }
        }

        if (map.physical.isEmpty()) {
            // 对不上（虚拟显示器驱动、名字被系统改写）：按逻辑尺寸乘缩放比，原点沿用逻辑原点。
            // 这条退路只保证"不崩、不越界"，精确性靠上面的名字匹配。
            const qreal ratio = screen->devicePixelRatio();
            map.physical = QRect(qRound(map.logical.x() * ratio), qRound(map.logical.y() * ratio),
                                 qRound(map.logical.width() * ratio),
                                 qRound(map.logical.height() * ratio));
        }

        maps.push_back(map);
    }
    return maps;
}

QRect logicalToPhysical(const QRect& logical, const QVector<HydrocapScreenMap>& maps)
{
    if (logical.isEmpty() || maps.isEmpty()) {
        return {};
    }

    // 找左上角所在的屏：跨屏的选择只按那一块算，其余部分裁掉。
    const HydrocapScreenMap* host = nullptr;
    for (const HydrocapScreenMap& map : maps) {
        if (map.logical.contains(logical.topLeft())) {
            host = &map;
            break;
        }
    }
    if (host == nullptr) {
        return {};
    }

    // 缩放比从两套几何现算，而不是读 devicePixelRatio：Qt 的逻辑几何可能带取整，
    // 用宽高之比能与它保持一致，避免"乘 dpr 后差 1 像素"。
    if (host->logical.width() <= 0 || host->logical.height() <= 0) {
        return {};
    }
    const double scaleX = static_cast<double>(host->physical.width()) / host->logical.width();
    const double scaleY = static_cast<double>(host->physical.height()) / host->logical.height();

    const int left = host->physical.x()
                     + qRound((logical.x() - host->logical.x()) * scaleX);
    const int top = host->physical.y()
                    + qRound((logical.y() - host->logical.y()) * scaleY);
    const int width = qRound(logical.width() * scaleX);
    const int height = qRound(logical.height() * scaleY);

    // 裁到这块屏里：越界部分采集层抓不到，留着只会让 BitBlt 拿到黑边。
    QRect physical(left, top, width, height);
    physical = physical.intersected(host->physical);
    if (physical.width() <= 0 || physical.height() <= 0) {
        return {};
    }

    // 编码器要偶数尺寸（与 CLI 的 --res 同一条规则），向下取偶而不是四舍五入——
    // 宁可少一列像素，也不要因为进位越出屏外。
    physical.setWidth(physical.width() & ~1);
    physical.setHeight(physical.height() & ~1);
    if (physical.width() <= 0 || physical.height() <= 0) {
        return {};
    }
    return physical;
}

QRect physicalToLogical(const QRect& physical, const QVector<HydrocapScreenMap>& maps)
{
    if (physical.isEmpty() || maps.isEmpty()) {
        return {};
    }

    const HydrocapScreenMap* host = nullptr;
    for (const HydrocapScreenMap& map : maps) {
        if (map.physical.contains(physical.topLeft())) {
            host = &map;
            break;
        }
    }
    if (host == nullptr || host->physical.width() <= 0 || host->physical.height() <= 0) {
        return {};
    }

    const double scaleX = static_cast<double>(host->logical.width()) / host->physical.width();
    const double scaleY = static_cast<double>(host->logical.height()) / host->physical.height();
    const int left = host->logical.x()
                     + qRound((physical.x() - host->physical.x()) * scaleX);
    const int top = host->logical.y()
                    + qRound((physical.y() - host->physical.y()) * scaleY);
    const int width = qRound(physical.width() * scaleX);
    const int height = qRound(physical.height() * scaleY);
    return QRect(left, top, width, height).intersected(host->logical);
}

} // namespace hydrocap::gui
