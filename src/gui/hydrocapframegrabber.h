#pragma once

/**
 * @file hydrocapframegrabber.h
 * @brief "抓一帧"：预览缩略图与截图共用的一条路径。
 *
 * 为什么走采集源而不是 GUI 自己 `BitBlt`：抓屏的区域解析（`monitor:N` → 显示器矩形、
 * DPI 感知顺序）、多平面像素格式、光标合成全在采集层里，GUI 再写一份必然与录制出来的
 * 画面不一致——预览与成片对不上是很难查的一类问题。这里用**同一个** `IHydrocapSourceFactory`
 * 造一个一次性视频源，取到第一帧就停。
 *
 * 它不占录制锁：GDI 抓屏是无状态的 `BitBlt`，会话在录的时候再抓一帧也不会打架
 * （代价只是多一次整屏拷贝）。所以截图按钮在录制中也能用。
 */

#include "hydrocap/config/hydrocaprecordingconfig.h"
#include "hydrocap/media/hydrocapvideoframe.h"

#include <QImage>
#include <QRect>
#include <QString>

namespace hydrocap::runtime {
struct HydrocapRuntime;
}

namespace hydrocap::gui {

/**
 * @brief 一次抓帧的结果。
 * @note 用"图像为空 + error 非空"表示失败，而不是 Optional：调用方几乎总要把错误文案
 *       直接显示出来，两段式更省事。
 */
struct HydrocapGrabbedFrame {
    QImage image;   /**< 抓到的一帧；空表示失败。 */
    QString error;  /**< 失败原因；成功时为空。 */
    /**< 可选的来源位置（全局逻辑坐标）。窗口截图时填入被选窗口的屏幕区域，
     *   截图界面据此把窗口画面和选区放回原来的位置，而不是居中缩放显示。 */
    QRect screenRect;
};

/**
 * @brief 抓一帧。
 * @param[in] runtime   组合根，提供采集源工厂。
 * @param[in] video     视频轨道配置：设备、区域、是否画光标都在里面。
 * @param[in] timeoutMs 等第一帧的上限。抓屏源的节奏由它自己定，30 fps 时首帧通常 <100 ms。
 * @return 图像或错误。
 * @note 同步阻塞调用方，最长 timeoutMs。预览和截图在工作线程中调用。
 */
[[nodiscard]] HydrocapGrabbedFrame grabSingleFrame(runtime::HydrocapRuntime& runtime,
                                                 const config::HydrocapVideoTrackConfig& video,
                                                 int timeoutMs = 3000);

[[nodiscard]] HydrocapGrabbedFrame grabScreenshotFrame(runtime::HydrocapRuntime& runtime,
                                                     config::HydrocapVideoTrackConfig video);

/**
 * @brief 把一帧已经采集到的画面转成 QImage。
 * @param[in] frame 采集帧（像素内存归帧自己所有，转换期间保持有效）。
 * @return 图像；像素格式不支持时 error 非空。
 * @note 录制中的截图走这条路径：不新建采集源，直接转换录制链路上的最近一帧。
 */
[[nodiscard]] HydrocapGrabbedFrame frameToImage(const media::HydrocapVideoFrame& frame);
[[nodiscard]] HydrocapGrabbedFrame frameToImage(const media::HydrocapVideoFrame& frame,
                                              const QSize& displaySize);

/**
 * @brief 把图像存成 PNG。
 * @param[in] image    要保存的图像。
 * @param[in] filePath 目标路径；父目录必须已存在。
 * @return 成功返回空字符串，失败返回给用户看的原因。
 */
[[nodiscard]] QString saveFrameAsPng(const QImage& image, const QString& filePath);

/**
 * @brief 生成截图文件名（含完整路径）。
 * @param[in] directory 输出目录。
 * @return 形如 `<目录>/hydrocap_shot_20261127_213000.png`。
 * @note 与录制的文件名模板分开：截图是 png，混进 `hydrocap_{date}_{time}.mp4` 的命名规则里
 *       只会让人以为分辨率选项生效了。
 */
[[nodiscard]] QString defaultScreenshotPath(const QString& directory);

} // namespace hydrocap::gui
