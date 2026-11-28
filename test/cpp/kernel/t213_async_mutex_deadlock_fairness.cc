/**
 * @file t213_async_mutex_deadlock_fairness.cc
 * @brief 验证零分配侵入式 AsyncMutex：严格 FIFO 公平性、高并发防丢唤醒死锁、热路径零分配及超时不泄锁。
 */

#include <galay/cpp/galay-kernel/async/async_mutex.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/when_all.hpp>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <new>
#include <vector>

using namespace galay::kernel;
using namespace std::chrono_literals;

namespace
{

thread_local bool g_count_allocs = false;
std::atomic<size_t> g_alloc_count{0};

Task<bool> verify_fifo_and_zero_alloc(Runtime* runtime)
{
    AsyncMutex mutex;
    std::vector<int> acquire_order;
    acquire_order.reserve(8);

    // Hold lock initially on single IO scheduler so 4 waiters queue in known order 0, 1, 2, 3.
    auto initial = co_await mutex.lock();
    if (!initial) {
        co_return false;
    }

    auto make_waiter = [&](int id) -> Task<void> {
        auto locked = co_await mutex.lock();
        if (locked) {
            acquire_order.push_back(id);
            mutex.unlock();
        }
    };

    std::vector<JoinHandle<void>> handles;
    for (int i = 0; i < 4; ++i) {
        auto h = runtime->spawn_io(make_waiter(i));
        if (!h) {
            mutex.unlock();
            co_return false;
        }
        handles.push_back(std::move(*h));
        // Yield so each waiter runs on the single IO thread and pushes onto mutex in order.
        co_await sleep(2ms);
    }

    mutex.unlock();
    for (auto& h : handles) {
        (void)co_await h;
    }

    if (acquire_order.size() != 4 ||
        acquire_order[0] != 0 || acquire_order[1] != 1 ||
        acquire_order[2] != 2 || acquire_order[3] != 3) {
        std::cerr << "[T213] FIFO order violated\n";
        co_return false;
    }

    // Verify 0 heap allocations on contended lock/unlock after coroutine frame warmup.
    auto contender = [](AsyncMutex* m, int iterations) -> Task<void> {
        for (int i = 0; i < iterations; ++i) {
            auto lk = co_await m->lock();
            if (lk) {
                co_yield true;
                m->unlock();
            }
        }
    };

    // Warmup
    auto [w1, w2] = co_await when_all(contender(&mutex, 8), contender(&mutex, 8));
    if (!w1 || !w2) {
        co_return false;
    }

    g_alloc_count.store(0, std::memory_order_relaxed);
    g_count_allocs = true;
    auto [r1, r2] = co_await when_all(contender(&mutex, 128), contender(&mutex, 128));
    g_count_allocs = false;

    if (!r1 || !r2) {
        co_return false;
    }
    const size_t allocs = g_alloc_count.load(std::memory_order_relaxed);
    if (allocs != 0) {
        std::cerr << "[T213] expected 0 heap allocations on contended AsyncMutex::lock(), got "
                  << allocs << "\n";
        co_return false;
    }
    co_return true;
}

Task<bool> verify_parallel_stress_and_timeout(Runtime* runtime)
{
    AsyncMutex mutex;
    uint64_t guarded_counter = 0;

    // 1. Timeout must NOT leak lock state when holder releases later.
    auto hold = co_await mutex.lock();
    if (!hold) {
        co_return false;
    }

    auto timed_waiter = [&mutex]() -> Task<bool> {
        auto res = co_await mutex.lock().timeout(10ms);
        if (res.has_value()) {
            mutex.unlock();
            co_return false;
        }
        co_return IOError::contains(res.error().code(), kTimeout);
    };

    auto th = runtime->spawn_io(timed_waiter());
    if (!th) {
        mutex.unlock();
        co_return false;
    }
    auto timed_ok = co_await *th;
    mutex.unlock();
    if (!timed_ok || !*timed_ok || mutex.is_locked()) {
        std::cerr << "[T213] timed out waiter leaked or corrupted mutex state\n";
        co_return false;
    }

    // 2. Multi-threaded ParallelScheduler stress: 16 coroutines * 500 critical sections = 8,000 locks
    std::vector<JoinHandle<void>> workers;
    workers.reserve(16);
    for (int w = 0; w < 16; ++w) {
        auto worker = [](AsyncMutex* m, uint64_t* counter) -> Task<void> {
            for (int iter = 0; iter < 500; ++iter) {
                auto lk = co_await m->lock();
                if (lk) {
                    *counter += 1;
                    m->unlock();
                }
            }
        }(&mutex, &guarded_counter);
        auto h = runtime->spawn_cpu(std::move(worker));
        if (!h) {
            co_return false;
        }
        workers.push_back(std::move(*h));
    }

    for (auto& h : workers) {
        (void)co_await h;
    }

    if (guarded_counter != 8000 || mutex.is_locked()) {
        std::cerr << "[T213] stress mismatch: counter=" << guarded_counter
                  << " locked=" << mutex.is_locked() << "\n";
        co_return false;
    }
    co_return true;
}

}  // namespace

void* operator new(std::size_t size)
{
    if (g_count_allocs) {
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
        return ptr;
    }
    std::abort();
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
    if (g_count_allocs) {
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    const size_t align_val = static_cast<size_t>(alignment);
    const size_t effective_align = align_val < sizeof(void*) ? sizeof(void*) : align_val;
    const size_t rounded = ((size == 0 ? 1 : size) + effective_align - 1) & ~(effective_align - 1);
    if (void* ptr = aligned_alloc(effective_align, rounded)) {
        return ptr;
    }
    std::abort();
}

void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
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
    {
        Runtime io_rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        if (!io_rt.start()) {
            return 1;
        }
        auto ok = io_rt.block_on_io(verify_fifo_and_zero_alloc(&io_rt));
        io_rt.stop();
        if (!ok || !*ok) {
            return 1;
        }
    }
    {
        Runtime mt_rt = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(4).build();
        if (!mt_rt.start()) {
            return 1;
        }
        auto ok = mt_rt.block_on_io(verify_parallel_stress_and_timeout(&mt_rt));
        mt_rt.stop();
        if (!ok || !*ok) {
            return 1;
        }
    }
    std::cout << "t213_async_mutex_deadlock_fairness PASSED\n";
    return 0;
}
