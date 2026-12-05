/**
 * @file async_semaphore.h
 * @brief 零分配无锁异步计数信号量（AsyncSemaphore / AsyncSemaphoreGuard）
 * @author galay-kernel
 * @version 2.0.0
 *
 * @details 基于单原子状态字 + 协程帧内联侵入式等待链表实现：
 * - 许可充足时 `await_ready()` 单次 CAS 直接扣减（零挂起、零堆分配）；
 * - 许可耗尽时将内联于 `AcquireAwaitable` 的 `Waiter` 无锁压栈，全程零堆分配；
 * - `release(n)` 通过整链原子摘除避免 ABA/UAF，按 FIFO 顺序公平唤醒等待协程。
 */

#ifndef GALAY_KERNEL_ASYNC_SEMAPHORE_H
#define GALAY_KERNEL_ASYNC_SEMAPHORE_H

#include "../core/waker.h"

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

namespace galay::kernel
{

class AsyncSemaphore;

class AsyncSemaphoreGuard
{
public:
    AsyncSemaphoreGuard() noexcept = default;
    explicit AsyncSemaphoreGuard(AsyncSemaphore* sem, size_t permits = 1) noexcept
        : m_sem(sem)
        , m_permits(permits)
    {
    }

    AsyncSemaphoreGuard(const AsyncSemaphoreGuard&) = delete;
    AsyncSemaphoreGuard& operator=(const AsyncSemaphoreGuard&) = delete;

    AsyncSemaphoreGuard(AsyncSemaphoreGuard&& other) noexcept
        : m_sem(std::exchange(other.m_sem, nullptr))
        , m_permits(std::exchange(other.m_permits, 0))
    {
    }

    AsyncSemaphoreGuard& operator=(AsyncSemaphoreGuard&& other) noexcept
    {
        if (this != &other) {
            release();
            m_sem = std::exchange(other.m_sem, nullptr);
            m_permits = std::exchange(other.m_permits, 0);
        }
        return *this;
    }

    ~AsyncSemaphoreGuard()
    {
        release();
    }

    void release() noexcept;

    [[nodiscard]] bool owns_permit() const noexcept { return m_sem != nullptr && m_permits > 0; }
    explicit operator bool() const noexcept { return owns_permit(); }

private:
    AsyncSemaphore* m_sem = nullptr;
    size_t m_permits = 0;
};

class AsyncSemaphore
{
public:
    struct alignas(alignof(void*)) Waiter
    {
        Waker waker{};
        Waiter* next = nullptr;
    };
    static_assert(alignof(Waiter) >= 2, "Waiter alignment must keep bit 0 clear for permit tagging");

    class AcquireAwaitable
    {
    public:
        explicit AcquireAwaitable(AsyncSemaphore& sem) noexcept
            : m_sem(&sem)
        {
        }

        AcquireAwaitable(AcquireAwaitable&& other) noexcept
            : m_sem(other.m_sem)
        {
        }

        AcquireAwaitable& operator=(AcquireAwaitable&& other) noexcept
        {
            if (this != &other) {
                m_sem = other.m_sem;
            }
            return *this;
        }

        AcquireAwaitable(const AcquireAwaitable&) = delete;
        AcquireAwaitable& operator=(const AcquireAwaitable&) = delete;

        bool await_ready() noexcept
        {
            return m_sem->try_acquire(1);
        }

        template <typename Promise>
        bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
        {
            m_waiter.waker = Waker(handle);
            uintptr_t state = m_sem->m_state.load(std::memory_order_acquire);
            for (;;) {
                if ((state & kPermitTag) != 0u) {
                    const size_t current = static_cast<size_t>(state >> 1);
                    const uintptr_t next = encode_permits(current - 1);
                    if (m_sem->m_state.compare_exchange_weak(
                            state,
                            next,
                            std::memory_order_acq_rel,
                            std::memory_order_acquire)) {
                        m_waiter.waker = Waker();
                        return false;
                    }
                    continue;
                }
                m_waiter.next = reinterpret_cast<Waiter*>(state);
                if (m_sem->m_state.compare_exchange_weak(
                        state,
                        reinterpret_cast<uintptr_t>(&m_waiter),
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    return true;
                }
            }
        }

        void await_resume() const noexcept {}

    private:
        AsyncSemaphore* m_sem;
        Waiter m_waiter{};
    };

    class AcquireGuardAwaitable
    {
    public:
        explicit AcquireGuardAwaitable(AsyncSemaphore& sem) noexcept
            : m_inner(sem)
            , m_sem(&sem)
        {
        }

        bool await_ready() noexcept { return m_inner.await_ready(); }

        template <typename Promise>
        bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
        {
            return m_inner.await_suspend(handle);
        }

        [[nodiscard]] AsyncSemaphoreGuard await_resume() noexcept
        {
            m_inner.await_resume();
            return AsyncSemaphoreGuard(m_sem, 1);
        }

    private:
        AcquireAwaitable m_inner;
        AsyncSemaphore* m_sem;
    };

    explicit AsyncSemaphore(size_t initial_permits) noexcept
        : m_state(encode_permits(initial_permits))
    {
    }

    AsyncSemaphore(const AsyncSemaphore&) = delete;
    AsyncSemaphore& operator=(const AsyncSemaphore&) = delete;

    [[nodiscard]] bool try_acquire(size_t permits = 1) noexcept
    {
        if (permits == 0) {
            return true;
        }
        uintptr_t state = m_state.load(std::memory_order_acquire);
        while ((state & kPermitTag) != 0u) {
            const size_t current = static_cast<size_t>(state >> 1);
            if (current < permits) {
                return false;
            }
            if (m_state.compare_exchange_weak(
                    state,
                    encode_permits(current - permits),
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::optional<AsyncSemaphoreGuard> try_acquire_guard(size_t permits = 1) noexcept
    {
        if (!try_acquire(permits)) {
            return std::nullopt;
        }
        return AsyncSemaphoreGuard(this, permits);
    }

    [[nodiscard]] AcquireAwaitable acquire() noexcept
    {
        return AcquireAwaitable(*this);
    }

    [[nodiscard]] AcquireGuardAwaitable acquire_guard() noexcept
    {
        return AcquireGuardAwaitable(*this);
    }

    void release(size_t permits = 1) noexcept
    {
        if (permits == 0) {
            return;
        }

        size_t remaining = permits;
        Waiter* detached = nullptr;
        Waiter* detached_tail = nullptr;
        Waiter* to_wake_head = nullptr;
        Waiter* to_wake_tail = nullptr;

        auto enqueue_wake = [&](Waiter* waiter) noexcept {
            waiter->next = nullptr;
            if (to_wake_tail == nullptr) {
                to_wake_head = waiter;
                to_wake_tail = waiter;
            } else {
                to_wake_tail->next = waiter;
                to_wake_tail = waiter;
            }
        };

        auto reverse_list = [](Waiter* head, Waiter** out_tail = nullptr) noexcept -> Waiter* {
            if (out_tail != nullptr) {
                *out_tail = head;
            }
            Waiter* prev = nullptr;
            Waiter* cur = head;
            while (cur != nullptr) {
                Waiter* next = cur->next;
                cur->next = prev;
                prev = cur;
                cur = next;
            }
            return prev;
        };

        for (;;) {
            while (remaining > 0 && detached != nullptr) {
                Waiter* waiter = detached;
                detached = waiter->next;
                if (detached == nullptr) {
                    detached_tail = nullptr;
                }
                --remaining;
                enqueue_wake(waiter);
            }

            if (remaining == 0 && detached == nullptr) {
                break;
            }

            if (remaining > 0) {
                uintptr_t state = m_state.load(std::memory_order_acquire);
                for (;;) {
                    if (state == 0u || (state & kPermitTag) != 0u) {
                        const size_t current = (state & kPermitTag) != 0u
                            ? static_cast<size_t>(state >> 1)
                            : 0u;
                        const size_t clamped = remaining > (kMaxPermits - current)
                            ? kMaxPermits
                            : current + remaining;
                        if (m_state.compare_exchange_weak(
                                state,
                                encode_permits(clamped),
                                std::memory_order_acq_rel,
                                std::memory_order_acquire)) {
                            remaining = 0;
                            break;
                        }
                        continue;
                    }
                    if (m_state.compare_exchange_weak(
                            state,
                            0u,
                            std::memory_order_acq_rel,
                            std::memory_order_acquire)) {
                        // Reverse LIFO stack into FIFO order for fair wakeup.
                        detached = reverse_list(reinterpret_cast<Waiter*>(state), &detached_tail);
                        break;
                    }
                }
                if (remaining == 0 && detached == nullptr) {
                    break;
                }
                continue;
            }

            // Re-link leftover FIFO waiters strictly ahead of any concurrently arrived newcomers.
            uintptr_t state = m_state.load(std::memory_order_acquire);
            for (;;) {
                if ((state & kPermitTag) != 0u) {
                    if (m_state.compare_exchange_weak(
                            state,
                            0u,
                            std::memory_order_acq_rel,
                            std::memory_order_acquire)) {
                        const size_t added = static_cast<size_t>(state >> 1);
                        remaining = added > (kMaxPermits - remaining)
                            ? kMaxPermits
                            : remaining + added;
                        break;
                    }
                    continue;
                }

                if (state != 0u) {
                    if (m_state.compare_exchange_weak(
                            state,
                            0u,
                            std::memory_order_acq_rel,
                            std::memory_order_acquire)) {
                        Waiter* newcomer_tail = nullptr;
                        Waiter* newcomer_fifo =
                            reverse_list(reinterpret_cast<Waiter*>(state), &newcomer_tail);
                        detached_tail->next = newcomer_fifo;
                        detached_tail = newcomer_tail;
                        state = 0u;
                    } else {
                        continue;
                    }
                }

                Waiter* lifo_tail = nullptr;
                Waiter* relink_head = reverse_list(detached, &lifo_tail);
                uintptr_t expected_empty = 0u;
                if (m_state.compare_exchange_strong(
                        expected_empty,
                        reinterpret_cast<uintptr_t>(relink_head),
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    detached = nullptr;
                    detached_tail = nullptr;
                    break;
                }

                detached = reverse_list(relink_head, &detached_tail);
                state = expected_empty;
            }
            if (remaining == 0 && detached == nullptr) {
                break;
            }
        }

        while (to_wake_head != nullptr) {
            Waiter* waiter = to_wake_head;
            to_wake_head = waiter->next;
            Waker waker = std::move(waiter->waker);
            waker.wake_up();
        }
    }

    [[nodiscard]] size_t available_permits() const noexcept
    {
        const uintptr_t state = m_state.load(std::memory_order_acquire);
        return (state & kPermitTag) != 0u ? static_cast<size_t>(state >> 1) : 0u;
    }

private:
    static constexpr uintptr_t kPermitTag = 1u;
    static constexpr size_t kMaxPermits =
        static_cast<size_t>(std::numeric_limits<uintptr_t>::max() >> 1);

    static constexpr uintptr_t encode_permits(size_t permits) noexcept
    {
        if (permits == 0) {
            return 0u;
        }
        const size_t clamped = permits > kMaxPermits ? kMaxPermits : permits;
        return (static_cast<uintptr_t>(clamped) << 1) | kPermitTag;
    }

    // 0: no permits & no waiters
    // bit 0 == 1: (state >> 1) available permits, no waiters
    // bit 0 == 0 && != 0: head pointer of intrusive LIFO Waiter stack
    std::atomic<uintptr_t> m_state;
};

inline void AsyncSemaphoreGuard::release() noexcept
{
    if (m_sem != nullptr && m_permits > 0) {
        auto* sem = std::exchange(m_sem, nullptr);
        const size_t count = std::exchange(m_permits, 0);
        sem->release(count);
    }
}

} // namespace galay::kernel

#endif // GALAY_KERNEL_ASYNC_SEMAPHORE_H
