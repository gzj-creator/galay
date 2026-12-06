#include <galay/cpp/galay-kernel/async/async_semaphore.h>
#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/async/async_udp.h>
#include <galay/cpp/galay-kernel/async/cancellation_token.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

using namespace galay::kernel;

namespace
{

Task<void> wait_for_cancel(CancellationToken token, std::atomic<int>* woken)
{
    co_await token.cancelled();
    woken->fetch_add(1, std::memory_order_acq_rel);
    co_return;
}

Task<void> semaphore_fifo_waiter(AsyncSemaphore* sem,
                                 int ticket,
                                 std::atomic<int>* queued,
                                 std::vector<int>* wake_order,
                                 std::atomic<int>* completed)
{
    queued->fetch_add(1, std::memory_order_acq_rel);
    if (!co_await sem->acquire()) {
        co_return;
    }
    wake_order->push_back(ticket);
    const int done = completed->fetch_add(1, std::memory_order_acq_rel) + 1;
    if (done == 256) {
        completed->notify_one();
    }
    co_return;
}

Task<void> semaphore_fifo_producer(IOScheduler* io_sched,
                                   AsyncSemaphore* sem,
                                   std::atomic<int>* queued,
                                   std::vector<int>* wake_order,
                                   std::atomic<int>* completed,
                                   std::atomic<bool>* producer_done)
{
    for (int i = 0; i < 256; ++i) {
        if (!schedule_task_immediately(
                *io_sched,
                semaphore_fifo_waiter(sem, i, queued, wake_order, completed))) {
            break;
        }
        if ((i & 7) == 7) {
            std::this_thread::yield();
        }
    }
    producer_done->store(true, std::memory_order_release);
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

struct ManualSemaphoreCoro
{
    struct promise_type
    {
        TaskRef m_empty_ref{};

        const TaskRef& task_ref_view() const noexcept { return m_empty_ref; }

        ManualSemaphoreCoro get_return_object() noexcept
        {
            return ManualSemaphoreCoro{std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::abort(); }
    };

    std::coroutine_handle<promise_type> handle{};

    explicit ManualSemaphoreCoro(std::coroutine_handle<promise_type> h) noexcept
        : handle(h)
    {
    }

    ManualSemaphoreCoro(ManualSemaphoreCoro&& other) noexcept
        : handle(std::exchange(other.handle, {}))
    {
    }

    ManualSemaphoreCoro(const ManualSemaphoreCoro&) = delete;
    ManualSemaphoreCoro& operator=(const ManualSemaphoreCoro&) = delete;

    ~ManualSemaphoreCoro()
    {
        destroy();
    }

    void resume() noexcept
    {
        if (handle && !handle.done()) {
            handle.resume();
        }
    }

    void destroy() noexcept
    {
        if (handle) {
            auto h = std::exchange(handle, {});
            h.destroy();
        }
    }
};

ManualSemaphoreCoro park_manual_semaphore_waiter(AsyncSemaphore* sem, std::atomic<int>* resumed_count)
{
    auto guard = co_await sem->acquire_guard();
    if (guard.owns_permit()) {
        resumed_count->fetch_add(1, std::memory_order_acq_rel);
    }
    co_return;
}

Task<void> semaphore_live_survivor(AsyncSemaphore* sem,
                                   std::atomic<bool>* entered,
                                   std::atomic<bool>* acquired)
{
    entered->store(true, std::memory_order_release);
    auto guard = co_await sem->acquire_guard();
    if (guard.owns_permit()) {
        acquired->store(true, std::memory_order_release);
    }
    co_return;
}

Task<void> semaphore_close_waiter(AsyncSemaphore* sem,
                                  std::atomic<int>* entered,
                                  std::atomic<int>* woken_without_permit)
{
    entered->fetch_add(1, std::memory_order_acq_rel);
    auto guard = co_await sem->acquire_guard();
    if (!guard.owns_permit()) {
        woken_without_permit->fetch_add(1, std::memory_order_acq_rel);
    }
    co_return;
}

Task<void> semaphore_plain_acquire_close_waiter(AsyncSemaphore* sem,
                                                std::atomic<int>* entered,
                                                std::atomic<int>* failed_acquires)
{
    entered->fetch_add(1, std::memory_order_acq_rel);
    const bool acquired = co_await sem->acquire();
    if (!acquired) {
        failed_acquires->fetch_add(1, std::memory_order_acq_rel);
    }
    co_return;
}

Task<void> semaphore_race_waiter(AsyncSemaphore* sem,
                                 std::atomic<int>* entered,
                                 std::atomic<int>* granted,
                                 std::atomic<int>* closed_wakes)
{
    entered->fetch_add(1, std::memory_order_acq_rel);
    if (co_await sem->acquire()) {
        granted->fetch_add(1, std::memory_order_acq_rel);
    } else {
        closed_wakes->fetch_add(1, std::memory_order_acq_rel);
    }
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
        if (!long_lived_root.cancel()) {
            std::cerr << "long_lived_root.cancel() failed\n";
            return 1;
        }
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

    // 6. CancellationRegistration::unregister() waits for concurrent in-flight callback + try_compact race
    {
        CancellationSource src;
        std::atomic<bool> cb_entered{false};
        std::atomic<bool> allow_finish{false};
        std::atomic<bool> cb_finished{false};
        std::atomic<bool> unregister_done{false};

        auto reg = src.token().register_callback([&]() noexcept {
            cb_entered.store(true, std::memory_order_release);
            cb_entered.notify_all();
            while (!allow_finish.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            cb_finished.store(true, std::memory_order_release);
        });

        std::atomic<bool> cancel_ok{false};
        std::thread canceller([&]() {
            cancel_ok.store(src.cancel(), std::memory_order_release);
        });
        cb_entered.wait(false, std::memory_order_acquire);

        std::thread unregistrar([&]() {
            reg.unregister();
            unregister_done.store(true, std::memory_order_release);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (unregister_done.load(std::memory_order_acquire)) {
            std::cerr << "unregister() returned while callback was still executing\n";
            allow_finish.store(true, std::memory_order_release);
            unregistrar.join();
            canceller.join();
            return 1;
        }

        allow_finish.store(true, std::memory_order_release);
        unregistrar.join();
        if (!cb_finished.load(std::memory_order_acquire)) {
            std::cerr << "unregister() did not wait for callback completion\n";
            canceller.join();
            return 1;
        }
        canceller.join();
        if (!cancel_ok.load(std::memory_order_acquire)) {
            std::cerr << "src.cancel() failed during concurrent unregister test\n";
            return 1;
        }

        // Re-entrant self-unregister inside callback must not deadlock.
        CancellationSource self_src;
        CancellationRegistration self_reg;
        std::atomic<int> self_calls{0};
        self_reg = self_src.token().register_callback([&]() noexcept {
            self_reg.unregister();
            self_calls.fetch_add(1, std::memory_order_acq_rel);
        });
        if (!self_src.cancel() || self_calls.load(std::memory_order_acquire) != 1) {
            std::cerr << "re-entrant self unregister failed\n";
            return 1;
        }

        // Concurrent try_compact() vs cancel(): cancel() must not return before live callbacks run.
        for (int round = 0; round < 32; ++round) {
            CancellationSource race_src;
            std::atomic<int> live_fired{0};
            auto live = race_src.token().register_callback([&]() noexcept {
                live_fired.fetch_add(1, std::memory_order_acq_rel);
            });
            std::vector<CancellationRegistration> ephemerals;
            ephemerals.reserve(40);
            for (int i = 0; i < 40; ++i) {
                ephemerals.push_back(race_src.token().register_callback([]() noexcept {}));
            }
            std::atomic<bool> start_race{false};
            std::thread compactor([&]() {
                while (!start_race.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                ephemerals.clear();
            });
            start_race.store(true, std::memory_order_release);
            const bool cancelled = race_src.cancel();
            if (!cancelled || live_fired.load(std::memory_order_acquire) != 1) {
                compactor.join();
                std::cerr << "cancel() returned before compacted survivor callback fired\n";
                return 1;
            }
            compactor.join();
        }
    }

    // 7. AsyncSemaphore strict FIFO order under interleaved release(1) + concurrent newcomer acquire()
    {
        constexpr int kTotalWaiters = 256;
        Runtime fifo_rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        if (!fifo_rt.start()) {
            std::cerr << "fifo_rt start failed\n";
            return 1;
        }
        IOScheduler* io_sched = fifo_rt.get_io_scheduler(0);
        AsyncSemaphore fifo_sem(0);
        std::atomic<int> queued{0};
        std::atomic<int> fifo_completed{0};
        std::atomic<bool> producer_done{false};
        std::vector<int> wake_order;
        wake_order.reserve(kTotalWaiters);

        std::thread releaser([&]() {
            int released = 0;
            while (released < kTotalWaiters) {
                const bool done = producer_done.load(std::memory_order_acquire);
                const int cur_queued = queued.load(std::memory_order_acquire);
                if ((!done && cur_queued - released >= 4) || (done && released < cur_queued)) {
                    fifo_sem.release(1);
                    ++released;
                } else {
                    std::this_thread::yield();
                }
            }
        });

        if (!fifo_rt.spawn_io(semaphore_fifo_producer(
                io_sched, &fifo_sem, &queued, &wake_order, &fifo_completed, &producer_done))) {
            producer_done.store(true, std::memory_order_release);
            releaser.join();
            fifo_rt.stop();
            std::cerr << "spawn semaphore_fifo_producer failed\n";
            return 1;
        }

        releaser.join();
        for (int i = 0; i < 400 && fifo_completed.load(std::memory_order_acquire) < kTotalWaiters; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        fifo_rt.stop();

        if (static_cast<int>(wake_order.size()) != kTotalWaiters) {
            std::cerr << "FIFO semaphore wake count mismatch: " << wake_order.size() << "\n";
            return 1;
        }
        for (int i = 0; i < kTotalWaiters; ++i) {
            if (wake_order[static_cast<size_t>(i)] != i) {
                std::cerr << "AsyncSemaphore violated FIFO order at index " << i
                          << ": got ticket " << wake_order[static_cast<size_t>(i)] << "\n";
                return 1;
            }
        }
    }

    // 8. Early awaitable destruction (queued & post-grant) + close() waking parked waiters
    {
        Runtime cancel_rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        if (!cancel_rt.start()) {
            std::cerr << "cancel_rt start failed\n";
            return 1;
        }

        // 8a. Queued waiter destroyed before release(1): zero UAF, permit goes to next live waiter
        AsyncSemaphore early_sem(0);
        std::atomic<int> doomed_resumed{0};
        {
            ManualSemaphoreCoro doomed = park_manual_semaphore_waiter(&early_sem, &doomed_resumed);
            doomed.resume();  // suspends on early_sem
            std::atomic<bool> survivor_entered{false};
            std::atomic<bool> survivor_acquired{false};
            if (!cancel_rt.spawn_io(
                    semaphore_live_survivor(&early_sem, &survivor_entered, &survivor_acquired))) {
                cancel_rt.stop();
                std::cerr << "spawn semaphore_live_survivor failed\n";
                return 1;
            }
            for (int i = 0; i < 100 && !survivor_entered.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));

            doomed.destroy();  // destroys AcquireAwaitable while queued ahead of survivor
            early_sem.release(1);

            for (int i = 0; i < 100 && !survivor_acquired.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            if (!survivor_acquired.load(std::memory_order_acquire) ||
                doomed_resumed.load(std::memory_order_acquire) != 0) {
                cancel_rt.stop();
                std::cerr << "early destruction of queued semaphore waiter broke survivor wake\n";
                return 1;
            }
        }
        for (int i = 0; i < 100 && early_sem.available_permits() != 1; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (early_sem.available_permits() != 1 || !early_sem.try_acquire(1)) {
            cancel_rt.stop();
            std::cerr << "permit count mismatch after survivor release\n";
            return 1;
        }

        // 8b. Waiter destroyed AFTER release(1) granted permit, BEFORE await_resume(): no permit leak
        {
            ManualSemaphoreCoro granted_then_aborted =
                park_manual_semaphore_waiter(&early_sem, &doomed_resumed);
            granted_then_aborted.resume();  // suspends on early_sem (0 permits)
            early_sem.release(1);           // transitions node to kGranted
            if (early_sem.available_permits() != 0) {
                cancel_rt.stop();
                std::cerr << "expected permit to be held by granted waiter\n";
                return 1;
            }
            granted_then_aborted.destroy(); // ~AcquireAwaitable returns unconsumed permit
            if (early_sem.available_permits() != 1) {
                cancel_rt.stop();
                std::cerr << "unconsumed granted permit leaked on awaitable destruction\n";
                return 1;
            }
        }

        // 8c. close() wakes all parked acquire_guard() & plain acquire() waiters with false/empty guard
        AsyncSemaphore close_sem(0);
        std::atomic<int> close_entered{0};
        std::atomic<int> close_woken{0};
        std::atomic<int> plain_close_entered{0};
        std::atomic<int> plain_close_failed{0};
        for (int i = 0; i < 4; ++i) {
            if (!cancel_rt.spawn_io(semaphore_close_waiter(&close_sem, &close_entered, &close_woken))) {
                cancel_rt.stop();
                std::cerr << "spawn semaphore_close_waiter failed\n";
                return 1;
            }
            if (!cancel_rt.spawn_io(semaphore_plain_acquire_close_waiter(
                    &close_sem, &plain_close_entered, &plain_close_failed))) {
                cancel_rt.stop();
                std::cerr << "spawn semaphore_plain_acquire_close_waiter failed\n";
                return 1;
            }
        }
        for (int i = 0; i < 100 && (close_entered.load(std::memory_order_acquire) < 4 ||
                                    plain_close_entered.load(std::memory_order_acquire) < 4);
             ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        close_sem.close();
        for (int i = 0; i < 100 && (close_woken.load(std::memory_order_acquire) < 4 ||
                                    plain_close_failed.load(std::memory_order_acquire) < 4);
             ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        // Already-closed acquire() must immediately report false via await_ready() + await_resume().
        std::atomic<int> immediate_entered{0};
        std::atomic<int> immediate_failed{0};
        if (!cancel_rt.spawn_io(semaphore_plain_acquire_close_waiter(
                &close_sem, &immediate_entered, &immediate_failed))) {
            cancel_rt.stop();
            std::cerr << "spawn immediate closed acquire waiter failed\n";
            return 1;
        }
        for (int i = 0; i < 100 && immediate_failed.load(std::memory_order_acquire) < 1; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        cancel_rt.stop();

        if (!close_sem.is_closed() ||
            close_sem.try_acquire(1) ||
            close_woken.load(std::memory_order_acquire) != 4 ||
            plain_close_failed.load(std::memory_order_acquire) != 4 ||
            immediate_failed.load(std::memory_order_acquire) != 1) {
            std::cerr << "AsyncSemaphore::close() failed to wake parked waiters cleanly\n";
            return 1;
        }

        // 8d. Middle aborted waiters are pruned during release() and concurrent abort/release stays safe
        {
            AsyncSemaphore prune_sem(0);
            std::atomic<int> manual_resumed{0};
            ManualSemaphoreCoro w1 = park_manual_semaphore_waiter(&prune_sem, &manual_resumed);
            ManualSemaphoreCoro w2 = park_manual_semaphore_waiter(&prune_sem, &manual_resumed);
            ManualSemaphoreCoro w3 = park_manual_semaphore_waiter(&prune_sem, &manual_resumed);
            w1.resume();
            w2.resume();
            w3.resume();
            w2.destroy();          // middle node aborted
            prune_sem.release(1);  // grants w1, prunes w2 while relinking w3
            w1.resume();
            w3.resume();           // w1 guard returned 1 permit -> w3 granted
            if (manual_resumed.load(std::memory_order_acquire) != 2 ||
                prune_sem.available_permits() != 1) {
                std::cerr << "middle aborted waiter pruning failed: resumed="
                          << manual_resumed.load() << " avail=" << prune_sem.available_permits() << "\n";
                return 1;
            }
        }

        // 8e. Multi-threaded cancel (early destroy) racing release() + close() racing release()
        {
            Runtime race_rt = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(0).build();
            if (!race_rt.start()) {
                std::cerr << "race_rt start failed\n";
                return 1;
            }

            // Multi-threaded cancel racing release(): zero permit leaks and zero UAF
            for (int round = 0; round < 32; ++round) {
                constexpr int kManualWaiters = 16;
                constexpr int kLiveWaiters = 8;
                AsyncSemaphore cancel_race_sem(0);
                std::atomic<int> manual_resumed{0};
                std::vector<ManualSemaphoreCoro> manuals;
                manuals.reserve(kManualWaiters);
                for (int i = 0; i < kManualWaiters; ++i) {
                    manuals.push_back(park_manual_semaphore_waiter(&cancel_race_sem, &manual_resumed));
                    manuals.back().resume();
                }

                std::atomic<int> live_entered{0};
                std::atomic<int> live_granted{0};
                std::atomic<int> live_closed{0};
                for (int i = 0; i < kLiveWaiters; ++i) {
                    if (!race_rt.spawn_io(semaphore_race_waiter(
                            &cancel_race_sem, &live_entered, &live_granted, &live_closed))) {
                        race_rt.stop();
                        std::cerr << "spawn semaphore_race_waiter failed\n";
                        return 1;
                    }
                }
                while (live_entered.load(std::memory_order_acquire) < kLiveWaiters) {
                    std::this_thread::yield();
                }

                std::atomic<bool> start_cancel_race{false};
                std::thread aborter([&]() {
                    while (!start_cancel_race.load(std::memory_order_acquire)) {
                        std::this_thread::yield();
                    }
                    manuals.clear();
                });
                std::thread releaser([&]() {
                    while (!start_cancel_race.load(std::memory_order_acquire)) {
                        std::this_thread::yield();
                    }
                    for (int i = 0; i < kLiveWaiters; ++i) {
                        cancel_race_sem.release(1);
                    }
                });
                start_cancel_race.store(true, std::memory_order_release);
                aborter.join();
                releaser.join();

                for (int i = 0; i < 200 && live_granted.load(std::memory_order_acquire) < kLiveWaiters; ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                if (live_granted.load(std::memory_order_acquire) != kLiveWaiters ||
                    live_closed.load(std::memory_order_acquire) != 0 ||
                    manual_resumed.load(std::memory_order_acquire) != 0 ||
                    cancel_race_sem.available_permits() != 0) {
                    race_rt.stop();
                    std::cerr << "multi-threaded cancel racing release() failed at round " << round
                              << " granted=" << live_granted.load()
                              << " avail=" << cancel_race_sem.available_permits() << "\n";
                    return 1;
                }
            }

            // close() racing release(): every waiter wakes cleanly with either true (<= released) or false
            for (int round = 0; round < 32; ++round) {
                constexpr int kWaiters = 16;
                constexpr int kReleased = 6;
                AsyncSemaphore close_race_sem(0);
                std::atomic<int> entered{0};
                std::atomic<int> granted{0};
                std::atomic<int> closed_wakes{0};
                for (int i = 0; i < kWaiters; ++i) {
                    if (!race_rt.spawn_io(semaphore_race_waiter(
                            &close_race_sem, &entered, &granted, &closed_wakes))) {
                        race_rt.stop();
                        std::cerr << "spawn close_race waiter failed\n";
                        return 1;
                    }
                }
                while (entered.load(std::memory_order_acquire) < kWaiters) {
                    std::this_thread::yield();
                }

                std::atomic<bool> go{false};
                std::thread releaser([&]() {
                    while (!go.load(std::memory_order_acquire)) {
                        std::this_thread::yield();
                    }
                    for (int i = 0; i < kReleased; ++i) {
                        close_race_sem.release(1);
                    }
                });
                std::thread closer([&]() {
                    while (!go.load(std::memory_order_acquire)) {
                        std::this_thread::yield();
                    }
                    close_race_sem.close();
                });
                go.store(true, std::memory_order_release);
                releaser.join();
                closer.join();

                for (int i = 0;
                     i < 200 && (granted.load(std::memory_order_acquire) +
                                 closed_wakes.load(std::memory_order_acquire)) < kWaiters;
                     ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                const int total_woken =
                    granted.load(std::memory_order_acquire) + closed_wakes.load(std::memory_order_acquire);
                if (total_woken != kWaiters ||
                    granted.load(std::memory_order_acquire) > kReleased ||
                    !close_race_sem.is_closed()) {
                    race_rt.stop();
                    std::cerr << "close() racing release() failed at round " << round
                              << " granted=" << granted.load()
                              << " closed=" << closed_wakes.load() << "\n";
                    return 1;
                }
            }

            race_rt.stop();
        }
    }

    std::cout << "T200-CancellationAndSemaphore PASS\n";
    return 0;
}
