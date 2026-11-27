/**
 * @file async_waiter.h
 * @brief 单原子状态机跨线程异步等待器
 * @author galay-kernel
 * @version 2.0.0
 *
 * @details 提供跨线程一次性结果交付与唤醒原语（`AsyncWaiter<T>` 与 `AsyncWaiter<void>`）：
 * - 统一单原子 `AsyncWaiterState` 状态机，消除旧实现三原子分裂以及 `notify()` 与 `mark_timeout()` / `await_resume()`
 *   并发读写 `Waker` 的数据竞争；
 * - 为非 `void` `AsyncWaiter<T>` 补齐完整的 `.timeout(...)` 取消与唤醒裁决支持。
 */

#ifndef GALAY_KERNEL_ASYNC_WAITER_H
#define GALAY_KERNEL_ASYNC_WAITER_H

#include "../common/error.h"
#include "../core/task.h"
#include "../core/timeout.hpp"
#include "../core/waker.h"
#include <atomic>
#include <concepts>
#include <coroutine>
#include <cstdint>
#include <expected>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

namespace galay::kernel
{

enum class AsyncWaiterState : uint8_t {
    kEmpty,
    kWaiting,
    kReady,
    kTimedOut,
};

template <typename T>
class AsyncWaiter;

namespace detail
{

class AsyncWaiterCore
{
public:
    AsyncWaiterCore() noexcept = default;
    AsyncWaiterCore(const AsyncWaiterCore&) = delete;
    AsyncWaiterCore& operator=(const AsyncWaiterCore&) = delete;

    bool try_begin_notify() noexcept
    {
        return !m_notified.exchange(true, std::memory_order_acq_rel);
    }

    void publish_ready_and_wake() noexcept
    {
        const auto previous = m_state.exchange(AsyncWaiterState::kReady, std::memory_order_acq_rel);
        if (previous != AsyncWaiterState::kWaiting) {
            return;
        }
        // m_state 从 kWaiting 原子转为 kReady：当前线程独占完成唤醒权，mark_timeout 的 CAS 必定失败。
        if (m_timeout_timer != nullptr) {
            auto timer = std::move(m_timeout_timer);
            if (timer->try_complete_operation()) {
                (void)timer->completion_waker().request_wake();
            }
            return;
        }
        (void)m_local_waker.request_wake();
    }

    bool prepare_wait(Waker&& waker, TimeoutTimer::ptr timeout_timer) noexcept
    {
        if (m_state.load(std::memory_order_acquire) == AsyncWaiterState::kReady) {
            return false;
        }
        m_has_timeout = static_cast<bool>(timeout_timer);
        if (m_has_timeout) {
            m_timeout_timer = std::move(timeout_timer);
        } else {
            m_local_waker.~DeferredWaker();
            new (&m_local_waker) DeferredWaker(std::move(waker));
        }
        return true;
    }

    bool finish_wait_after_cas(bool cas_succeeded) noexcept
    {
        if (!cas_succeeded) {
            // notify() 已先行发布 kReady，当前等待线程仍独占本地唤醒槽位，直接清理并同步恢复。
            m_timeout_timer.reset();
            m_local_waker.clear_waker();
            return false;
        }
        if (m_has_timeout) {
            return true;
        }
        return m_local_waker.arm();
    }

    void cancel_on_timeout() noexcept
    {
        AsyncWaiterState expected = AsyncWaiterState::kWaiting;
        if (m_state.compare_exchange_strong(expected,
                                            AsyncWaiterState::kTimedOut,
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
            // 当前线程独占将 kWaiting -> kTimedOut，notify() 的 exchange 不会触碰唤醒器。
            m_timeout_timer.reset();
            m_local_waker.clear_waker();
        }
    }

    void cleanup_after_ready_resume() noexcept
    {
        if (m_state.load(std::memory_order_acquire) == AsyncWaiterState::kReady) {
            m_timeout_timer.reset();
            m_local_waker.clear_waker();
        }
    }

    bool is_waiting() const noexcept
    {
        return m_state.load(std::memory_order_acquire) == AsyncWaiterState::kWaiting;
    }

    bool is_ready() const noexcept
    {
        return m_state.load(std::memory_order_acquire) == AsyncWaiterState::kReady;
    }

    std::atomic<AsyncWaiterState> m_state{AsyncWaiterState::kEmpty};

private:
    DeferredWaker m_local_waker{};
    TimeoutTimer::ptr m_timeout_timer{};
    std::atomic<bool> m_notified{false};
    bool m_has_timeout = false;
};

}  // namespace detail

/**
 * @brief AsyncWaiter<T> 的等待体
 */
template <typename T>
class AsyncWaiterAwaitable : public TimeoutMethods<AsyncWaiterAwaitable<T>>
{
public:
    static_assert(std::movable<T> && (!std::is_void_v<T>),
                  "AsyncWaiterAwaitable<T> requires movable, non-void T");

    explicit AsyncWaiterAwaitable(AsyncWaiter<T>* waiter) noexcept
        : m_waiter(waiter)
    {
    }

    bool await_ready() const noexcept;

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept;

    std::expected<T, IOError> await_resume() noexcept;

    void mark_timeout() noexcept;

    void bind_timeout_timer(const TimeoutTimer::ptr& timer) noexcept
    {
        m_timeout_timer = timer;
    }

private:
    friend struct WithTimeout<AsyncWaiterAwaitable<T>>;
    AsyncWaiter<T>* m_waiter = nullptr;
    TimeoutTimer::ptr m_timeout_timer{};
    bool m_timed_out = false;
};

/**
 * @brief void 特化的等待体
 */
template <>
class AsyncWaiterAwaitable<void> : public TimeoutMethods<AsyncWaiterAwaitable<void>>
{
public:
    explicit AsyncWaiterAwaitable(AsyncWaiter<void>* waiter) noexcept
        : m_waiter(waiter)
    {
    }

    bool await_ready() const noexcept;

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept;

    std::expected<void, IOError> await_resume() noexcept;

    void mark_timeout() noexcept;

    void bind_timeout_timer(const TimeoutTimer::ptr& timer) noexcept
    {
        m_timeout_timer = timer;
    }

private:
    friend struct WithTimeout<AsyncWaiterAwaitable<void>>;
    AsyncWaiter<void>* m_waiter = nullptr;
    TimeoutTimer::ptr m_timeout_timer{};
    std::expected<void, IOError> m_result{};
};

/**
 * @brief 异步等待器
 */
template <typename T>
class AsyncWaiter
{
public:
    static_assert(std::movable<T> && (!std::is_void_v<T>),
                  "AsyncWaiter<T> requires movable, non-void T");

    AsyncWaiter() = default;
    AsyncWaiter(const AsyncWaiter&) = delete;
    AsyncWaiter& operator=(const AsyncWaiter&) = delete;
    AsyncWaiter(AsyncWaiter&&) = delete;
    AsyncWaiter& operator=(AsyncWaiter&&) = delete;

    AsyncWaiterAwaitable<T> wait() noexcept
    {
        return AsyncWaiterAwaitable<T>(this);
    }

    bool notify(T result)
    {
        if (!m_core.try_begin_notify()) {
            return false;
        }
        m_result.emplace(std::move(result));
        m_core.publish_ready_and_wake();
        return true;
    }

    bool is_waiting() const noexcept { return m_core.is_waiting(); }
    bool is_ready() const noexcept { return m_core.is_ready(); }

private:
    friend class AsyncWaiterAwaitable<T>;

    std::optional<T> m_result;
    detail::AsyncWaiterCore m_core;
};

/**
 * @brief void 特化版本
 */
template <>
class AsyncWaiter<void>
{
public:
    AsyncWaiter() = default;
    AsyncWaiter(const AsyncWaiter&) = delete;
    AsyncWaiter& operator=(const AsyncWaiter&) = delete;
    AsyncWaiter(AsyncWaiter&&) = delete;
    AsyncWaiter& operator=(AsyncWaiter&&) = delete;

    AsyncWaiterAwaitable<void> wait() noexcept
    {
        return AsyncWaiterAwaitable<void>(this);
    }

    bool notify() noexcept
    {
        if (!m_core.try_begin_notify()) {
            return false;
        }
        m_core.publish_ready_and_wake();
        return true;
    }

    bool is_waiting() const noexcept { return m_core.is_waiting(); }
    bool is_ready() const noexcept { return m_core.is_ready(); }

private:
    friend class AsyncWaiterAwaitable<void>;

    detail::AsyncWaiterCore m_core;
};

template <typename T>
bool AsyncWaiterAwaitable<T>::await_ready() const noexcept
{
    return m_waiter != nullptr && m_waiter->is_ready();
}

template <typename T>
template <typename Promise>
bool AsyncWaiterAwaitable<T>::await_suspend(std::coroutine_handle<Promise> handle) noexcept
{
    auto* waiter = m_waiter;
    if (waiter == nullptr) {
        m_timed_out = true;
        return false;
    }
    if (!waiter->m_core.prepare_wait(Waker(handle), std::move(m_timeout_timer))) {
        return false;
    }

    AsyncWaiterState expected = AsyncWaiterState::kEmpty;
    const bool published = waiter->m_core.m_state.compare_exchange_strong(
        expected,
        AsyncWaiterState::kWaiting,
        std::memory_order_acq_rel,
        std::memory_order_acquire);
    return waiter->m_core.finish_wait_after_cas(published);
}

template <typename T>
void AsyncWaiterAwaitable<T>::mark_timeout() noexcept
{
    m_timed_out = true;
    if (m_waiter != nullptr) {
        m_waiter->m_core.cancel_on_timeout();
    }
}

template <typename T>
std::expected<T, IOError> AsyncWaiterAwaitable<T>::await_resume() noexcept
{
    if (m_waiter == nullptr) {
        return std::unexpected(IOError(kParamInvalid, 0));
    }
    if (m_timed_out && !m_waiter->is_ready()) {
        return std::unexpected(IOError(kTimeout, 0));
    }
    m_waiter->m_core.cleanup_after_ready_resume();
    if (m_waiter->m_result.has_value()) {
        return std::move(*m_waiter->m_result);
    }
    return std::unexpected(IOError(kTimeout, 0));
}

inline bool AsyncWaiterAwaitable<void>::await_ready() const noexcept
{
    return m_waiter != nullptr && m_waiter->is_ready();
}

template <typename Promise>
inline bool AsyncWaiterAwaitable<void>::await_suspend(std::coroutine_handle<Promise> handle) noexcept
{
    auto* waiter = m_waiter;
    if (waiter == nullptr) {
        m_result = std::unexpected(IOError(kParamInvalid, 0));
        return false;
    }
    if (!waiter->m_core.prepare_wait(Waker(handle), std::move(m_timeout_timer))) {
        return false;
    }

    AsyncWaiterState expected = AsyncWaiterState::kEmpty;
    const bool published = waiter->m_core.m_state.compare_exchange_strong(
        expected,
        AsyncWaiterState::kWaiting,
        std::memory_order_acq_rel,
        std::memory_order_acquire);
    return waiter->m_core.finish_wait_after_cas(published);
}

inline void AsyncWaiterAwaitable<void>::mark_timeout() noexcept
{
    m_result = std::unexpected(IOError(kTimeout, 0));
    if (m_waiter != nullptr) {
        m_waiter->m_core.cancel_on_timeout();
    }
}

inline std::expected<void, IOError> AsyncWaiterAwaitable<void>::await_resume() noexcept
{
    if (m_waiter == nullptr) {
        return std::unexpected(IOError(kParamInvalid, 0));
    }
    if (!m_result.has_value() && !m_waiter->is_ready()) {
        return m_result;
    }
    m_waiter->m_core.cleanup_after_ready_resume();
    return {};
}

}  // namespace galay::kernel

#endif  // GALAY_KERNEL_ASYNC_WAITER_H
