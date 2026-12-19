#pragma once

/**
 * @file guieventpump.h
 * @brief GUI 测试共用的事件循环工具。
 *
 * 控制器把内核回调一律投成 QueuedConnection，所以"回调发过了"不等于"处理过了"；
 * 窗口层的断言全部建立在"界面已经跟着状态走完一趟"之上。两边的用例都要先把
 * 队列转空，因此单独放这里，避免两个测试文件各抄一份。
 */

#include <QCoreApplication>
#include <QEventLoop>

#include <chrono>
#include <thread>

namespace hydrocap::test {

/**
 * @brief 把队列里的事件跑到空。
 * @param[in] rounds 轮数；每轮最多等 20 ms。
 */
inline void pumpEvents(int rounds = 6)
{
    for (int index = 0; index < rounds; ++index) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    }
}

/**
 * @brief 转事件循环直到条件成立或超时。
 * @param[in] done      条件。
 * @param[in] timeoutMs 上限。
 * @return 条件是否成立。
 * @note 用于等异步结果：保存在后台线程跑，`poll()` 靠 200 ms 的 QTimer 刷新。
 */
template <typename Predicate>
bool spinUntil(Predicate done, int timeoutMs = 5000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return done();
}

} // namespace hydrocap::test
