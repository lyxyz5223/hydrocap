#pragma once

/**
 * @file fakeeventlog.h
 * @brief 多个替身共用的一份生命周期事件日志，读写都加锁。
 *
 * 为什么需要它：会话现在有三条线程会往同一份日志里写事件
 *   * 主线程：装配（muxer.open / addStream / writeHeader）与视频编码（video:encode）
 *   * 音频采集线程：音频编码（audio:encode）
 *   * 写盘线程：封装器收包与收尾（mux:writePacket / mux:finalize）
 * 裸的 `std::vector<std::string>` 被并发 `emplace_back` 会在扩容时把未构造的内存
 * 当元素移动，Debug 堆上表现为 0xcd 填充值上的解引用（2026-11-25 实测 17% 崩溃率）。
 *
 * 为什么不能只加锁：加锁只挡崩溃，挡不了"顺序不确定"。两条线程产生的同名事件，
 * 谁先谁后看调度。所以每个写者把自己的 kind 写进事件名（`video:` / `audio:` /
 * `mux:`），断言按**确切名字**查，等价于"先按 kind 过滤再比顺序"——同名事件
 * 在日志里不可能来自两个写者，顺序就重新确定了。
 *
 * 读端也必须走这里的方法：测试线程直接遍历 vector，与写者并发同样是数据竞争，
 * 只是崩溃概率低一些。需要自己扫一遍全表时用 snapshot() 拿拷贝。
 */

#include <cstddef>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace hydrocap::test {

/**
 * @brief 线程安全的事件日志：追加事件、按下标/名字查询。
 */
class HydrocapEventLog {
public:
    /**
     * @brief 追加一条事件，可从任意线程调用。
     * @param[in] name 事件名，带 kind 前缀（`video:encode`、`audio:flush`、`mux:finalize`）。
     * @note 分配失败时静默丢弃：替身只服务于测试，记录失败不该把被测对象拖进异常路径。
     */
    void record(std::string_view name) noexcept
    {
        try {
            const std::lock_guard<std::mutex> guard(m_mutex);
            m_events.emplace_back(name);
        } catch (...) {
            // 见 @note。
        }
    }

    /**
     * @brief 已有事件条数。
     * @return 条数。
     */
    [[nodiscard]] std::size_t size() const
    {
        const std::lock_guard<std::mutex> guard(m_mutex);
        return m_events.size();
    }

    /**
     * @brief 取某个事件首次出现的位置。
     * @param[in] name 事件名（含 kind 前缀，精确匹配）。
     * @return 下标；没出现时返回当时的 size()。
     * @note 返回 size() 而不是 npos，沿用测试里"不等于 size() 才算找到了"的写法。
     */
    [[nodiscard]] std::size_t indexOf(std::string_view name) const
    {
        const std::lock_guard<std::mutex> guard(m_mutex);
        for (std::size_t index = 0; index < m_events.size(); ++index) {
            if (m_events[index] == name) {
                return index;
            }
        }
        return m_events.size();
    }

    /**
     * @brief 统计某个事件出现的次数。
     * @param[in] name 事件名（含 kind 前缀，精确匹配）。
     * @return 次数。
     */
    [[nodiscard]] std::size_t countOf(std::string_view name) const
    {
        const std::lock_guard<std::mutex> guard(m_mutex);
        std::size_t count = 0;
        for (const std::string& event : m_events) {
            if (event == name) {
                ++count;
            }
        }
        return count;
    }

    /**
     * @brief 判断某个事件是否出现在指定位置之后。
     * @param[in] position 起点下标（不含）。
     * @param[in] name     事件名。
     * @return true 表示 position 之后还有该事件。
     */
    [[nodiscard]] bool occursAfter(std::size_t position, std::string_view name) const
    {
        const std::lock_guard<std::mutex> guard(m_mutex);
        for (std::size_t index = position + 1; index < m_events.size(); ++index) {
            if (m_events[index] == name) {
                return true;
            }
        }
        return false;
    }

    /**
     * @brief 最后一条事件。
     * @return 事件名；日志为空时返回空串。
     */
    [[nodiscard]] std::string back() const
    {
        const std::lock_guard<std::mutex> guard(m_mutex);
        return m_events.empty() ? std::string{} : m_events.back();
    }

    /**
     * @brief 取一份完整拷贝。
     * @return 当前所有事件，按记录顺序。
     * @note 给需要自己扫全表的断言用；不要在测试里直接遍历内部 vector。
     */
    [[nodiscard]] std::vector<std::string> snapshot() const
    {
        const std::lock_guard<std::mutex> guard(m_mutex);
        return m_events;
    }

private:
    mutable std::mutex m_mutex;      /**< 保护 m_events：三条线程写、测试线程读。 */
    std::vector<std::string> m_events; /**< 按发生顺序排列的事件名。 */
};

} // namespace hydrocap::test
