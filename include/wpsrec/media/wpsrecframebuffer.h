#pragma once

/**
 * @file wpsrecframebuffer.h
 * @brief 帧数据的底层内存块。
 * @note 设计要点：帧一旦发布就是**只读**的（对外只暴露 shared_ptr<const WpsRecFrameBuffer>），
 *       生产者写完再"冻结"交出，消费者无需拷贝也无需加锁——这消掉了"这帧还能不能改"
 *       的跨模块争论，也让队列传帧变成纯粹的引用计数操作。
 */

#include <cstddef>
#include <cstdint>
#include <memory>

namespace wpsrec::media {

/**
 * @brief 一块连续字节内存，可被多帧共享。
 * @note 构造函数私有：只能通过 allocate() 创建，保证对象总是由 shared_ptr 持有。
 */
class WpsRecFrameBuffer final {
public:
    /**
     * @brief 分配指定字节数并交给 shared_ptr 管理。
     * @param[in] bytes 需要的字节数。
     * @return 非空的共享指针；内存被值初始化为 0，便于定位"没写到的区域"。
     */
    [[nodiscard]] static std::shared_ptr<WpsRecFrameBuffer> allocate(std::size_t bytes)
    {
        // 用 new 而非 make_shared：构造函数私有，且大块内存不需要控制块合并优化
        return std::shared_ptr<WpsRecFrameBuffer>(new WpsRecFrameBuffer(bytes));
    }

    WpsRecFrameBuffer(const WpsRecFrameBuffer&) = delete;
    WpsRecFrameBuffer& operator=(const WpsRecFrameBuffer&) = delete;

    /**
     * @brief 取可写首地址，仅供生产者填充数据。
     * @return 指向首字节的指针；空缓冲区返回有效指针但长度为 0。
     */
    [[nodiscard]] std::uint8_t* data() noexcept { return m_data.get(); }

    /**
     * @brief 取只读首地址，消费者与帧视图使用它。
     * @return 指向首字节的常量指针。
     */
    [[nodiscard]] const std::uint8_t* data() const noexcept { return m_data.get(); }

    /**
     * @brief 取分配时的字节数。
     * @return 缓冲区容量。
     */
    [[nodiscard]] std::size_t size() const noexcept { return m_size; }

private:
    /**
     * @brief 分配内存并清零。
     * @param[in] bytes 字节数。
     */
    explicit WpsRecFrameBuffer(std::size_t bytes)
        : m_data(new std::uint8_t[bytes]()) // 值初始化：未写到的区域是确定的 0，便于定位问题
        , m_size(bytes)
    {
    }

    std::unique_ptr<std::uint8_t[]> m_data;
    std::size_t m_size;
};

} // namespace wpsrec::media
