/**
 * @file t251_lifecycle_and_inotify_regressions.cc
 * @brief 验证 TaskState TLS 销毁顺序、CancellationToken 同步抛异常防护、
 *        CloseAwaitable 陈旧 errno 清理、ParallelScheduler 并发 start() 与 inotify 事件名边界（KRN-06/07/11/12/14）。
 */

#include <galay/cpp/galay-kernel/async/cancellation_token.h>
#include <galay/cpp/galay-kernel/core/awaitable.h>
#include <galay/cpp/galay-kernel/core/io_handlers.hpp>
#include <galay/cpp/galay-kernel/core/task.h>
#include <galay/cpp/galay-kernel/parallel/parallel_scheduler.h>

#if defined(USE_EPOLL) || defined(USE_IOURING)
#include <sys/inotify.h>
#endif

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace galay::kernel;
using namespace std::chrono_literals;

namespace
{

Task<void> simple_task_coro()
{
    co_return;
}

struct LateTaskRefHolder
{
    TaskRef held;
};

Task<void> close_on_parallel_coro(std::atomic<bool>* done,
                                  std::atomic<bool>* matched)
{
    IOController ctrl(GHandle{.fd = 9999});
    errno = EACCES;
    CloseAwaitable aw(&ctrl);
    auto res = co_await aw;
    const bool ok = !res.has_value() &&
                    IOError::contains(res.error().code(), kNotRunningOnIOScheduler) &&
                    (res.error().code() >> 32) == 0;
    matched->store(ok, std::memory_order_release);
    done->store(true, std::memory_order_release);
}

bool test_krn06_task_state_tls_late_destroy()
{
    // 在子线程中先构造 thread_local LateTaskRefHolder，再分配 Task<void> 触发
    // g_taskStateFreeListCleanup 构造。线程退出按构造逆序析构，确保
    // LateTaskRefHolder 在 g_taskStateFreeListCleanup 之后销毁 TaskState，
    // 验证释放不会压回已销毁的 TLS 空闲链导致泄漏。
    std::thread worker([]() {
        thread_local LateTaskRefHolder holder;
        Task<void> t = simple_task_coro();
        holder.held = detail::TaskAccess::task_ref(t);
    });
    worker.join();
    return true;
}

bool test_krn07_cancellation_token_throwing_callbacks()
{
    {
        CancellationSource src;
        auto token = src.token();
        src.cancel();

        auto reg = token.register_callback([]() {
            throw std::runtime_error("register_callback throwing on cancelled token");
        });
        if (reg) {
            std::cerr << "[T251][KRN-07] expected empty registration on cancelled token\n";
            return false;
        }

        const bool invoked = token.on_cancel([]() {
            throw std::runtime_error("on_cancel throwing on cancelled token");
        });
        if (!invoked) {
            std::cerr << "[T251][KRN-07] expected on_cancel() to return true on cancelled token\n";
            return false;
        }
    }

    // 竞态取消路径：并发 cancel() 与 register_callback(throwing_cb) 不得触发 std::terminate()
    for (int round = 0; round < 64; ++round) {
        CancellationSource src;
        auto token = src.token();
        std::atomic<int> gate{0};
        std::thread canceller([&]() {
            gate.fetch_add(1, std::memory_order_acq_rel);
            while (gate.load(std::memory_order_acquire) < 2) {}
            (void)src.cancel();
        });
        gate.fetch_add(1, std::memory_order_acq_rel);
        while (gate.load(std::memory_order_acquire) < 2) {}
        auto reg = token.register_callback([]() {
            throw std::runtime_error("racing throwing callback");
        });
        canceller.join();
        (void)reg;
    }
    return true;
}

bool test_krn11_close_awaitable_no_stale_errno()
{
    ParallelScheduler scheduler;
    if (!scheduler.start()) {
        std::cerr << "[T251][KRN-11] ParallelScheduler start failed\n";
        return false;
    }

    std::atomic<bool> done{false};
    std::atomic<bool> matched{false};
    if (!schedule_task(scheduler, close_on_parallel_coro(&done, &matched))) {
        scheduler.stop();
        std::cerr << "[T251][KRN-11] schedule_task failed\n";
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(2ms);
    }
    scheduler.stop();

    if (!done.load(std::memory_order_acquire) || !matched.load(std::memory_order_acquire)) {
        std::cerr << "[T251][KRN-11] CloseAwaitable carried stale errno or unexpected error\n";
        return false;
    }
    return true;
}

bool test_krn12_parallel_scheduler_concurrent_start()
{
    static constexpr int kThreads = 8;
    for (int round = 0; round < 16; ++round) {
        ParallelScheduler scheduler;
        std::atomic<int> ready{0};
        std::atomic<int> ok_count{0};

        std::vector<std::thread> starters;
        starters.reserve(kThreads);
        for (int i = 0; i < kThreads; ++i) {
            starters.emplace_back([&]() {
                ready.fetch_add(1, std::memory_order_acq_rel);
                while (ready.load(std::memory_order_acquire) < kThreads) {}
                if (scheduler.start().has_value()) {
                    ok_count.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        for (auto& t : starters) {
            t.join();
        }
        if (ok_count.load(std::memory_order_acquire) != kThreads) {
            scheduler.stop();
            std::cerr << "[T251][KRN-12] concurrent start() failed on round " << round << "\n";
            return false;
        }

        std::atomic<bool> work_ran{false};
        ParallelWorkItem item(
            &work_ran,
            0,
            [](void* ctx, std::size_t) noexcept {
                static_cast<std::atomic<bool>*>(ctx)->store(true, std::memory_order_release);
            },
            nullptr);
        if (!scheduler.schedule_work(std::move(item))) {
            scheduler.stop();
            std::cerr << "[T251][KRN-12] schedule_work failed after concurrent start\n";
            return false;
        }
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (!work_ran.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        scheduler.stop();
        if (!work_ran.load(std::memory_order_acquire)) {
            std::cerr << "[T251][KRN-12] scheduled work did not run on round " << round << "\n";
            return false;
        }
    }
    return true;
}

#if defined(USE_EPOLL) || defined(USE_IOURING)
bool test_krn14_inotify_event_name_bounded()
{
    alignas(struct inotify_event) std::array<char, sizeof(struct inotify_event) + 16> raw{};
    raw.fill('X');
    auto* ev = reinterpret_cast<struct inotify_event*>(raw.data());
    ev->wd = 1;
    ev->mask = IN_MODIFY;
    ev->cookie = 0;
    ev->len = 4;
    // 无 NUL 终止符：紧跟非零保护字节 "XYZ"
    std::memcpy(ev->name, "abcdXYZ", 7);

    const FileWatchResult res1 = io::make_inotify_watch_result(*ev);
    if (res1.name != "abcd" || !res1.has(FileWatchEvent::Modify)) {
        std::cerr << "[T251][KRN-14] unterminated name was not bounded by event.len: got '"
                  << res1.name << "'\n";
        return false;
    }

    // 正常含内部 NUL 填充的事件名应正确截断至首个 NUL
    ev->len = 8;
    const char padded[8] = {'h', 'i', '\0', '\0', 'Z', 'Z', 'Z', 'Z'};
    std::memcpy(ev->name, padded, sizeof(padded));
    const FileWatchResult res2 = io::make_inotify_watch_result(*ev);
    if (res2.name != "hi") {
        std::cerr << "[T251][KRN-14] NUL-padded name mismatch: got '" << res2.name << "'\n";
        return false;
    }
    return true;
}
#endif

} // namespace

int main()
{
    if (!test_krn06_task_state_tls_late_destroy()) {
        return 1;
    }
    if (!test_krn07_cancellation_token_throwing_callbacks()) {
        return 1;
    }
    if (!test_krn11_close_awaitable_no_stale_errno()) {
        return 1;
    }
    if (!test_krn12_parallel_scheduler_concurrent_start()) {
        return 1;
    }
#if defined(USE_EPOLL) || defined(USE_IOURING)
    if (!test_krn14_inotify_event_name_bounded()) {
        return 1;
    }
#endif

    std::cout << "t251_lifecycle_and_inotify_regressions PASSED\n";
    return 0;
}
