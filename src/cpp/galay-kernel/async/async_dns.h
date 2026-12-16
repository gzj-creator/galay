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
#include "../core/timeout.hpp"
#include "../core/waker.h"

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <string_view>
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

        auto state = std::shared_ptr<detail::DnsAsyncState>(
            new (std::nothrow) detail::DnsAsyncState{});
        if (!state) {
            m_result = std::unexpected(IOError(kOutOfMemory, 0));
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

} // namespace galay::kernel

namespace galay::async
{
using ::galay::kernel::DnsResolveAwaitable;
using ::galay::kernel::async_resolve_host;
using ::galay::kernel::resolve_host_sync;
} // namespace galay::async

#endif // GALAY_KERNEL_ASYNC_DNS_H
