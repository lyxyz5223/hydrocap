#pragma once

/**
 * @file wpsrecwindowgrabber.h
 * @brief 窗口抓屏后端：按窗口句柄抓一块，而不是按屏幕坐标抓。
 *
 * 为什么单独一个后端而不是"算出窗口矩形再交给 GDI 整屏抓"：窗口被别的窗口压住时，
 * 整屏抓拿到的是压在上面的那个窗口；而 `PrintWindow(PW_RENDERFULLCONTENT)` 让目标窗口
 * 自己把内容画出来，被遮挡、窗口在副屏、甚至被拖到屏幕外都还能抓到。
 *
 * **明确策略（需求 FR-B6-1 要求"按明确策略处理并在界面写明"）**：
 *   * 窗口移动 / 缩放：每帧重新取窗口矩形。画面会跟着窗口走，但帧尺寸只在
 *     `prepare()` 时定一次；尺寸变了不会自己重建——采集层只在 `prepare()` 时建资源，
 *     中途换尺寸要重新协商编码器，而编码器的帧尺寸是 `open()` 时定死的。
 *     因此"窗口被拉伸"期间，抓到的是新尺寸画面被裁到旧尺寸的结果（左上角对齐）。
 *     这是取舍：宁可裁掉一部分，也不让录制中途因为尺寸变化而失败。
 *   * 窗口被遮挡：不受影响（见上）。
 *   * 窗口最小化：`IsIconic` 为真时返回上一帧，不返回新内容——最小化窗口没有可画的内容，
 *     强行 `PrintWindow` 会得到一片纯黑或上一次的残影。
 *   * 窗口销毁：返回 `DeviceUnavailable`，由采集源上报并停止录制（不静默继续录一片空白）。
 *
 * 线程契约与 `WpsRecScreenGrabber` 相同：只在采集线程上串行调用。
 */

#include "capture/wpsrecscreengrabber.h"

#include <memory>

namespace wpsrec::capture {

/**
 * @brief 创建窗口抓屏后端。
 * @param[in] windowHandle 目标窗口的 `HWND`（以 `void*` 传入，避免本头出现 windows.h）。
 * @return 后端对象；句柄为 0 时返回空指针。
 * @note 句柄在 `prepare()` / `grab()` 时才被真正使用，不在这里校验是否还有效：
 *       构造与 `start()` 之间隔着一个"用户点了开始"的间隙，窗口关掉是正常情况。
 */
[[nodiscard]] std::unique_ptr<WpsRecScreenGrabber> createWindowScreenGrabber(void* windowHandle);

} // namespace wpsrec::capture
