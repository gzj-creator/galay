// Verifies O(1) owner-thread timer unlink on cancel, zero-alloc TimeoutTimer reuse,
// owner-local FIFO deferred scheduling without cross-thread injection, and IO-local sleep().

#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/common/timer_manager.hpp>
#include <galay/cpp/galay-kernel/core/io_ready_queue.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/timeout.hpp>
#include <galay/cpp/galay-kernel/core/timer_scheduler.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <new>
#include <thread>

namespace {

bool g_count_allocs = false;
std::size_t g_alloc_count = 0;

void* alloc_tracked(std::size_t size, std::size_t align)
{
    if (g_count_allocs) {
        ++g_alloc_count;
    }
    const std::size_t actual_size = size == 0 ? 1 : size;
    if (align > alignof(std::max_align_t)) {
        void* ptr = nullptr;
        if (posix_memalign(&ptr, align, actual_size) != 0) {
            std::abort();
        }
        return ptr;
    }
    void* ptr = std::malloc(actual_size);
    if (ptr == nullptr) {
        std::abort();
    }
    return ptr;
}

bool verify_immediate_cancel_unlink_and_zero_alloc_reuse()
{
    galay::kernel::TimingWheelTimerManager wheel(1'000'000ULL);

    // Warm one slot in the thread-local TimeoutTimerPool.
    {
        auto warm = galay::kernel::TimeoutTimer::create(std::chrono::seconds(60));
        assert(wheel.push(warm));
        assert(wheel.size() == 1);
        warm->cancel();
        assert(wheel.empty());
    }

    g_alloc_count = 0;
    g_count_allocs = true;
    for (int i = 0; i < 50'000; ++i) {
        auto timer = galay::kernel::TimeoutTimer::create(std::chrono::seconds(60));
        if (!wheel.push(timer)) {
            g_count_allocs = false;
            std::cerr << "[T208] wheel.push failed at iter " << i << "\n";
            return false;
        }
        if (wheel.size() != 1) {
            g_count_allocs = false;
            std::cerr << "[T208] wheel retained cancelled timer, size=" << wheel.size() << "\n";
            return false;
        }
        timer->cancel();
        if (!wheel.empty()) {
            g_count_allocs = false;
            std::cerr << "[T208] cancel() did not immediately unlink timer\n";
            return false;
        }
    }
    g_count_allocs = false;

    if (g_alloc_count != 0) {
        std::cerr << "[T208] expected 0 heap allocations in push+cancel loop, got "
                  << g_alloc_count << "\n";
        return false;
    }
    return true;
}

bool verify_cross_thread_cancel_is_safe()
{
    galay::kernel::TimingWheelTimerManager wheel(1'000'000ULL);
    auto timer = galay::kernel::TimeoutTimer::create(std::chrono::seconds(60));
    if (!wheel.push(timer) || wheel.size() != 1) {
        return false;
    }
    std::thread canceller([timer]() {
        timer->cancel();
    });
    canceller.join();
    // Cross-thread cancel must not touch the owner wheel directly,
    // and owner-thread unlink_from_wheel_if_owner() must reclaim it in O(1).
    if (!timer->cancelled() || wheel.size() != 1) {
        std::cerr << "[T208] unexpected wheel state after cross-thread cancel\n";
        return false;
    }
    timer->unlink_from_wheel_if_owner();
    if (!wheel.empty()) {
        std::cerr << "[T208] owner-thread unlink did not reclaim cross-thread cancelled timer\n";
        return false;
    }
    return true;
}

galay::kernel::Task<void> dummy_task()
{
    co_return;
}

bool verify_local_deferred_stays_local_fifo()
{
    galay::kernel::IOReadyQueue queue;
    auto t1 = galay::kernel::detail::TaskAccess::detach_task(dummy_task());
    auto t2 = galay::kernel::detail::TaskAccess::detach_task(dummy_task());
    auto t3 = galay::kernel::detail::TaskAccess::detach_task(dummy_task());
    auto* s1 = t1.state();
    auto* s2 = t2.state();
    auto* s3 = t3.state();

    queue.schedule_local_deferred(std::move(t1));
    queue.schedule_local_deferred(std::move(t2));
    queue.schedule_local_deferred(std::move(t3));

    if (queue.has_pending_injected()) {
        std::cerr << "[T208] schedule_local_deferred touched cross-thread inject queue\n";
        return false;
    }
    if (queue.local_ring.size() != 3) {
        std::cerr << "[T208] expected 3 entries in local_ring, got "
                  << queue.local_ring.size() << "\n";
        return false;
    }

    galay::kernel::TaskRef popped;
    if (!queue.pop_next(popped) || popped.state() != s1) { return false; }
    if (!queue.pop_next(popped) || popped.state() != s2) { return false; }
    if (!queue.pop_next(popped) || popped.state() != s3) { return false; }
    return !queue.has_local_work();
}

galay::kernel::Task<void> io_local_sleep_probe(std::atomic<bool>* ok, std::thread::id* before_tid, std::thread::id* after_tid)
{
    *before_tid = std::this_thread::get_id();
    const auto start = std::chrono::steady_clock::now();
    co_await galay::kernel::sleep(std::chrono::milliseconds(10));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    *after_tid = std::this_thread::get_id();
    // Should wake on the exact same IO thread in ~10ms (1ms wheel granularity, not 50ms).
    ok->store(elapsed.count() >= 8 && elapsed.count() < 45, std::memory_order_release);
    co_return;
}

bool verify_io_local_sleep_granularity()
{
    auto runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    auto started = runtime.start();
    if (!started) {
        return false;
    }
    std::atomic<bool> ok{false};
    std::thread::id before_tid;
    std::thread::id after_tid;
    auto res = runtime.block_on_io(io_local_sleep_probe(&ok, &before_tid, &after_tid));
    const std::size_t global_timers = galay::kernel::TimerScheduler::get_instance()->size();
    runtime.stop();
    if (!res || !ok.load(std::memory_order_acquire) || before_tid != after_tid || global_timers != 0) {
        std::cerr << "[T208] io-local sleep failed: ok=" << ok.load()
                  << " same_tid=" << (before_tid == after_tid)
                  << " global_timers=" << global_timers << "\n";
        return false;
    }
    return true;
}

galay::kernel::Task<void> uncompleted_inline_sleep_task(std::shared_ptr<int> probe,
                                                        std::atomic<bool>* entered)
{
    entered->store(true, std::memory_order_release);
    entered->notify_one();
    co_await galay::kernel::sleep(std::chrono::hours(1));
    if (!probe || *probe != 77) {
        co_return;
    }
    co_return;
}

bool verify_wheel_clear_releases_inline_sleep_waker()
{
    auto probe = std::make_shared<int>(77);
    {
        galay::kernel::IOScheduler scheduler;
        if (!scheduler.start()) {
            std::cerr << "[T208] failed to start IOScheduler for wheel clear test\n";
            return false;
        }
        std::atomic<bool> entered{false};
        if (!galay::kernel::schedule_task(scheduler, uncompleted_inline_sleep_task(probe, &entered))) {
            scheduler.stop();
            std::cerr << "[T208] failed to schedule uncompleted_inline_sleep_task\n";
            return false;
        }
        entered.wait(false, std::memory_order_acquire);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (probe.use_count() != 2) {
            scheduler.stop();
            std::cerr << "[T208] expected sleeping frame to hold probe ref (use_count=2), got "
                      << probe.use_count() << "\n";
            return false;
        }
        scheduler.stop();
    }
    if (probe.use_count() != 1) {
        std::cerr << "[T208] TimingWheelTimerManager::clear() leaked InlineSleepTimer Waker TaskRef, use_count="
                  << probe.use_count() << "\n";
        return false;
    }
    return true;
}

}  // namespace

void* operator new(std::size_t size)
{
    return alloc_tracked(size, alignof(std::max_align_t));
}

void* operator new(std::size_t size, std::align_val_t align)
{
    return alloc_tracked(size, static_cast<std::size_t>(align));
}

void operator delete(void* ptr) noexcept
{
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept
{
    std::free(ptr);
}

void operator delete(void* ptr, std::align_val_t) noexcept
{
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept
{
    std::free(ptr);
}
// nothrow 版本也必须替换：协程帧分配器使用 nothrow 对齐 new，未替换时 sanitizer
// 运行时会接管它，而释放走上面的 free()，形成分配/释放不匹配。替换版失败即 abort，
// 不会抛出，可直接转发。
void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    return ::operator new(size);
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    return ::operator new(size, alignment);
}
void operator delete(void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }

int main()
{
    if (!verify_immediate_cancel_unlink_and_zero_alloc_reuse()) {
        return 1;
    }
    if (!verify_cross_thread_cancel_is_safe()) {
        return 1;
    }
    if (!verify_local_deferred_stays_local_fifo()) {
        return 1;
    }
    if (!verify_io_local_sleep_granularity()) {
        return 1;
    }
    if (!verify_wheel_clear_releases_inline_sleep_waker()) {
        return 1;
    }
    std::cout << "T208-TimerCancelMemory PASS\n";
    return 0;
}
