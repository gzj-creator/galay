/**
 * @file t223_blocking_executor_park_wakeup.cc
 * @brief 提交与 worker 停靠竞争时不得丢唤醒。
 * 单个不可超时退出的 worker（min = max = 1）：每轮提交一个任务并等待完成，
 * 下一轮提交与 worker 刚执行完、准备停靠的路径竞争。丢唤醒时任务会一直
 * 留在队列里，本轮超过期限即判失败。
 */

#include <galay/cpp/galay-kernel/core/blocking_executor.h>

#include <array>
#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

using namespace galay::kernel;

namespace
{

void update_peak(std::atomic<int>& peak, int value) noexcept
{
    int cur = peak.load(std::memory_order_relaxed);
    while (cur < value &&
           !peak.compare_exchange_weak(cur, value, std::memory_order_relaxed)) {
    }
}

bool verify_idle_retirement_burst_and_rapid_destroy()
{
    using namespace std::chrono_literals;

    // 1. 已有 1 个停靠空闲线程时，并发突发提交必须原子认领并扩容出额外 worker，不得串行退化。
    {
        BlockingExecutor scale_exec(0, 4, 100ms);
        std::atomic<bool> warm_done{false};
        if (!scale_exec.submit([&warm_done] {
                warm_done.store(true, std::memory_order_release);
                warm_done.notify_one();
            })) {
            std::cerr << "warm submit failed\n";
            return false;
        }
        warm_done.wait(false, std::memory_order_acquire);
        std::this_thread::sleep_for(2ms);

        std::atomic<int> active{0};
        std::atomic<int> peak{0};
        std::atomic<int> burst_done{0};
        for (int i = 0; i < 4; ++i) {
            if (!scale_exec.submit([&] {
                    const int cur = active.fetch_add(1, std::memory_order_acq_rel) + 1;
                    update_peak(peak, cur);
                    std::this_thread::sleep_for(20ms);
                    active.fetch_sub(1, std::memory_order_acq_rel);
                    if (burst_done.fetch_add(1, std::memory_order_acq_rel) + 1 == 4) {
                        burst_done.notify_one();
                    }
                })) {
                std::cerr << "scale burst submit failed\n";
                return false;
            }
        }
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (burst_done.load(std::memory_order_acquire) < 4) {
            if (std::chrono::steady_clock::now() >= deadline) {
                std::cerr << "scale burst timed out\n";
                return false;
            }
            std::this_thread::sleep_for(1ms);
        }
        if (peak.load(std::memory_order_acquire) < 2) {
            std::cerr << "expected concurrent scale-up when 1 worker was idle, peak="
                      << peak.load() << "\n";
            return false;
        }
    }

    // 2. BlockingExecutor(0, 4, 2ms) 空闲超时退役边界上的多线程突发提交不得丢任务。
    {
        constexpr size_t kSubmitters = 4;
        constexpr int kWaves = 24;
        constexpr int kTasksPerThread = 4;
        BlockingExecutor executor(0, 4, 2ms);
        std::atomic<int> completed{0};

        for (int wave = 0; wave < kWaves; ++wave) {
            std::this_thread::sleep_for(std::chrono::milliseconds((wave % 3) + 1));
            std::atomic<bool> go{false};
            std::atomic<bool> submit_ok{true};
            std::array<std::thread, kSubmitters> threads;
            for (size_t t = 0; t < kSubmitters; ++t) {
                threads[t] = std::thread([&] {
                    while (!go.load(std::memory_order_acquire)) {
                        std::this_thread::yield();
                    }
                    for (int k = 0; k < kTasksPerThread; ++k) {
                        if (!executor.submit([&completed] {
                                completed.fetch_add(1, std::memory_order_acq_rel);
                            })) {
                            submit_ok.store(false, std::memory_order_release);
                        }
                    }
                });
            }
            go.store(true, std::memory_order_release);
            for (auto& th : threads) {
                th.join();
            }
            if (!submit_ok.load(std::memory_order_acquire)) {
                std::cerr << "burst submit unexpectedly failed at wave " << wave << "\n";
                return false;
            }

            const int expected = (wave + 1) * static_cast<int>(kSubmitters) * kTasksPerThread;
            const auto deadline = std::chrono::steady_clock::now() + 2s;
            while (completed.load(std::memory_order_acquire) != expected) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    std::cerr << "stranded task on idle retirement race at wave " << wave
                              << " completed=" << completed.load()
                              << " expected=" << expected << "\n";
                    executor.stop();
                    return false;
                }
                std::this_thread::yield();
            }
        }
    }

    // 3. 快速销毁竞争：detached 工作线程退出通知与 ~BlockingExecutor() 并发不得 UAF。
    {
        constexpr int kRounds = 64;
        constexpr int kPerRound = 8;
        std::atomic<int> total_done{0};
        for (int r = 0; r < kRounds; ++r) {
            BlockingExecutor ephemeral(0, 4, 2ms);
            for (int j = 0; j < kPerRound; ++j) {
                if (!ephemeral.submit([&total_done] {
                        total_done.fetch_add(1, std::memory_order_acq_rel);
                    })) {
                    std::cerr << "ephemeral submit failed\n";
                    return false;
                }
            }
        }
        if (total_done.load(std::memory_order_acquire) != kRounds * kPerRound) {
            std::cerr << "ephemeral rapid destroy lost tasks: " << total_done.load() << "\n";
            return false;
        }
    }

    return true;
}

}  // namespace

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
    if (!verify_idle_retirement_burst_and_rapid_destroy()) {
        return 1;
    }
    std::cout << "blocking executor park wakeup PASS iterations=" << kIterations << std::endl;
    return 0;
}
