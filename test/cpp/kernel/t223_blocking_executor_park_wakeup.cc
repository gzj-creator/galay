/**
 * @file t223_blocking_executor_park_wakeup.cc
 * @brief 提交与 worker 停靠竞争时不得丢唤醒。
 * 单个不可超时退出的 worker（min = max = 1）：每轮提交一个任务并等待完成，
 * 下一轮提交与 worker 刚执行完、准备停靠的路径竞争。丢唤醒时任务会一直
 * 留在队列里，本轮超过期限即判失败。
 */

#include <galay/cpp/galay-kernel/core/blocking_executor.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

using namespace galay::kernel;

int main()
{
    using namespace std::chrono_literals;
    constexpr int kIterations = 200000;
    BlockingExecutor executor(1, 1, std::chrono::milliseconds(60000));
    std::atomic<int> done{0};
    for (int i = 0; i != kIterations; ++i) {
        auto submitted = executor.submit([&done] {
            done.fetch_add(1, std::memory_order_release);
        });
        if (!submitted) {
            std::cerr << "submit failed at iteration " << i << std::endl;
            return 1;
        }
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (done.load(std::memory_order_acquire) != i + 1) {
            if (std::chrono::steady_clock::now() >= deadline) {
                std::cerr << "lost wakeup at iteration " << i << std::endl;
                // stop() wakes the parked worker under the mutex and drains.
                executor.stop();
                return 1;
            }
            std::this_thread::yield();
        }
    }
    std::cout << "blocking executor park wakeup PASS iterations=" << kIterations << std::endl;
}
