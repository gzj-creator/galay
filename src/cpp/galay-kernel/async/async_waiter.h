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
    kRegistering,
    kWaiting,
    kNotifying,
    kReady,
    kTimedOut,
};

template <typename T>
class AsyncWaiter;

namespace detail
{

inline void waiter_spin_pause() noexcept
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield" ::: "memory");
#endif
}

enum class AsyncWaiterPrepareResult : uint8_t
{
    kRegistered = 0,
    kAlreadyReady = 1,
    kBusy = 2,
};

class AsyncWaiterCore
{
public:
    AsyncWaiterCore() noexcept = default;
    ~AsyncWaiterCore() noexcept
    {
        while (m_state.load(std::memory_order_acquire) == AsyncWaiterState::kNotifying) {
            waiter_spin_pause();
        }
        m_state.store(AsyncWaiterState::kTimedOut, std::memory_order_release);
        TimeoutTimer::ptr timer = std::move(m_timeout_timer);
        if (timer != nullptr) {
            timer->clear_waker();
            timer.reset();
        }
        m_local_waker.clear_waker();
    }
    AsyncWaiterCore(const AsyncWaiterCore&) = delete;
    AsyncWaiterCore& operator=(const AsyncWaiterCore&) = delete;

    bool try_begin_notify() noexcept
    {
        return !m_notified.exchange(true, std::memory_order_acq_rel);
    }

    void publish_ready_and_wake() noexcept
    {
        AsyncWaiterState state = m_state.load(std::memory_order_acquire);
        for (;;) {
            if (state == AsyncWaiterState::kReady) {
                return;
            }
            if (state == AsyncWaiterState::kWaiting) {
                if (!m_state.compare_exchange_weak(state,
                                                   AsyncWaiterState::kNotifying,
                                                   std::memory_order_acq_rel,
                                                   std::memory_order_acquire)) {
                    continue;
                }
                // 2-phase kWaiting -> kNotifying -> kReady:
                // 先把 m_timeout_timer 与 m_local_waker 提取到当前线程栈局部变量，
                // 再发布 kReady；发布 kReady 后严禁再访问 this，彻底杜绝并发销毁 UAF。
                TimeoutTimer::ptr timer = std::move(m_timeout_timer);
                Waker waker;
                if (!timer) {
                    waker = m_local_waker.take_wake();
                }
                m_state.store(AsyncWaiterState::kReady, std::memory_order_release);

                if (timer != nullptr) {
                    if (timer->try_complete_operation()) {
                        (void)timer->completion_waker().request_wake();
                    }
                    return;
                }
                waker.wake_up();
                return;
            }

            // kEmpty / kRegistering / kTimedOut -> 直接原子发布 kReady（注册方会在 CAS 失败分支自行清理）
            if (m_state.compare_exchange_weak(state,
                                              AsyncWaiterState::kReady,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
                return;
            }
        }
    }

    AsyncWaiterPrepareResult prepare_wait(Waker&& waker, TimeoutTimer::ptr timeout_timer) noexcept
    {
        AsyncWaiterState state = m_state.load(std::memory_order_acquire);
        for (;;) {
            if (state == AsyncWaiterState::kNotifying) {
                waiter_spin_pause();
                state = m_state.load(std::memory_order_acquire);
                continue;
            }
            if (state == AsyncWaiterState::kReady) {
                return AsyncWaiterPrepareResult::kAlreadyReady;
            }
            if (state == AsyncWaiterState::kRegistering ||
                state == AsyncWaiterState::kWaiting) {
                return AsyncWaiterPrepareResult::kBusy;
            }
            if (m_state.compare_exchange_weak(state,
                                              AsyncWaiterState::kRegistering,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
                break;
            }
        }

        m_has_timeout = static_cast<bool>(timeout_timer);
        if (m_has_timeout) {
            m_timeout_timer = std::move(timeout_timer);
        } else {
            m_local_waker.~DeferredWaker();
            new (&m_local_waker) DeferredWaker(std::move(waker));
        }
        return AsyncWaiterPrepareResult::kRegistered;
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
        if (!m_local_waker.arm()) {
            m_local_waker.clear_waker();
            return false;
        }
        return true;
    }

    void cancel_on_timeout() noexcept
    {
        AsyncWaiterState state = m_state.load(std::memory_order_acquire);
        for (;;) {
            if (state == AsyncWaiterState::kNotifying) {
                waiter_spin_pause();
                state = m_state.load(std::memory_order_acquire);
                continue;
            }
            if (state == AsyncWaiterState::kReady) {
                // notify() 已完成 kNotifying -> kReady 发布，不再访问本地唤醒槽位。
                m_timeout_timer.reset();
                m_local_waker.clear_waker();
                return;
            }
            if (state != AsyncWaiterState::kWaiting) {
                return;
            }
            if (m_state.compare_exchange_weak(state,
                                              AsyncWaiterState::kTimedOut,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
                // 当前线程独占将 kWaiting -> kTimedOut，notify() 不会再触碰唤醒器。
                m_timeout_timer.reset();
                m_local_waker.clear_waker();
                return;
            }
        }
    }

    void cleanup_after_ready_resume() noexcept
    {
        while (m_state.load(std::memory_order_acquire) == AsyncWaiterState::kNotifying) {
            waiter_spin_pause();
        }
        m_timeout_timer.reset();
        m_local_waker.clear_waker();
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

    AsyncWaiterAwaitable(const AsyncWaiterAwaitable&) = delete;
    AsyncWaiterAwaitable& operator=(const AsyncWaiterAwaitable&) = delete;

    AsyncWaiterAwaitable(AsyncWaiterAwaitable&& other) noexcept
        : m_waiter(std::exchange(other.m_waiter, nullptr))
        , m_timeout_timer(std::move(other.m_timeout_timer))
        , m_timed_out(std::exchange(other.m_timed_out, false))
        , m_registered(std::exchange(other.m_registered, false))
        , m_rejected_busy(std::exchange(other.m_rejected_busy, false))
    {
    }

    AsyncWaiterAwaitable& operator=(AsyncWaiterAwaitable&& other) noexcept;

    ~AsyncWaiterAwaitable() noexcept;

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
    bool m_registered = false;
    bool m_rejected_busy = false;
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

    AsyncWaiterAwaitable(const AsyncWaiterAwaitable&) = delete;
    AsyncWaiterAwaitable& operator=(const AsyncWaiterAwaitable&) = delete;

    AsyncWaiterAwaitable(AsyncWaiterAwaitable&& other) noexcept
        : m_waiter(std::exchange(other.m_waiter, nullptr))
        , m_timeout_timer(std::move(other.m_timeout_timer))
        , m_result(std::move(other.m_result))
        , m_registered(std::exchange(other.m_registered, false))
        , m_rejected_busy(std::exchange(other.m_rejected_busy, false))
    {
    }

    AsyncWaiterAwaitable& operator=(AsyncWaiterAwaitable&& other) noexcept;

    ~AsyncWaiterAwaitable() noexcept;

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
    bool m_registered = false;
    bool m_rejected_busy = false;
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
AsyncWaiterAwaitable<T>& AsyncWaiterAwaitable<T>::operator=(AsyncWaiterAwaitable&& other) noexcept
{
    if (this != &other) {
        if (m_registered && m_waiter != nullptr) {
            m_waiter->m_core.cancel_on_timeout();
        }
        m_waiter = std::exchange(other.m_waiter, nullptr);
        m_timeout_timer = std::move(other.m_timeout_timer);
        m_timed_out = std::exchange(other.m_timed_out, false);
        m_registered = std::exchange(other.m_registered, false);
        m_rejected_busy = std::exchange(other.m_rejected_busy, false);
    }
    return *this;
}

template <typename T>
AsyncWaiterAwaitable<T>::~AsyncWaiterAwaitable() noexcept
{
    if (m_registered && m_waiter != nullptr) {
        m_waiter->m_core.cancel_on_timeout();
        m_registered = false;
    }
}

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
    const auto prep = waiter->m_core.prepare_wait(Waker(handle), std::move(m_timeout_timer));
    if (prep == detail::AsyncWaiterPrepareResult::kBusy) {
        m_rejected_busy = true;
        return false;
    }
    if (prep == detail::AsyncWaiterPrepareResult::kAlreadyReady) {
        return false;
    }

    // arm() 成功即可并发恢复，必须在发布等待状态前记录析构责任。
    m_registered = true;
    AsyncWaiterState expected = AsyncWaiterState::kRegistering;
    const bool published = waiter->m_core.m_state.compare_exchange_strong(
        expected,
        AsyncWaiterState::kWaiting,
        std::memory_order_acq_rel,
        std::memory_order_acquire);
    if (waiter->m_core.finish_wait_after_cas(published)) {
        return true;
    }
    m_registered = false;
    return false;
}

template <typename T>
void AsyncWaiterAwaitable<T>::mark_timeout() noexcept
{
    m_timed_out = true;
    const bool was_registered = std::exchange(m_registered, false);
    if (was_registered && m_waiter != nullptr) {
        m_waiter->m_core.cancel_on_timeout();
    }
}

template <typename T>
std::expected<T, IOError> AsyncWaiterAwaitable<T>::await_resume() noexcept
{
    m_registered = false;
    if (m_waiter == nullptr) {
        return std::unexpected(IOError(kParamInvalid, 0));
    }
    if (m_rejected_busy) {
        return std::unexpected(IOError(kNotReady, EBUSY));
    }
    if (m_timed_out && !m_waiter->is_ready()) {
        return std::unexpected(IOError(kTimeout, 0));
    }
    if (!m_waiter->is_ready()) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    m_waiter->m_core.cleanup_after_ready_resume();
    if (m_waiter->m_result.has_value()) {
        return std::move(*m_waiter->m_result);
    }
    return std::unexpected(IOError(kTimeout, 0));
}

inline AsyncWaiterAwaitable<void>& AsyncWaiterAwaitable<void>::operator=(AsyncWaiterAwaitable&& other) noexcept
{
    if (this != &other) {
        if (m_registered && m_waiter != nullptr) {
            m_waiter->m_core.cancel_on_timeout();
        }
        m_waiter = std::exchange(other.m_waiter, nullptr);
        m_timeout_timer = std::move(other.m_timeout_timer);
        m_result = std::move(other.m_result);
        m_registered = std::exchange(other.m_registered, false);
        m_rejected_busy = std::exchange(other.m_rejected_busy, false);
    }
    return *this;
}

inline AsyncWaiterAwaitable<void>::~AsyncWaiterAwaitable() noexcept
{
    if (m_registered && m_waiter != nullptr) {
        m_waiter->m_core.cancel_on_timeout();
        m_registered = false;
    }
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
    const auto prep = waiter->m_core.prepare_wait(Waker(handle), std::move(m_timeout_timer));
    if (prep == detail::AsyncWaiterPrepareResult::kBusy) {
        m_rejected_busy = true;
        m_result = std::unexpected(IOError(kNotReady, EBUSY));
        return false;
    }
    if (prep == detail::AsyncWaiterPrepareResult::kAlreadyReady) {
        return false;
    }

    // arm() 成功即可并发恢复，必须在发布等待状态前记录析构责任。
    m_registered = true;
    AsyncWaiterState expected = AsyncWaiterState::kRegistering;
    const bool published = waiter->m_core.m_state.compare_exchange_strong(
        expected,
        AsyncWaiterState::kWaiting,
        std::memory_order_acq_rel,
        std::memory_order_acquire);
    if (waiter->m_core.finish_wait_after_cas(published)) {
        return true;
    }
    m_registered = false;
    return false;
}

inline void AsyncWaiterAwaitable<void>::mark_timeout() noexcept
{
    m_result = std::unexpected(IOError(kTimeout, 0));
    const bool was_registered = std::exchange(m_registered, false);
    if (was_registered && m_waiter != nullptr) {
        m_waiter->m_core.cancel_on_timeout();
    }
}

inline std::expected<void, IOError> AsyncWaiterAwaitable<void>::await_resume() noexcept
{
    m_registered = false;
    if (m_waiter == nullptr) {
        return std::unexpected(IOError(kParamInvalid, 0));
    }
    if (m_rejected_busy) {
        return std::unexpected(IOError(kNotReady, EBUSY));
    }
    if (!m_result.has_value() && !m_waiter->is_ready()) {
        return m_result;
    }
    if (!m_waiter->is_ready()) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    m_waiter->m_core.cleanup_after_ready_resume();
    return {};
}

}  // namespace galay::kernel

#endif  // GALAY_KERNEL_ASYNC_WAITER_H
