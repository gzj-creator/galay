/**
 * @file t215_join_handle_completion_race.cc
 * @brief 回归：子任务在父协程 `co_await JoinHandle` 挂接 continuation 的同一时刻跨线程完成时不得丢唤醒。
 *
 * @details 覆盖 Task 完成路径（spawn_io / spawn_cpu）与阻塞完成路径（spawn_blocking）。
 *          修复前 complete_task_state / finish_publish 在“检查 kAttachingAwaiter”与“exchange(kDone)”
 *          之间存在窗口：awaiter 在窗口内抢到 Pending→Attaching 后挂起，但 continuation 已被提前取空，
 *          父协程永久挂起。
 */

#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/task.h>
#include <galay/cpp/galay-kernel/async/async_waiter.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>

using namespace galay::kernel;
using namespace std::chrono_literals;

namespace
{

constexpr int kWorkers = 8;
constexpr int kIterations = 20000;

Task<int> leaf(int value)
{
    co_return value;
}

Task<int> wait_for_completion_gate(AsyncWaiter<void>& gate)
{
    auto opened = co_await gate.wait();
    co_return opened ? 42 : -1;
}

Task<bool> consume_shared_result(JoinHandle<int> shared)
{
    auto result = co_await shared;
    co_return result && *result == 42;
}

Task<void> mark_scheduler_progress(std::atomic<bool>& reached)
{
    reached.store(true, std::memory_order_release);
    co_return;
}

void require_progress(auto condition, const char* message)
{
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!condition()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            std::cerr << "[T215] " << message << '\n';
            std::_Exit(1);
        }
        std::this_thread::sleep_for(1ms);
    }
}

void test_mixed_waiters(Runtime& runtime, bool blocking_first)
{
    AsyncWaiter<void> gate;
    auto child = wait_for_completion_gate(gate);
    TaskRef ref = detail::TaskAccess::task_ref(child);
    auto* state = ref.state();
    auto scheduled = runtime.spawn_io(std::move(child));
    if (!scheduled) {
        std::_Exit(1);
    }
    std::atomic<bool> blocking_started{false};
    std::atomic<bool> blocking_done{false};
    auto run_blocking_waiter = [&] {
        blocking_started.store(true, std::memory_order_release);
        blocking_done.store(JoinHandle<int>(ref).wait().has_value(), std::memory_order_release);
    };
    std::thread blocking;
    if (blocking_first) {
        blocking = std::thread(run_blocking_waiter);
        require_progress([&] {
            return state->m_completion_status.load(std::memory_order_acquire) ==
                detail::TaskCompletionStatus::kWaiting;
        }, "blocking wait did not register");
    }

    auto awaited = runtime.spawn_io(consume_shared_result(JoinHandle<int>(ref)));
    if (!awaited) {
        std::_Exit(1);
    }
    if (!blocking_first) {
        require_progress([&] {
            return state->m_completion_status.load(std::memory_order_acquire) ==
                detail::TaskCompletionStatus::kAwaiterAttached;
        }, "coroutine wait did not register");
        blocking = std::thread(run_blocking_waiter);
        require_progress([&] { return blocking_started.load(std::memory_order_acquire); },
                         "blocking wait did not start");
        std::this_thread::sleep_for(20ms);
    }

    std::atomic<bool> progressed{false};
    auto marker = runtime.spawn_io(mark_scheduler_progress(progressed));
    if (!marker) {
        std::_Exit(1);
    }
    require_progress([&] { return progressed.load(std::memory_order_acquire); },
                     "coroutine wait blocked the I/O scheduler");
    if (!gate.notify()) {
        std::_Exit(1);
    }
    require_progress([&] { return blocking_done.load(std::memory_order_acquire); },
                     "completion did not release the blocking waiter");
    blocking.join();
    require_progress([&] { return awaited->done(); }, "completion did not release the coroutine waiter");
    const auto result = awaited->join();
    if (!result || !*result) {
        std::_Exit(1);
    }
}

Task<void> worker(int worker_id, std::atomic<int>* finished, std::atomic<int>* errors)
{
    auto rt = RuntimeHandle::current();
    if (!rt.has_value()) {
        errors->fetch_add(1);
        finished->fetch_add(1);
        co_return;
    }
    for (int i = 0; i < kIterations; ++i) {
        const int expected = worker_id * kIterations + i;
        switch (i % 3) {
        case 0: {
            auto h = rt->spawn_cpu(leaf(expected));
            if (!h.has_value()) { errors->fetch_add(1); break; }
            auto r = co_await std::move(*h);
            if (!r.has_value() || *r != expected) { errors->fetch_add(1); }
            break;
        }
        case 1: {
            auto h = rt->spawn_io(leaf(expected));
            if (!h.has_value()) { errors->fetch_add(1); break; }
            auto r = co_await std::move(*h);
            if (!r.has_value() || *r != expected) { errors->fetch_add(1); }
            break;
        }
        default: {
            auto h = rt->spawn_blocking([expected] { return expected; });
            if (!h.has_value()) { errors->fetch_add(1); break; }
            auto r = co_await std::move(*h);
            if (!r.has_value() || *r != expected) { errors->fetch_add(1); }
            break;
        }
        }
    }
    finished->fetch_add(1);
    co_return;
}

} // namespace

int main()
{
    {
        auto runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        if (!runtime.start()) {
            return 1;
        }
        test_mixed_waiters(runtime, true);
        test_mixed_waiters(runtime, false);
        runtime.stop();
    }

    auto runtime = RuntimeBuilder()
        .io_scheduler_count(4)
        .parallel_scheduler_count(2)
        .build();

    std::atomic<int> finished{0};
    std::atomic<int> errors{0};
    std::vector<JoinHandle<void>> handles;
    handles.reserve(kWorkers);
    for (int w = 0; w < kWorkers; ++w) {
        auto h = runtime.spawn_io(worker(w, &finished, &errors));
        if (!h.has_value()) {
            std::cerr << "[T215] spawn worker failed\n";
            return 1;
        }
        handles.push_back(std::move(*h));
    }

    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (finished.load() < kWorkers) {
        if (std::chrono::steady_clock::now() > deadline) {
            std::cerr << "[T215] lost wakeup: only " << finished.load() << "/" << kWorkers
                      << " workers finished\n";
            std::_Exit(1);
        }
        std::this_thread::sleep_for(5ms);
    }
    for (auto& h : handles) {
        if (!h.join().has_value()) {
            std::cerr << "[T215] worker join failed\n";
            return 1;
        }
    }
    if (errors.load() != 0) {
        std::cerr << "[T215] errors=" << errors.load() << "\n";
        return 1;
    }
    std::cout << "t215_join_handle_completion_race PASSED\n";
    return 0;
}
