/**
 * @file async_semaphore.h
 * @brief 无锁异步计数信号量（AsyncSemaphore / AsyncSemaphoreGuard）
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 提供零阻塞锁、协程友好的异步计数信号量：
 * - 许可充足时 `await_ready()` 无锁 CAS 直接扣减（零挂起、零堆分配）；
 * - 许可耗尽时入队无锁等待队列，并做二次校验避免丢唤醒竞争；
 * - `release(n)` 优先直接移交许可给等待协程，剩余许可原子归还计数器。
 */

#ifndef GALAY_KERNEL_ASYNC_SEMAPHORE_H
#define GALAY_KERNEL_ASYNC_SEMAPHORE_H

#include "../core/waker.h"

#include <atomic>
#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>
#include <coroutine>
#include <cstddef>
#include <memory>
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
    struct Waiter
    {
        Waker waker{};
        std::atomic<bool> completed{false};
    };

    class AcquireAwaitable
    {
    public:
        explicit AcquireAwaitable(AsyncSemaphore& sem) noexcept
            : m_sem(&sem)
        {
        }

        bool await_ready() noexcept
        {
            return m_sem->try_acquire(1);
        }

        template <typename Promise>
        bool await_suspend(std::coroutine_handle<Promise> handle)
        {
            auto waiter = std::make_shared<Waiter>();
            waiter->waker = Waker(handle);
            m_sem->enqueue_waiter(waiter);

            // Re-check permits after enqueueing to close the acquire/release race window.
            if (m_sem->try_acquire(1)) {
                if (!waiter->completed.exchange(true, std::memory_order_acq_rel)) {
                    // Claimed permit directly; cancel queued waiter without suspending.
                    return false;
                }
                // Another thread already handed a permit to this waiter; return the extra permit.
                m_sem->release(1);
            }
            return true;
        }

        void await_resume() const noexcept {}

    private:
        AsyncSemaphore* m_sem;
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
        bool await_suspend(std::coroutine_handle<Promise> handle)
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
        : m_permits(initial_permits)
    {
    }

    AsyncSemaphore(const AsyncSemaphore&) = delete;
    AsyncSemaphore& operator=(const AsyncSemaphore&) = delete;

    [[nodiscard]] bool try_acquire(size_t permits = 1) noexcept
    {
        if (permits == 0) {
            return true;
        }
        size_t current = m_permits.load(std::memory_order_acquire);
        while (current >= permits) {
            if (m_permits.compare_exchange_weak(
                    current,
                    current - permits,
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
        while (remaining > 0) {
            std::shared_ptr<Waiter> waiter;
            if (!m_waiters.try_dequeue(waiter)) {
                break;
            }
            if (waiter && !waiter->completed.exchange(true, std::memory_order_acq_rel)) {
                --remaining;
                waiter->waker.wake_up();
            }
        }

        if (remaining > 0) {
            m_permits.fetch_add(remaining, std::memory_order_acq_rel);
            // Close race where a waiter enqueued just before fetch_add.
            drain_waiters_from_permits();
        }
    }

    [[nodiscard]] size_t available_permits() const noexcept
    {
        return m_permits.load(std::memory_order_acquire);
    }

private:
    void enqueue_waiter(std::shared_ptr<Waiter> waiter)
    {
        (void)m_waiters.enqueue(std::move(waiter));
    }

    void drain_waiters_from_permits() noexcept
    {
        while (try_acquire(1)) {
            std::shared_ptr<Waiter> waiter;
            bool handed_off = false;
            while (m_waiters.try_dequeue(waiter)) {
                if (waiter && !waiter->completed.exchange(true, std::memory_order_acq_rel)) {
                    waiter->waker.wake_up();
                    handed_off = true;
                    break;
                }
            }
            if (!handed_off) {
                m_permits.fetch_add(1, std::memory_order_acq_rel);
                return;
            }
        }
    }

    std::atomic<size_t> m_permits;
    moodycamel::ConcurrentQueue<std::shared_ptr<Waiter>> m_waiters;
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
