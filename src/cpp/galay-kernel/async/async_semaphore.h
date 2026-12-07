/**
 * @file async_semaphore.h
 * @brief 无锁异步计数信号量（AsyncSemaphore / AsyncSemaphoreGuard）
 * @author galay-kernel
 * @version 2.1.0
 *
 * @details 基于单原子状态字 + 线程本地池化引用计数等待节点实现：
 * - 许可充足时 `await_ready()` 单次 CAS 直接扣减（零挂起、零分配）；
 * - 许可耗尽时使用线程本地池化 `Waiter` 节点无锁压栈，稳态零堆分配；
 * - 支持挂起协程提前销毁（取消 / 超时 / Runtime 停止）安全摘除，杜绝悬垂栈指针 UAF 与许可泄漏；
 * - 支持 `close()` 原子关闭信号量并立即唤醒全部排队等待者。
 */

#ifndef GALAY_KERNEL_ASYNC_SEMAPHORE_H
#define GALAY_KERNEL_ASYNC_SEMAPHORE_H

#include "../core/waker.h"

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <utility>

namespace galay::kernel
{

class AsyncSemaphore;

namespace detail
{

struct alignas(16) AsyncSemaphoreWaitNode
{
    static constexpr uint8_t kQueued = 0;
    static constexpr uint8_t kGranted = 1;
    static constexpr uint8_t kAborted = 2;
    static constexpr uint8_t kClosed = 3;

    Waker waker{};
    AsyncSemaphoreWaitNode* next = nullptr;
    AsyncSemaphoreWaitNode* fifo_next = nullptr;
    AsyncSemaphoreWaitNode* fifo_head = nullptr;
    AsyncSemaphoreWaitNode* fifo_tail = nullptr;
    AsyncSemaphoreWaitNode* wake_next = nullptr;
    std::atomic<uint32_t> refs{0};
    std::atomic<uint8_t> state{kQueued};

    void reset(Waker&& incoming_waker) noexcept
    {
        waker = std::move(incoming_waker);
        next = nullptr;
        fifo_next = nullptr;
        fifo_head = nullptr;
        fifo_tail = nullptr;
        wake_next = nullptr;
        refs.store(2, std::memory_order_relaxed);  // 1 awaitable + 1 semaphore stack
        state.store(kQueued, std::memory_order_relaxed);
    }
};
static_assert(alignof(AsyncSemaphoreWaitNode) >= 16,
              "AsyncSemaphoreWaitNode alignment must keep low tag bits clear");

inline thread_local bool t_semaphore_node_pool_destroyed = false;

class AsyncSemaphoreNodePool
{
public:
    static constexpr size_t kMaxCached = 512;

    AsyncSemaphoreNodePool() noexcept = default;

    ~AsyncSemaphoreNodePool()
    {
        m_alive = false;
        t_semaphore_node_pool_destroyed = true;
        while (m_count > 0) {
            delete m_free[--m_count];
        }
    }

    AsyncSemaphoreWaitNode* acquire(Waker&& waker) noexcept
    {
        AsyncSemaphoreWaitNode* node = nullptr;
        if (m_alive && m_count > 0) {
            node = m_free[--m_count];
        } else {
            node = new (std::nothrow) AsyncSemaphoreWaitNode{};
        }
        if (node != nullptr) {
            node->reset(std::move(waker));
        }
        return node;
    }

    void release(AsyncSemaphoreWaitNode* node) noexcept
    {
        if (node == nullptr) {
            return;
        }
        node->waker = Waker{};
        node->next = nullptr;
        node->fifo_next = nullptr;
        node->fifo_head = nullptr;
        node->fifo_tail = nullptr;
        node->wake_next = nullptr;
        if (m_alive && m_count < kMaxCached) {
            m_free[m_count++] = node;
        } else {
            delete node;
        }
    }

private:
    AsyncSemaphoreWaitNode* m_free[kMaxCached]{};
    size_t m_count = 0;
    bool m_alive = true;
};

inline AsyncSemaphoreNodePool& async_semaphore_node_pool() noexcept
{
    thread_local AsyncSemaphoreNodePool pool;
    return pool;
}

inline AsyncSemaphoreWaitNode* acquire_semaphore_wait_node(Waker&& waker) noexcept
{
    if (t_semaphore_node_pool_destroyed) {
        auto* node = new (std::nothrow) AsyncSemaphoreWaitNode{};
        if (node != nullptr) {
            node->reset(std::move(waker));
        }
        return node;
    }
    return async_semaphore_node_pool().acquire(std::move(waker));
}

inline void recycle_semaphore_wait_node(AsyncSemaphoreWaitNode* node) noexcept
{
    if (node == nullptr) {
        return;
    }
    if (t_semaphore_node_pool_destroyed) {
        delete node;
        return;
    }
    async_semaphore_node_pool().release(node);
}

inline void release_semaphore_wait_node_ref(AsyncSemaphoreWaitNode* node) noexcept
{
    if (node != nullptr && node->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        recycle_semaphore_wait_node(node);
    }
}

}  // namespace detail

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
    using Waiter = detail::AsyncSemaphoreWaitNode;
    class AcquireGuardAwaitable;

    class AcquireAwaitable
    {
    public:
        explicit AcquireAwaitable(AsyncSemaphore& sem) noexcept
            : m_sem(&sem)
        {
        }

        AcquireAwaitable(AcquireAwaitable&& other) noexcept
            : m_sem(std::exchange(other.m_sem, nullptr))
            , m_node(std::exchange(other.m_node, nullptr))
            , m_acquired(std::exchange(other.m_acquired, false))
            , m_resumed(std::exchange(other.m_resumed, false))
        {
        }

        AcquireAwaitable& operator=(AcquireAwaitable&& other) noexcept
        {
            if (this != &other) {
                cancel_or_cleanup();
                m_sem = std::exchange(other.m_sem, nullptr);
                m_node = std::exchange(other.m_node, nullptr);
                m_acquired = std::exchange(other.m_acquired, false);
                m_resumed = std::exchange(other.m_resumed, false);
            }
            return *this;
        }

        AcquireAwaitable(const AcquireAwaitable&) = delete;
        AcquireAwaitable& operator=(const AcquireAwaitable&) = delete;

        ~AcquireAwaitable()
        {
            cancel_or_cleanup();
        }

        bool await_ready() noexcept
        {
            if (m_sem == nullptr) {
                return true;
            }
            if (m_sem->try_acquire(1)) {
                m_acquired = true;
                return true;
            }
            return m_sem->is_closed();
        }

        template <typename Promise>
        bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
        {
            if (m_sem == nullptr) {
                return false;
            }
            Waiter* node = nullptr;
            uintptr_t state = m_sem->m_state.load(std::memory_order_acquire);
            for (;;) {
                if (state == kClosedState) {
                    discard_unpushed_node(node);
                    m_acquired = false;
                    return false;
                }
                if ((state & kPermitTag) != 0u) {
                    const size_t current = static_cast<size_t>(state >> 1);
                    const uintptr_t next = encode_permits(current - 1);
                    if (m_sem->m_state.compare_exchange_weak(
                            state,
                            next,
                            std::memory_order_acq_rel,
                            std::memory_order_acquire)) {
                        discard_unpushed_node(node);
                        m_acquired = true;
                        return false;
                    }
                    continue;
                }

                if (node == nullptr) {
                    node = detail::acquire_semaphore_wait_node(Waker(handle));
                    if (node == nullptr) {
                        m_acquired = false;
                        return false;
                    }
                }
                node->next = reinterpret_cast<Waiter*>(state);
                m_node = node;
                if (m_sem->m_state.compare_exchange_weak(
                        state,
                        reinterpret_cast<uintptr_t>(node),
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    return true;
                }
                m_node = nullptr;
            }
        }

        [[nodiscard]] bool await_resume() noexcept
        {
            return consume_resume_state();
        }

    private:
        friend class AcquireGuardAwaitable;

        bool consume_resume_state() noexcept
        {
            m_resumed = true;
            if (m_node != nullptr) {
                auto* node = std::exchange(m_node, nullptr);
                m_acquired = (node->state.load(std::memory_order_acquire) == Waiter::kGranted);
                detail::release_semaphore_wait_node_ref(node);
            }
            return m_acquired;
        }

        static void discard_unpushed_node(Waiter*& node) noexcept
        {
            if (node != nullptr) {
                detail::recycle_semaphore_wait_node(std::exchange(node, nullptr));
            }
        }

        void cancel_or_cleanup() noexcept
        {
            if (m_node != nullptr) {
                auto* node = std::exchange(m_node, nullptr);
                uint8_t expected = Waiter::kQueued;
                if (node->state.compare_exchange_strong(
                        expected,
                        Waiter::kAborted,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    node->waker = Waker{};
                } else if (!m_resumed && expected == Waiter::kGranted && m_sem != nullptr) {
                    m_sem->release(1);
                }
                detail::release_semaphore_wait_node_ref(node);
                return;
            }
            if (!m_resumed && m_acquired && m_sem != nullptr) {
                m_acquired = false;
                m_sem->release(1);
            }
        }

        AsyncSemaphore* m_sem = nullptr;
        Waiter* m_node = nullptr;
        bool m_acquired = false;
        bool m_resumed = false;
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
            if (!m_inner.consume_resume_state()) {
                return AsyncSemaphoreGuard{};
            }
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

    ~AsyncSemaphore()
    {
        close();
    }

    AsyncSemaphore(const AsyncSemaphore&) = delete;
    AsyncSemaphore& operator=(const AsyncSemaphore&) = delete;

    [[nodiscard]] bool is_closed() const noexcept
    {
        return m_state.load(std::memory_order_acquire) == kClosedState;
    }

    void close() noexcept
    {
        const uintptr_t prev = m_state.exchange(kClosedState, std::memory_order_acq_rel);
        if (prev == 0u || prev == kClosedState || (prev & kPermitTag) != 0u) {
            return;
        }
        Waiter* fifo = detach_to_fifo(reinterpret_cast<Waiter*>(prev), nullptr);
        Waiter* wake_head = nullptr;
        Waiter* wake_tail = nullptr;
        while (fifo != nullptr) {
            Waiter* next = fifo->fifo_next;
            fifo->fifo_next = nullptr;
            uint8_t expected = Waiter::kQueued;
            if (fifo->state.compare_exchange_strong(
                    expected,
                    Waiter::kClosed,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                append_wake_node(wake_head, wake_tail, fifo);
            } else {
                detail::release_semaphore_wait_node_ref(fifo);
            }
            fifo = next;
        }
        wake_detached_nodes(wake_head);
    }

    [[nodiscard]] bool try_acquire(size_t permits = 1) noexcept
    {
        uintptr_t state = m_state.load(std::memory_order_acquire);
        if (state == kClosedState) {
            return false;
        }
        if (permits == 0) {
            return true;
        }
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
        Waiter* wake_head = nullptr;
        Waiter* wake_tail = nullptr;

        for (;;) {
            while (remaining > 0 && detached != nullptr) {
                Waiter* waiter = detached;
                detached = waiter->fifo_next;
                waiter->fifo_next = nullptr;
                if (detached == nullptr) {
                    detached_tail = nullptr;
                }
                uint8_t expected = Waiter::kQueued;
                if (waiter->state.compare_exchange_strong(
                        expected,
                        Waiter::kGranted,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    --remaining;
                    append_wake_node(wake_head, wake_tail, waiter);
                } else {
                    detail::release_semaphore_wait_node_ref(waiter);
                }
            }

            // Reclaim any leading aborted waiters in O(1) per dead head.
            while (detached != nullptr &&
                   detached->state.load(std::memory_order_acquire) != Waiter::kQueued) {
                Waiter* dead = detached;
                detached = dead->fifo_next;
                dead->fifo_next = nullptr;
                if (detached == nullptr) {
                    detached_tail = nullptr;
                }
                detail::release_semaphore_wait_node_ref(dead);
            }

            if (remaining == 0 && detached == nullptr) {
                break;
            }

            if (remaining > 0) {
                uintptr_t state = m_state.load(std::memory_order_acquire);
                for (;;) {
                    if (state == kClosedState) {
                        remaining = 0;
                        break;
                    }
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
                        detached = detach_to_fifo(reinterpret_cast<Waiter*>(state), &detached_tail);
                        break;
                    }
                }
                if (remaining == 0 && detached == nullptr) {
                    break;
                }
                continue;
            }

            // O(1) re-link of leftover FIFO queue [detached, detached_tail] without reversing back!
            uintptr_t state = m_state.load(std::memory_order_acquire);
            for (;;) {
                if (state == kClosedState) {
                    while (detached != nullptr) {
                        Waiter* w = detached;
                        detached = w->fifo_next;
                        w->fifo_next = nullptr;
                        uint8_t expected = Waiter::kQueued;
                        if (w->state.compare_exchange_strong(
                                expected,
                                Waiter::kClosed,
                                std::memory_order_acq_rel,
                                std::memory_order_acquire)) {
                            append_wake_node(wake_head, wake_tail, w);
                        } else {
                            detail::release_semaphore_wait_node_ref(w);
                        }
                    }
                    detached_tail = nullptr;
                    break;
                }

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
                        Waiter* newcomer_fifo = detach_to_fifo(
                            reinterpret_cast<Waiter*>(state), &newcomer_tail);
                        if (newcomer_fifo != nullptr) {
                            detached_tail->fifo_next = newcomer_fifo;
                            detached_tail = newcomer_tail;
                        }
                        state = 0u;
                    } else {
                        continue;
                    }
                }

                while (detached != nullptr &&
                       detached->state.load(std::memory_order_acquire) != Waiter::kQueued) {
                    Waiter* dead = detached;
                    detached = dead->fifo_next;
                    dead->fifo_next = nullptr;
                    if (detached == nullptr) {
                        detached_tail = nullptr;
                    }
                    detail::release_semaphore_wait_node_ref(dead);
                }
                if (detached == nullptr) {
                    detached_tail = nullptr;
                    break;
                }

                detached->next = nullptr;
                detached->fifo_head = detached;
                detached->fifo_tail = detached_tail;
                uintptr_t expected_empty = 0u;
                if (m_state.compare_exchange_strong(
                        expected_empty,
                        reinterpret_cast<uintptr_t>(detached),
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    detached = nullptr;
                    detached_tail = nullptr;
                    break;
                }

                detached->fifo_head = nullptr;
                detached->fifo_tail = nullptr;
                state = expected_empty;
            }
            if (remaining == 0 && detached == nullptr) {
                break;
            }
        }

        wake_detached_nodes(wake_head);
    }

    [[nodiscard]] size_t available_permits() const noexcept
    {
        const uintptr_t state = m_state.load(std::memory_order_acquire);
        return (state & kPermitTag) != 0u ? static_cast<size_t>(state >> 1) : 0u;
    }

private:
    static constexpr uintptr_t kPermitTag = 1u;
    static constexpr uintptr_t kClosedState = 2u;
    static constexpr size_t kMaxPermits =
        static_cast<size_t>(std::numeric_limits<uintptr_t>::max() >> 1);

    static void append_wake_node(Waiter*& head, Waiter*& tail, Waiter* node) noexcept
    {
        node->wake_next = nullptr;
        if (tail != nullptr) {
            tail->wake_next = node;
        } else {
            head = node;
        }
        tail = node;
    }

    static void wake_detached_nodes(Waiter* head) noexcept
    {
        while (head != nullptr) {
            Waiter* node = head;
            head = node->wake_next;
            node->wake_next = nullptr;
            Waker waker = std::move(node->waker);
            detail::release_semaphore_wait_node_ref(node);
            waker.wake_up();
        }
    }

    static Waiter* detach_to_fifo(Waiter* raw_top, Waiter** out_tail) noexcept
    {
        Waiter* lifo_reversed_head = nullptr;
        Waiter* lifo_reversed_tail = nullptr;
        Waiter* existing_fifo_head = nullptr;
        Waiter* existing_fifo_tail = nullptr;

        Waiter* cur = raw_top;
        while (cur != nullptr) {
            if (cur->fifo_head != nullptr) {
                existing_fifo_head = cur;
                existing_fifo_tail = cur->fifo_tail;
                cur->fifo_head = nullptr;
                cur->fifo_tail = nullptr;
                break;
            }
            Waiter* next = cur->next;
            cur->next = nullptr;
            cur->fifo_next = nullptr;
            if (cur->state.load(std::memory_order_acquire) != Waiter::kQueued) {
                detail::release_semaphore_wait_node_ref(cur);
                cur = next;
                continue;
            }
            if (lifo_reversed_tail == nullptr) {
                lifo_reversed_tail = cur;
            }
            cur->fifo_next = lifo_reversed_head;
            lifo_reversed_head = cur;
            cur = next;
        }

        if (existing_fifo_head != nullptr) {
            if (lifo_reversed_head != nullptr) {
                existing_fifo_tail->fifo_next = lifo_reversed_head;
                existing_fifo_tail = lifo_reversed_tail;
            }
            if (out_tail != nullptr) {
                *out_tail = existing_fifo_tail;
            }
            return existing_fifo_head;
        }

        if (out_tail != nullptr) {
            *out_tail = lifo_reversed_tail;
        }
        return lifo_reversed_head;
    }

    static constexpr uintptr_t encode_permits(size_t permits) noexcept
    {
        if (permits == 0) {
            return 0u;
        }
        const size_t clamped = permits > kMaxPermits ? kMaxPermits : permits;
        return (static_cast<uintptr_t>(clamped) << 1) | kPermitTag;
    }

    // 0: open, no permits & no waiters
    // 2 (kClosedState): closed, no permits & no waiters
    // bit 0 == 1: open, (state >> 1) available permits, no waiters
    // (state & 0xF) == 0 && state != 0: open, head pointer of LIFO Waiter stack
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
