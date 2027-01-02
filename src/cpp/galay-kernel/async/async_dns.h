/**
 * @file async_dns.h
 * @brief 零分配快路径 + 阻塞线程池卸载的异步 DNS / Host 解析器
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 提供：
 * - `resolve_host_sync`：支持 `[...]` IPv6 字面量剥离、`"localhost"`（含尾点、大小写变体）零系统调用直返、
 *   `inet_pton` IPv4/IPv6 字面量零系统调用解析、256 槽无锁 TTL DNS 缓存与 `::getaddrinfo` 回退。
 * - `async_resolve_host`：返回轻量 `DnsResolveAwaitable`；命中字面量、`"localhost"` 或
 *   TTL 缓存时 `await_ready() == true`（0 挂起、0 堆分配），仅在缓存未命中时卸载到
 *   `BlockingExecutor` 并通过 `Waker` 恢复协程，绝不阻塞 `IOScheduler` 线程。
 */

#ifndef GALAY_KERNEL_ASYNC_DNS_H
#define GALAY_KERNEL_ASYNC_DNS_H

#include "../common/error.h"
#include "../common/host.hpp"
#include "../core/io_scheduler.hpp"
#include "../core/task.h"
#include "../core/timeout.hpp"
#include "../core/waker.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

namespace galay::kernel
{

namespace detail
{

struct DnsAsyncState
{
    static constexpr uint8_t kPending = 0;
    static constexpr uint8_t kCompleting = 1;
    static constexpr uint8_t kCompleted = 2;
    static constexpr uint8_t kCancelled = 3;

    std::atomic<uint8_t> state{kPending};
    Waker waker{};
    TimeoutTimer::ptr timeout_timer{};
    std::expected<Host, IOError> result{std::unexpected(IOError(kNotReady, 0))};
};

bool try_resolve_host_fast(std::string_view host,
                           uint16_t port,
                           IPType hint,
                           std::expected<Host, IOError>& out) noexcept;

bool submit_dns_resolve_task(std::string_view host,
                             uint16_t port,
                             IPType hint,
                             Runtime* task_runtime,
                             std::shared_ptr<DnsAsyncState> state) noexcept;

void cancel_dns_async_state(const std::shared_ptr<DnsAsyncState>& state) noexcept;

void clear_dns_cache() noexcept;

} // namespace detail

/**
 * @brief 同步解析主机名或 IP 字面量为 `Host`
 * @param host 主机名、IPv4 字面量、IPv6 字面量（可选 `[...]`）或 `"localhost"`
 * @param port 主机字节序端口
 * @param hint 期望协议栈类型（默认 `IPType::AUTO`）
 * @return 成功返回 `Host`，失败返回 `IOError`
 */
[[nodiscard]] std::expected<Host, IOError> resolve_host_sync(
    std::string_view host,
    uint16_t port,
    IPType hint = IPType::AUTO) noexcept;

/**
 * @brief 异步主机解析等待体
 * @details 命中 IP 字面量、`"localhost"` 或进程内无锁 TTL 缓存时，`await_ready()`
 *          直接同步返回 `true`（零协程挂起、零堆分配）；未命中时提交至阻塞执行器。
 */
class DnsResolveAwaitable : public TimeoutMethods<DnsResolveAwaitable>
{
public:
    static constexpr size_t kMaxHostBytes = 255;

    DnsResolveAwaitable(std::string_view host, uint16_t port, IPType hint) noexcept
        : m_port(port)
        , m_hint(hint)
    {
        if (host.size() > kMaxHostBytes) {
            m_overflow = true;
            m_resolved = true;
            m_result = std::unexpected(IOError(kParamInvalid, 0));
            return;
        }
        if (!host.empty()) {
            std::memcpy(m_host_buf, host.data(), host.size());
        }
        m_host_len = static_cast<uint8_t>(host.size());
    }

    DnsResolveAwaitable(const DnsResolveAwaitable&) = delete;
    DnsResolveAwaitable& operator=(const DnsResolveAwaitable&) = delete;

    DnsResolveAwaitable(DnsResolveAwaitable&& other) noexcept
        : m_port(other.m_port)
        , m_hint(other.m_hint)
        , m_host_len(other.m_host_len)
        , m_resolved(other.m_resolved)
        , m_overflow(other.m_overflow)
        , m_result(std::move(other.m_result))
        , m_timeout_timer(std::move(other.m_timeout_timer))
        , m_async_state(std::move(other.m_async_state))
    {
        if (m_host_len > 0) {
            std::memcpy(m_host_buf, other.m_host_buf, m_host_len);
        }
        other.m_resolved = true;
    }

    DnsResolveAwaitable& operator=(DnsResolveAwaitable&& other) noexcept
    {
        if (this != &other) {
            cancel_in_flight();
            m_port = other.m_port;
            m_hint = other.m_hint;
            m_host_len = other.m_host_len;
            m_resolved = other.m_resolved;
            m_overflow = other.m_overflow;
            m_result = std::move(other.m_result);
            m_timeout_timer = std::move(other.m_timeout_timer);
            m_async_state = std::move(other.m_async_state);
            if (m_host_len > 0) {
                std::memcpy(m_host_buf, other.m_host_buf, m_host_len);
            }
            other.m_resolved = true;
        }
        return *this;
    }

    ~DnsResolveAwaitable() noexcept
    {
        cancel_in_flight();
    }

    bool await_ready() noexcept
    {
        if (m_resolved) {
            return true;
        }
        if (detail::try_resolve_host_fast(host_view(), m_port, m_hint, m_result)) {
            m_resolved = true;
            return true;
        }
        return false;
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
    {
        if (m_resolved) {
            return false;
        }
        if (detail::try_resolve_host_fast(host_view(), m_port, m_hint, m_result)) {
            m_resolved = true;
            return false;
        }

        std::shared_ptr<detail::DnsAsyncState> state;
        try {
            state = std::make_shared<detail::DnsAsyncState>();
        } catch (...) {
            m_result = std::unexpected(IOError(kOutOfMemory, ENOMEM));
            m_resolved = true;
            return false;
        }

        Waker waker(handle);
        if (waker.get_scheduler() == nullptr) {
            m_result = std::unexpected(IOError(kNotRunningOnIOScheduler, 0));
            m_resolved = true;
            return false;
        }

        Runtime* task_runtime = nullptr;
        if constexpr (requires(const Promise& p) { p.task_ref_view(); }) {
            if (auto* ts = handle.promise().task_ref_view().state(); ts != nullptr) {
                task_runtime = ts->m_runtime;
            }
        }

        state->waker = std::move(waker);
        state->timeout_timer = m_timeout_timer;
        m_async_state = state;

        if (!detail::submit_dns_resolve_task(
                host_view(), m_port, m_hint, task_runtime, std::move(state))) {
            m_async_state.reset();
            m_result = std::unexpected(IOError(kNotReady, 0));
            m_resolved = true;
            return false;
        }
        return true;
    }

    std::expected<Host, IOError> await_resume() noexcept
    {
        if (auto state = std::move(m_async_state)) {
            const uint8_t st = state->state.load(std::memory_order_acquire);
            if (st == detail::DnsAsyncState::kCompleted) {
                return std::move(state->result);
            }
            detail::cancel_dns_async_state(state);
            if (state->state.load(std::memory_order_acquire) == detail::DnsAsyncState::kCompleted &&
                !m_timed_out) {
                return std::move(state->result);
            }
        }
        return m_result;
    }

    void bind_timeout_timer(const TimeoutTimer::ptr& timer) noexcept
    {
        m_timeout_timer = timer;
    }

    void set_timeout() noexcept
    {
        m_timed_out = true;
        cancel_in_flight();
        m_result = std::unexpected(IOError(kTimeout, 0));
    }

private:
    std::string_view host_view() const noexcept
    {
        return std::string_view(m_host_buf, m_host_len);
    }

    void cancel_in_flight() noexcept
    {
        if (m_async_state) {
            detail::cancel_dns_async_state(m_async_state);
            m_async_state.reset();
        }
    }

    char m_host_buf[kMaxHostBytes + 1]{};
    uint16_t m_port = 0;
    IPType m_hint = IPType::AUTO;
    uint8_t m_host_len = 0;
    bool m_resolved = false;
    bool m_overflow = false;
    bool m_timed_out = false;
    std::expected<Host, IOError> m_result{std::unexpected(IOError(kNotReady, 0))};
    TimeoutTimer::ptr m_timeout_timer{};
    std::shared_ptr<detail::DnsAsyncState> m_async_state{};
};

/**
 * @brief 异步解析主机名或 IP 字面量为 `Host`
 * @param host 主机名、IPv4 字面量、IPv6 字面量（可选 `[...]`）或 `"localhost"`
 * @param port 主机字节序端口
 * @param hint 期望协议栈类型（默认 `IPType::AUTO`）
 * @return `DnsResolveAwaitable`
 */
[[nodiscard]] inline DnsResolveAwaitable async_resolve_host(
    std::string_view host,
    uint16_t port,
    IPType hint = IPType::AUTO) noexcept
{
    return DnsResolveAwaitable(host, port, hint);
}

namespace detail
{

inline void slow_dns_spin_pause() noexcept
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield" ::: "memory");
#endif
}

/**
 * @brief 冷 DNS 主机名解析与异步协议握手的共享交接桥（支持 WithTimeout 共享 TimeoutTimer 仲裁）。
 */
template <typename ClientT, typename ResultT>
struct SlowDnsConnectBridge
{
    static constexpr uint8_t kPending = 0;
    static constexpr uint8_t kCompleting = 1;
    static constexpr uint8_t kCompleted = 2;
    static constexpr uint8_t kCancelled = 3;

    std::atomic<uint8_t> state{kPending};
    DeferredWaker waker{};
    TimeoutTimer::ptr timeout_timer{};
    // Only the DNS scheduler touches the handshake socket, including an owner-side close.
    std::unique_ptr<ClientT> connecting_client;
    std::unique_ptr<ClientT> connected_client;
    std::optional<ResultT> result;

    [[nodiscard]] bool is_pending() const noexcept
    {
        const uint8_t st = state.load(std::memory_order_acquire);
        return st == kPending || st == kCompleting;
    }

    [[nodiscard]] bool can_connect() const noexcept
    {
        return state.load(std::memory_order_acquire) == kPending &&
               (!timeout_timer || !timeout_timer->timeouted());
    }

    [[nodiscard]] bool arm_suspend() noexcept
    {
        return timeout_timer != nullptr ? true : waker.arm();
    }

    [[nodiscard]] bool try_publish(std::unique_ptr<ClientT>& candidate_client,
                                   ResultT outcome) noexcept
    {
        uint8_t expected = kPending;
        if (!state.compare_exchange_strong(
                expected,
                kCompleting,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return false;
        }

        if (timeout_timer != nullptr) {
            if (!timeout_timer->try_complete_operation()) {
                // The timeout owns the wake. Keep the bridge pending until
                // WithTimeout observes the registration and cancels it.
                state.store(kPending, std::memory_order_release);
                return false;
            }
            auto timer = timeout_timer;
            connected_client = std::move(candidate_client);
            result.emplace(std::move(outcome));
            state.store(kCompleted, std::memory_order_release);
            (void)timer->completion_waker().request_wake(); // Caller may have cancelled concurrently
            return true;
        }

        connected_client = std::move(candidate_client);
        result.emplace(std::move(outcome));
        state.store(kCompleted, std::memory_order_release);
        (void)waker.request_wake(); // Caller may have cancelled concurrently
        return true;
    }

    static void cancel(std::shared_ptr<SlowDnsConnectBridge>& bridge_slot) noexcept
    {
        if (bridge_slot == nullptr) {
            return;
        }
        auto bridge = std::move(bridge_slot);
        uint8_t current = bridge->state.load(std::memory_order_acquire);
        for (;;) {
            if (current == kPending) {
                if (bridge->state.compare_exchange_weak(
                        current,
                        kCancelled,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    bridge->waker.clear_waker();
                    if (bridge->timeout_timer != nullptr) {
                        bridge->timeout_timer->completion_waker().clear_waker();
                    }
                    return;
                }
                continue;
            }
            if (current == kCompleting) {
                slow_dns_spin_pause();
                current = bridge->state.load(std::memory_order_acquire);
                continue;
            }
            if (current == kCompleted) {
                if (bridge->state.compare_exchange_weak(
                        current,
                        kCancelled,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    bridge->waker.clear_waker();
                    if (bridge->timeout_timer != nullptr) {
                        bridge->timeout_timer->completion_waker().clear_waker();
                    }
                    if (bridge->connected_client != nullptr) {
                        auto orphan = std::move(bridge->connected_client);
                        if (auto* sched = orphan->scheduler(); sched != nullptr) {
                            (void)schedule_task(sched, close_orphan_client(std::move(orphan)));
                        }
                    }
                    return;
                }
                continue;
            }
            return;
        }
    }

    static Task<void> close_orphan_client(std::unique_ptr<ClientT> client) {
        if (client != nullptr) {
            auto cl = co_await client->close();
            (void)cl; // Best-effort cleanup of cancelled slow-DNS client
        }
        co_return;
    }

    static ResultT consume_on_resume(std::shared_ptr<SlowDnsConnectBridge>& bridge_slot,
                                     ClientT*& target_slot,
                                     ResultT&& incomplete_fallback) noexcept
    {
        auto bridge = std::move(bridge_slot);
        auto* target = std::exchange(target_slot, nullptr);
        if (bridge == nullptr) {
            return std::move(incomplete_fallback);
        }
        uint8_t current = bridge->state.load(std::memory_order_acquire);
        for (;;) {
            if (current == kPending) {
                if (bridge->state.compare_exchange_weak(
                        current,
                        kCancelled,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    bridge->waker.clear_waker();
                    if (bridge->timeout_timer != nullptr) {
                        bridge->timeout_timer->completion_waker().clear_waker();
                    }
                    return std::move(incomplete_fallback);
                }
                continue;
            }
            if (current == kCompleting) {
                slow_dns_spin_pause();
                current = bridge->state.load(std::memory_order_acquire);
                continue;
            }
            if (current == kCompleted) {
                if (bridge->state.compare_exchange_weak(
                        current,
                        kCancelled,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    bridge->waker.clear_waker();
                    if (bridge->timeout_timer != nullptr) {
                        bridge->timeout_timer->completion_waker().clear_waker();
                    }
                    if (bridge->connected_client != nullptr && target != nullptr) {
                        *target = std::move(*bridge->connected_client);
                    }
                    if (bridge->result.has_value()) {
                        return std::move(*bridge->result);
                    }
                    return std::move(incomplete_fallback);
                }
                continue;
            }
            return std::move(incomplete_fallback);
        }
    }
};

template <typename ClientT,
          typename ResultT,
          typename AsyncCfgT,
          typename ConnectCfgT,
          typename MakeDnsErrFn,
          typename MakeFastConnectFn>
Task<void> run_slow_dns_connect(
    std::shared_ptr<SlowDnsConnectBridge<ClientT, ResultT>> bridge,
    IOScheduler* client_scheduler,
    AsyncCfgT client_async_config,
    ConnectCfgT config,
    std::chrono::milliseconds timeout_ms,
    MakeDnsErrFn make_dns_err,
    MakeFastConnectFn make_fast_connect)
{
    if (bridge == nullptr || !bridge->can_connect()) {
        co_return;
    }
    if (timeout_ms < std::chrono::milliseconds::zero() && bridge->timeout_timer != nullptr) {
        timeout_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::nanoseconds(bridge->timeout_timer->get_delay()));
    }

    const auto start_tp = std::chrono::steady_clock::now();
    std::expected<Host, IOError> resolved{std::unexpected(IOError(kNotReady, 0))};
    if (timeout_ms >= std::chrono::milliseconds::zero()) {
        resolved = co_await async_resolve_host(config.host, config.port, IPType::AUTO)
                       .timeout(timeout_ms);
    } else {
        resolved = co_await async_resolve_host(config.host, config.port, IPType::AUTO);
    }

    if (!bridge->can_connect()) {
        co_return;
    }

    if (!resolved) {
        std::unique_ptr<ClientT> empty_client;
        (void)bridge->try_publish(
            empty_client, ResultT(std::unexpected(make_dns_err(resolved.error()))));
        co_return;
    }

    auto& temp_client = bridge->connecting_client;
    using FastConnectT = std::remove_cvref_t<decltype(
        make_fast_connect(*temp_client, std::move(config), *resolved))>;
    std::optional<FastConnectT> fast_connect;
    try {
        temp_client = std::make_unique<ClientT>(
            client_scheduler, std::move(client_async_config));
        fast_connect.emplace(make_fast_connect(*temp_client, std::move(config), *resolved));
    } catch (...) {
        temp_client.reset();
        std::unique_ptr<ClientT> empty_client;
        (void)bridge->try_publish(
            empty_client, ResultT(std::unexpected(make_dns_err(IOError(kOutOfMemory, ENOMEM)))));
        co_return;
    }

    std::optional<ResultT> conn_res;
    if (timeout_ms >= std::chrono::milliseconds::zero()) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start_tp);
        const auto rem = elapsed < timeout_ms
            ? (timeout_ms - elapsed)
            : std::chrono::milliseconds::zero();
        conn_res.emplace(co_await std::move(*fast_connect).timeout(rem));
    } else {
        conn_res.emplace(co_await std::move(*fast_connect));
    }

    if (*conn_res && (*conn_res)->has_value()) {
        if (!bridge->try_publish(temp_client, std::move(*conn_res)) && temp_client != nullptr) {
            auto cl = co_await temp_client->close();
            (void)cl; // Cancelled slow-DNS connect cleanup
        }
        co_return;
    }

    if (temp_client->has_in_flight_io() || !temp_client->is_closed()) {
        auto cl = co_await temp_client->close();
        (void)cl; // Failed slow-DNS connect cleanup
    }
    std::unique_ptr<ClientT> empty_client;
    (void)bridge->try_publish(empty_client, std::move(*conn_res));
}

} // namespace detail

} // namespace galay::kernel

namespace galay::async
{
using ::galay::kernel::DnsResolveAwaitable;
using ::galay::kernel::async_resolve_host;
using ::galay::kernel::resolve_host_sync;
} // namespace galay::async

#endif // GALAY_KERNEL_ASYNC_DNS_H
