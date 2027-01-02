/**
 * @file t214_async_waiter_timeout_race.cc
 * @brief 验证 AsyncWaiter<T> / AsyncWaiter<void> 单原子状态机、.timeout() 支持、跨线程竞态与独立 ParallelScheduler 定时支持。
 */

#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/parallel/parallel_scheduler.h>
#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

using namespace galay::kernel;
using namespace std::chrono_literals;

namespace
{

Task<void> notify_waiter_coro(std::shared_ptr<AsyncWaiter<int>> w, int idx)
{
    if ((idx & 1) == 0) {
        co_await sleep(1ms);
    }
    (void)w->notify(1000 + idx);
    co_return;
}

Task<void> standalone_sleep_coro(std::atomic<bool>* finished)
{
    co_await sleep(15ms);
    finished->store(true, std::memory_order_release);
}

Task<bool> verify_waiter_timeout_and_race(Runtime* runtime)
{
    // 1. Typed AsyncWaiter<std::string> timeout expiration + late notify safety
    auto late_typed = std::make_shared<AsyncWaiter<std::string>>();
    auto typed_res = co_await late_typed->wait().timeout(12ms);
    if (typed_res.has_value() || !IOError::contains(typed_res.error().code(), kTimeout)) {
        std::cerr << "[T214] expected kTimeout on typed AsyncWaiter\n";
        co_return false;
    }
    // Late notify after waiter timed out and awaitable destroyed must not crash or touch dead waker!
    if (!late_typed->notify("too-late")) {
        std::cerr << "[T214] expected first late notify() to return true\n";
        co_return false;
    }

    // 2. Void AsyncWaiter<void> timeout expiration + late notify safety
    auto late_void = std::make_shared<AsyncWaiter<void>>();
    auto void_res = co_await late_void->wait().timeout(12ms);
    if (void_res.has_value() || !IOError::contains(void_res.error().code(), kTimeout)) {
        std::cerr << "[T214] expected kTimeout on void AsyncWaiter\n";
        co_return false;
    }
    if (!late_void->notify()) {
        std::cerr << "[T214] expected first late void notify() to return true\n";
        co_return false;
    }

    // 3. Tight notify-vs-timeout race across 128 iterations on CPU threads
    for (int i = 0; i < 128; ++i) {
        auto race_waiter = std::make_shared<AsyncWaiter<int>>();
        auto notifier = runtime->spawn_cpu(notify_waiter_coro(race_waiter, i));
        if (!notifier) {
            std::cerr << "[T214] spawn_cpu failed at iter " << i << "\n";
            co_return false;
        }
        auto r = co_await race_waiter->wait().timeout(5ms);
        if (r.has_value() && *r != 1000 + i) {
            std::cerr << "[T214] corrupted value in race iteration " << i << "\n";
            co_return false;
        }
        (void)co_await *notifier;
    }

    co_return true;
}

bool verify_standalone_parallel_scheduler_timer()
{
    ParallelScheduler scheduler;
    if (!scheduler.start()) {
        std::cerr << "[T214] standalone ParallelScheduler start failed\n";
        return false;
    }

    std::atomic<bool> finished{false};
    if (!schedule_task(scheduler, standalone_sleep_coro(&finished))) {
        scheduler.stop();
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (!finished.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(2ms);
    }
    scheduler.stop();
    if (!finished.load(std::memory_order_acquire)) {
        std::cerr << "[T214] standalone ParallelScheduler sleep() did not wake up\n";
        return false;
    }
    return true;
}

}  // namespace

int main()
{
    if (!verify_standalone_parallel_scheduler_timer()) {
        return 1;
    }

    Runtime runtime = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(2).build();
    if (!runtime.start()) {
        return 1;
    }
    auto ok = runtime.block_on_io(verify_waiter_timeout_and_race(&runtime));
    runtime.stop();
    if (!ok || !*ok) {
        return 1;
    }
    std::cout << "t214_async_waiter_timeout_race PASSED\n";
    return 0;
}
