#pragma once

/**
 * @file hydrocapframebuffer.h
 * @brief 帧数据的底层内存块。
 * @note 设计要点：帧一旦发布就是**只读**的（对外只暴露 shared_ptr<const HydrocapFrameBuffer>），
 *       生产者写完再"冻结"交出，消费者无需拷贝也无需加锁——这消掉了"这帧还能不能改"
 *       的跨模块争论，也让队列传帧变成纯粹的引用计数操作。
 */

#include <cstddef>
#include <cstdint>
#include <memory>

namespace hydrocap::media {

/**
 * @brief 一块连续字节内存，可被多帧共享。
 * @note 构造函数私有：只能通过 allocate() 创建，保证对象总是由 shared_ptr 持有。
 */
class HydrocapFrameBuffer final {
public:
    /**
     * @brief 分配指定字节数并交给 shared_ptr 管理。
     * @param[in] bytes 需要的字节数。
     * @return 非空的共享指针；内存被值初始化为 0，便于定位"没写到的区域"。
     */
    [[nodiscard]] static std::shared_ptr<HydrocapFrameBuffer> allocate(std::size_t bytes)
    {
        // 用 new 而非 make_shared：构造函数私有，且大块内存不需要控制块合并优化
        return std::shared_ptr<HydrocapFrameBuffer>(new HydrocapFrameBuffer(bytes, true));
    }

    /**
     * @brief 分配指定字节数，内容保持未初始化。
     * @param[in] bytes 需要的字节数。
     * @return 非空的共享指针，内容未定义。
     * @note 只给"生产者会完整覆写整块内存"的路径用，例如抓屏后整帧 memcpy。
     *       默认的 allocate() 会清零，那是为了便于定位"没写到的区域"；但在 4K 分辨率下
     *       单帧 23MB，多出来的一次清零就是白白多搬一遍内存——实测占了抓屏周期的不小一块。
     * @warning 使用前请确认真的不会读到未写区域；拿不准就用 allocate()。
     */
    [[nodiscard]] static std::shared_ptr<HydrocapFrameBuffer> allocateUninitialized(std::size_t bytes)
    {
        return std::shared_ptr<HydrocapFrameBuffer>(new HydrocapFrameBuffer(bytes, false));
    }

    HydrocapFrameBuffer(const HydrocapFrameBuffer&) = delete;
    HydrocapFrameBuffer& operator=(const HydrocapFrameBuffer&) = delete;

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
     * @brief 分配内存。
     * @param[in] bytes    字节数。
     * @param[in] zeroFill true 表示值初始化为 0。
     */
    explicit HydrocapFrameBuffer(std::size_t bytes, bool zeroFill)
        : m_data(zeroFill ? std::make_unique<std::uint8_t[]>(bytes)   // 值初始化：未写区域是确定的 0
                          : std::unique_ptr<std::uint8_t[]>(new std::uint8_t[bytes]))
        , m_size(bytes)
    {
    }

    std::unique_ptr<std::uint8_t[]> m_data;
    std::size_t m_size;
};

} // namespace hydrocap::media
