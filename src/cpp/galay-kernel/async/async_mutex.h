/**
 * @file async_mutex.h
 * @brief 零分配侵入式 FIFO 异步互斥锁
 * @author galay-kernel
 * @version 2.0.0
 *
 * @details 提供协程友好的无锁状态机互斥锁：
 * - 单原子字 `m_state` 同时编码锁占用位与新到达等待者的 Treiber 栈，彻底消除“先检查后重入队”丢唤醒死锁；
 * - 持锁者在 `unlock()` 时将 Treiber 栈反转为私有 FIFO 链表并直接移交锁所有权，保证严格 FIFO 公平性；
 * - 常规 `co_await mutex.lock()` 直接使用协程帧内联节点（0 堆分配、0 shared_ptr）；
 * - 带 `.timeout(...)` 路径使用引用计数池化节点与 `TimeoutTimer::try_complete_operation()` 原子裁决，
 *   超时协程立即安全销毁帧且绝不泄漏锁占用状态。
 */

#ifndef GALAY_KERNEL_ASYNC_MUTEX_H
#define GALAY_KERNEL_ASYNC_MUTEX_H

#include "../core/task.h"
#include "../core/timeout.hpp"
#include "../core/waker.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <coroutine>
#include <expected>
#include <new>
#include <utility>

namespace galay::kernel
{

class AsyncMutex;
class AsyncMutexAwaitable;

namespace detail
{

struct alignas(16) AsyncMutexWaitNode
{
    static constexpr uint8_t kQueued = 0;
    static constexpr uint8_t kGranted = 1;
    static constexpr uint8_t kAborted = 2;

    AsyncMutexWaitNode* stack_next = nullptr;
    AsyncMutexWaitNode* fifo_next = nullptr;
    DeferredWaker local_waker{};
    TimeoutTimer::ptr timeout_timer{};
    std::atomic<uint32_t> refs{0};
    std::atomic<uint8_t> state{kQueued};
    bool has_timeout = false;

    void reset(Waker&& waker, TimeoutTimer::ptr timer) noexcept
    {
        stack_next = nullptr;
        fifo_next = nullptr;
        has_timeout = static_cast<bool>(timer);
        local_waker.~DeferredWaker();
        if (has_timeout) {
            new (&local_waker) DeferredWaker{};
            timeout_timer = std::move(timer);
        } else {
            new (&local_waker) DeferredWaker(std::move(waker));
            timeout_timer.reset();
        }
        refs.store(2, std::memory_order_relaxed);  // 1 awaitable + 1 mutex queue
        state.store(kQueued, std::memory_order_relaxed);
    }
};

inline thread_local bool t_mutex_node_pool_destroyed = false;

class AsyncMutexNodePool
{
public:
    static constexpr size_t kMaxCached = 512;

    AsyncMutexNodePool() noexcept = default;

    ~AsyncMutexNodePool()
    {
        m_alive = false;
        t_mutex_node_pool_destroyed = true;
        while (m_count > 0) {
            delete m_free[--m_count];
        }
    }

    AsyncMutexWaitNode* acquire(Waker&& waker, TimeoutTimer::ptr timer) noexcept
    {
        AsyncMutexWaitNode* node = nullptr;
        if (m_alive && m_count > 0) {
            node = m_free[--m_count];
        } else {
            node = new (std::nothrow) AsyncMutexWaitNode{};
        }
        if (node != nullptr) {
            node->reset(std::move(waker), std::move(timer));
        }
        return node;
    }

    void release(AsyncMutexWaitNode* node) noexcept
    {
        if (node == nullptr) {
            return;
        }
        node->timeout_timer.reset();
        node->local_waker.clear_waker();
        node->stack_next = nullptr;
        node->fifo_next = nullptr;
        node->has_timeout = false;
        if (m_alive && m_count < kMaxCached) {
            m_free[m_count++] = node;
        } else {
            delete node;
        }
    }

private:
    AsyncMutexWaitNode* m_free[kMaxCached]{};
    size_t m_count = 0;
    bool m_alive = true;
};

inline AsyncMutexNodePool& async_mutex_node_pool() noexcept
{
    thread_local AsyncMutexNodePool pool;
    return pool;
}

inline AsyncMutexWaitNode* acquire_mutex_wait_node(Waker&& waker,
                                                   TimeoutTimer::ptr timer) noexcept
{
    if (t_mutex_node_pool_destroyed) {
        auto* node = new (std::nothrow) AsyncMutexWaitNode{};
        if (node != nullptr) {
            node->reset(std::move(waker), std::move(timer));
        }
        return node;
    }
    return async_mutex_node_pool().acquire(std::move(waker), std::move(timer));
}

inline void recycle_mutex_wait_node(AsyncMutexWaitNode* node) noexcept
{
    if (node == nullptr) {
        return;
    }
    if (t_mutex_node_pool_destroyed) {
        node->timeout_timer.reset();
        node->local_waker.clear_waker();
        delete node;
        return;
    }
    async_mutex_node_pool().release(node);
}

inline void release_mutex_wait_node_ref(AsyncMutexWaitNode* node) noexcept
{
    if (node == nullptr) {
        return;
    }
    if (node->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        recycle_mutex_wait_node(node);
    }
}

}  // namespace detail

/**
 * @brief AsyncMutex 的等待体
 */
class AsyncMutexAwaitable : public TimeoutMethods<AsyncMutexAwaitable>
{
public:
    explicit AsyncMutexAwaitable(AsyncMutex* mutex) noexcept
        : m_mutex(mutex)
    {
    }

    AsyncMutexAwaitable(const AsyncMutexAwaitable&) = delete;
    AsyncMutexAwaitable& operator=(const AsyncMutexAwaitable&) = delete;

    AsyncMutexAwaitable(AsyncMutexAwaitable&& other) noexcept
        : m_mutex(std::exchange(other.m_mutex, nullptr))
        , m_result(std::move(other.m_result))
        , m_timeout_timer(std::move(other.m_timeout_timer))
        , m_waiter(std::exchange(other.m_waiter, nullptr))
        , m_fast_acquired(std::exchange(other.m_fast_acquired, false))
        , m_resumed(std::exchange(other.m_resumed, false))
    {
    }

    AsyncMutexAwaitable& operator=(AsyncMutexAwaitable&& other) noexcept
    {
        if (this != &other) {
            cancel_or_cleanup();
            m_mutex = std::exchange(other.m_mutex, nullptr);
            m_result = std::move(other.m_result);
            m_timeout_timer = std::move(other.m_timeout_timer);
            m_waiter = std::exchange(other.m_waiter, nullptr);
            m_fast_acquired = std::exchange(other.m_fast_acquired, false);
            m_resumed = std::exchange(other.m_resumed, false);
        }
        return *this;
    }

    ~AsyncMutexAwaitable()
    {
        cancel_or_cleanup();
    }

    bool await_ready() noexcept;

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept;

    std::expected<void, IOError> await_resume() noexcept
    {
        m_resumed = true;
        m_fast_acquired = false;
        if (m_waiter != nullptr) {
            auto* node = std::exchange(m_waiter, nullptr);
            if (node->state.load(std::memory_order_acquire) ==
                detail::AsyncMutexWaitNode::kGranted) {
                m_result = {};
            } else if (m_result.has_value()) {
                m_result = std::unexpected(IOError(kDisconnectError, ECANCELED));
            }
            detail::release_mutex_wait_node_ref(node);
        }
        return m_result;
    }

    void mark_timeout() noexcept
    {
        m_result = std::unexpected(IOError(kTimeout, 0));
        if (m_waiter != nullptr) {
            uint8_t expected = detail::AsyncMutexWaitNode::kQueued;
            if (m_waiter->state.compare_exchange_strong(
                    expected,
                    detail::AsyncMutexWaitNode::kAborted,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                m_waiter->local_waker.clear_waker();
                detail::release_mutex_wait_node_ref(std::exchange(m_waiter, nullptr));
            }
        }
    }

    void bind_timeout_timer(const TimeoutTimer::ptr& timer) noexcept
    {
        m_timeout_timer = timer;
    }

private:
    friend struct WithTimeout<AsyncMutexAwaitable>;

    void cancel_or_cleanup() noexcept;

    AsyncMutex* m_mutex = nullptr;
    std::expected<void, IOError> m_result{};
    TimeoutTimer::ptr m_timeout_timer{};
    detail::AsyncMutexWaitNode* m_waiter = nullptr;
    bool m_fast_acquired = false;
    bool m_resumed = false;
};

/**
 * @brief 池化引用计数侵入式 FIFO 异步互斥锁
 */
class AsyncMutex
{
public:
    explicit AsyncMutex(size_t /*initial_capacity*/ = 32) noexcept {}

    ~AsyncMutex()
    {
        detail::AsyncMutexWaitNode* fifo = std::exchange(m_fifo_head, nullptr);
        const uintptr_t raw = m_state.exchange(kUnlocked, std::memory_order_acq_rel);

        while (fifo != nullptr) {
            auto* node = fifo;
            fifo = node->fifo_next;
            node->fifo_next = nullptr;
            node->state.store(detail::AsyncMutexWaitNode::kAborted, std::memory_order_release);
            if (node->timeout_timer != nullptr) {
                node->timeout_timer->clear_waker();
                node->timeout_timer.reset();
            }
            node->local_waker.clear_waker();
            detail::release_mutex_wait_node_ref(node);
        }
        if (raw != kUnlocked && raw != kLockedNoWaiters) {
            auto* cursor = reinterpret_cast<detail::AsyncMutexWaitNode*>(raw);
            while (cursor != nullptr) {
                auto* next = cursor->stack_next;
                cursor->stack_next = nullptr;
                cursor->state.store(detail::AsyncMutexWaitNode::kAborted, std::memory_order_release);
                if (cursor->timeout_timer != nullptr) {
                    cursor->timeout_timer->clear_waker();
                    cursor->timeout_timer.reset();
                }
                cursor->local_waker.clear_waker();
                detail::release_mutex_wait_node_ref(cursor);
                cursor = next;
            }
        }
    }

    AsyncMutex(const AsyncMutex&) = delete;
    AsyncMutex& operator=(const AsyncMutex&) = delete;
    AsyncMutex(AsyncMutex&&) = delete;
    AsyncMutex& operator=(AsyncMutex&&) = delete;

    AsyncMutexAwaitable lock() noexcept
    {
        return AsyncMutexAwaitable(this);
    }

    void unlock() noexcept
    {
        for (;;) {
            // 1. 优先按严格 FIFO 顺序唤醒当前持锁者已接管的等待链表。
            while (m_fifo_head != nullptr) {
                detail::AsyncMutexWaitNode* node = m_fifo_head;
                m_fifo_head = node->fifo_next;
                node->fifo_next = nullptr;
                if (transfer_lock_to_waiter(node)) {
                    return;
                }
            }

            // 2. FIFO 链表为空，若没有新入栈等待者则原子释放锁。
            uintptr_t state = m_state.load(std::memory_order_acquire);
            if (state == kLockedNoWaiters) {
                if (m_state.compare_exchange_strong(state,
                                                    kUnlocked,
                                                    std::memory_order_release,
                                                    std::memory_order_acquire)) {
                    return;
                }
            }
            if (state == kUnlocked) {
                return;
            }

            // 3. 原子摘取 Treiber 栈（保持锁占用态 kLockedNoWaiters）并反转为严格 FIFO 顺序。
            const uintptr_t raw_stack =
                m_state.exchange(kLockedNoWaiters, std::memory_order_acq_rel);
            if (raw_stack != kLockedNoWaiters && raw_stack != kUnlocked) {
                detail::AsyncMutexWaitNode* fifo = nullptr;
                auto* cursor = reinterpret_cast<detail::AsyncMutexWaitNode*>(raw_stack);
                while (cursor != nullptr) {
                    detail::AsyncMutexWaitNode* next = cursor->stack_next;
                    cursor->stack_next = nullptr;
                    cursor->fifo_next = fifo;
                    fifo = cursor;
                    cursor = next;
                }
                m_fifo_head = fifo;
            }
        }
    }

    bool is_locked() const noexcept
    {
        return m_state.load(std::memory_order_acquire) != kUnlocked;
    }

    /**
     * @brief 非阻塞尝试立即获取互斥锁，不创建等待者
     * @return 成功获取返回 true，锁已被占用返回 false
     */
    bool try_lock() noexcept
    {
        uintptr_t expected = kUnlocked;
        return m_state.compare_exchange_strong(expected,
                                               kLockedNoWaiters,
                                               std::memory_order_acquire,
                                               std::memory_order_relaxed);
    }

private:
    friend class AsyncMutexAwaitable;

    static constexpr uintptr_t kUnlocked = 0;
    static constexpr uintptr_t kLockedNoWaiters = 1;

    static bool transfer_lock_to_waiter(detail::AsyncMutexWaitNode* node) noexcept
    {
        if (!node->has_timeout) {
            uint8_t expected = detail::AsyncMutexWaitNode::kQueued;
            if (!node->state.compare_exchange_strong(
                    expected,
                    detail::AsyncMutexWaitNode::kGranted,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                detail::release_mutex_wait_node_ref(node);
                return false;
            }
            Waker waker = node->local_waker.take_wake();
            detail::release_mutex_wait_node_ref(node);
            waker.wake_up();
            return true;
        }

        TimeoutTimer* timer = node->timeout_timer.get();
        if (timer != nullptr) {
            if (!timer->try_complete_operation()) {
                // 超时已先获胜，跳过该失效节点并继续将锁移交给后续等待者或解锁。
                detail::release_mutex_wait_node_ref(node);
                return false;
            }
            uint8_t expected = detail::AsyncMutexWaitNode::kQueued;
            if (!node->state.compare_exchange_strong(
                    expected,
                    detail::AsyncMutexWaitNode::kGranted,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                detail::release_mutex_wait_node_ref(node);
                return false;
            }
            Waker waker = timer->completion_waker().take_wake();
            detail::release_mutex_wait_node_ref(node);
            waker.wake_up();
            return true;
        }

        detail::release_mutex_wait_node_ref(node);
        return false;
    }

    std::atomic<uintptr_t> m_state{kUnlocked};
    detail::AsyncMutexWaitNode* m_fifo_head = nullptr;
};

inline void AsyncMutexAwaitable::cancel_or_cleanup() noexcept
{
    if (m_waiter != nullptr) {
        auto* node = std::exchange(m_waiter, nullptr);
        uint8_t expected = detail::AsyncMutexWaitNode::kQueued;
        if (node->state.compare_exchange_strong(
                expected,
                detail::AsyncMutexWaitNode::kAborted,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            node->local_waker.clear_waker();
        } else if (!m_resumed &&
                   expected == detail::AsyncMutexWaitNode::kGranted &&
                   m_mutex != nullptr) {
            m_mutex->unlock();
        }
        detail::release_mutex_wait_node_ref(node);
        return;
    }
    if (!m_resumed && m_fast_acquired && m_mutex != nullptr) {
        m_fast_acquired = false;
        m_mutex->unlock();
    }
}

inline bool AsyncMutexAwaitable::await_ready() noexcept
{
    if (m_mutex != nullptr && m_mutex->try_lock()) {
        m_fast_acquired = true;
        m_result = {};
        return true;
    }
    return false;
}

template <typename Promise>
inline bool AsyncMutexAwaitable::await_suspend(std::coroutine_handle<Promise> handle) noexcept
{
    auto* mutex = m_mutex;
    if (mutex == nullptr) {
        m_result = std::unexpected(IOError(kParamInvalid, 0));
        return false;
    }

    const bool has_timeout = static_cast<bool>(m_timeout_timer);
    m_waiter = detail::acquire_mutex_wait_node(Waker(handle), std::move(m_timeout_timer));
    if (m_waiter == nullptr) {
        m_result = std::unexpected(IOError(kOutOfMemory, 0));
        return false;
    }

    auto waiter = m_waiter;
    uintptr_t state = mutex->m_state.load(std::memory_order_acquire);
    for (;;) {
        if (state == AsyncMutex::kUnlocked) {
            if (mutex->m_state.compare_exchange_weak(state,
                                                     AsyncMutex::kLockedNoWaiters,
                                                     std::memory_order_acquire,
                                                     std::memory_order_acquire)) {
                m_waiter = nullptr;
                detail::recycle_mutex_wait_node(waiter);
                m_fast_acquired = true;
                m_result = {};
                return false;
            }
            continue;
        }

        waiter->stack_next = (state == AsyncMutex::kLockedNoWaiters)
            ? nullptr
            : reinterpret_cast<detail::AsyncMutexWaitNode*>(state);
        if (mutex->m_state.compare_exchange_weak(state,
                                                 reinterpret_cast<uintptr_t>(waiter),
                                                 std::memory_order_release,
                                                 std::memory_order_acquire)) {
            if (has_timeout) {
                // WithTimeout 在注册定时器后统一调用 timer->arm_waker()。
                return true;
            }
            return waiter->local_waker.arm();
        }
    }
}

}  // namespace galay::kernel

#endif  // GALAY_KERNEL_ASYNC_MUTEX_H
