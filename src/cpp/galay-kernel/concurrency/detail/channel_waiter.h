/**
 * @file channel_waiter.h
 * @brief MPSC/MPMC 异步通道共享的零分配侵入式等待节点与 Vyukov 等待队列
 * @author galay-kernel
 * @version 2.0.0
 *
 * @details 统一 `mpsc::BoundedChannel`、`mpmc::BoundedChannel` 与 `mpmc::UnboundedChannel`
 *          的等待体和等待队列实现：
 *          - 常规无超时等待路径将 `IntrusiveChannelWaiter<T>` 内联于协程帧 awaitable 内，
 *            配合侵入式 Vyukov MPSC `ChannelWaitQueue` 实现挂起与唤醒全程 0 堆分配；
 *          - 带 `.timeout(...)` 路径使用 8 字节侵入式引用计数堆节点（免 `std::shared_ptr`
 *            控制块开销），保证超时立即销毁协程帧时队列中残留节点无悬垂；
 *          - `issue_deferred_wakes` 通过 `DeferredWaker::take_wake()` 先将 `Waker` 拷至栈上
 *            并释放节点引用后再调用 `wake_up()`，彻底消除内联恢复时的回收自旋死锁。
 */

#ifndef GALAY_KERNEL_CONCURRENCY_DETAIL_CHANNEL_WAITER_H
#define GALAY_KERNEL_CONCURRENCY_DETAIL_CHANNEL_WAITER_H

#include "../../core/timeout.hpp"
#include "../../core/waker.h"
#include "channel_cpu_pause.h"
#include "channel_waiter_state.h"
#include "../../../galay-utils/common/defn.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <utility>

namespace galay::kernel::detail
{

struct ChannelWaiterNodeBase
{
    std::atomic<ChannelWaiterNodeBase*> queueNext{nullptr};
};

template <typename T>
struct IntrusiveChannelWaiter;

/**
 * @brief 8 字节侵入式通道等待节点智能指针
 */
template <typename T>
class IntrusiveChannelWaiterPtr
{
public:
    using element_type = IntrusiveChannelWaiter<T>;

    constexpr IntrusiveChannelWaiterPtr() noexcept = default;
    constexpr IntrusiveChannelWaiterPtr(std::nullptr_t) noexcept {}

    IntrusiveChannelWaiterPtr(const IntrusiveChannelWaiterPtr& other) noexcept
        : m_ptr(other.m_ptr)
    {
        if (m_ptr != nullptr) {
            m_ptr->add_ref();
        }
    }

    IntrusiveChannelWaiterPtr(IntrusiveChannelWaiterPtr&& other) noexcept
        : m_ptr(std::exchange(other.m_ptr, nullptr))
    {
    }

    IntrusiveChannelWaiterPtr& operator=(const IntrusiveChannelWaiterPtr& other) noexcept
    {
        if (this != &other) {
            IntrusiveChannelWaiterPtr copy(other);
            swap(copy);
        }
        return *this;
    }

    IntrusiveChannelWaiterPtr& operator=(IntrusiveChannelWaiterPtr&& other) noexcept
    {
        if (this != &other) {
            reset();
            m_ptr = std::exchange(other.m_ptr, nullptr);
        }
        return *this;
    }

    IntrusiveChannelWaiterPtr& operator=(std::nullptr_t) noexcept
    {
        reset();
        return *this;
    }

    ~IntrusiveChannelWaiterPtr() noexcept
    {
        reset();
    }

    [[nodiscard]] static IntrusiveChannelWaiterPtr adopt(element_type* ptr) noexcept
    {
        IntrusiveChannelWaiterPtr result;
        result.m_ptr = ptr;
        return result;
    }

    [[nodiscard]] static IntrusiveChannelWaiterPtr retain(element_type* ptr) noexcept
    {
        if (ptr != nullptr) {
            ptr->add_ref();
        }
        return adopt(ptr);
    }

    [[nodiscard]] static IntrusiveChannelWaiterPtr make_heap(
        Waker waiter_waker,
        TimeoutTimer::ptr timeout_timer = {}) noexcept
    {
        auto* raw = new (std::nothrow) element_type(
            std::move(waiter_waker),
            std::move(timeout_timer),
            false);
        return adopt(raw);
    }

    void reset() noexcept
    {
        if (m_ptr != nullptr) {
            element_type* ptr = std::exchange(m_ptr, nullptr);
            ptr->release_ref();
        }
    }

    void swap(IntrusiveChannelWaiterPtr& other) noexcept
    {
        std::swap(m_ptr, other.m_ptr);
    }

    [[nodiscard]] element_type* get() const noexcept { return m_ptr; }
    [[nodiscard]] element_type* operator->() const noexcept { return m_ptr; }
    [[nodiscard]] element_type& operator*() const noexcept { return *m_ptr; }
    [[nodiscard]] explicit operator bool() const noexcept { return m_ptr != nullptr; }

    [[nodiscard]] friend bool operator==(const IntrusiveChannelWaiterPtr& lhs,
                                         const IntrusiveChannelWaiterPtr& rhs) noexcept
    {
        return lhs.m_ptr == rhs.m_ptr;
    }

    [[nodiscard]] friend bool operator==(const IntrusiveChannelWaiterPtr& lhs,
                                         std::nullptr_t) noexcept
    {
        return lhs.m_ptr == nullptr;
    }

private:
    element_type* m_ptr = nullptr;
};

/**
 * @brief MPSC/MPMC 异步通道共用的侵入式等待体
 */
template <typename T>
struct IntrusiveChannelWaiter : ChannelWaiterNodeBase
{
    std::optional<T> value;
    IntrusiveChannelWaiterPtr<T> deferredWakeNext;
    DeferredWaker localWaker;
    const TimeoutTimer::ptr timeoutTimer;
    DeferredWaker* const completionWaker;
    std::atomic<ChannelWaiterState> state{ChannelWaiterState::kWaiting};
    std::atomic<bool> queued{false};
    std::atomic<uint32_t> refs{1};
    bool ownedByAwaitable{false};
    bool deferredTimeoutWake{false};

    explicit IntrusiveChannelWaiter(Waker waiter_waker,
                                    TimeoutTimer::ptr timeout_timer = {},
                                    bool owned_by_awaitable = false) noexcept
        : localWaker(timeout_timer ? Waker() : std::move(waiter_waker))
        , timeoutTimer(std::move(timeout_timer))
        , completionWaker(timeoutTimer != nullptr
              ? &timeoutTimer->completion_waker()
              : &localWaker)
        , ownedByAwaitable(owned_by_awaitable)
    {
    }

    void add_ref() noexcept
    {
        refs.fetch_add(1, std::memory_order_relaxed);
    }

    void release_ref() noexcept
    {
        if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1 && !ownedByAwaitable) {
            delete this;
        }
    }
};

/**
 * @brief 内联于协程帧 awaitable 的零分配等待体存储槽
 * @note 必须声明在对应 `IntrusiveChannelWaiterPtr<T> m_waiter` 之前，
 *       确保析构时先由 `m_waiter` 释放本地引用，再由本槽等待外部引用归零后原地析构。
 */
template <typename T>
class InlineChannelWaiterStorage
{
public:
    InlineChannelWaiterStorage() noexcept = default;
    InlineChannelWaiterStorage(const InlineChannelWaiterStorage&) = delete;
    InlineChannelWaiterStorage& operator=(const InlineChannelWaiterStorage&) = delete;

    // 仅允许在 await_suspend() 之前（m_constructed == false）移动 awaitable。
    InlineChannelWaiterStorage(InlineChannelWaiterStorage&&) noexcept {}
    InlineChannelWaiterStorage& operator=(InlineChannelWaiterStorage&&) noexcept
    {
        return *this;
    }

    ~InlineChannelWaiterStorage() noexcept
    {
        destroy_when_unreferenced();
    }

    [[nodiscard]] IntrusiveChannelWaiterPtr<T> emplace(Waker waker) noexcept
    {
        destroy_when_unreferenced();
        auto* ptr = std::construct_at(
            reinterpret_cast<IntrusiveChannelWaiter<T>*>(m_storage),
            std::move(waker),
            TimeoutTimer::ptr{},
            true);
        m_constructed = true;
        return IntrusiveChannelWaiterPtr<T>::adopt(ptr);
    }

    void wait_until_only_owner_ref() noexcept
    {
        if (!m_constructed) {
            return;
        }
        auto* ptr = std::launder(reinterpret_cast<IntrusiveChannelWaiter<T>*>(m_storage));
        while (ptr->refs.load(std::memory_order_acquire) > 1) {
            channel_cpu_pause();
        }
    }

private:
    void destroy_when_unreferenced() noexcept
    {
        if (!m_constructed) {
            return;
        }
        auto* ptr = std::launder(reinterpret_cast<IntrusiveChannelWaiter<T>*>(m_storage));
        while (ptr->refs.load(std::memory_order_acquire) != 0) {
            channel_cpu_pause();
        }
        std::destroy_at(ptr);
        m_constructed = false;
    }

    alignas(IntrusiveChannelWaiter<T>) std::byte m_storage[sizeof(IntrusiveChannelWaiter<T>)];
    bool m_constructed = false;
};

/**
 * @brief 把已完成 waiter 追加到 pump 的本地延迟唤醒链。
 */
template <typename T>
inline void append_deferred_channel_wake(IntrusiveChannelWaiterPtr<T>& wakeHead,
                                         IntrusiveChannelWaiter<T>*& wakeTail,
                                         const IntrusiveChannelWaiterPtr<T>& waiter,
                                         bool timeoutWinner) noexcept
{
    waiter->deferredWakeNext.reset();
    waiter->deferredTimeoutWake = timeoutWinner;
    if (wakeTail != nullptr) {
        wakeTail->deferredWakeNext = waiter;
    } else {
        wakeHead = waiter;
    }
    wakeTail = waiter.get();
}

/**
 * @brief 在释放 channel pump 所有权后依次发出唤醒；先释放 waiter 引用再调用 wake_up()，
 *        即使发生同线程内联恢复也能立即观察到 refs == 1 而无自旋死锁。
 */
template <typename T>
inline void issue_deferred_channel_wakes(IntrusiveChannelWaiterPtr<T> wakeHead) noexcept
{
    while (wakeHead) {
        IntrusiveChannelWaiterPtr<T> current = std::move(wakeHead);
        wakeHead = std::move(current->deferredWakeNext);
        const bool timeoutWinner = current->deferredTimeoutWake;
        current->deferredTimeoutWake = false;
        if (timeoutWinner && current->timeoutTimer != nullptr) {
            TimeoutTimer::ptr timer = current->timeoutTimer;
            current.reset();
            timer->wake_timeout_winner();
        } else {
            Waker waker = current->completionWaker->take_wake();
            current.reset();
            waker.wake_up();
        }
    }
}

/**
 * @brief 多生产者入队、单 pump 消费者出队的无锁零分配 Vyukov 侵入式等待队列
 */
template <typename T>
class ChannelWaitQueue
{
public:
    using Waiter = IntrusiveChannelWaiter<T>;
    using WaiterPtr = IntrusiveChannelWaiterPtr<T>;

    ChannelWaitQueue() noexcept
        : m_producerHead(&m_stub)
        , m_consumerTail(&m_stub)
    {
    }

    ChannelWaitQueue(const ChannelWaitQueue&) = delete;
    ChannelWaitQueue& operator=(const ChannelWaitQueue&) = delete;
    ChannelWaitQueue(ChannelWaitQueue&&) = delete;
    ChannelWaitQueue& operator=(ChannelWaitQueue&&) = delete;

    ~ChannelWaitQueue() noexcept
    {
        WaiterPtr ignored;
        while (try_dequeue(ignored)) {
        }
    }

    void enqueue_nonnull(Waiter& node) noexcept
    {
        node.add_ref();
        node.queueNext.store(nullptr, std::memory_order_relaxed);
        m_sizeApprox.fetch_add(1, std::memory_order_relaxed);
        ChannelWaiterNodeBase* const previous =
            m_producerHead.exchange(&node, std::memory_order_acq_rel);
        previous->queueNext.store(&node, std::memory_order_release);
    }

    bool enqueue(const WaiterPtr& waiter) noexcept
    {
        Waiter* const node = waiter.get();
        if (node == nullptr) {
            return false;
        }
        enqueue_nonnull(*node);
        return true;
    }

    bool enqueue(const WaiterPtr& waiter, std::atomic<size_t>& activeCount) noexcept
    {
        Waiter* const node = waiter.get();
        if (node == nullptr) {
            return false;
        }
        size_t current = activeCount.load(std::memory_order_seq_cst);
        while (current != std::numeric_limits<size_t>::max()) {
            if (activeCount.compare_exchange_weak(current,
                                                  current + 1,
                                                  std::memory_order_seq_cst,
                                                  std::memory_order_seq_cst)) {
                enqueue_nonnull(*node);
                return true;
            }
        }
        return false;
    }

    bool try_dequeue(WaiterPtr& waiter) noexcept
    {
        ChannelWaiterNodeBase* tail = m_consumerTail;
        ChannelWaiterNodeBase* next = tail->queueNext.load(std::memory_order_acquire);
        if (tail == &m_stub) {
            if (next == nullptr) {
                if (m_producerHead.load(std::memory_order_acquire) == &m_stub) {
                    return false;
                }
                while ((next = tail->queueNext.load(std::memory_order_acquire)) == nullptr) {
                    channel_cpu_pause();
                }
            }
            m_consumerTail = next;
            tail = next;
            next = tail->queueNext.load(std::memory_order_acquire);
        }

        if (next != nullptr) {
            m_consumerTail = next;
            tail->queueNext.store(nullptr, std::memory_order_relaxed);
            m_sizeApprox.fetch_sub(1, std::memory_order_relaxed);
            waiter = WaiterPtr::adopt(static_cast<Waiter*>(tail));
            return true;
        }

        if (tail != m_producerHead.load(std::memory_order_acquire)) {
            while ((next = tail->queueNext.load(std::memory_order_acquire)) == nullptr) {
                channel_cpu_pause();
            }
            m_consumerTail = next;
            tail->queueNext.store(nullptr, std::memory_order_relaxed);
            m_sizeApprox.fetch_sub(1, std::memory_order_relaxed);
            waiter = WaiterPtr::adopt(static_cast<Waiter*>(tail));
            return true;
        }

        // tail 是队列中最后一个真实节点：重新追加哨兵节点以安全摘离 tail。
        m_stub.queueNext.store(nullptr, std::memory_order_relaxed);
        ChannelWaiterNodeBase* const previous =
            m_producerHead.exchange(&m_stub, std::memory_order_acq_rel);
        previous->queueNext.store(&m_stub, std::memory_order_release);
        while ((next = tail->queueNext.load(std::memory_order_acquire)) == nullptr) {
            channel_cpu_pause();
        }
        m_consumerTail = next;
        tail->queueNext.store(nullptr, std::memory_order_relaxed);
        m_sizeApprox.fetch_sub(1, std::memory_order_relaxed);
        waiter = WaiterPtr::adopt(static_cast<Waiter*>(tail));
        return true;
    }

    [[nodiscard]] size_t size_approx() const noexcept
    {
        return m_sizeApprox.load(std::memory_order_relaxed);
    }

private:
    alignas(::galay::utils::kCacheLineSize)
        std::atomic<ChannelWaiterNodeBase*> m_producerHead;
    alignas(::galay::utils::kCacheLineSize) ChannelWaiterNodeBase* m_consumerTail;
    ChannelWaiterNodeBase m_stub;
    std::atomic<size_t> m_sizeApprox{0};
};

} // namespace galay::kernel::detail

#endif // GALAY_KERNEL_CONCURRENCY_DETAIL_CHANNEL_WAITER_H
