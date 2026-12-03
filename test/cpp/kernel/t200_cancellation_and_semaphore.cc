#include <galay/cpp/galay-kernel/async/async_semaphore.h>
#include <galay/cpp/galay-kernel/async/cancellation_token.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

using namespace galay::kernel;

namespace
{

Task<void> wait_for_cancel(CancellationToken token, std::atomic<int>* woken)
{
    co_await token.cancelled();
    woken->fetch_add(1, std::memory_order_acq_rel);
    co_return;
}

Task<void> semaphore_worker(AsyncSemaphore* sem,
                            std::atomic<int>* in_flight,
                            std::atomic<int>* peak_in_flight,
                            std::atomic<int>* completed)
{
    auto guard = co_await sem->acquire_guard();
    const int cur = in_flight->fetch_add(1, std::memory_order_acq_rel) + 1;
    int prev_peak = peak_in_flight->load(std::memory_order_acquire);
    while (cur > prev_peak &&
           !peak_in_flight->compare_exchange_weak(prev_peak, cur, std::memory_order_acq_rel)) {
    }
    co_await sleep(std::chrono::milliseconds(5));
    in_flight->fetch_sub(1, std::memory_order_acq_rel);
    guard.release();
    completed->fetch_add(1, std::memory_order_acq_rel);
    co_return;
}

} // namespace

int main()
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    auto started = runtime.start();
    if (!started) {
        std::cerr << "runtime start failed\n";
        return 1;
    }

    // 1. CancellationSource + linked token + callback + coroutine waiters
    CancellationSource root;
    CancellationSource child = CancellationSource::create_linked(root.token());
    std::atomic<int> cb_count{0};
    std::atomic<int> woken{0};

    if (!child.token().on_cancel([&]() noexcept { cb_count.fetch_add(1, std::memory_order_acq_rel); })) {
        std::cerr << "on_cancel registration failed\n";
        runtime.stop();
        return 1;
    }

    for (int i = 0; i < 4; ++i) {
        auto s = runtime.spawn_io(wait_for_cancel(child.token(), &woken));
        if (!s) {
            std::cerr << "spawn wait_for_cancel failed\n";
            runtime.stop();
            return 1;
        }
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    if (woken.load(std::memory_order_acquire) != 0 || child.is_cancelled()) {
        std::cerr << "token cancelled prematurely\n";
        runtime.stop();
        return 1;
    }

    if (!root.cancel() || root.cancel()) {
        std::cerr << "cancel() idempotency failed\n";
        runtime.stop();
        return 1;
    }

    for (int i = 0; i < 200 && woken.load(std::memory_order_acquire) < 4; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (woken.load(std::memory_order_acquire) != 4 || cb_count.load(std::memory_order_acquire) != 1 ||
        !child.is_cancelled()) {
        std::cerr << "cancellation propagation failed: woken=" << woken.load()
                  << " cb=" << cb_count.load() << "\n";
        runtime.stop();
        return 1;
    }

    // 2. AsyncSemaphore concurrency bound & RAII guard
    AsyncSemaphore sem(2);
    std::atomic<int> in_flight{0};
    std::atomic<int> peak_in_flight{0};
    std::atomic<int> completed{0};

    for (int i = 0; i < 10; ++i) {
        auto s = runtime.spawn_io(semaphore_worker(&sem, &in_flight, &peak_in_flight, &completed));
        if (!s) {
            std::cerr << "spawn semaphore_worker failed\n";
            runtime.stop();
            return 1;
        }
    }

    for (int i = 0; i < 400 && completed.load(std::memory_order_acquire) < 10; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    runtime.stop();

    if (completed.load(std::memory_order_acquire) != 10 ||
        peak_in_flight.load(std::memory_order_acquire) > 2 ||
        sem.available_permits() != 2) {
        std::cerr << "AsyncSemaphore check failed: completed=" << completed.load()
                  << " peak=" << peak_in_flight.load()
                  << " avail=" << sem.available_permits() << "\n";
        return 1;
    }

    std::cout << "T200-CancellationAndSemaphore PASS\n";
    return 0;
}
