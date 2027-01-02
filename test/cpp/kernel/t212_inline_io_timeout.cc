/**
 * @file t212_inline_io_timeout.cc
 * @brief 验证 owner-thread InlineIoTimeoutTimer 零堆分配路径、超时触发、正常完成取消及跨线程 add_timer 安全性。
 */

#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <new>
#include <memory>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace galay::kernel;
using namespace galay::async;
using namespace std::chrono_literals;

namespace
{

thread_local bool g_track_alloc = false;
std::atomic<size_t> g_allocs{0};

struct ParkOnWheel {
    TimingWheelTimerManager& wheel;
    InlineIoTimeoutTimer timer{};

    bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<TaskPromise<void>> handle)
    {
        timer.arm_on_owner(1h, handle.promise().task_ref_view().state());
        const bool added = wheel.push_raw(&timer);
        timer.finish_arming();
        return added;
    }
    void await_resume() const noexcept {}
};

Task<void> parked_frame(TimingWheelTimerManager& wheel, std::shared_ptr<int> lifetime)
{
    co_await ParkOnWheel{wheel};
    ++*lifetime;
}

bool verify_owner_teardown()
{
    IOScheduler scheduler;
    detail::SchedulerThreadScope owner(&scheduler);
    TimingWheelTimerManager wheel;
    for (bool explicit_destroy : {true, false}) {
        auto marker = std::make_shared<int>(1);
        std::weak_ptr<int> lifetime = marker;
        auto parked = parked_frame(wheel, std::move(marker));
        auto* state = detail::TaskAccess::task_ref(parked).state();
        state->m_scheduler = &scheduler;
        state->m_handle.resume();
        if (wheel.size() != 1) return false;
        if (explicit_destroy) {
            bool destroyed = false;
            std::thread other([&] { destroyed = detail::destroy_task_frame(state); });
            other.join();
            if (destroyed || lifetime.expired() || !detail::destroy_task_frame(state)) return false;
        } else {
            std::thread other([task = std::move(parked)]() mutable { task = Task<void>{}; });
            other.join();
            if (lifetime.expired() || wheel.size() != 1) return false;
            wheel.clear();
        }
        if (!lifetime.expired() || !wheel.empty()) return false;
    }
    return true;
}

Task<bool> test_inline_timeout_paths(Runtime* runtime)
{
    int fds[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        std::cerr << "[T212] socketpair failed\n";
        co_return false;
    }

    AsyncTcpSocket reader(GHandle{.fd = fds[0]});
    AsyncTcpSocket writer(GHandle{.fd = fds[1]});
    if (!reader.option().handle_non_block() || !writer.option().handle_non_block()) {
        std::cerr << "[T212] failed to set non-blocking\n";
        co_return false;
    }

    char buf[32]{};

    // 1. Timeout expiration path on empty socket
    auto timeout_res = co_await reader.recv(buf, sizeof(buf)).timeout(15ms);
    if (timeout_res.has_value() || !IOError::contains(timeout_res.error().code(), kTimeout)) {
        std::cerr << "[T212] expected kTimeout on empty socket recv\n";
        co_return false;
    }

    // 2. Warmup suspended recv + delayed write completion
    struct DelayedWriterHelper {
        static Task<void> run(AsyncTcpSocket* w) {
            for (int i = 0; i < 64; ++i) {
                co_await sleep(1ms);
                const char msg[] = "ping";
                (void)co_await w->send(msg, 4);
            }
        }
    };

    auto writer_handle = runtime->spawn_io(DelayedWriterHelper::run(&writer));
    if (!writer_handle) {
        std::cerr << "[T212] failed to spawn writer coroutine\n";
        co_return false;
    }

    // First 4 iterations warm up any reactor registration vectors.
    for (int i = 0; i < 4; ++i) {
        auto r = co_await reader.recv(buf, 4).timeout(500ms);
        if (!r || *r != 4) {
            std::cerr << "[T212] warmup recv failed\n";
            co_return false;
        }
    }

    // Measure remaining 60 suspended recv().timeout(500ms) cycles: must do 0 heap allocations!
    g_allocs.store(0, std::memory_order_relaxed);
    g_track_alloc = true;
    for (int i = 4; i < 64; ++i) {
        auto r = co_await reader.recv(buf, 4).timeout(500ms);
        if (!r || *r != 4) {
            g_track_alloc = false;
            std::cerr << "[T212] measured recv failed at iter " << i << "\n";
            co_return false;
        }
    }
    g_track_alloc = false;

    const size_t total_allocs = g_allocs.load(std::memory_order_relaxed);
    if (total_allocs != 0) {
        std::cerr << "[T212] expected 0 heap allocations for InlineIoTimeoutTimer, got "
                  << total_allocs << "\n";
        co_return false;
    }

    (void)co_await *writer_handle;
    (void)co_await reader.close();
    (void)co_await writer.close();
    co_return true;
}

}  // namespace

void* operator new(std::size_t size)
{
    if (g_track_alloc) {
        g_allocs.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
        return ptr;
    }
    std::abort();
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
    if (g_track_alloc) {
        g_allocs.fetch_add(1, std::memory_order_relaxed);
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
    if (!verify_owner_teardown()) {
        std::cerr << "[T212] timer did not retain its frame until owner cleanup\n";
        return 1;
    }
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!runtime.start()) {
        return 1;
    }

    // Cross-thread add_timer race safety check while IOScheduler is actively running
    std::atomic<int> cross_fired{0};
    auto* io_sched = runtime.get_next_io_scheduler();
    std::thread external([&]() {
        for (int i = 0; i < 32; ++i) {
            auto cb_timer = std::make_shared<CBTimer>(2ms, [&cross_fired]() {
                cross_fired.fetch_add(1, std::memory_order_acq_rel);
            });
            (void)io_sched->add_timer(cb_timer);
        }
    });

    auto ok = runtime.block_on_io(test_inline_timeout_paths(&runtime));
    external.join();

    // Wait up to 200ms for cross-thread fallback timers to fire.
    for (int i = 0; i < 40 && cross_fired.load(std::memory_order_acquire) < 32; ++i) {
        std::this_thread::sleep_for(5ms);
    }
    runtime.stop();

    if (io_sched->add_timer(std::make_shared<CBTimer>(1h, [] {}))) {
        std::cerr << "[T212] stopped IO scheduler accepted an external timer\n";
        return 1;
    }
    if (!ok || !*ok || cross_fired.load(std::memory_order_acquire) != 32) {
        std::cerr << "[T212] failed: ok=" << (ok && *ok)
                  << " cross_fired=" << cross_fired.load(std::memory_order_acquire) << "\n";
        return 1;
    }
    std::cout << "t212_inline_io_timeout PASSED\n";
    return 0;
}
