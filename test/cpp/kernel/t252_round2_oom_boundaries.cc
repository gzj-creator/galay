#include "../common/test_socket.h"
/**
 * @file t252_round2_oom_boundaries.cc
 * @brief 验证第 2 轮内核运行期 OOM / 异常边界修复（KRN2-01~05, KRN2-07, KRN2-08, KRN2-11）。
 */

#include <galay/cpp/galay-kernel/async/async_dns.h>
#if defined(USE_KQUEUE) || defined(USE_IOURING)
#include <galay/cpp/galay-kernel/async/async_file.h>
#endif
#if defined(USE_IOURING) || defined(USE_EPOLL) || defined(USE_KQUEUE)
#include <galay/cpp/galay-kernel/async/async_file_watcher.h>
#endif
#ifdef USE_EPOLL
#include <galay/cpp/galay-kernel/async/async_aio.h>
#endif
#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/async/async_udp.h>
#include <galay/cpp/galay-kernel/async/cancellation_token.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/io_handlers.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/timeout.hpp>
#include <galay/cpp/galay-kernel/core/when_all.hpp>
#include <galay/cpp/galay-kernel/parallel/parallel_scheduler.h>

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#if defined(USE_EPOLL) || defined(USE_IOURING)
#include <sys/inotify.h>
#endif

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using namespace galay::kernel;
using namespace galay::async;
using namespace std::chrono_literals;

namespace
{

thread_local int g_oom_fail_after = -1;
thread_local int g_oom_fail_remaining = 0;

bool should_fail_alloc() noexcept
{
    if (g_oom_fail_after < 0 || g_oom_fail_remaining <= 0) {
        return false;
    }
    if (g_oom_fail_after == 0) {
        --g_oom_fail_remaining;
        if (g_oom_fail_remaining <= 0) {
            g_oom_fail_after = -1;
            g_oom_fail_remaining = 0;
        }
        return true;
    }
    --g_oom_fail_after;
    return false;
}

class ScopedOomGuard
{
public:
    explicit ScopedOomGuard(int fail_after = 0, int fail_count = 1) noexcept
        : m_prev_after(g_oom_fail_after)
        , m_prev_remaining(g_oom_fail_remaining)
    {
        g_oom_fail_after = fail_after;
        g_oom_fail_remaining = (fail_after >= 0 && fail_count > 0) ? fail_count : 0;
    }

    ~ScopedOomGuard() noexcept
    {
        g_oom_fail_after = m_prev_after;
        g_oom_fail_remaining = m_prev_remaining;
    }

    void disarm() noexcept
    {
        g_oom_fail_after = -1;
        g_oom_fail_remaining = 0;
    }

    ScopedOomGuard(const ScopedOomGuard&) = delete;
    ScopedOomGuard& operator=(const ScopedOomGuard&) = delete;

private:
    int m_prev_after;
    int m_prev_remaining;
};

void* alloc_aligned_impl(std::size_t size, std::size_t alignment) noexcept
{
    const std::size_t eff_align = alignment < sizeof(void*) ? sizeof(void*) : alignment;
    const std::size_t eff_size = size == 0 ? 1 : size;
    const std::size_t rounded = (eff_size + eff_align - 1) & ~(eff_align - 1);
    return std::aligned_alloc(eff_align, rounded);
}

// ---------- KRN2-01 helpers ----------

Task<bool> dns_resolve_oom_coro(int fail_after, IOErrorCode expected_code)
{
    auto aw = async_resolve_host("nonexistent.invalid", 80, IPType::AUTO);
    std::expected<Host, IOError> res{std::unexpected(IOError(kNotReady, 0))};
    {
        ScopedOomGuard guard(fail_after);
        res = co_await std::move(aw);
    }
    co_return !res.has_value() && IOError::contains(res.error().code(), expected_code);
}

bool test_krn2_01_dns_submit_oom()
{
    auto state = std::make_shared<galay::kernel::detail::DnsAsyncState>();

    // Fallback executor submit OOM (DnsJob > 48B forces heap allocation in BlockingTask)
    bool fallback_submitted = true;
    {
        ScopedOomGuard guard(0);
        fallback_submitted = galay::kernel::detail::submit_dns_resolve_task(
            "nonexistent.invalid", 80, IPType::AUTO, nullptr, state);
    }
    if (fallback_submitted) {
        std::cerr << "[T252][KRN2-01] expected fallback submit_dns_resolve_task to return false on OOM\n";
        return false;
    }

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        std::cerr << "[T252][KRN2-01] failed to start runtime\n";
        return false;
    }

    // Runtime blocking_executor submit OOM
    bool rt_submitted = true;
    {
        ScopedOomGuard guard(0);
        rt_submitted = galay::kernel::detail::submit_dns_resolve_task(
            "nonexistent.invalid", 80, IPType::AUTO, &rt, state);
    }
    if (rt_submitted) {
        rt.stop();
        std::cerr << "[T252][KRN2-01] expected runtime submit_dns_resolve_task to return false on OOM\n";
        return false;
    }

    // async_resolve_host OOM on DnsAsyncState make_shared (fail_after=0) -> kOutOfMemory
    auto r0 = rt.block_on_io(dns_resolve_oom_coro(0, kOutOfMemory));
    // async_resolve_host OOM on submit_dns_resolve_task BlockingTask alloc (fail_after=1) -> kNotReady
    auto r1 = rt.block_on_io(dns_resolve_oom_coro(1, kNotReady));
    rt.stop();

    if (!r0.has_value() || !*r0) {
        std::cerr << "[T252][KRN2-01] async_resolve_host make_shared OOM did not map to kOutOfMemory\n";
        return false;
    }
    if (!r1.has_value() || !*r1) {
        std::cerr << "[T252][KRN2-01] async_resolve_host submit OOM did not map to kNotReady\n";
        return false;
    }
    return true;
}

// ---------- KRN2-02 helpers ----------

#if defined(USE_EPOLL) || defined(USE_IOURING)
bool test_krn2_02_inotify_parse_oom()
{
    alignas(struct inotify_event) char buf[256]{};
    auto* ev = reinterpret_cast<struct inotify_event*>(buf);
    ev->wd = 1;
    ev->mask = IN_MODIFY;
    ev->cookie = 0;
    const char long_name[] = "very_long_filename_exceeding_sso_buffer_threshold_for_oom_test.txt";
    ev->len = static_cast<uint32_t>(sizeof(long_name));
    std::memcpy(ev->name, long_name, sizeof(long_name));
    const size_t total_len = sizeof(struct inotify_event) + ev->len;

    std::deque<FileWatchResult> ready_events;
    std::expected<FileWatchResult, IOError> parsed{std::unexpected(IOError(kNotReady, 0))};
    {
        ScopedOomGuard guard(0);
        parsed = io::parse_inotify_events(buf, total_len, &ready_events);
    }
    if (parsed.has_value() ||
        !IOError::contains(parsed.error().code(), kOutOfMemory) ||
        (parsed.error().code() >> 32) != ENOMEM) {
        std::cerr << "[T252][KRN2-02] parse_inotify_events OOM did not return kOutOfMemory/ENOMEM\n";
        return false;
    }

    size_t appended = 1;
    {
        ScopedOomGuard guard(0);
        appended = io::append_inotify_events(buf, total_len, &ready_events);
    }
    if (appended != 0) {
        std::cerr << "[T252][KRN2-02] append_inotify_events OOM expected 0 pushed events\n";
        return false;
    }

#ifdef USE_IOURING
    io_uring_cqe cqe{};
    cqe.res = static_cast<int>(total_len);
    std::expected<FileWatchResult, IOError> handled{std::unexpected(IOError(kNotReady, 0))};
    {
        ScopedOomGuard guard(0);
        handled = io::handle_file_watch(&cqe, buf, &ready_events);
    }
    if (handled.has_value() ||
        !IOError::contains(handled.error().code(), kOutOfMemory) ||
        (handled.error().code() >> 32) != ENOMEM) {
        std::cerr << "[T252][KRN2-02] io_uring handle_file_watch OOM did not return kOutOfMemory/ENOMEM\n";
        return false;
    }
#endif
    return true;
}
#endif

// ---------- KRN2-03 helpers ----------

Task<bool> parked_accept_coro(AsyncTcpSocket* listener, std::atomic<bool>* parked)
{
    Host peer;
    parked->store(true, std::memory_order_release);
    auto res = co_await listener->accept(&peer);
    co_return !res.has_value() && IOError::contains(res.error().code(), kClosed);
}

Task<void> close_listener_coro(AsyncTcpSocket* listener)
{
    auto res = co_await listener->close();
    (void)res;
}

Task<void> close_listener_under_oom_coro(AsyncTcpSocket* listener)
{
    ScopedOomGuard guard(0);
    auto res = co_await listener->close();
    (void)res;
}

bool test_krn2_03_accept_close_oom()
{
    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        std::cerr << "[T252][KRN2-03] failed to start runtime\n";
        return false;
    }

    AsyncTcpSocket listener;
    if (!listener.option().handle_reuse_addr()) {
        rt.stop();
        std::cerr << "[T252][KRN2-03] reuse_addr failed\n";
        return false;
    }
    if (!listener.bind(Host(IPType::IPV4, "127.0.0.1", 0)) || !listener.listen(8)) {
        rt.stop();
        std::cerr << "[T252][KRN2-03] bind/listen failed\n";
        return false;
    }

    std::atomic<bool> parked{false};
    auto accept_handle = rt.spawn_io(parked_accept_coro(&listener, &parked));
    if (!accept_handle) {
        rt.stop();
        std::cerr << "[T252][KRN2-03] spawn_io accept failed\n";
        return false;
    }
    while (!parked.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(1ms);
    }
    std::this_thread::sleep_for(15ms);

    auto close_res = rt.block_on_io(close_listener_under_oom_coro(&listener));
    auto accept_res = accept_handle->join();
    rt.stop();

    if (!close_res.has_value()) {
        std::cerr << "[T252][KRN2-03] close under OOM failed\n";
        return false;
    }
    if (!accept_res.has_value() || !*accept_res) {
        std::cerr << "[T252][KRN2-03] parked accept did not receive kClosed under OOM close\n";
        return false;
    }
    return true;
}

// ---------- KRN2-04 helpers ----------

struct ThrowingMoveCallable
{
    ThrowingMoveCallable() = default;
    ThrowingMoveCallable(const ThrowingMoveCallable&) = default;
    ThrowingMoveCallable(ThrowingMoveCallable&&)
    {
        throw std::runtime_error("simulated functor move failure");
    }
    int operator()() const { return 7; }
};

bool test_krn2_04_spawn_blocking_oom()
{
    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        std::cerr << "[T252][KRN2-04] failed to start runtime\n";
        return false;
    }

    // 1) make_shared<TaskCompletionState<int>> OOM
    {
        ScopedOomGuard guard(0);
        auto res = rt.spawn_blocking([]() { return 42; });
        if (res.has_value() || res.error().code() != RuntimeErrorCode::kBlockingSubmitFailed) {
            rt.stop();
            std::cerr << "[T252][KRN2-04] make_shared OOM did not return kBlockingSubmitFailed\n";
            return false;
        }
    }

    // 2) BlockingTask heap allocation OOM (>48B capture)
    {
        std::array<uint64_t, 12> pad{};
        pad[0] = 99;
        ScopedOomGuard guard(1);
        auto res = rt.spawn_blocking([pad]() { return static_cast<int>(pad[0]); });
        if (res.has_value() || res.error().code() != RuntimeErrorCode::kBlockingSubmitFailed) {
            rt.stop();
            std::cerr << "[T252][KRN2-04] BlockingTask heap OOM did not return kBlockingSubmitFailed\n";
            return false;
        }
    }

    // 3) Functor move constructor throws
    {
        auto res = rt.spawn_blocking(ThrowingMoveCallable{});
        if (res.has_value() || res.error().code() != RuntimeErrorCode::kBlockingSubmitFailed) {
            rt.stop();
            std::cerr << "[T252][KRN2-04] throwing functor move did not return kBlockingSubmitFailed\n";
            return false;
        }
    }

    rt.stop();
    return true;
}

// ---------- KRN2-05 helpers ----------

struct FakeAsyncCfg
{
    bool throw_on_ctor = false;
};

struct FakeConnectCfg
{
    std::string host = "127.0.0.1";
    uint16_t port = 8080;
};

struct FakeFastConnectAwaitable
{
    bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    std::expected<std::optional<int>, IOError> await_resume() const noexcept
    {
        return std::optional<int>(1);
    }
    FakeFastConnectAwaitable timeout(std::chrono::milliseconds) && noexcept { return *this; }
};

class FakeSlowDnsClient
{
public:
    FakeSlowDnsClient(IOScheduler* sched, FakeAsyncCfg cfg)
        : m_scheduler(sched)
    {
        if (cfg.throw_on_ctor) {
            throw std::bad_alloc();
        }
    }

    IOScheduler* scheduler() const noexcept { return m_scheduler; }
    bool has_in_flight_io() const noexcept { return false; }
    bool is_closed() const noexcept { return true; }
    Task<std::expected<void, IOError>> close() { co_return std::expected<void, IOError>{}; }

private:
    IOScheduler* m_scheduler = nullptr;
};

bool test_krn2_05_slow_dns_connect_exception_publishes()
{
    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        std::cerr << "[T252][KRN2-05] failed to start runtime\n";
        return false;
    }

    using ResultT = std::expected<std::optional<int>, IOError>;
    using BridgeT = galay::kernel::detail::SlowDnsConnectBridge<FakeSlowDnsClient, ResultT>;
    IOScheduler* sched = rt.get_next_io_scheduler();

    // Case 1: ClientT constructor throws
    {
        auto bridge = std::make_shared<BridgeT>();
        auto make_err = [](IOError err) { return err; };
        auto make_fast = [](FakeSlowDnsClient&, FakeConnectCfg, const Host&) {
            return FakeFastConnectAwaitable{};
        };
        auto done = rt.block_on_io(galay::kernel::detail::run_slow_dns_connect<FakeSlowDnsClient, ResultT>(
            bridge, sched, FakeAsyncCfg{true}, FakeConnectCfg{}, -1ms, make_err, make_fast));
        if (!done.has_value() ||
            bridge->state.load(std::memory_order_acquire) != BridgeT::kCompleted ||
            !bridge->result.has_value() ||
            bridge->result->has_value() ||
            !IOError::contains(bridge->result->error().code(), kOutOfMemory)) {
            rt.stop();
            std::cerr << "[T252][KRN2-05] client ctor throw did not publish kOutOfMemory to bridge\n";
            return false;
        }
    }

    // Case 2: make_fast_connect throws
    {
        auto bridge = std::make_shared<BridgeT>();
        auto make_err = [](IOError err) { return err; };
        auto make_fast = [](FakeSlowDnsClient&, FakeConnectCfg, const Host&) -> FakeFastConnectAwaitable {
            throw std::runtime_error("make_fast_connect failed");
        };
        auto done = rt.block_on_io(galay::kernel::detail::run_slow_dns_connect<FakeSlowDnsClient, ResultT>(
            bridge, sched, FakeAsyncCfg{false}, FakeConnectCfg{}, -1ms, make_err, make_fast));
        if (!done.has_value() ||
            bridge->state.load(std::memory_order_acquire) != BridgeT::kCompleted ||
            bridge->connecting_client != nullptr ||
            !bridge->result.has_value() ||
            bridge->result->has_value() ||
            !IOError::contains(bridge->result->error().code(), kOutOfMemory)) {
            rt.stop();
            std::cerr << "[T252][KRN2-05] make_fast_connect throw did not publish kOutOfMemory to bridge\n";
            return false;
        }
    }

    rt.stop();
    return true;
}

// ---------- KRN2-07 helpers ----------

struct NonInlineDummyAwaitable : TimeoutSupport<NonInlineDummyAwaitable>
{
    bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<>) noexcept { return true; }
    std::expected<void, IOError> await_resume() noexcept { return m_result; }
    void mark_timeout() noexcept { m_result = std::unexpected(IOError(kTimeout, 0)); }

    std::expected<void, IOError> m_result{std::unexpected(IOError(kNotReady, 0))};
};

Task<bool> with_timeout_oom_coro()
{
    auto aw = NonInlineDummyAwaitable{}.timeout(50ms);
    std::expected<void, IOError> res{std::unexpected(IOError(kNotReady, 0))};
    {
        ScopedOomGuard guard(0, 2);
        res = co_await std::move(aw);
    }
    co_return !res.has_value() && IOError::contains(res.error().code(), kTimeout);
}

#if defined(USE_EPOLL) || defined(USE_IOURING)
Task<bool> accept_timeout_oom_coro(AsyncTcpSocket* listener)
{
    Host peer;
    auto aw = listener->accept(&peer).timeout(50ms);
    std::expected<GHandle, IOError> res{std::unexpected(IOError(kNotReady, 0))};
    {
        ScopedOomGuard guard(0, 2);
        res = co_await std::move(aw);
    }
    co_return !res.has_value() &&
              IOError::contains(res.error().code(), kOutOfMemory) &&
              (res.error().code() >> 32) == ENOMEM;
}
#endif

Task<void> sleep_oom_on_parallel_coro(std::atomic<bool>* completed)
{
    {
        ScopedOomGuard guard(0, 2);
        co_await sleep(20ms);
    }
    completed->store(true, std::memory_order_release);
}

bool test_krn2_07_timeout_accept_sleep_oom()
{
    // 1) WithTimeout::ensure_timer / await_suspend OOM on fresh runtime
    {
        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        if (!rt.start()) {
            std::cerr << "[T252][KRN2-07] failed to start runtime for WithTimeout\n";
            return false;
        }
        auto ok = rt.block_on_io(with_timeout_oom_coro());
        rt.stop();
        if (!ok.has_value() || !*ok) {
            std::cerr << "[T252][KRN2-07] WithTimeout OOM did not inject kTimeout cleanly\n";
            return false;
        }
    }

#if defined(USE_EPOLL) || defined(USE_IOURING)
    // 2) AcceptAwaitable::ensure_timer / suspend OOM on fresh runtime (empty timer pool)
    {
        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        if (!rt.start()) {
            std::cerr << "[T252][KRN2-07] failed to start runtime for AcceptAwaitable\n";
            return false;
        }
        AsyncTcpSocket listener;
        (void)listener.option().handle_reuse_addr();
        if (!listener.bind(Host(IPType::IPV4, "127.0.0.1", 0)) || !listener.listen(8)) {
            rt.stop();
            std::cerr << "[T252][KRN2-07] bind/listen failed\n";
            return false;
        }
        auto ok = rt.block_on_io(accept_timeout_oom_coro(&listener));
        (void)rt.block_on_io(close_listener_coro(&listener));
        rt.stop();
        if (!ok.has_value() || !*ok) {
            std::cerr << "[T252][KRN2-07] AcceptAwaitable timeout OOM did not return kOutOfMemory\n";
            return false;
        }
    }
#endif

    // 3) SleepAwaitable::await_suspend OOM on ParallelScheduler (non-inline timer path)
    {
        ParallelScheduler ps;
        if (!ps.start()) {
            std::cerr << "[T252][KRN2-07] failed to start ParallelScheduler\n";
            return false;
        }
        std::atomic<bool> completed{false};
        if (!schedule_task(ps, sleep_oom_on_parallel_coro(&completed))) {
            ps.stop();
            std::cerr << "[T252][KRN2-07] failed to schedule sleep_oom_on_parallel_coro\n";
            return false;
        }
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (!completed.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(2ms);
        }
        ps.stop();
        if (!completed.load(std::memory_order_acquire)) {
            std::cerr << "[T252][KRN2-07] SleepAwaitable OOM did not complete cleanly\n";
            return false;
        }
    }

    return true;
}

// ---------- KRN2-08 helpers ----------

Task<int> return_int_coro(int value)
{
    co_return value;
}

Task<bool> when_all_and_when_any_oom_coro()
{
    // 1) WhenAllRangeAwaitable (vector) ctor OOM -> m_slots falls back to TaskAccess::take_result
    {
        std::vector<Task<int>> tasks;
        tasks.push_back(return_int_coro(11));
        tasks.push_back(return_int_coro(22));
        std::optional<galay::kernel::detail::WhenAllRangeAwaitable<int>> aw;
        {
            ScopedOomGuard guard(0);
            aw.emplace(when_all(std::move(tasks)));
        }
        auto results = co_await std::move(*aw);
        if (results.size() != 2 || !results[0] || !results[1] ||
            *results[0] != 11 || *results[1] != 22) {
            co_return false;
        }
    }

    // 2) WhenAllRangeAwaitable (span) ctor OOM + synchronous await_resume OOM
    {
        std::array<Task<int>, 2> tasks{return_int_coro(33), return_int_coro(44)};
        (void)co_await tasks[0];
        (void)co_await tasks[1];
        std::optional<galay::kernel::detail::WhenAllRangeAwaitable<int>> aw;
        {
            ScopedOomGuard guard(0);
            aw.emplace(when_all(std::span<Task<int>>(tasks)));
        }
        std::vector<std::expected<int, galay::kernel::detail::TaskResultError>> res;
        {
            ScopedOomGuard guard(0);
            res = co_await std::move(*aw);
        }
        if (!res.empty()) {
            co_return false;
        }
    }

    // 3) Variadic when_any OOM -> returns empty WhenAnyAwaitable yielding kInvalidState
    {
        auto t1 = return_int_coro(1);
        auto t2 = return_int_coro(2);
        std::optional<galay::kernel::detail::WhenAnyAwaitable<int>> aw;
        {
            ScopedOomGuard guard(0);
            aw.emplace(when_any(std::move(t1), std::move(t2)));
        }
        auto res = co_await std::move(*aw);
        if (res.value.has_value() ||
            res.value.error().code() != galay::kernel::detail::TaskResultErrorCode::kInvalidState) {
            co_return false;
        }
    }

    co_return true;
}

bool test_krn2_08_when_all_when_any_oom()
{
    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        std::cerr << "[T252][KRN2-08] failed to start runtime\n";
        return false;
    }
    auto ok = rt.block_on_io(when_all_and_when_any_oom_coro());
    rt.stop();
    if (!ok.has_value() || !*ok) {
        std::cerr << "[T252][KRN2-08] WhenAllRangeAwaitable / variadic when_any OOM check failed\n";
        return false;
    }
    return true;
}

// ---------- KRN2-11 helpers ----------

bool test_krn2_11_cancellation_source_oom()
{
    {
        ScopedOomGuard guard(0);
        CancellationSource src;
        if (src.is_cancelled() || src.cancel() || src.token().is_cancelled()) {
            std::cerr << "[T252][KRN2-11] OOM CancellationSource not in valid empty state\n";
            return false;
        }
    }

    CancellationSource parent;
    {
        ScopedOomGuard guard(0);
        CancellationSource child = CancellationSource::create_linked(parent.token());
        if (child.is_cancelled() || child.cancel()) {
            std::cerr << "[T252][KRN2-11] OOM create_linked() child not in valid empty state\n";
            return false;
        }
    }

    return true;
}

// ---------- KRN3-01 helpers ----------

bool test_krn3_01_timer_pool_init_oom()
{
    // Sub-case (a): fresh thread hits OOM on first TimeoutTimer::create and SleepTimer::create,
    // then succeeds and safely falls back to ::operator delete on release_block when capacity()==0.
    std::atomic<bool> subcase_a_ok{false};
    std::thread worker_a([&subcase_a_ok]() {
        bool timeout_threw_bad_alloc = false;
        try {
            ScopedOomGuard guard(0, 2);
            auto timer = TimeoutTimer::create(10ms);
            (void)timer;
        } catch (const std::bad_alloc&) {
            timeout_threw_bad_alloc = true;
        }
        if (!timeout_threw_bad_alloc) {
            return;
        }

        bool sleep_threw_bad_alloc = false;
        try {
            ScopedOomGuard guard(0, 2);
            auto timer = SleepTimer::create(10ms, Waker{});
            (void)timer;
        } catch (const std::bad_alloc&) {
            sleep_threw_bad_alloc = true;
        }
        if (!sleep_threw_bad_alloc) {
            return;
        }

        auto timeout_timer = TimeoutTimer::create(10ms);
        auto sleep_timer = SleepTimer::create(10ms, Waker{});
        if (!timeout_timer || !sleep_timer) {
            return;
        }
        timeout_timer.reset();
        sleep_timer.reset();
        subcase_a_ok.store(true, std::memory_order_release);
    });
    worker_a.join();
    if (!subcase_a_ok.load(std::memory_order_acquire)) {
        std::cerr << "[T252][KRN3-01] fresh-thread TimeoutTimer/SleepTimer pool init OOM failed\n";
        return false;
    }

    // Sub-case (b): direct noexcept pool accessor init under one-shot OOM,
    // then unpooled acquire_block / release_block fallback.
    std::atomic<bool> subcase_b_ok{false};
    std::thread worker_b([&subcase_b_ok]() {
        galay::kernel::detail::TimerSharedBlockPool* timeout_pool = nullptr;
        {
            ScopedOomGuard guard(0);
            timeout_pool = &galay::kernel::detail::TimeoutTimerPoolAccessor::pool<64, 8>();
        }
        galay::kernel::detail::TimerSharedBlockPool* sleep_pool = nullptr;
        {
            ScopedOomGuard guard(0);
            sleep_pool = &galay::kernel::detail::SleepTimerPoolAccessor::pool<64, 8>();
        }
        if (timeout_pool == nullptr || sleep_pool == nullptr) {
            return;
        }
        void* p1 = timeout_pool->acquire_block(64, 8);
        void* p2 = sleep_pool->acquire_block(64, 8);
        if (p1 == nullptr || p2 == nullptr) {
            if (p1 != nullptr) {
                timeout_pool->release_block(p1, 64, 8);
            }
            if (p2 != nullptr) {
                sleep_pool->release_block(p2, 64, 8);
            }
            return;
        }
        timeout_pool->release_block(p1, 64, 8);
        sleep_pool->release_block(p2, 64, 8);
        subcase_b_ok.store(true, std::memory_order_release);
    });
    worker_b.join();
    if (!subcase_b_ok.load(std::memory_order_acquire)) {
        std::cerr << "[T252][KRN3-01] direct TimerSharedBlockPool accessor OOM fallback failed\n";
        return false;
    }

    return true;
}

// ---------- KRN3-02 helpers ----------

bool test_krn3_02_socket_ctor_oom_no_fd_leak()
{
    auto probe_next_fd = []() -> int {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            (void)::close(fd);
        }
        return fd;
    };

    // 1) AsyncTcpSocket(IPType::IPV4) under OOM: no exception, invalid handle, null controller, no FD leak
    {
        const int probed_fd = probe_next_fd();
        if (probed_fd < 0) {
            std::cerr << "[T252][KRN3-02] failed to probe next fd for AsyncTcpSocket ctor\n";
            return false;
        }
        try {
            std::optional<AsyncTcpSocket> sock;
            {
                ScopedOomGuard guard(0);
                sock.emplace(IPType::IPV4);
            }
            if (sock->handle() != GHandle::invalid() || sock->controller() != nullptr) {
                std::cerr << "[T252][KRN3-02] AsyncTcpSocket(IPType) OOM left non-empty handle/controller\n";
                return false;
            }
        } catch (...) {
            std::cerr << "[T252][KRN3-02] AsyncTcpSocket(IPType) leaked exception on OOM\n";
            return false;
        }
        errno = 0;
        if (::fcntl(probed_fd, F_GETFD) != -1 || errno != EBADF) {
            std::cerr << "[T252][KRN3-02] AsyncTcpSocket(IPType) leaked fd=" << probed_fd << " on OOM\n";
            return false;
        }
    }

    // 2) AsyncUdpSocket(IPType::IPV4) under OOM: no exception, invalid handle, null controller, no FD leak
    {
        const int probed_fd = probe_next_fd();
        if (probed_fd < 0) {
            std::cerr << "[T252][KRN3-02] failed to probe next fd for AsyncUdpSocket ctor\n";
            return false;
        }
        try {
            std::optional<AsyncUdpSocket> sock;
            {
                ScopedOomGuard guard(0);
                sock.emplace(IPType::IPV4);
            }
            if (sock->handle() != GHandle::invalid() || sock->controller() != nullptr) {
                std::cerr << "[T252][KRN3-02] AsyncUdpSocket(IPType) OOM left non-empty handle/controller\n";
                return false;
            }
        } catch (...) {
            std::cerr << "[T252][KRN3-02] AsyncUdpSocket(IPType) leaked exception on OOM\n";
            return false;
        }
        errno = 0;
        if (::fcntl(probed_fd, F_GETFD) != -1 || errno != EBADF) {
            std::cerr << "[T252][KRN3-02] AsyncUdpSocket(IPType) leaked fd=" << probed_fd << " on OOM\n";
            return false;
        }
    }

    // 3) AsyncTcpSocket::create(IPType::IPV4) under OOM still returns IOError(kOpenFailed, ENOMEM) without FD leak
    {
        const int probed_fd = probe_next_fd();
        if (probed_fd < 0) {
            std::cerr << "[T252][KRN3-02] failed to probe next fd for AsyncTcpSocket::create\n";
            return false;
        }
        std::expected<AsyncTcpSocket, IOError> res = std::unexpected(IOError(kNotReady, 0));
        {
            ScopedOomGuard guard(0);
            res = AsyncTcpSocket::create(IPType::IPV4);
        }
        if (res.has_value() ||
            !IOError::contains(res.error().code(), kOpenFailed) ||
            (res.error().code() >> 32) != ENOMEM) {
            std::cerr << "[T252][KRN3-02] AsyncTcpSocket::create OOM did not return kOpenFailed/ENOMEM\n";
            return false;
        }
        errno = 0;
        if (::fcntl(probed_fd, F_GETFD) != -1 || errno != EBADF) {
            std::cerr << "[T252][KRN3-02] AsyncTcpSocket::create leaked fd=" << probed_fd << " on OOM\n";
            return false;
        }
    }

    // 4) AsyncUdpSocket::create(IPType::IPV4) under OOM still returns IOError(kOpenFailed, ENOMEM) without FD leak
    {
        const int probed_fd = probe_next_fd();
        if (probed_fd < 0) {
            std::cerr << "[T252][KRN3-02] failed to probe next fd for AsyncUdpSocket::create\n";
            return false;
        }
        std::expected<AsyncUdpSocket, IOError> res = std::unexpected(IOError(kNotReady, 0));
        {
            ScopedOomGuard guard(0);
            res = AsyncUdpSocket::create(IPType::IPV4);
        }
        if (res.has_value() ||
            !IOError::contains(res.error().code(), kOpenFailed) ||
            (res.error().code() >> 32) != ENOMEM) {
            std::cerr << "[T252][KRN3-02] AsyncUdpSocket::create OOM did not return kOpenFailed/ENOMEM\n";
            return false;
        }
        errno = 0;
        if (::fcntl(probed_fd, F_GETFD) != -1 || errno != EBADF) {
            std::cerr << "[T252][KRN3-02] AsyncUdpSocket::create leaked fd=" << probed_fd << " on OOM\n";
            return false;
        }
    }

    return true;
}

// ---------- KRN4-02 helpers ----------

bool test_krn4_02_async_file_watcher_aio_ctor_oom()
{
#if defined(USE_IOURING) || defined(USE_EPOLL)
    auto probe_next_fd = []() -> int {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            (void)::close(fd);
        }
        return fd;
    };
#endif

#if defined(USE_KQUEUE) || defined(USE_IOURING)
    // 1) AsyncFile() under OOM
    {
        try {
            std::optional<AsyncFile> file;
            {
                ScopedOomGuard guard(0);
                file.emplace();
            }
            if (file->get_controller() != nullptr || file->handle() != GHandle::invalid()) {
                std::cerr << "[T252][KRN4-02] AsyncFile() OOM left non-null controller or valid handle\n";
                return false;
            }
            auto sz = file->size();
            if (sz.has_value() || !IOError::contains(sz.error().code(), kClosed)) {
                std::cerr << "[T252][KRN4-02] AsyncFile::size() after ctor OOM did not return kClosed\n";
                return false;
            }
            auto synced = file->sync();
            if (synced.has_value() || !IOError::contains(synced.error().code(), kClosed)) {
                std::cerr << "[T252][KRN4-02] AsyncFile::sync() after ctor OOM did not return kClosed\n";
                return false;
            }
            std::expected<void, IOError> opened = std::unexpected(IOError(kNotReady, 0));
            {
                ScopedOomGuard guard(0);
                opened = file->open("/tmp/galay_krn4_02_nonexistent", FileOpenMode::Read);
            }
            if (opened.has_value() ||
                !IOError::contains(opened.error().code(), kOpenFailed) ||
                (opened.error().code() >> 32) != ENOMEM) {
                std::cerr << "[T252][KRN4-02] AsyncFile::open() under OOM did not return kOpenFailed/ENOMEM\n";
                return false;
            }
        } catch (...) {
            std::cerr << "[T252][KRN4-02] AsyncFile() leaked exception on OOM\n";
            return false;
        }
    }
#endif

#ifdef USE_EPOLL
    // 2) AsyncAio(int) under OOM
    {
        try {
            std::optional<AsyncAio> aio;
            {
                ScopedOomGuard guard(0);
                aio.emplace(8);
            }
            if (aio->get_controller() != nullptr ||
                aio->is_valid() ||
                aio->handle() != GHandle::invalid()) {
                std::cerr << "[T252][KRN4-02] AsyncAio(8) OOM left non-null controller or valid handle\n";
                return false;
            }
            auto sz = aio->size();
            if (sz.has_value() || !IOError::contains(sz.error().code(), kClosed)) {
                std::cerr << "[T252][KRN4-02] AsyncAio::size() after ctor OOM did not return kClosed\n";
                return false;
            }
            auto synced = aio->sync();
            if (synced.has_value() || !IOError::contains(synced.error().code(), kClosed)) {
                std::cerr << "[T252][KRN4-02] AsyncAio::sync() after ctor OOM did not return kClosed\n";
                return false;
            }
            auto opened = aio->open("/tmp/galay_krn4_02_nonexistent", AioOpenMode::Read);
            if (opened.has_value() ||
                !IOError::contains(opened.error().code(), kClosed) ||
                (opened.error().code() >> 32) != EBADF) {
                std::cerr << "[T252][KRN4-02] AsyncAio::open() after ctor OOM did not return kClosed/EBADF\n";
                return false;
            }
        } catch (...) {
            std::cerr << "[T252][KRN4-02] AsyncAio(8) leaked exception on OOM\n";
            return false;
        }
    }
#endif

#if defined(USE_IOURING) || defined(USE_EPOLL) || defined(USE_KQUEUE)
    // 3) AsyncFileWatcher() under OOM on m_controller (0), std::deque map (1), and std::deque node (2)
    {
#if defined(__GLIBCXX__)
        constexpr int kMaxFailAfter = 2;
#else
        constexpr int kMaxFailAfter = 0;
#endif
        for (int fail_after = 0; fail_after <= kMaxFailAfter; ++fail_after) {
#if defined(USE_IOURING) || defined(USE_EPOLL)
            const int probed_fd = probe_next_fd();
            if (probed_fd < 0) {
                std::cerr << "[T252][KRN4-02] failed to probe next fd for AsyncFileWatcher\n";
                return false;
            }
#endif
            try {
                std::optional<AsyncFileWatcher> watcher;
                {
                    ScopedOomGuard guard(fail_after);
                    watcher.emplace();
                }
                if (watcher->get_controller() != nullptr ||
                    watcher->is_valid() ||
                    watcher->fd() != -1) {
                    std::cerr << "[T252][KRN4-02] AsyncFileWatcher() OOM (fail_after=" << fail_after
                              << ") left invalid state\n";
                    return false;
                }
                auto added = watcher->add_watch("/tmp", FileWatchEvent::Modify);
                if (added.has_value() ||
                    !IOError::contains(added.error().code(), kOpenFailed) ||
                    (added.error().code() >> 32) != EBADF) {
                    std::cerr << "[T252][KRN4-02] AsyncFileWatcher::add_watch() after OOM (fail_after="
                              << fail_after << ") did not return kOpenFailed/EBADF\n";
                    return false;
                }
                auto watch_aw = watcher->watch();
                (void)watch_aw;
            } catch (...) {
                std::cerr << "[T252][KRN4-02] AsyncFileWatcher() leaked exception on OOM (fail_after="
                          << fail_after << ")\n";
                return false;
            }
#if defined(USE_IOURING) || defined(USE_EPOLL)
            errno = 0;
            if (::fcntl(probed_fd, F_GETFD) != -1 || errno != EBADF) {
                std::cerr << "[T252][KRN4-02] AsyncFileWatcher() leaked inotify fd=" << probed_fd
                          << " on OOM (fail_after=" << fail_after << ")\n";
                return false;
            }
#endif
        }
    }
#endif

    return true;
}

#ifdef USE_EPOLL
// ---------- KRN4-03 helpers ----------

bool test_krn4_03_async_aio_pre_rw_oom()
{
    alignas(512) char buf[512]{};

    auto expect_commit_enomem_zero_alloc = [](AsyncAio& aio, const char* label) -> bool {
        try {
            std::optional<AioCommitAwaitable> aw;
            {
                ScopedOomGuard guard(0);
                aw.emplace(aio.commit());
            }
            if (!aw->await_ready()) {
                std::cerr << "[T252][KRN4-03] " << label << ": expected await_ready() == true\n";
                return false;
            }
            auto res = aw->await_resume();
            if (res.has_value() ||
                !IOError::contains(res.error().code(), kNotReady) ||
                (res.error().code() >> 32) != ENOMEM) {
                std::cerr << "[T252][KRN4-03] " << label << ": expected kNotReady/ENOMEM\n";
                return false;
            }
        } catch (...) {
            std::cerr << "[T252][KRN4-03] " << label << ": unexpected exception\n";
            return false;
        }
        return true;
    };

    auto expect_commit_empty_ok = [](AsyncAio& aio, const char* label) -> bool {
        auto aw = aio.commit();
        if (!aw.await_ready()) {
            std::cerr << "[T252][KRN4-03] " << label << ": expected empty commit await_ready() == true\n";
            return false;
        }
        auto res = aw.await_resume();
        if (!res.has_value() || !res->empty()) {
            std::cerr << "[T252][KRN4-03] " << label << ": expected empty success from commit()\n";
            return false;
        }
        return true;
    };

    // 1) pre_read() OOM swallows bad_alloc, skips further enqueue while latched, commit() returns ENOMEM without heap alloc, and clears error
    {
        AsyncAio aio(8);
        try {
            ScopedOomGuard guard(0);
            aio.pre_read(buf, sizeof(buf), 0);
        } catch (...) {
            std::cerr << "[T252][KRN4-03] pre_read() leaked exception on OOM\n";
            return false;
        }
        // Further enqueue while m_pending_error != 0 must be skipped
        aio.pre_read(buf, sizeof(buf), 512);
        aio.pre_write(buf, sizeof(buf), 1024);

        if (!expect_commit_enomem_zero_alloc(aio, "pre_read OOM")) {
            return false;
        }
        if (!expect_commit_empty_ok(aio, "post-commit clear")) {
            return false;
        }
    }

    // 2) pre_write() OOM after partial enqueue discards partial pending_cbs and returns ENOMEM
    {
        AsyncAio aio(8);
        aio.pre_write(buf, sizeof(buf), 0);
        try {
            ScopedOomGuard guard(0);
            aio.pre_write(buf, sizeof(buf), 512);
        } catch (...) {
            std::cerr << "[T252][KRN4-03] pre_write() leaked exception on OOM\n";
            return false;
        }
        if (!expect_commit_enomem_zero_alloc(aio, "pre_write partial OOM")) {
            return false;
        }
        if (!expect_commit_empty_ok(aio, "post-partial-commit clear")) {
            return false;
        }
    }

    // 3) pre_read_batch() and pre_write_batch() OOM
    {
        const std::vector<std::tuple<char*, size_t, off_t>> reads{
            {buf, sizeof(buf), 0},
            {buf, sizeof(buf), 512},
        };
        AsyncAio aio_r(8);
        try {
            ScopedOomGuard guard(0);
            aio_r.pre_read_batch(reads);
        } catch (...) {
            std::cerr << "[T252][KRN4-03] pre_read_batch() leaked exception on OOM\n";
            return false;
        }
        if (!expect_commit_enomem_zero_alloc(aio_r, "pre_read_batch OOM")) {
            return false;
        }

        const std::vector<std::tuple<const char*, size_t, off_t>> writes{
            {buf, sizeof(buf), 0},
            {buf, sizeof(buf), 512},
        };
        AsyncAio aio_w(8);
        try {
            ScopedOomGuard guard(0);
            aio_w.pre_write_batch(writes);
        } catch (...) {
            std::cerr << "[T252][KRN4-03] pre_write_batch() leaked exception on OOM\n";
            return false;
        }
        if (!expect_commit_enomem_zero_alloc(aio_w, "pre_write_batch OOM")) {
            return false;
        }
    }

    // 4) clear() and close() reset m_pending_error
    {
        AsyncAio aio_clear(8);
        {
            ScopedOomGuard guard(0);
            aio_clear.pre_read(buf, sizeof(buf), 0);
        }
        aio_clear.clear();
        if (!expect_commit_empty_ok(aio_clear, "after clear()")) {
            return false;
        }

        AsyncAio aio_close(8);
        {
            ScopedOomGuard guard(0);
            aio_close.pre_write(buf, sizeof(buf), 0);
        }
        aio_close.close();
        if (!expect_commit_empty_ok(aio_close, "after close()")) {
            return false;
        }
    }

    // 5) Move-construction and move-assignment transfer m_pending_error and clear moved-from state
    {
        AsyncAio src1(8);
        {
            ScopedOomGuard guard(0);
            src1.pre_read(buf, sizeof(buf), 0);
        }
        AsyncAio dst1(std::move(src1));
        if (!expect_commit_empty_ok(src1, "moved-from after move ctor")) {
            return false;
        }
        if (!expect_commit_enomem_zero_alloc(dst1, "destination after move ctor")) {
            return false;
        }

        AsyncAio src2(8);
        {
            ScopedOomGuard guard(0);
            src2.pre_write(buf, sizeof(buf), 0);
        }
        AsyncAio dst2(8);
        dst2 = std::move(src2);
        if (!expect_commit_empty_ok(src2, "moved-from after move assign")) {
            return false;
        }
        if (!expect_commit_enomem_zero_alloc(dst2, "destination after move assign")) {
            return false;
        }
    }

    return true;
}
#endif

} // namespace

void* operator new(std::size_t size)
{
    if (should_fail_alloc()) {
        throw std::bad_alloc();
    }
    if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
        return ptr;
    }
    throw std::bad_alloc();
}

void* operator new[](std::size_t size)
{
    return ::operator new(size);
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
    if (should_fail_alloc()) {
        throw std::bad_alloc();
    }
    if (void* ptr = alloc_aligned_impl(size, static_cast<std::size_t>(alignment))) {
        return ptr;
    }
    throw std::bad_alloc();
}

void* operator new[](std::size_t size, std::align_val_t alignment)
{
    return ::operator new(size, alignment);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    if (should_fail_alloc()) {
        return nullptr;
    }
    return std::malloc(size == 0 ? 1 : size);
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept
{
    return ::operator new(size, std::nothrow);
}

void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    if (should_fail_alloc()) {
        return nullptr;
    }
    return alloc_aligned_impl(size, static_cast<std::size_t>(alignment));
}

void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    return ::operator new(size, alignment, std::nothrow);
}

void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete[](void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }

int main()
{
    if (!test_krn2_01_dns_submit_oom()) {
        return 1;
    }
#if defined(USE_EPOLL) || defined(USE_IOURING)
    if (!test_krn2_02_inotify_parse_oom()) {
        return 1;
    }
#endif
    if (!test_krn2_03_accept_close_oom()) {
        return 1;
    }
    if (!test_krn2_04_spawn_blocking_oom()) {
        return 1;
    }
    if (!test_krn2_05_slow_dns_connect_exception_publishes()) {
        return 1;
    }
    if (!test_krn2_07_timeout_accept_sleep_oom()) {
        return 1;
    }
    if (!test_krn2_08_when_all_when_any_oom()) {
        return 1;
    }
    if (!test_krn2_11_cancellation_source_oom()) {
        return 1;
    }
    if (!test_krn3_01_timer_pool_init_oom()) {
        return 1;
    }
    if (!test_krn3_02_socket_ctor_oom_no_fd_leak()) {
        return 1;
    }
    if (!test_krn4_02_async_file_watcher_aio_ctor_oom()) {
        return 1;
    }
#ifdef USE_EPOLL
    if (!test_krn4_03_async_aio_pre_rw_oom()) {
        return 1;
    }
#endif

    std::cout << "t252_round2_oom_boundaries PASSED\n";
    return 0;
}
