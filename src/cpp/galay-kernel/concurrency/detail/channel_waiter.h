/**
 * @file channel_waiter.h
 * @brief MPSC/MPMC 异步通道共享的池化侵入式等待节点、重入队缓冲与 Vyukov 等待队列
 * @author galay-kernel
 * @version 2.1.0
 *
 * @details 统一 `mpsc::BoundedChannel`、`mpmc::BoundedChannel` 与 `mpmc::UnboundedChannel`
 *          的等待体和等待队列实现：
 *          - 使用线程本地对象池复用的 8 字节侵入式引用计数 `IntrusiveChannelWaiter<T>`，
 *            稳态热路径 0 堆分配，且协程帧提前销毁时无需自旋等待队列排空；
 *          - `ChannelRequeueList<T>` 在挂起/就绪协程帧于 `await_resume()` 前被提前销毁时，
 *            无损归还已认领而未消费的消息，保证通道绝不因取消或提前销毁丢消息；
 *          - `issue_deferred_wakes` 通过 `DeferredWaker::take_wake()` 先将 `Waker` 拷至栈上
 *            并释放节点引用后再调用 `wake_up()`。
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

[[nodiscard]] bool channel_asymmetric_barrier_supported() noexcept;
[[nodiscard]] bool channel_asymmetric_heavy_barrier() noexcept;

inline void channel_asymmetric_light_barrier() noexcept
{
#if defined(__linux__) && (defined(__GNUC__) || defined(__clang__))
    __asm__ __volatile__("" ::: "memory");
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

template <typename T>
struct IntrusiveChannelWaiter;

template <typename T>
class ChannelWaiterPool
{
public:
    static constexpr size_t kMaxCached = 256;

    struct ThreadCache
    {
        void* slots[kMaxCached]{};
        size_t count = 0;
        bool destroyed = false;

        ~ThreadCache() noexcept
        {
            destroyed = true;
            for (size_t i = 0; i < count; ++i) {
                free_raw(slots[i]);
                slots[i] = nullptr;
            }
            count = 0;
        }
    };

    [[nodiscard]] static void* allocate_raw() noexcept
    {
        auto& cache = thread_cache();
        if (!cache.destroyed && cache.count > 0) [[likely]] {
            return cache.slots[--cache.count];
        }
        if constexpr (alignof(IntrusiveChannelWaiter<T>) > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
            return ::operator new(sizeof(IntrusiveChannelWaiter<T>),
                                  std::align_val_t(alignof(IntrusiveChannelWaiter<T>)),
                                  std::nothrow);
        } else {
            return ::operator new(sizeof(IntrusiveChannelWaiter<T>), std::nothrow);
        }
    }

    static void free_raw(void* raw) noexcept
    {
        if (raw == nullptr) {
            return;
        }
        if constexpr (alignof(IntrusiveChannelWaiter<T>) > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
            ::operator delete(raw, std::align_val_t(alignof(IntrusiveChannelWaiter<T>)));
        } else {
            ::operator delete(raw);
        }
    }

    static void recycle(IntrusiveChannelWaiter<T>* node) noexcept
    {
        std::destroy_at(node);
        auto& cache = thread_cache();
        if (!cache.destroyed && cache.count < kMaxCached) [[likely]] {
            cache.slots[cache.count++] = static_cast<void*>(node);
            return;
        }
        free_raw(static_cast<void*>(node));
    }

private:
    static ThreadCache& thread_cache() noexcept
    {
        static thread_local ThreadCache cache;
        return cache;
    }
};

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

    [[nodiscard]] static IntrusiveChannelWaiterPtr make_pooled(
        Waker waiter_waker,
        TimeoutTimer::ptr timeout_timer = {}) noexcept
    {
        void* raw = ChannelWaiterPool<T>::allocate_raw();
        if (raw == nullptr) {
            return {};
        }
        auto* node = std::construct_at(
            static_cast<element_type*>(raw),
            std::move(waiter_waker),
            std::move(timeout_timer),
            true);
        return adopt(node);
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
    bool pooled{false};
    bool deferredTimeoutWake{false};

    explicit IntrusiveChannelWaiter(Waker waiter_waker,
                                    TimeoutTimer::ptr timeout_timer = {},
                                    bool from_pool = false) noexcept
        : localWaker(timeout_timer ? Waker() : std::move(waiter_waker))
        , timeoutTimer(std::move(timeout_timer))
        , completionWaker(timeoutTimer != nullptr
              ? &timeoutTimer->completion_waker()
              : &localWaker)
        , pooled(from_pool)
    {
    }

    void add_ref() noexcept
    {
        refs.fetch_add(1, std::memory_order_relaxed);
    }

    void release_ref() noexcept
    {
        if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (pooled) {
                ChannelWaiterPool<T>::recycle(this);
            } else {
                delete this;
            }
        }
    }
};

/**
 * @brief 接收协程帧提前销毁时归还未消费消息的冷路径缓冲队列
 * @details 正常路径 `m_count == 0` 仅一次无竞争 `relaxed load`，零堆分配、零 RMW。
 */
template <typename T>
class ChannelRequeueList
{
public:
    ChannelRequeueList() noexcept = default;
    ChannelRequeueList(const ChannelRequeueList&) = delete;
    ChannelRequeueList& operator=(const ChannelRequeueList&) = delete;
    ChannelRequeueList(ChannelRequeueList&&) = delete;
    ChannelRequeueList& operator=(ChannelRequeueList&&) = delete;

    ~ChannelRequeueList() noexcept
    {
        Node* in = m_inStack.exchange(nullptr, std::memory_order_relaxed);
        while (in != nullptr) {
            Node* next = in->next;
            delete in;
            in = next;
        }
        Node* out = m_outHead;
        m_outHead = nullptr;
        while (out != nullptr) {
            Node* next = out->next;
            delete out;
            out = next;
        }
    }

    bool push(T&& item) noexcept
    {
        auto* node = new (std::nothrow) Node(std::move(item));
        if (node == nullptr) {
            return false;
        }
        m_count.fetch_add(1, std::memory_order_release);
        Node* head = m_inStack.load(std::memory_order_relaxed);
        do {
            node->next = head;
        } while (!m_inStack.compare_exchange_weak(
            head, node, std::memory_order_release, std::memory_order_relaxed));
        return true;
    }

    template <typename Consume>
    bool try_pop_to(Consume&& consume) noexcept
    {
        if (m_count.load(std::memory_order_relaxed) == 0) [[likely]] {
            return false;
        }
        return try_pop_slow(std::forward<Consume>(consume));
    }

    bool try_pop(T& out) noexcept
    {
        return try_pop_to([&out](T&& item) noexcept {
            out = std::move(item);
        });
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return m_count.load(std::memory_order_acquire) == 0;
    }

    [[nodiscard]] size_t size() const noexcept
    {
        return m_count.load(std::memory_order_relaxed);
    }

private:
    struct Node
    {
        Node* next = nullptr;
        T value;

        explicit Node(T&& item) noexcept
            : value(std::move(item))
        {
        }
    };

    template <typename Consume>
    bool try_pop_slow(Consume&& consume) noexcept
    {
        while (m_popLock.test_and_set(std::memory_order_acquire)) {
            channel_cpu_pause();
        }
        if (m_outHead == nullptr) {
            Node* in = m_inStack.exchange(nullptr, std::memory_order_acq_rel);
            while (in != nullptr) {
                Node* next = in->next;
                in->next = m_outHead;
                m_outHead = in;
                in = next;
            }
        }
        Node* node = m_outHead;
        if (node == nullptr) {
            m_popLock.clear(std::memory_order_release);
            return false;
        }
        m_outHead = node->next;
        m_count.fetch_sub(1, std::memory_order_release);
        m_popLock.clear(std::memory_order_release);
        consume(std::move(node->value));
        delete node;
        return true;
    }

    std::atomic<size_t> m_count{0};
    std::atomic<Node*> m_inStack{nullptr};
    std::atomic_flag m_popLock = ATOMIC_FLAG_INIT;
    Node* m_outHead = nullptr;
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
            ChannelWaiterState expected = ChannelWaiterState::kWaiting;
            (void)ignored->state.compare_exchange_strong(
                expected,
                ChannelWaiterState::kCancelled,
                std::memory_order_acq_rel,
                std::memory_order_acquire);
            ignored->completionWaker->clear_waker();
            ignored.reset();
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
    alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> m_sizeApprox{0};
    alignas(::galay::utils::kCacheLineSize) ChannelWaiterNodeBase* m_consumerTail;
    ChannelWaiterNodeBase m_stub;
};

} // namespace galay::kernel::detail

#endif // GALAY_KERNEL_CONCURRENCY_DETAIL_CHANNEL_WAITER_H
