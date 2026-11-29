/**
 * @file t224_parallel_idle_wakeup.cc
 * @brief 验证 ParallelScheduler 在空闲过渡各阶段接收四类跨线程提交时不丢唤醒。
 *
 * 覆盖 schedule、schedule_deferred、schedule_work、request_task_resume_state_detailed
 * 四个跨线程提交入口；每个入口提交 500 次，提交时刻在 0–200us 间随机分布以扫过
 * 空闲过渡（循环顶部复查、睡眠前复查、等待自旋、已阻塞），每次提交后不产生任何无关事件，
 * 以 1s 看门狗判定是否被处理。通过与否不依赖机器负载。
 */

#include <galay/cpp/galay-kernel/core/task.h>
#include <galay/cpp/galay-kernel/parallel/parallel_scheduler.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <random>
#include <thread>

using namespace galay::kernel;
using namespace std::chrono_literals;

namespace {

constexpr uint64_t kSeed = 20261129ULL;
constexpr int kIterationsPerKind = 500;
constexpr auto kWatchdog = 1s;

void busy_or_sleep_delay(std::mt19937_64& rng)
{
    const uint64_t mode = rng() % 4;
    if (mode == 0) {
        return;  // 紧接上一次完成，竞争 φ1/φ2
    }
    if (mode == 1) {
        const uint64_t spins = rng() % 200;
        for (uint64_t i = 0; i < spins; ++i) {
            std::atomic_signal_fence(std::memory_order_seq_cst);
        }
        return;  // 短自旋，竞争 φ2/φ3
    }
    if (mode == 2) {
        std::this_thread::sleep_for(std::chrono::microseconds(1 + (rng() % 30)));
        return;  // 竞争 φ3/φ4
    }
    std::this_thread::sleep_for(std::chrono::microseconds(50 + (rng() % 150)));
}

bool wait_watchdog(auto&& predicate)
{
    const auto deadline = std::chrono::steady_clock::now() + kWatchdog;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::yield();
    }
    return predicate();
}

Task<void> notify_done_task(std::atomic<int>* done, std::atomic<bool>* wrong_thread,
                            std::thread::id submitter_id)
{
    if (std::this_thread::get_id() == submitter_id) {
        wrong_thread->store(true, std::memory_order_release);
    }
    done->fetch_add(1, std::memory_order_release);
    co_return;
}

bool test_schedule(bool deferred, std::mt19937_64& rng)
{
    ParallelScheduler scheduler;
    if (!scheduler.start()) {
        std::cerr << "[T224] scheduler start failed\n";
        return false;
    }
    std::atomic<int> done{0};
    std::atomic<bool> wrong_thread{false};
    const auto submitter_id = std::this_thread::get_id();

    for (int i = 0; i < kIterationsPerKind; ++i) {
        busy_or_sleep_delay(rng);
        Task<void> task = notify_done_task(&done, &wrong_thread, submitter_id);
        const bool accepted = deferred
            ? schedule_task_deferred(scheduler, std::move(task))
            : schedule_task(scheduler, std::move(task));
        if (!accepted) {
            std::cerr << "[T224] schedule(" << (deferred ? "deferred" : "normal")
                      << ") rejected at iteration " << i << '\n';
            scheduler.stop();
            return false;
        }
        if (!wait_watchdog([&] { return done.load(std::memory_order_acquire) >= i + 1; })) {
            std::cerr << "[T224] watchdog timeout for schedule("
                      << (deferred ? "deferred" : "normal") << ") at iteration " << i << '\n';
            scheduler.stop();
            return false;
        }
    }
    scheduler.stop();
    if (wrong_thread.load(std::memory_order_acquire)) {
        std::cerr << "[T224] task ran on submitter thread\n";
        return false;
    }
    return true;
}

struct WorkContext {
    std::atomic<int>* done;
    std::atomic<bool>* wrong_thread;
    std::thread::id submitter_id;
};

void run_work_item(void* raw_ctx, std::size_t) noexcept
{
    auto* ctx = static_cast<WorkContext*>(raw_ctx);
    if (std::this_thread::get_id() == ctx->submitter_id) {
        ctx->wrong_thread->store(true, std::memory_order_release);
    }
    ctx->done->fetch_add(1, std::memory_order_release);
}

bool test_schedule_work(std::mt19937_64& rng)
{
    ParallelScheduler scheduler;
    if (!scheduler.start()) {
        std::cerr << "[T224] scheduler start failed\n";
        return false;
    }
    std::atomic<int> done{0};
    std::atomic<bool> wrong_thread{false};
    WorkContext ctx{&done, &wrong_thread, std::this_thread::get_id()};

    for (int i = 0; i < kIterationsPerKind; ++i) {
        busy_or_sleep_delay(rng);
        ParallelWorkItem item;
        item.context = &ctx;
        item.index = static_cast<std::size_t>(i);
        item.run = &run_work_item;
        if (!scheduler.schedule_work(std::move(item))) {
            std::cerr << "[T224] schedule_work rejected at iteration " << i << '\n';
            scheduler.stop();
            return false;
        }
        if (!wait_watchdog([&] { return done.load(std::memory_order_acquire) >= i + 1; })) {
            std::cerr << "[T224] watchdog timeout for schedule_work at iteration " << i << '\n';
            scheduler.stop();
            return false;
        }
    }
    scheduler.stop();
    if (wrong_thread.load(std::memory_order_acquire)) {
        std::cerr << "[T224] work item ran on submitter thread\n";
        return false;
    }
    return true;
}

struct ResumeState {
    std::atomic<int> parked{0};
    std::atomic<int> resumed{0};
    std::atomic<bool> done{false};
    std::atomic<bool> wrong_thread{false};
    std::thread::id submitter_id;
    TaskRef parked_task;
};

struct ParkAwaiter {
    ResumeState* state;
    int generation;

    bool await_ready() const noexcept { return false; }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
    {
        state->parked_task = handle.promise().task_ref_view();
        state->parked.store(generation, std::memory_order_release);
        return true;
    }

    void await_resume() noexcept
    {
        if (std::this_thread::get_id() == state->submitter_id) {
            state->wrong_thread.store(true, std::memory_order_release);
        }
        state->resumed.store(generation, std::memory_order_release);
    }
};

Task<void> parked_resume_task(ResumeState* state)
{
    for (int i = 1; i <= kIterationsPerKind; ++i) {
        co_await ParkAwaiter{state, i};
    }
    state->done.store(true, std::memory_order_release);
    co_return;
}

bool test_schedule_resume(std::mt19937_64& rng)
{
    ParallelScheduler scheduler;
    if (!scheduler.start()) {
        std::cerr << "[T224] scheduler start failed\n";
        return false;
    }
    ResumeState state;
    state.submitter_id = std::this_thread::get_id();
    if (!schedule_task(scheduler, parked_resume_task(&state))) {
        std::cerr << "[T224] failed to schedule parked_resume_task\n";
        scheduler.stop();
        return false;
    }

    for (int i = 1; i <= kIterationsPerKind; ++i) {
        if (!wait_watchdog([&] { return state.parked.load(std::memory_order_acquire) >= i; })) {
            std::cerr << "[T224] task did not park at iteration " << i << '\n';
            scheduler.stop();
            return false;
        }
        busy_or_sleep_delay(rng);
        if (detail::request_task_resume_state_detailed(state.parked_task.state()) !=
            detail::TaskResumeResult::kAccepted) {
            std::cerr << "[T224] resume request rejected at iteration " << i << '\n';
            scheduler.stop();
            return false;
        }
        if (!wait_watchdog([&] { return state.resumed.load(std::memory_order_acquire) >= i; })) {
            std::cerr << "[T224] watchdog timeout for schedule_resume at iteration " << i << '\n';
            scheduler.stop();
            return false;
        }
    }

    const bool finished = wait_watchdog([&] { return state.done.load(std::memory_order_acquire); });
    scheduler.stop();
    if (!finished || state.wrong_thread.load(std::memory_order_acquire)) {
        std::cerr << "[T224] resume task did not finish cleanly\n";
        return false;
    }
    return true;
}

}  // namespace

int main()
{
    std::mt19937_64 rng(kSeed);
    bool ok = true;
    ok = test_schedule(false, rng) && ok;
    ok = test_schedule(true, rng) && ok;
    ok = test_schedule_work(rng) && ok;
    ok = test_schedule_resume(rng) && ok;
    if (!ok) {
        std::cerr << "[T224] parallel idle wakeup FAIL (seed=" << kSeed << ")\n";
        return 1;
    }
    std::cout << "[T224] parallel idle wakeup PASS (seed=" << kSeed
              << ", iterations=" << kIterationsPerKind << "x4)\n";
    return 0;
}
