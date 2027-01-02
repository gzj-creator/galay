/**
 * @file t253_round2_scheduler_timer_tls.cc
 * @brief 验证第 2 轮 ParallelScheduler 并发启停、CBTimer 空/抛异常回调防护与 TLS 空闲链析构后分配守卫（KRN2-06, KRN2-09, KRN2-10）。
 */

#include <galay/cpp/galay-kernel/common/timer.hpp>
#include <galay/cpp/galay-kernel/core/io_scheduler.hpp>
#include <galay/cpp/galay-kernel/core/task.h>
#include <galay/cpp/galay-kernel/core/timer_scheduler.h>
#include <galay/cpp/galay-kernel/parallel/parallel_scheduler.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <iostream>
#include <memory>
#include <new>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace galay::kernel;
using namespace std::chrono_literals;

namespace
{

Task<void> warmup_task_coro()
{
    co_return;
}

Task<void> set_flag_coro(std::atomic<bool>* flag)
{
    flag->store(true, std::memory_order_release);
    co_return;
}

Task<void> increment_counter_coro(std::atomic<int>* counter)
{
    counter->fetch_add(1, std::memory_order_acq_rel);
    co_return;
}

void work_item_run(void* context, std::size_t) noexcept
{
    auto* ran = static_cast<std::atomic<bool>*>(context);
    ran->store(true, std::memory_order_release);
}

bool test_krn2_06_parallel_scheduler_concurrent_start_stop()
{
    ParallelScheduler scheduler;

    for (int round = 0; round < 64; ++round) {
        std::atomic<int> ready{0};
        std::thread starter([&]() {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (ready.load(std::memory_order_acquire) < 2) {}
            (void)scheduler.start();
        });
        std::thread stopper([&]() {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (ready.load(std::memory_order_acquire) < 2) {}
            scheduler.stop();
        });
        starter.join();
        stopper.join();
        scheduler.stop();
    }

    if (!scheduler.start()) {
        std::cerr << "[T253][KRN2-06] scheduler.start() failed after concurrent start/stop stress\n";
        return false;
    }

    std::atomic<bool> work_ran{false};
    if (!scheduler.schedule_work(ParallelWorkItem(&work_ran, 0, &work_item_run, nullptr))) {
        scheduler.stop();
        std::cerr << "[T253][KRN2-06] schedule_work() failed after restart\n";
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!work_ran.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    scheduler.stop();

    if (!work_ran.load(std::memory_order_acquire)) {
        std::cerr << "[T253][KRN2-06] work item did not execute after restart\n";
        return false;
    }
    return true;
}

bool test_krn2_09_cb_timer_empty_and_throwing_callback()
{
    auto* ts = TimerScheduler::get_instance();
    if (!ts->start()) {
        std::cerr << "[T253][KRN2-09] TimerScheduler::start() failed\n";
        return false;
    }

    auto empty_timer = std::make_shared<CBTimer>(5ms, std::function<void()>{});
    auto throwing_timer = std::make_shared<CBTimer>(10ms, []() {
        throw std::runtime_error("intentional CBTimer callback exception");
    });
    std::atomic<bool> sentinel_fired{false};
    auto sentinel_timer = std::make_shared<CBTimer>(20ms, [&sentinel_fired]() {
        sentinel_fired.store(true, std::memory_order_release);
    });

    if (!ts->add_timer(empty_timer) ||
        !ts->add_timer(throwing_timer) ||
        !ts->add_timer(sentinel_timer)) {
        ts->stop();
        std::cerr << "[T253][KRN2-09] failed to register CBTimer instances\n";
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while ((!sentinel_fired.load(std::memory_order_acquire) ||
            !empty_timer->done() ||
            !throwing_timer->done()) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(2ms);
    }
    ts->stop();

    if (!empty_timer->done()) {
        std::cerr << "[T253][KRN2-09] empty CBTimer was not marked done()\n";
        return false;
    }
    if (!throwing_timer->done()) {
        std::cerr << "[T253][KRN2-09] throwing CBTimer was not marked done()\n";
        return false;
    }
    if (!sentinel_fired.load(std::memory_order_acquire)) {
        std::cerr << "[T253][KRN2-09] subsequent sentinel CBTimer did not fire\n";
        return false;
    }
    return true;
}

struct PostTlsTeardownAllocator
{
    std::atomic<bool>* ok_out = nullptr;

    ~PostTlsTeardownAllocator() noexcept
    {
        if (ok_out == nullptr) {
            return;
        }
        bool all_ok = true;

        void* frame = detail::allocate_frame_storage(64, alignof(std::max_align_t));
        if (frame == nullptr) {
            all_ok = false;
        } else {
            detail::release_frame_storage(frame, 64, alignof(std::max_align_t));
        }

        void* ts1 = TaskState::operator new(sizeof(TaskState), std::nothrow);
        if (ts1 == nullptr) {
            all_ok = false;
        } else {
            TaskState::operator delete(ts1);
        }

        void* ts2 = TaskState::operator new(
            sizeof(TaskState), std::align_val_t(alignof(TaskState)), std::nothrow);
        if (ts2 == nullptr) {
            all_ok = false;
        } else {
            TaskState::operator delete(ts2, std::align_val_t(alignof(TaskState)));
        }

        ok_out->store(all_ok, std::memory_order_release);
    }
};

bool test_krn2_10_tls_freelist_teardown_alloc_guards()
{
    std::atomic<bool> teardown_ok{false};
    std::thread worker([&teardown_ok]() {
        // 先构造 PostTlsTeardownAllocator，再通过 Task<void> 触发 TLS freelist cleanup 构造；
        // 线程退出按逆序析构，确保 PostTlsTeardownAllocator 在 freelist 已销毁后执行分配。
        thread_local PostTlsTeardownAllocator guard;
        guard.ok_out = &teardown_ok;
        {
            Task<void> warmup = warmup_task_coro();
            (void)warmup;
        }
    });
    worker.join();

    if (!teardown_ok.load(std::memory_order_acquire)) {
        std::cerr << "[T253][KRN2-10] post-TLS-teardown allocation failed\n";
        return false;
    }
    return true;
}

bool test_krn4_01_io_scheduler_concurrent_start_stop()
{
    // 1) Concurrent start() + stop() across two barrier-synchronized threads (32 rounds)
    IOScheduler scheduler;
    for (int round = 0; round < 32; ++round) {
        std::atomic<int> ready{0};
        std::thread starter([&]() {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (ready.load(std::memory_order_acquire) < 2) {}
            (void)scheduler.start();
        });
        std::thread stopper([&]() {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (ready.load(std::memory_order_acquire) < 2) {}
            scheduler.stop();
        });
        starter.join();
        stopper.join();
        scheduler.stop();
    }

    // 2) Concurrent start() + start() across 4 barrier-synchronized threads (16 rounds)
    for (int round = 0; round < 16; ++round) {
        IOScheduler fresh_scheduler;
        constexpr int kThreads = 4;
        std::atomic<int> ready{0};
        std::atomic<int> start_ok{0};
        std::atomic<int> scheduled_ok{0};
        std::atomic<int> ran_count{0};
        std::vector<std::thread> starters;
        starters.reserve(kThreads);
        for (int i = 0; i < kThreads; ++i) {
            starters.emplace_back([&]() {
                ready.fetch_add(1, std::memory_order_acq_rel);
                while (ready.load(std::memory_order_acquire) < kThreads) {}
                auto started = fresh_scheduler.start();
                if (started.has_value()) {
                    start_ok.fetch_add(1, std::memory_order_acq_rel);
                    if (schedule_task(fresh_scheduler, increment_counter_coro(&ran_count))) {
                        scheduled_ok.fetch_add(1, std::memory_order_acq_rel);
                    }
                }
            });
        }
        for (auto& t : starters) {
            t.join();
        }

        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (ran_count.load(std::memory_order_acquire) < kThreads &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        fresh_scheduler.stop();

        if (start_ok.load(std::memory_order_acquire) != kThreads ||
            scheduled_ok.load(std::memory_order_acquire) != kThreads ||
            ran_count.load(std::memory_order_acquire) != kThreads) {
            std::cerr << "[T253][KRN4-01] concurrent start() round=" << round
                      << " start_ok=" << start_ok.load()
                      << " scheduled_ok=" << scheduled_ok.load()
                      << " ran_count=" << ran_count.load() << "\n";
            return false;
        }
    }

    // 3) Post-stress start() + named coroutine execution + stop()
    if (!scheduler.start()) {
        std::cerr << "[T253][KRN4-01] scheduler.start() failed after concurrent start/stop stress\n";
        return false;
    }
    std::atomic<bool> task_ran{false};
    if (!schedule_task(scheduler, set_flag_coro(&task_ran))) {
        scheduler.stop();
        std::cerr << "[T253][KRN4-01] schedule_task() failed after restart\n";
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!task_ran.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    scheduler.stop();

    if (!task_ran.load(std::memory_order_acquire)) {
        std::cerr << "[T253][KRN4-01] named coroutine did not execute after restart\n";
        return false;
    }
    return true;
}

} // namespace

int main()
{
    if (!test_krn2_06_parallel_scheduler_concurrent_start_stop()) {
        return 1;
    }
    if (!test_krn2_09_cb_timer_empty_and_throwing_callback()) {
        return 1;
    }
    if (!test_krn2_10_tls_freelist_teardown_alloc_guards()) {
        return 1;
    }
    if (!test_krn4_01_io_scheduler_concurrent_start_stop()) {
        return 1;
    }

    std::cout << "t253_round2_scheduler_timer_tls PASSED\n";
    return 0;
}
