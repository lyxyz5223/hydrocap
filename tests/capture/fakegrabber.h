#pragma once

/**
 * @file fakegrabber.h
 * @brief 假抓屏后端：不碰屏幕，也能把采集源的节奏、pts、错误传播全部测到。
 */

#include "capture/wpsrecscreengrabber.h"

#include <cstring>
#include <string_view>

namespace wpsrec::test {

/**
 * @brief 可编程的抓屏替身。
 */
class WpsRecFakeScreenGrabber final : public capture::WpsRecScreenGrabber {
public:
    [[nodiscard]] std::string_view backendId() const noexcept override { return "fake"; }

    WpsRecStatus prepare(const capture::WpsRecGrabRegion& region) override
    {
        ++m_prepareCalls;
        if (m_failPrepare) {
            return {WpsRecErrorCode::DeviceUnavailable, "假后端：准备失败"};
        }
        if (!region.valid()) {
            return {WpsRecErrorCode::InvalidArgument, "假后端：区域非法"};
        }
        m_region = region;
        return {};
    }

    WpsRecStatus grab(const capture::WpsRecGrabRegion& region, capture::WpsRecGrabResult& result) override
    {
        ++m_grabCalls;
        if (m_failGrab) {
            return {WpsRecErrorCode::DeviceUnavailable, "假后端：抓屏失败"};
        }
        const std::size_t rowBytes = static_cast<std::size_t>(region.width) * 4U;
        const std::size_t totalBytes = rowBytes * static_cast<std::size_t>(region.height);
        result.buffer = media::WpsRecFrameBuffer::allocate(totalBytes);
        if (result.buffer != nullptr && result.buffer->size() > 0) {
            // 填一个可识别的字节模式，顺带证明"写进去的确实是我们的缓冲"
            std::memset(result.buffer->data(), m_fillByte, result.buffer->size());
        }
        result.stride = static_cast<std::ptrdiff_t>(rowBytes);
        return {};
    }

    void release() noexcept override { ++m_releaseCalls; }

    /** @brief 让下一次 prepare 失败。 */
    void failPrepare(bool value) noexcept { m_failPrepare = value; }

    /** @brief 让每一次 grab 失败。 */
    void failGrab(bool value) noexcept { m_failGrab = value; }

    /** @brief 设置填充字节，用于区分不同帧。 */
    void fillByte(std::uint8_t value) noexcept { m_fillByte = value; }

    [[nodiscard]] int grabCalls() const noexcept { return m_grabCalls; }
    [[nodiscard]] int prepareCalls() const noexcept { return m_prepareCalls; }
    [[nodiscard]] int releaseCalls() const noexcept { return m_releaseCalls; }

private:
    bool m_failPrepare{false};   /**< 是否让 prepare 失败。 */
    bool m_failGrab{false};      /**< 是否让 grab 失败。 */
    std::uint8_t m_fillByte{0x7F}; /**< 填充字节。 */
    int m_grabCalls{0};          /**< grab 调用次数。 */
    int m_prepareCalls{0};       /**< prepare 调用次数。 */
    int m_releaseCalls{0};       /**< release 调用次数。 */
    capture::WpsRecGrabRegion m_region{}; /**< 最近一次准备成功的区域。 */
};

} // namespace wpsrec::test
