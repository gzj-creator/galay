#include <galay/cpp/galay-kernel/async/async_semaphore.h>
#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/async/async_udp.h>
#include <galay/cpp/galay-kernel/async/cancellation_token.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <chrono>
#include <fcntl.h>
#include <iostream>
#include <memory>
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

    // 3. CancellationRegistration & repeated create_linked unregistration / compaction
    {
        CancellationSource long_lived_root;
        auto guard_probe = std::make_shared<int>(42);
        std::atomic<int> unregistered_cb_calls{0};
        {
            auto reg = long_lived_root.token().register_callback(
                [guard_probe, &unregistered_cb_calls]() noexcept {
                    unregistered_cb_calls.fetch_add(1, std::memory_order_acq_rel);
                });
            if (!reg || guard_probe.use_count() < 2) {
                std::cerr << "register_callback did not retain callback\n";
                return 1;
            }
        }
        // Scope exit must immediately release captured shared_ptr!
        if (guard_probe.use_count() != 1) {
            std::cerr << "CancellationRegistration destructor leaked captured callback\n";
            return 1;
        }
        for (int i = 0; i < 256; ++i) {
            CancellationSource ephemeral_child = CancellationSource::create_linked(long_lived_root.token());
            if (ephemeral_child.is_cancelled()) {
                std::cerr << "ephemeral linked child unexpectedly cancelled\n";
                return 1;
            }
        }
        std::atomic<int> surviving_cb_calls{0};
        auto live_reg = long_lived_root.token().register_callback(
            [&]() noexcept { surviving_cb_calls.fetch_add(1, std::memory_order_acq_rel); });
        (void)long_lived_root.cancel();
        if (unregistered_cb_calls.load(std::memory_order_acquire) != 0 ||
            surviving_cb_calls.load(std::memory_order_acquire) != 1) {
            std::cerr << "compaction/unregister check failed\n";
            return 1;
        }
    }

    // 4. Default O_NONBLOCK and FD_CLOEXEC on AsyncTcpSocket & AsyncUdpSocket
    {
        galay::async::AsyncTcpSocket tcp_sock;
        galay::async::AsyncUdpSocket udp_sock;
        const int tcp_fl = ::fcntl(tcp_sock.handle().fd, F_GETFL, 0);
        const int tcp_fd = ::fcntl(tcp_sock.handle().fd, F_GETFD, 0);
        const int udp_fl = ::fcntl(udp_sock.handle().fd, F_GETFL, 0);
        const int udp_fd = ::fcntl(udp_sock.handle().fd, F_GETFD, 0);
        if ((tcp_fl & O_NONBLOCK) == 0 || (tcp_fd & FD_CLOEXEC) == 0 ||
            (udp_fl & O_NONBLOCK) == 0 || (udp_fd & FD_CLOEXEC) == 0) {
            std::cerr << "Async sockets must default to O_NONBLOCK | FD_CLOEXEC\n";
            return 1;
        }
    }

    // 5. Multi-scheduler lock-free intrusive AsyncSemaphore stress & inline SleepAwaitable
    {
        static_assert(sizeof(AsyncSemaphore) == sizeof(void*),
                      "Intrusive lock-free AsyncSemaphore should fit in a single atomic word");
        Runtime mt_runtime = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(0).build();
        if (!mt_runtime.start()) {
            std::cerr << "mt_runtime start failed\n";
            return 1;
        }
        AsyncSemaphore mt_sem(3);
        std::atomic<int> mt_in_flight{0};
        std::atomic<int> mt_peak{0};
        std::atomic<int> mt_completed{0};
        for (int i = 0; i < 48; ++i) {
            if (!mt_runtime.spawn_io(semaphore_worker(&mt_sem, &mt_in_flight, &mt_peak, &mt_completed))) {
                std::cerr << "spawn mt semaphore_worker failed\n";
                mt_runtime.stop();
                return 1;
            }
        }
        for (int i = 0; i < 600 && mt_completed.load(std::memory_order_acquire) < 48; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        mt_runtime.stop();
        if (mt_completed.load(std::memory_order_acquire) != 48 ||
            mt_peak.load(std::memory_order_acquire) > 3 ||
            mt_sem.available_permits() != 3) {
            std::cerr << "Multi-scheduler AsyncSemaphore stress failed: completed="
                      << mt_completed.load() << " peak=" << mt_peak.load()
                      << " avail=" << mt_sem.available_permits() << "\n";
            return 1;
        }
    }

    std::cout << "T200-CancellationAndSemaphore PASS\n";
    return 0;
}
