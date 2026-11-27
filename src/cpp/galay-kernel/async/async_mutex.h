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
#include <vector>

namespace galay::kernel
{

class AsyncMutex;
class AsyncMutexAwaitable;

namespace detail
{

struct alignas(16) AsyncMutexWaitNode
{
    AsyncMutexWaitNode* stack_next = nullptr;
    AsyncMutexWaitNode* fifo_next = nullptr;
    DeferredWaker local_waker{};
    TimeoutTimer::ptr timeout_timer{};
    std::atomic<uint32_t> refs{0};
    bool pooled = false;

    void reset_inline(Waker&& waker) noexcept
    {
        stack_next = nullptr;
        fifo_next = nullptr;
        local_waker.~DeferredWaker();
        new (&local_waker) DeferredWaker(std::move(waker));
        timeout_timer.reset();
        refs.store(0, std::memory_order_relaxed);
        pooled = false;
    }

    void reset_timed(TimeoutTimer::ptr timer) noexcept
    {
        stack_next = nullptr;
        fifo_next = nullptr;
        local_waker.~DeferredWaker();
        new (&local_waker) DeferredWaker{};
        timeout_timer = std::move(timer);
        refs.store(2, std::memory_order_relaxed);  // 1 awaitable + 1 mutex queue
        pooled = true;
    }
};

class AsyncMutexTimedNodePool
{
public:
    static constexpr size_t kMaxCached = 512;

    AsyncMutexTimedNodePool()
    {
        m_free.reserve(kMaxCached);
    }

    ~AsyncMutexTimedNodePool()
    {
        m_alive = false;
        for (auto* node : m_free) {
            delete node;
        }
    }

    AsyncMutexWaitNode* acquire(TimeoutTimer::ptr timer)
    {
        AsyncMutexWaitNode* node = nullptr;
        if (!m_free.empty()) {
            node = m_free.back();
            m_free.pop_back();
        } else {
            node = new (std::nothrow) AsyncMutexWaitNode{};
        }
        if (node != nullptr) {
            node->reset_timed(std::move(timer));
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
        if (m_alive && m_free.size() < kMaxCached && m_free.size() < m_free.capacity()) {
            m_free.push_back(node);
        } else {
            delete node;
        }
    }

private:
    std::vector<AsyncMutexWaitNode*> m_free;
    bool m_alive = true;
};

inline AsyncMutexTimedNodePool& async_mutex_node_pool() noexcept
{
    thread_local AsyncMutexTimedNodePool pool;
    return pool;
}

inline void release_mutex_wait_node_ref(AsyncMutexWaitNode* node) noexcept
{
    if (node == nullptr || !node->pooled) {
        return;
    }
    if (node->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        async_mutex_node_pool().release(node);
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
    {
    }

    AsyncMutexAwaitable& operator=(AsyncMutexAwaitable&& other) noexcept
    {
        if (this != &other) {
            release_owned_node();
            m_mutex = std::exchange(other.m_mutex, nullptr);
            m_result = std::move(other.m_result);
            m_timeout_timer = std::move(other.m_timeout_timer);
            m_waiter = std::exchange(other.m_waiter, nullptr);
        }
        return *this;
    }

    ~AsyncMutexAwaitable()
    {
        release_owned_node();
    }

    bool await_ready() noexcept;

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept;

    std::expected<void, IOError> await_resume() noexcept
    {
        if (m_waiter != nullptr && !m_waiter->pooled) {
            m_waiter->local_waker.clear_waker();
            m_waiter = nullptr;
        } else {
            release_owned_node();
        }
        return m_result;
    }

    void mark_timeout() noexcept
    {
        m_result = std::unexpected(IOError(kTimeout, 0));
        release_owned_node();
    }

    void bind_timeout_timer(const TimeoutTimer::ptr& timer) noexcept
    {
        m_timeout_timer = timer;
    }

private:
    friend struct WithTimeout<AsyncMutexAwaitable>;

    void release_owned_node() noexcept
    {
        if (m_waiter != nullptr) {
            auto* node = std::exchange(m_waiter, nullptr);
            if (node->pooled) {
                detail::release_mutex_wait_node_ref(node);
            } else {
                node->local_waker.clear_waker();
            }
        }
    }

    AsyncMutex* m_mutex = nullptr;
    std::expected<void, IOError> m_result{};
    TimeoutTimer::ptr m_timeout_timer{};
    detail::AsyncMutexWaitNode* m_waiter = nullptr;
    detail::AsyncMutexWaitNode m_inline_node{};
};

/**
 * @brief 零分配侵入式 FIFO 异步互斥锁
 */
class AsyncMutex
{
public:
    explicit AsyncMutex(size_t /*initial_capacity*/ = 32) noexcept {}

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

private:
    friend class AsyncMutexAwaitable;

    static constexpr uintptr_t kUnlocked = 0;
    static constexpr uintptr_t kLockedNoWaiters = 1;

    bool try_lock() noexcept
    {
        uintptr_t expected = kUnlocked;
        return m_state.compare_exchange_strong(expected,
                                               kLockedNoWaiters,
                                               std::memory_order_acquire,
                                               std::memory_order_relaxed);
    }

    static bool transfer_lock_to_waiter(detail::AsyncMutexWaitNode* node) noexcept
    {
        if (!node->pooled) {
            // 非超时内联节点：锁所有权直接移交给该等待协程；request_wake 是最后一次触碰帧内存。
            (void)node->local_waker.request_wake();
            return true;
        }

        TimeoutTimer* timer = node->timeout_timer.get();
        if (timer != nullptr) {
            if (!timer->try_complete_operation()) {
                // 超时已先获胜，跳过该失效节点并继续将锁移交给后续等待者或解锁。
                detail::release_mutex_wait_node_ref(node);
                return false;
            }
            auto& gate = timer->completion_waker();
            (void)gate.request_wake();
            detail::release_mutex_wait_node_ref(node);
            return true;
        }

        detail::release_mutex_wait_node_ref(node);
        return false;
    }

    std::atomic<uintptr_t> m_state{kUnlocked};
    detail::AsyncMutexWaitNode* m_fifo_head = nullptr;
};

inline bool AsyncMutexAwaitable::await_ready() noexcept
{
    if (m_mutex != nullptr && m_mutex->try_lock()) {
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
    if (has_timeout) {
        m_waiter = detail::async_mutex_node_pool().acquire(std::move(m_timeout_timer));
        if (m_waiter == nullptr) {
            m_result = std::unexpected(IOError(kOutOfMemory, 0));
            return false;
        }
    } else {
        m_inline_node.reset_inline(Waker(handle));
        m_waiter = &m_inline_node;
    }

    auto waiter = m_waiter;
    uintptr_t state = mutex->m_state.load(std::memory_order_acquire);
    for (;;) {
        if (state == AsyncMutex::kUnlocked) {
            if (mutex->m_state.compare_exchange_weak(state,
                                                     AsyncMutex::kLockedNoWaiters,
                                                     std::memory_order_acquire,
                                                     std::memory_order_acquire)) {
                if (has_timeout) {
                    // 同步抢锁成功：回收队列侧与本地侧的池节点引用。
                    detail::release_mutex_wait_node_ref(waiter);
                    release_owned_node();
                } else {
                    waiter->local_waker.clear_waker();
                    m_waiter = nullptr;
                }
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
