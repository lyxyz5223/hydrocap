/**
 * @file hydrocaptaskbar.cpp
 * @brief 任务栏探测与悬浮条避让。
 */

#include "gui/hydrocaptaskbar.h"

#include <QGuiApplication>
#include <QScreen>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace hydrocap::gui {

namespace {
constexpr int kBarMargin = 12;
constexpr int kTaskbarGap = 8;
constexpr int kAutoHideReserve = 48;
} // namespace

HydrocapTaskbarInfo queryTaskbar(QScreen* screen)
{
    HydrocapTaskbarInfo info;
#ifdef _WIN32
    APPBARDATA data{};
    data.cbSize = sizeof(data);
    if (SHAppBarMessage(ABM_GETTASKBARPOS, &data) == 0) {
        return info;
    }

    const QRect native(data.rc.left, data.rc.top, data.rc.right - data.rc.left,
                       data.rc.bottom - data.rc.top);
    if (native.isEmpty()) {
        return info;
    }

    QScreen* targetScreen = screen != nullptr ? screen : QGuiApplication::primaryScreen();
    if (targetScreen == nullptr) {
        return info;
    }

    // SHAppBarMessage 用的是物理像素，Qt 的屏幕几何是设备无关像素。
    const qreal ratio = targetScreen->devicePixelRatio();
    const QRect logical(qRound(native.left() / ratio), qRound(native.top() / ratio),
                        qRound(native.width() / ratio), qRound(native.height() / ratio));
    if (!targetScreen->geometry().intersects(logical)) {
        return info;
    }

    info.valid = true;
    info.rect = logical;
    const QRect screenGeometry = targetScreen->geometry();
    if (logical.width() >= screenGeometry.width() / 2) {
        info.edge = logical.center().y() < screenGeometry.center().y()
                        ? HydrocapTaskbarEdge::Top
                        : HydrocapTaskbarEdge::Bottom;
        info.thickness = logical.height();
    } else {
        info.edge = logical.center().x() < screenGeometry.center().x()
                        ? HydrocapTaskbarEdge::Left
                        : HydrocapTaskbarEdge::Right;
        info.thickness = logical.width();
    }

    APPBARDATA state{};
    state.cbSize = sizeof(state);
    const UINT_PTR flags = SHAppBarMessage(ABM_GETSTATE, &state);
    info.autoHide = (flags & ABS_AUTOHIDE) != 0;
    if (info.autoHide) {
        // 自动隐藏时任务栏常常只留下 1–2px 触发条，按完整高度预留。
        info.thickness = qMax(info.thickness, kAutoHideReserve);
    }
#endif
    return info;
}

QRect floatingBarWorkArea(const QRect& available, const HydrocapTaskbarInfo& taskbar)
{
    QRect area = available;
    if (area.isEmpty()) {
        return area;
    }

    // 自动隐藏的任务栏会在鼠标靠近时滑出；从对应边预留它滑出的高度。
    if (taskbar.valid && taskbar.autoHide) {
        const int reserve = taskbar.thickness + kTaskbarGap;
        switch (taskbar.edge) {
        case HydrocapTaskbarEdge::Top:
            area.setTop(area.top() + reserve);
            break;
        case HydrocapTaskbarEdge::Bottom:
            area.setBottom(area.bottom() - reserve);
            break;
        case HydrocapTaskbarEdge::Left:
            area.setLeft(area.left() + reserve);
            break;
        case HydrocapTaskbarEdge::Right:
            area.setRight(area.right() - reserve);
            break;
        default:
            break;
        }
    }
    return area;
}

QRect clampFloatingBar(const QRect& desired, const QRect& available,
                       const HydrocapTaskbarInfo& taskbar)
{
    if (desired.isEmpty()) {
        return QRect();
    }
    const QRect area = floatingBarWorkArea(available, taskbar);
    if (area.isEmpty()) {
        return QRect();
    }

    const int width = desired.width();
    const int height = desired.height();
    const int x = width <= area.width()
                      ? qBound(area.left(), desired.left(), area.right() - width + 1)
                      : area.left();
    const int y = height <= area.height()
                      ? qBound(area.top(), desired.top(), area.bottom() - height + 1)
                      : area.top();
    return QRect(x, y, width, height);
}

QRect placeFloatingBar(const QRect& target, const QSize& barSize, const QRect& available,
                       const HydrocapTaskbarInfo& taskbar)
{
    if (barSize.isEmpty()) {
        return QRect();
    }

    QRect area = floatingBarWorkArea(available, taskbar);
    if (area.isEmpty()) {
        area = target;
    }

    // 水平居中，垂直优先留在目标顶部；两者都再夹进工作区。
    const int width = barSize.width();
    const int height = barSize.height();

    int x = target.left() + (target.width() - width) / 2;
    if (width <= area.width()) {
        x = qBound(area.left(), x, area.right() - width + 1);
    } else {
        x = area.left();
    }

    int y = target.top() + kBarMargin;
    if (y + height > target.bottom() + 1) {
        y = qMax(target.top(), target.bottom() - height + 1);
    }
    if (height <= area.height()) {
        y = qBound(area.top(), y, area.bottom() - height + 1);
    } else {
        y = area.top();
    }

    QRect bar(x, y, width, height);

    // 非自动隐藏的任务栏理论上已被 availableGeometry 排除；这里再兜一次，
    // 处理多显示器/任务栏贴边时工作区没有及时更新的情况。
    if (taskbar.valid && !taskbar.autoHide && bar.intersects(taskbar.rect)) {
        switch (taskbar.edge) {
        case HydrocapTaskbarEdge::Top:
            y = taskbar.rect.bottom() + kTaskbarGap;
            break;
        case HydrocapTaskbarEdge::Bottom:
            y = taskbar.rect.top() - height - kTaskbarGap;
            break;
        case HydrocapTaskbarEdge::Left:
            x = taskbar.rect.right() + kTaskbarGap;
            break;
        case HydrocapTaskbarEdge::Right:
            x = taskbar.rect.left() - width - kTaskbarGap;
            break;
        default:
            break;
        }
        if (width <= area.width()) {
            x = qBound(area.left(), x, area.right() - width + 1);
        }
        if (height <= area.height()) {
            y = qBound(area.top(), y, area.bottom() - height + 1);
        }
        bar.moveTo(x, y);
    }

    return bar;
}

} // namespace hydrocap::gui
