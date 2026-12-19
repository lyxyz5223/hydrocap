#pragma once

/**
 * @file hydrocapscreengeometry.h
 * @brief 逻辑坐标 → 物理像素的换算。
 *
 * 为什么需要它：区域框选是在 Qt 的逻辑坐标里拖出来的，而 `config.video.regionX/Y/Width/Height`
 * 要的是**物理像素的虚拟桌面坐标**（采集层直接把它喂给 `BitBlt`，坐标原点可以不在 0,0）。
 * 单屏 100% 缩放下两者相等，125% / 150% 或多屏混合缩放下就不相等了——照逻辑坐标写进去，
 * 录出来的是屏幕上错位的一小块，而且"看起来像录了，只是偏了"，非常难查。
 *
 * 换算规则取自 Qt 的高 DPI 布局：每块屏各自线性缩放，`native = 该屏物理原点 +
 * (logical - 该屏逻辑原点) * 该屏缩放比`。屏幕之间靠名字对上（Qt 的 `QScreen::name()`
 * 与 Win32 `MONITORINFOEXW.szDevice` 在 Windows 上是同一个 `\\.\DISPLAYn`）。
 */

#include <QRect>
#include <QVector>

namespace hydrocap::gui {

/**
 * @brief 一块屏幕的两套坐标。
 */
struct HydrocapScreenMap {
    QRect logical;  /**< Qt 逻辑几何。 */
    QRect physical; /**< 原生（虚拟桌面物理像素）几何。 */
};

/**
 * @brief 枚举当前所有屏幕的两套几何。
 * @return 每个 `QScreen` 一项；对不上的屏幕退回"物理 = 逻辑 * devicePixelRatio，原点取逻辑原点"。
 */
[[nodiscard]] QVector<HydrocapScreenMap> screenMaps();

/**
 * @brief 把逻辑矩形换算成物理矩形。
 * @param[in] logical 逻辑坐标下的矩形（Qt 全局坐标）。
 * @param[in] maps    屏幕映射表，来自 screenMaps()，也可由测试构造。
 * @return 物理矩形；输入为空、或落在所有屏幕之外时返回空矩形。
 * @note 只按**左上角所在屏幕**换算并裁到该屏内：跨屏框选时采集层也只有一块矩形可抓，
 *       与其猜"该用哪个屏的比例"，不如把选择限制在一块屏里（界面会提示）。
 */
[[nodiscard]] QRect logicalToPhysical(const QRect& logical, const QVector<HydrocapScreenMap>& maps);

/**
 * @brief 把物理矩形换算成逻辑矩形（倒计时浮层定位用）。
 * @param[in] physical 物理坐标下的矩形。
 * @param[in] maps     屏幕映射表。
 * @return 逻辑矩形；输入为空、或落在所有屏幕之外时返回空矩形。
 * @note 与 logicalToPhysical 同一套线性换算、只按左上角所在屏计算，不做偶数对齐：
 *       这是给窗口定位用的，不写进编码配置。
 */
[[nodiscard]] QRect physicalToLogical(const QRect& physical, const QVector<HydrocapScreenMap>& maps);

} // namespace hydrocap::gui
