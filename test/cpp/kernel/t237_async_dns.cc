/**
 * @file t237_async_dns.cc
 * @brief 验证 resolve_host_sync 与 async_resolve_host 的字面量零系统调用、缓存命中与非阻塞解析。
 */

#include <galay/cpp/galay-kernel/async/async_dns.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/when_all.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <new>
#include <string>
#include <thread>
#include <unistd.h>

using namespace galay::kernel;
using namespace std::chrono_literals;

namespace
{

thread_local bool g_count_dns_allocs = false;
std::atomic<size_t> g_dns_alloc_count{0};

bool verify_sync_literals_and_localhost()
{
    auto v4 = resolve_host_sync("127.0.0.1", 8080, IPType::AUTO);
    if (!v4 || v4->is_ipv6() || v4->ip() != "127.0.0.1" || v4->port() != 8080) {
        std::cerr << "[T237] IPv4 literal resolution failed\n";
        return false;
    }

    auto v4_mismatch = resolve_host_sync("127.0.0.1", 8080, IPType::IPV6);
    if (v4_mismatch.has_value()) {
        std::cerr << "[T237] IPv4 literal with IPV6 hint should fail\n";
        return false;
    }

    auto v6_bracketed = resolve_host_sync("[::1]", 9090, IPType::AUTO);
    if (!v6_bracketed || !v6_bracketed->is_ipv6() ||
        v6_bracketed->ip() != "::1" || v6_bracketed->port() != 9090) {
        std::cerr << "[T237] bracketed IPv6 literal resolution failed\n";
        return false;
    }

    auto v6_plain = resolve_host_sync("::1", 9091, IPType::IPV6);
    if (!v6_plain || !v6_plain->is_ipv6() ||
        v6_plain->ip() != "::1" || v6_plain->port() != 9091) {
        std::cerr << "[T237] plain IPv6 literal resolution failed\n";
        return false;
    }

    auto lo_auto = resolve_host_sync("localhost", 3306, IPType::AUTO);
    if (!lo_auto || lo_auto->is_ipv6() || lo_auto->ip() != "127.0.0.1" ||
        lo_auto->port() != 3306) {
        std::cerr << "[T237] localhost AUTO resolution failed\n";
        return false;
    }

    auto fast = async_resolve_host("LoCaLhOsT.", 5432, IPType::IPV6);
    if (!fast.await_ready()) {
        std::cerr << "[T237] absolute localhost must not depend on the system resolver\n";
        return false;
    }
    const auto loopback = fast.await_resume();
    if (!loopback || loopback->ip() != "::1" || loopback->port() != 5432) return false;

    auto lo_v6 = resolve_host_sync("LOCALHOST.", 5432, IPType::IPV6);
    if (!lo_v6 || !lo_v6->is_ipv6() || lo_v6->ip() != "::1" ||
        lo_v6->port() != 5432) {
        std::cerr << "[T237] LOCALHOST. IPV6 resolution failed\n";
        return false;
    }

    auto empty_err = resolve_host_sync("", 80, IPType::AUTO);
    if (empty_err.has_value() || !IOError::contains(empty_err.error().code(), kParamInvalid)) {
        std::cerr << "[T237] empty host should return kParamInvalid\n";
        return false;
    }

    return true;
}

bool verify_zero_alloc_await_ready_and_cache_hit()
{
    g_dns_alloc_count.store(0, std::memory_order_relaxed);
    g_count_dns_allocs = true;

    auto v4_aw = async_resolve_host("10.20.30.40", 6379, IPType::AUTO);
    const bool v4_ready = v4_aw.await_ready();
    auto v4_res = v4_aw.await_resume();

    auto v6_aw = async_resolve_host("[::1]", 6380, IPType::AUTO);
    const bool v6_ready = v6_aw.await_ready();
    auto v6_res = v6_aw.await_resume();

    auto lo_aw = async_resolve_host("localhost", 6381, IPType::AUTO);
    const bool lo_ready = lo_aw.await_ready();
    auto lo_res = lo_aw.await_resume();

    g_count_dns_allocs = false;
    const size_t fast_allocs = g_dns_alloc_count.load(std::memory_order_relaxed);

    if (!v4_ready || !v4_res || v4_res->ip() != "10.20.30.40" ||
        !v6_ready || !v6_res || v6_res->ip() != "::1" ||
        !lo_ready || !lo_res || lo_res->ip() != "127.0.0.1") {
        std::cerr << "[T237] fast-path await_ready() resolution failed\n";
        return false;
    }
    if (fast_allocs != 0) {
        std::cerr << "[T237] expected 0 heap allocations on literal/localhost await_ready, got "
                  << fast_allocs << "\n";
        return false;
    }

    // Resolve local machine hostname (if resolvable in /etc/hosts) to populate TTL cache
    // and verify subsequent async_resolve_host hits cache with await_ready() == true and 0 allocs.
    char hostname_buf[256]{};
    if (::gethostname(hostname_buf, sizeof(hostname_buf) - 1) == 0 && hostname_buf[0] != '\0') {
        const std::string local_name(hostname_buf);
        auto warm = resolve_host_sync(local_name, 7000, IPType::AUTO);
        if (warm.has_value()) {
            g_dns_alloc_count.store(0, std::memory_order_relaxed);
            g_count_dns_allocs = true;
            auto cached_aw = async_resolve_host(local_name, 7001, IPType::AUTO);
            const bool cached_ready = cached_aw.await_ready();
            auto cached_res = cached_aw.await_resume();
            g_count_dns_allocs = false;
            const size_t cache_allocs = g_dns_alloc_count.load(std::memory_order_relaxed);
            if (!cached_ready || !cached_res || cached_res->port() != 7001) {
                std::cerr << "[T237] expected DNS TTL cache hit in await_ready()\n";
                return false;
            }
            if (cache_allocs != 0) {
                std::cerr << "[T237] expected 0 heap allocations on DNS cache hit, got "
                          << cache_allocs << "\n";
                return false;
            }
        }
    }

    return true;
}

Task<bool> tick_during_resolution(std::atomic<int>& ticks)
{
    for (int i = 0; i < 3; ++i) {
        co_await sleep(1ms);
        ticks.fetch_add(1, std::memory_order_relaxed);
    }
    co_return true;
}

Task<bool> resolve_on_runtime()
{
    auto ok_v4 = co_await async_resolve_host("127.0.0.1", 8088, IPType::IPV4);
    if (!ok_v4 || ok_v4->port() != 8088) {
        co_return false;
    }
    // An empty label exercises the executor without querying an external DNS server.
    auto bad = co_await async_resolve_host(
        "bad..runtime", 80, IPType::AUTO);
    co_return !bad.has_value();
}

Task<void> resolve_without_runtime(std::atomic<bool>& done, std::atomic<bool>& passed)
{
    // Clear current_runtime() to exercise standalone IOScheduler fallback BlockingExecutor.
    detail::CurrentRuntimeScope clear_rt(nullptr);
    auto bad = co_await async_resolve_host(
        "bad..standalone", 443, IPType::AUTO);
    passed.store(!bad.has_value(), std::memory_order_release);
    done.store(true, std::memory_order_release);
}

Task<bool> verify_runtime_and_nonblocking_io_resolution()
{
    std::atomic<int> ticks{0};

    auto [t_res, r_res] = co_await when_all(tick_during_resolution(ticks), resolve_on_runtime());
    co_return t_res.has_value() && *t_res &&
              r_res.has_value() && *r_res &&
              ticks.load(std::memory_order_relaxed) == 3;
}

bool verify_standalone_io_scheduler_fallback()
{
    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        return false;
    }
    auto* sched = rt.get_next_io_scheduler();
    std::atomic<bool> done{false};
    std::atomic<bool> passed{false};

    Task<void> task = resolve_without_runtime(done, passed);
    TaskRef ref = detail::TaskAccess::detach_task(std::move(task));
    detail::set_task_scheduler(ref, sched);
    if (!sched->schedule(ref)) {
        rt.stop();
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!done.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(2ms);
    }
    rt.stop();
    return done.load(std::memory_order_acquire) && passed.load(std::memory_order_acquire);
}

struct MockSlowDnsClient
{
    MockSlowDnsClient() = default;
    MockSlowDnsClient(IOScheduler* sched, std::atomic<int>* closed_counter, int id_val) noexcept
        : m_scheduler(sched)
        , m_closed_counter(closed_counter)
        , m_id(id_val)
    {
    }
    MockSlowDnsClient(MockSlowDnsClient&& other) noexcept
        : m_scheduler(std::exchange(other.m_scheduler, nullptr))
        , m_closed_counter(std::exchange(other.m_closed_counter, nullptr))
        , m_id(std::exchange(other.m_id, 0))
    {
    }
    MockSlowDnsClient& operator=(MockSlowDnsClient&& other) noexcept
    {
        if (this != &other) {
            m_scheduler = std::exchange(other.m_scheduler, nullptr);
            m_closed_counter = std::exchange(other.m_closed_counter, nullptr);
            m_id = std::exchange(other.m_id, 0);
        }
        return *this;
    }

    IOScheduler* scheduler() const noexcept { return m_scheduler; }

    Task<std::expected<void, IOError>> close()
    {
        if (m_closed_counter != nullptr) {
            m_closed_counter->fetch_add(1, std::memory_order_acq_rel);
        }
        co_return std::expected<void, IOError>{};
    }

    IOScheduler* m_scheduler = nullptr;
    std::atomic<int>* m_closed_counter = nullptr;
    int m_id = 0;
};

bool verify_slow_dns_bridge_race()
{
    using Result = std::expected<int, IOError>;
    using Bridge = detail::SlowDnsConnectBridge<MockSlowDnsClient, Result>;

    // A late DNS result must leave the winning timeout free to wake its caller.
    {
        auto bridge = std::make_shared<Bridge>();
        auto timer = TimeoutTimer::create(50ms);
        bridge->timeout_timer = timer;
        auto candidate = std::make_unique<MockSlowDnsClient>();
        timer->mark_timeout_without_wake();
        if (bridge->try_publish(candidate, Result(1)) || !candidate ||
            !bridge->is_pending() || !timer->completion_waker().request_wake()) {
            std::cerr << "[T237] late DNS result displaced the winning timeout\n";
            return false;
        }
        Bridge::cancel(bridge);
    }

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        std::cerr << "[T237] failed to start runtime for R2-01 slow DNS bridge race test\n";
        return false;
    }
    auto* sched = rt.get_next_io_scheduler();

    std::atomic<int> closed_count{0};
    int transferred_count = 0;
    constexpr int kRounds = 200;

    for (int i = 0; i < kRounds; ++i) {
        auto bridge = std::make_shared<Bridge>();
        auto timer = TimeoutTimer::create(50ms);
        bridge->timeout_timer = timer;

        std::atomic<bool> go{false};
        std::thread publisher([bridge, sched, &closed_count, &go, i]() {
            while (!go.load(std::memory_order_acquire)) {
                detail::slow_dns_spin_pause();
            }
            if (bridge->timeout_timer != nullptr) {
                (void)bridge->timeout_timer->get_delay();
            }
            auto candidate = std::make_unique<MockSlowDnsClient>(sched, &closed_count, i + 1);
            if (!bridge->try_publish(candidate, Result(i + 1)) && candidate != nullptr) {
                closed_count.fetch_add(1, std::memory_order_acq_rel);
            }
        });

        auto caller_slot = bridge;
        MockSlowDnsClient target;
        MockSlowDnsClient* target_ptr = &target;

        go.store(true, std::memory_order_release);
        if ((i & 1) == 0) {
            Bridge::cancel(caller_slot);
        } else {
            auto res = Bridge::consume_on_resume(
                caller_slot,
                target_ptr,
                Result(std::unexpected(IOError(kTimeout, 0))));
            if (res.has_value() && target.m_id == i + 1) {
                ++transferred_count;
            }
        }
        publisher.join();
    }

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (closed_count.load(std::memory_order_acquire) + transferred_count < kRounds &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(2ms);
    }
    rt.stop();

    const int accounted = closed_count.load(std::memory_order_acquire) + transferred_count;
    if (accounted != kRounds) {
        std::cerr << "[T237] R2-01 slow DNS bridge race leaked clients: accounted="
                  << accounted << " expected=" << kRounds << "\n";
        return false;
    }
    return true;
}

} // namespace

void* operator new(std::size_t size)
{
    if (g_count_dns_allocs) {
        g_dns_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
        return ptr;
    }
    std::abort();
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
    if (g_count_dns_allocs) {
        g_dns_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    const size_t align_val = static_cast<size_t>(alignment);
    const size_t effective_align = align_val < sizeof(void*) ? sizeof(void*) : align_val;
    const size_t rounded = ((size == 0 ? 1 : size) + effective_align - 1) & ~(effective_align - 1);
    if (void* ptr = std::aligned_alloc(effective_align, rounded)) {
        return ptr;
    }
    std::abort();
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    return ::operator new(size);
}

void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    return ::operator new(size, alignment);
}

void* operator new[](std::size_t size) { return ::operator new(size); }
void* operator new[](std::size_t size, std::align_val_t alignment) { return ::operator new(size, alignment); }
void* operator new[](std::size_t size, const std::nothrow_t& tag) noexcept { return ::operator new(size, tag); }
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t& tag) noexcept { return ::operator new(size, alignment, tag); }

void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }

int main()
{
    if (!verify_sync_literals_and_localhost() ||
        !verify_zero_alloc_await_ready_and_cache_hit() ||
        !verify_standalone_io_scheduler_fallback() ||
        !verify_slow_dns_bridge_race()) {
        return 1;
    }

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        return 1;
    }
    auto res = rt.block_on_io(verify_runtime_and_nonblocking_io_resolution());
    rt.stop();
    if (!res || !*res) {
        std::cerr << "[T237] runtime async DNS resolution check failed\n";
        return 1;
    }

    std::cout << "t237_async_dns PASSED\n";
    return 0;
}
