/**
 * @file bounded_channel.h
 * @brief 有界 MPSC 异步通道。
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 默认数据通路是共享 ring，多个生产者通过 tail CAS 认领 slot。
 * 已知 producer 数时可构造分片模式：每个 ProducerToken 独占一条 SPSC ring，
 * 唯一消费者按固定配额轮询，生产热路不再有共享 tail CAS。共享模式的异步
 * send 以及两种模式的异步 recv 只挂起协程，不阻塞调度器线程。
 */

#ifndef GALAY_CONCURRENCY_MPSC_BOUNDED_CHANNEL_H
#define GALAY_CONCURRENCY_MPSC_BOUNDED_CHANNEL_H

#include "../../common/error.h"
#include "../../core/timeout.hpp"
#include "../../core/waker.h"
#include "../detail/channel_backoff.h"
#include "../detail/channel_waiter.h"
#include "../detail/channel_waiter_state.h"
#include "../../../galay-utils/common/defn.hpp"
#include <coroutine>

#include <algorithm>
#include <atomic>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace galay::mpsc
{

using kernel::IOError;
using kernel::TimeoutTimer;
using kernel::TimeoutSupport;
using kernel::Waker;
using kernel::WithTimeout;
using kernel::kClosed;
using kernel::kNotReady;
using kernel::kTimeout;

namespace channel_detail = ::galay::kernel::detail;

/**
 * @brief 约束 BoundedChannel 可存储的元素类型。
 * @tparam T 元素类型；必须可移动且移动构造不得抛出异常。
 */
template <typename T>
concept BoundedValue =
    std::movable<T> && std::is_nothrow_move_constructible_v<T>;

struct BoundedChannelTestAccess;

template <BoundedValue T>
class BoundedChannel;

template <BoundedValue T>
class BoundedSendAwaitable;

template <BoundedValue T>
class BoundedRecvAwaitable;

template <BoundedValue T>
class BoundedRecvBatchAwaitable;

namespace bounded_detail
{

enum class WaiterProgress : uint8_t {
    kNotClaimed, ///< waiter 已被其他路径认领或参数无效
    kWaiting,    ///< waiter 尚未完成并已重新进入等待队列
    kCompleted,  ///< waiter 已成功、关闭或失败结束，当前资源事件已处理
    kSkipped     ///< waiter 已结束但未消费当前资源，scanner 必须继续
};

enum class TestHookPoint : uint8_t {
    kSendBeforeArm,
    kRecvBeforeArm,
    kPumpBeforeRelease
};

#if defined(GALAY_MPSC_BOUNDED_TEST_HOOKS)
using TestHook = void (*)(TestHookPoint, void*) noexcept;

inline std::atomic<TestHook> g_test_hook{nullptr};
inline std::atomic<void*> g_testHookContext{nullptr};

inline void set_test_hook(TestHook hook, void* context) noexcept
{
    g_testHookContext.store(context, std::memory_order_release);
    g_test_hook.store(hook, std::memory_order_release);
}

inline void clear_test_hook() noexcept
{
    g_test_hook.store(nullptr, std::memory_order_release);
    g_testHookContext.store(nullptr, std::memory_order_release);
}

inline void invoke_test_hook(TestHookPoint point) noexcept
{
    const TestHook hook = g_test_hook.load(std::memory_order_acquire);
    if (hook != nullptr) {
        hook(point, g_testHookContext.load(std::memory_order_acquire));
    }
}
#else
inline void invoke_test_hook(TestHookPoint) noexcept {}
#endif

/**
 * @brief BoundedChannel 的异步等待体（统一复用共享侵入式节点）。
 * @tparam T 通道元素类型。
 * @details 接收者使用 value 保存交接到的消息；发送者使用 value 保存待发送消息。
 */
template <BoundedValue T>
using ChannelWaiter = channel_detail::IntrusiveChannelWaiter<T>;

template <BoundedValue T>
using ChannelWaiterPtr = channel_detail::IntrusiveChannelWaiterPtr<T>;

/**
 * @brief 等待已被对端认领的 waiter 完成有限的值搬运和状态发布窗口。
 * @tparam T 通道元素类型。
 * @param waiter 当前状态可能为 kFulfilling 的等待体。
 * @return 无返回值
 * @note 这里只等待一次有限发布窗口，不等待 ring 的满或空条件。
 */
template <BoundedValue T>
void wait_for_fulfillment(ChannelWaiter<T>& waiter) noexcept
{
    while (waiter.state.load(std::memory_order_acquire) ==
           channel_detail::ChannelWaiterState::kFulfilling) {
        channel_detail::channel_cpu_pause();
    }
}

} // namespace bounded_detail

/**
 * @brief 异步发送等待体。
 * @tparam T 通道元素类型。
 * @details 满时挂起协程而不阻塞线程；结果通过 std::expected<void, IOError> 返回。
 */
template <BoundedValue T>
class BoundedSendAwaitable : public TimeoutSupport<BoundedSendAwaitable<T>>
{
public:
    /**
     * @brief 创建异步发送等待体。
     * @param channel 目标通道的非拥有指针，等待体完成前必须保持有效。
     * @param value 待发送值，所有权移入等待体。
     */
    explicit BoundedSendAwaitable(BoundedChannel<T>* channel, T&& value)
        : m_channel(channel), m_value(std::move(value)) {}

    BoundedSendAwaitable(const BoundedSendAwaitable&) = delete;
    BoundedSendAwaitable& operator=(const BoundedSendAwaitable&) = delete;

    BoundedSendAwaitable(BoundedSendAwaitable&& other) noexcept
        : m_channel(std::exchange(other.m_channel, nullptr))
        , m_value(std::move(other.m_value))
        , m_waiter(std::move(other.m_waiter))
        , m_timeoutTimer(std::move(other.m_timeoutTimer))
        , m_sent(other.m_sent)
        , m_timedOut(other.m_timedOut)
        , m_notReady(other.m_notReady)
        , m_resumed(std::exchange(other.m_resumed, true))
    {
    }

    BoundedSendAwaitable& operator=(BoundedSendAwaitable&& other) noexcept(
        std::is_nothrow_move_assignable_v<T>)
    {
        if (this != &other) {
            cancel_pending_on_destroy();
            m_channel = std::exchange(other.m_channel, nullptr);
            m_value = std::move(other.m_value);
            m_waiter = std::move(other.m_waiter);
            m_timeoutTimer = std::move(other.m_timeoutTimer);
            m_sent = other.m_sent;
            m_timedOut = other.m_timedOut;
            m_notReady = other.m_notReady;
            m_resumed = std::exchange(other.m_resumed, true);
        }
        return *this;
    }

    ~BoundedSendAwaitable() noexcept
    {
        cancel_pending_on_destroy();
    }

    /**
     * @brief 尝试在不挂起协程的情况下完成发送。
     * @return 已发送或通道已关闭时返回 true；需要注册发送等待者时返回 false。
     */
    bool await_ready() noexcept;

    /**
     * @brief 注册发送等待者，并在注册后重新检查发送或关闭状态。
     * @tparam Promise 调用方协程 promise 类型。
     * @param handle 当前调用方的协程句柄。
     * @return 需要等待接收方释放容量时返回 true；已同步完成或失败时返回 false。
     * @note 该函数只挂起协程，不阻塞调度器线程。
     */
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept;

    /**
     * @brief 获取异步发送结果。
     * @return 成功返回空 expected；关闭、超时或等待队列失败分别返回
     *         IOError(kClosed)、IOError(kTimeout) 或 IOError(kNotReady)。
     */
    std::expected<void, IOError> await_resume() noexcept;

    /**
     * @brief 由超时设施尝试取消尚未被对端认领的发送等待者。
     * @return 无返回值
     * @note 已进入值搬运阶段的 waiter 不会被超时路径抢占。
     */
    void mark_timeout() noexcept;

private:
    friend struct WithTimeout<BoundedSendAwaitable<T>>;

    /**
     * @brief 把 WithTimeout 的完成权绑定到后续发布的 channel waiter。
     * @param timer 定时器
     * @return 无返回值
     */
    void bind_timeout_timer(const TimeoutTimer::ptr& timer) noexcept
    {
        m_timeoutTimer = timer;
    }

    void cancel_pending_on_destroy() noexcept;

    BoundedChannel<T>* m_channel;
    T m_value;
    bounded_detail::ChannelWaiterPtr<T> m_waiter;
    TimeoutTimer::ptr m_timeoutTimer;
    bool m_sent = false;
    bool m_timedOut = false;
    bool m_notReady = false;
    bool m_resumed = false;
};

/**
 * @brief 异步单条接收等待体。
 * @tparam T 通道元素类型。
 * @details 空时挂起协程而不阻塞线程；关闭和超时通过 IOError 返回。
 */
template <BoundedValue T>
class BoundedRecvAwaitable : public TimeoutSupport<BoundedRecvAwaitable<T>>
{
public:
    /**
     * @brief 创建异步单条接收等待体。
     * @param channel 目标通道的非拥有指针，等待体完成前必须保持有效。
     */
    explicit BoundedRecvAwaitable(BoundedChannel<T>* channel)
        : m_channel(channel) {}

    BoundedRecvAwaitable(const BoundedRecvAwaitable&) = delete;
    BoundedRecvAwaitable& operator=(const BoundedRecvAwaitable&) = delete;

    BoundedRecvAwaitable(BoundedRecvAwaitable&& other) noexcept
        : m_channel(std::exchange(other.m_channel, nullptr))
        , m_ready(std::move(other.m_ready))
        , m_waiter(std::move(other.m_waiter))
        , m_timeoutTimer(std::move(other.m_timeoutTimer))
        , m_timedOut(other.m_timedOut)
        , m_failed(other.m_failed)
        , m_resumed(std::exchange(other.m_resumed, true))
    {
    }

    BoundedRecvAwaitable& operator=(BoundedRecvAwaitable&& other) noexcept(
        std::is_nothrow_move_assignable_v<T>)
    {
        if (this != &other) {
            cancel_pending_on_destroy();
            m_channel = std::exchange(other.m_channel, nullptr);
            m_ready = std::move(other.m_ready);
            m_waiter = std::move(other.m_waiter);
            m_timeoutTimer = std::move(other.m_timeoutTimer);
            m_timedOut = other.m_timedOut;
            m_failed = other.m_failed;
            m_resumed = std::exchange(other.m_resumed, true);
        }
        return *this;
    }

    ~BoundedRecvAwaitable() noexcept
    {
        cancel_pending_on_destroy();
    }

    /**
     * @brief 尝试在不挂起协程的情况下接收一条消息。
     * @return 已取得消息或通道已关闭时返回 true；需要注册接收等待者时返回 false。
     */
    bool await_ready() noexcept;

    /**
     * @brief 注册接收等待者，并在注册后重新检查数据或关闭状态。
     * @tparam Promise 调用方协程 promise 类型。
     * @param handle 当前调用方的协程句柄。
     * @return 需要等待生产者提供消息时返回 true；已同步完成或失败时返回 false。
     * @note 该函数只挂起协程，不阻塞调度器线程。
     */
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept;

    /**
     * @brief 获取异步单条接收结果。
     * @return 成功返回收到的消息；关闭、超时或等待队列失败分别返回
     *         IOError(kClosed)、IOError(kTimeout) 或 IOError(kNotReady)。
     */
    std::expected<T, IOError> await_resume() noexcept;

    /**
     * @brief 由超时设施尝试取消尚未被对端认领的接收等待者。
     * @return 无返回值
     * @note 已进入值搬运阶段的 waiter 不会被超时路径抢占。
     */
    void mark_timeout() noexcept;

private:
    friend struct WithTimeout<BoundedRecvAwaitable<T>>;

    /**
     * @brief 把 WithTimeout 的完成权绑定到后续发布的 channel waiter。
     * @param timer 定时器
     * @return 无返回值
     */
    void bind_timeout_timer(const TimeoutTimer::ptr& timer) noexcept
    {
        m_timeoutTimer = timer;
    }

    void cancel_pending_on_destroy() noexcept;

    BoundedChannel<T>* m_channel;
    std::optional<T> m_ready;
    bounded_detail::ChannelWaiterPtr<T> m_waiter;
    TimeoutTimer::ptr m_timeoutTimer;
    bool m_timedOut = false;
    bool m_failed = false;
    bool m_resumed = false;
};

/**
 * @brief 异步批量接收等待体。
 * @tparam T 通道元素类型。
 * @details 等待至少一条消息，恢复时尽量补齐请求数量；不会阻塞调度器线程。
 */
template <BoundedValue T>
class BoundedRecvBatchAwaitable : public TimeoutSupport<BoundedRecvBatchAwaitable<T>>
{
public:
    /**
     * @brief 创建异步批量接收等待体。
     * @param channel 目标通道的非拥有指针，等待体完成前必须保持有效。
     * @param count 单次最多接收的消息数；0 表示立即返回空批次。
     */
    BoundedRecvBatchAwaitable(BoundedChannel<T>* channel, size_t count)
        : m_channel(channel), m_count(count) {}

    BoundedRecvBatchAwaitable(const BoundedRecvBatchAwaitable&) = delete;
    BoundedRecvBatchAwaitable& operator=(const BoundedRecvBatchAwaitable&) = delete;

    BoundedRecvBatchAwaitable(BoundedRecvBatchAwaitable&& other) noexcept
        : m_channel(std::exchange(other.m_channel, nullptr))
        , m_count(other.m_count)
        , m_ready(std::move(other.m_ready))
        , m_waiter(std::move(other.m_waiter))
        , m_timeoutTimer(std::move(other.m_timeoutTimer))
        , m_timedOut(other.m_timedOut)
        , m_failed(other.m_failed)
        , m_resumed(std::exchange(other.m_resumed, true))
    {
    }

    BoundedRecvBatchAwaitable& operator=(BoundedRecvBatchAwaitable&& other) noexcept
    {
        if (this != &other) {
            cancel_pending_on_destroy();
            m_channel = std::exchange(other.m_channel, nullptr);
            m_count = other.m_count;
            m_ready = std::move(other.m_ready);
            m_waiter = std::move(other.m_waiter);
            m_timeoutTimer = std::move(other.m_timeoutTimer);
            m_timedOut = other.m_timedOut;
            m_failed = other.m_failed;
            m_resumed = std::exchange(other.m_resumed, true);
        }
        return *this;
    }

    ~BoundedRecvBatchAwaitable() noexcept
    {
        cancel_pending_on_destroy();
    }

    /**
     * @brief 尝试在不挂起协程的情况下取得一批消息。
     * @return 已取得批次或通道已关闭时返回 true；需要注册接收等待者时返回 false。
     */
    bool await_ready();

    /**
     * @brief 注册批量接收等待者，并在注册后重新检查数据或关闭状态。
     * @tparam Promise 调用方协程 promise 类型。
     * @param handle 当前调用方的协程句柄。
     * @return 需要等待至少一条消息时返回 true；已同步完成或失败时返回 false。
     * @note 该函数只挂起协程，不阻塞调度器线程。
     */
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle);

    /**
     * @brief 获取异步批量接收结果。
     * @return 成功返回最多 count 条消息；关闭、超时或等待队列失败分别返回
     *         IOError(kClosed)、IOError(kTimeout) 或 IOError(kNotReady)。
     */
    std::expected<std::vector<T>, IOError> await_resume();

    /**
     * @brief 由超时设施尝试取消尚未被对端认领的批量接收等待者。
     * @return 无返回值
     * @note 已进入值搬运阶段的 waiter 不会被超时路径抢占。
     */
    void mark_timeout() noexcept;

private:
    friend struct WithTimeout<BoundedRecvBatchAwaitable<T>>;

    /**
     * @brief 把 WithTimeout 的完成权绑定到后续发布的 channel waiter。
     * @param timer 定时器
     * @return 无返回值
     */
    void bind_timeout_timer(const TimeoutTimer::ptr& timer) noexcept
    {
        m_timeoutTimer = timer;
    }

    void cancel_pending_on_destroy() noexcept;

    BoundedChannel<T>* m_channel;
    size_t m_count;
    std::optional<std::vector<T>> m_ready;
    bounded_detail::ChannelWaiterPtr<T> m_waiter;
    TimeoutTimer::ptr m_timeoutTimer;
    bool m_timedOut = false;
    bool m_failed = false;
    bool m_resumed = false;
};

/**
 * @brief 固定容量的多生产者单消费者异步通道。
 * @tparam T 元素类型，要求可移动且移动构造不得抛出异常。
 *
 * @details
 * - 容量会向上取整为不小于 2 的 2 的幂，超出安全上限时钳制到该上限。
 * - 单参数构造使用共享 ring，多个生产者通过 tail CAS 并发认领 slot。
 * - 双参数构造按 producer 数分配 SPSC ring，显式 token 发送不访问共享 tail。
 * - 唯一消费者直接推进 head，不执行消费者间 CAS 或竞争退避。
 * - 共享 ring 的 send() 以及两种模式的 recv()/recv_batch() 只挂起协程，
 *   不阻塞底层线程。
 * - 多生产者之间不保证全局顺序；每个生产者自身发送的消息保持 FIFO。
 * - 高频吞吐路径应使用 drain_to() 批量排空；低频或延迟敏感路径可使用 try_recv()。
 *
 * @note 调用方必须保证同一时刻只有一个消费者执行接收操作。生产者可以代替挂起的
 *       接收协程完成一次 ring 消费；waiter 状态 CAS 保证该逻辑消费者只由一个线程推进。
 * @note 通道是身份对象，不可复制或移动。通道必须存活到所有挂起操作完成或超时。
 * @note try_send() 只有在成功取得 slot 后才移动参数；失败时参数保持未移动。
 */
template <BoundedValue T>
class BoundedChannel
{
private:
    static constexpr size_t kConsumerQuota = 128;
    static constexpr size_t kProducerReleaseBatch = 64;

    struct ProducerSlot
    {
        alignas(T) std::byte storage[sizeof(T)];

        T* raw_storage() noexcept
        {
            return reinterpret_cast<T*>(storage);
        }

        T* value() noexcept
        {
            return std::launder(raw_storage());
        }
    };

    /** @brief 一个 producer 独占写入、唯一 consumer 读取的 ring。 */
    struct ProducerRing
    {
        explicit ProducerRing(size_t ringCapacity)
            : capacity(ringCapacity)
            , releaseStep(compute_release_step(ringCapacity))
            , slots(physical_slot_capacity(ringCapacity))
            , mask(slots.size() - 1)
            , slotData(slots.data())
        {
        }

        static size_t physical_slot_capacity(size_t ringCapacity) noexcept
        {
            return std::bit_ceil(ringCapacity < 2 ? size_t{2} : ringCapacity);
        }

        static constexpr size_t compute_release_step(size_t ringCapacity) noexcept
        {
            if (ringCapacity <= 32) {
                return 1;
            }
            const size_t eighth = ringCapacity / 8;
            return eighth < kProducerReleaseBatch ? eighth : kProducerReleaseBatch;
        }

        size_t slot_index(size_t position) const noexcept
        {
            return position & mask;
        }

        const size_t capacity;
        const size_t releaseStep;
        std::vector<ProducerSlot> slots;
        const size_t mask;
        ProducerSlot* const slotData;

        alignas(::galay::utils::kCacheLineSize) size_t producerTail = 0;
        size_t cachedReleased = 0;
        std::atomic<size_t> published{0};

        alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> consumerHead{0};
        size_t cachedPublished = 0;
        size_t lastReleased = 0;

        alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> released{0};
    };

public:
    static_assert(BoundedValue<T>,
                  "BoundedChannel requires a nothrow-move-constructible T");

    /**
     * @brief 显式 producer 独占句柄。
     * @details 句柄直接绑定一条 SPSC ring，发送热路不读写共享 tail。
     * @note 只能由一个 producer 串行使用；channel 必须比 token 的发送调用活得更久。
     */
    class ProducerToken
    {
    public:
        ProducerToken(const ProducerToken&) = delete;
        ProducerToken& operator=(const ProducerToken&) = delete;

        ProducerToken(ProducerToken&& other) noexcept
            : m_channel(std::exchange(other.m_channel, nullptr))
            , m_ring(std::exchange(other.m_ring, nullptr))
        {
        }

        ProducerToken& operator=(ProducerToken&& other) noexcept
        {
            if (this != &other) {
                std::swap(m_channel, other.m_channel);
                std::swap(m_ring, other.m_ring);
            }
            return *this;
        }

        [[nodiscard]] bool valid() const noexcept
        {
            return m_channel != nullptr && m_ring != nullptr;
        }

    private:
        friend class BoundedChannel;

        ProducerToken() noexcept = default;
        ProducerToken(BoundedChannel* channel, ProducerRing* ring) noexcept
            : m_channel(channel), m_ring(ring)
        {
        }

        [[nodiscard]] bool valid_for(const BoundedChannel* channel) const noexcept
        {
            return m_channel == channel && m_ring != nullptr;
        }

        BoundedChannel* m_channel = nullptr;
        ProducerRing* m_ring = nullptr;
    };

    /**
     * @brief 构造有界 MPSC 通道。
     * @param capacity 期望容量；小值提升到 2，其余向上取整并钳制到安全上限。
     * @note 构造完成后可由多个生产者和唯一消费者并发访问。
     */
    explicit BoundedChannel(size_t capacity)
        : m_perProducerMode(false)
        , m_capacity(normalize_capacity(capacity))
        , m_mask(m_capacity - 1)
        , m_slots(m_capacity)
    {
        for (size_t i = 0; i < m_capacity; ++i) {
            m_slots[i].sequence.store(i, std::memory_order_relaxed);
        }
    }

    /**
     * @brief 构造固定 producer 数的分片有界通道。
     * @param capacity 所有 producer ring 共享的总容量。
     * @param producerCount producer 数；必须在 [1, capacity()] 内，越界时
     *        构造出的通道处于关闭状态。
     * @details 总容量在 producer ring 之间精确分片，每个 token 独占一片。
     *          该模式只支持显式 token 发送；直接 try_send()/send()
     *          不能确定 producer 归属，因此返回失败/kNotReady。
     * @note 调用 close() 前必须先停止并 join 所有 token producer。
     */
    BoundedChannel(size_t capacity, size_t producerCount)
        : m_perProducerMode(true)
        , m_capacity(normalize_capacity(capacity))
        , m_mask(m_capacity - 1)
    {
        if (producerCount == 0 || producerCount > m_capacity) {
            m_producerRingsClosed.store(true, std::memory_order_relaxed);
            return;
        }
        m_producerRings.reserve(producerCount);
        const size_t baseCapacity = m_capacity / producerCount;
        const size_t remainder = m_capacity % producerCount;
        for (size_t producer = 0; producer < producerCount; ++producer) {
            m_producerRings.push_back(std::make_unique<ProducerRing>(
                baseCapacity + (producer < remainder ? 1 : 0)));
        }
        m_activeConsumerRing = m_producerRings[0].get();
    }

    /**
     * @brief 销毁 ring 中尚未消费的已发布消息并释放通道资源。
     * @pre 不得再有并发调用方或挂起在该通道上的 awaitable。
     * @note 析构过程不负责关闭通道或等待其他线程退出。
     */
    ~BoundedChannel() noexcept
    {
        if (uses_producer_rings()) {
            for (const auto& ring : m_producerRings) {
                size_t position =
                    ring->consumerHead.load(std::memory_order_relaxed);
                const size_t published =
                    ring->published.load(std::memory_order_relaxed);
                while (position != published) {
                    std::destroy_at(
                        ring->slotData[position & ring->mask].value());
                    ++position;
                }
            }
            return;
        }
        const size_t head = m_head.load(std::memory_order_relaxed);
        const size_t tail =
            m_tail.load(std::memory_order_relaxed) & kTailPositionMask;
        const size_t pending = tail - head;
        const size_t count = pending < m_capacity ? pending : m_capacity;
        for (size_t i = 0; i < count; ++i) {
            const size_t position = head + i;
            Slot& slot = m_slots[position & m_mask];
            if (slot.sequence.load(std::memory_order_relaxed) == position + 1) {
                std::destroy_at(slot.value());
            }
        }
    }

    /** @brief 禁止复制构造；通道具有唯一身份。 */
    BoundedChannel(const BoundedChannel&) = delete;

    /**
     * @brief 禁止复制赋值；通道具有唯一身份。
     * @return 该操作已禁用，不可调用
     */
    BoundedChannel& operator=(const BoundedChannel&) = delete;

    /** @brief 禁止移动构造，避免使已注册 waiter 持有失效地址。 */
    BoundedChannel(BoundedChannel&&) = delete;

    /**
     * @brief 禁止移动赋值，避免使已注册 waiter 持有失效地址。
     * @return 该操作已禁用，不可调用
     */
    BoundedChannel& operator=(BoundedChannel&&) = delete;

    /**
     * @brief 为分片模式取得一个 producer 独占 token。
     * @return 成功时 valid()==true；非分片模式、通道已关闭或 token 用尽时
     *         返回无效 token。
     */
    [[nodiscard]] ProducerToken make_producer_token() noexcept
    {
        if (!uses_producer_rings() || is_closed()) {
            return ProducerToken();
        }
        const size_t index =
            m_nextProducer.fetch_add(1, std::memory_order_relaxed);
        if (index >= m_producerRings.size()) {
            return ProducerToken();
        }
        return ProducerToken(this, m_producerRings[index].get());
    }

    /**
     * @brief 通过独占 producer ring 尝试发送一条消息。
     * @param token 操作令牌
     * @param value 待设置或处理的值
     * @return 发送成功返回 true；token 无效、已关闭或该 producer 分片已满返回 false。
     * @note 失败不移动 value。
     */
    [[nodiscard]] bool try_send(ProducerToken& token, T&& value) noexcept
    {
        if (!token.valid_for(this)) {
            return false;
        }
        const auto result = producer_ring_enqueue_result(*token.m_ring,
                                                      std::move(value));
        if (result != RingEnqueueResult::kSent) {
            return false;
        }
        if (should_notify_recv_waiters()) {
            request_pump(kRecvWork);
        }
        return true;
    }

    [[nodiscard]] bool try_send(ProducerToken& token, const T& value)
        requires std::copy_constructible<T>
    {
        if (!token.valid_for(this)) {
            return false;
        }
        T copy = value;
        return try_send(token, std::move(copy));
    }

    /**
     * @brief 尝试立即发送一条消息。
     * @param value 待发送消息；只有发送成功时才会被移动。
     * @return true 表示发送成功；false 表示通道已关闭或当前已满。
     * @note 多个生产者可并发调用；tail CAS 竞争在当前调用内通过 CPU hint 重试。
     */
    bool try_send(T&& value)
    {
        const auto result = ring_enqueue_result(std::move(value));
        if (result == RingEnqueueResult::kClosedAndNotify) {
            request_pump(static_cast<uint8_t>(kRecvWork | kSendWork));
        }
        if (result != RingEnqueueResult::kSent) {
            return false;
        }
        if (should_notify_recv_waiters()) {
            request_pump(kRecvWork);
        }
        return true;
    }

    /**
     * @brief 复制并尝试立即发送一条消息。
     * @param value 待复制消息。
     * @return true 表示发送成功；false 表示通道已关闭或当前已满。
     * @note 先创建本地副本，再复用移动发送路径；发送失败不会修改原值。
     */
    bool try_send(const T& value) requires std::copy_constructible<T>
    {
        T copy = value;
        return try_send(std::move(copy));
    }

    /**
     * @brief 异步发送一条消息。
     * @param value 待发送消息；会移动进等待体。
     * @return 可 co_await 的等待体；关闭返回 IOError(kClosed, 0)，超时返回 IOError(kTimeout, 0)。
     * @note 满时挂起协程而不阻塞调度器线程；通道必须在等待期间保持有效。
     */
    BoundedSendAwaitable<T> send(T&& value);

    /**
     * @brief 尝试立即接收一条消息。
     * @return 有消息时返回消息；为空时返回 std::nullopt。关闭不影响排空残留消息。
     * @note 只能由唯一消费者调用；head 通过原子 load/store 推进，不执行消费者 CAS。
     */
    std::optional<T> try_recv()
    {
        std::optional<T> value;
        if (m_requeued.try_pop_to([&value](T&& item) noexcept {
                value.emplace(std::move(item));
            })) {
            return value;
        }
        if (ring_dequeue_to([&value](T&& item) {
                value.emplace(std::move(item));
            })) {
            if (should_notify_send_waiters()) {
                request_pump(kSendWork);
            }
            return value;
        }
        return std::nullopt;
    }

    /**
     * @brief 把消息追加到调用方预留的 vector，且绝不扩容。
     * @param destination 目标 vector；只使用现有 spare capacity。
     * @param maxCount 本次最多排空的消息数。
     * @return 实际追加数量；容量不足或当前为空时返回 0。
     * @note 仅唯一消费者可调用；稳态路径不分配内存，并且整批只做一次
     *       head 提交与一次 send-waiter 探测。
     */
    [[nodiscard]] size_t drain_to(
        std::vector<T>& destination, size_t maxCount) noexcept
    {
        const size_t spare = destination.capacity() - destination.size();
        const size_t limit = std::min(maxCount, spare);
        size_t drained = 0;
        while (drained < limit &&
               m_requeued.try_pop_to([&destination](T&& value) noexcept {
                   destination.push_back(std::move(value));
               })) {
            ++drained;
        }
        if (uses_producer_rings()) {
            drained += producer_ring_drain_to(destination, limit - drained);
            return drained;
        }
        size_t position = m_head.load(std::memory_order_relaxed);
        size_t ringDrained = 0;
        while (drained < limit) {
            Slot& slot = m_slots[position & m_mask];
            if (slot.sequence.load(std::memory_order_acquire) != position + 1) {
                break;
            }
            destination.push_back(std::move(*slot.value()));
            std::destroy_at(slot.value());
            slot.sequence.store(position + m_capacity,
                                std::memory_order_release);
            ++position;
            ++drained;
            ++ringDrained;
        }
        if (ringDrained == 0) {
            return drained;
        }
        m_head.store(position, std::memory_order_release);
        if (should_notify_send_waiters()) {
            request_pump(kSendWork);
        }
        return drained;
    }

    /**
     * @brief 异步接收一条消息。
     * @return 可 co_await 的等待体；关闭且已排空时返回 IOError(kClosed, 0)，超时返回 IOError(kTimeout, 0)。
     * @note 空时挂起协程而不阻塞调度器线程；调用方必须遵守单消费者约束。
     */
    BoundedRecvAwaitable<T> recv();

    /**
     * @brief 异步批量接收消息。
     * @param count 单次最多接收的消息数。
     * @return 可 co_await 的等待体；至少收到一条后尽量补齐至 count 条。
     * @note count 为 0 时立即返回空批次；调用方必须遵守单消费者约束。
     */
    BoundedRecvBatchAwaitable<T> recv_batch(size_t count);

    /**
     * @brief 尝试批量接收消息。
     * @param count 单次最多接收的消息数；0 返回空 vector。
     * @return 收到至少一条消息时返回消息批次；否则返回 std::nullopt。
     * @note 唯一消费者使用本地 head 连续排空，不会等待后续消息来补齐 count。
     */
    std::optional<std::vector<T>> try_recv_batch(size_t count)
    {
        if (count == 0) {
            return std::vector<T>{};
        }

        const size_t initial_cap = std::min<size_t>({count, m_capacity, size_t{64}});
        std::vector<T> values;
        while (values.size() < count &&
               m_requeued.try_pop_to([&values, initial_cap](T&& value) {
                   if (values.empty()) {
                       values.reserve(initial_cap);
                   }
                   values.push_back(std::move(value));
               })) {
        }
        if (uses_producer_rings()) {
            [[maybe_unused]] const size_t drained =
                producer_ring_drain_to(values, count - values.size());
            if (values.empty()) {
                return std::nullopt;
            }
            return values;
        }
        size_t position = m_head.load(std::memory_order_relaxed);
        size_t ringDrained = 0;
        while (values.size() < count) {
            Slot& slot = m_slots[position & m_mask];
            const size_t sequence =
                slot.sequence.load(std::memory_order_acquire);
            if (sequence != position + 1) {
                break;
            }
            if (values.empty()) {
                values.reserve(initial_cap);
            }
            values.push_back(std::move(*slot.value()));
            std::destroy_at(slot.value());
            slot.sequence.store(position + m_capacity,
                                std::memory_order_release);
            ++position;
            ++ringDrained;
        }
        if (values.empty()) {
            return std::nullopt;
        }
        if (ringDrained > 0) {
            m_head.store(position, std::memory_order_release);
            if (should_notify_send_waiters()) {
                request_pump(kSendWork);
            }
        }
        return values;
    }

    /**
     * @brief 关闭通道并唤醒所有等待者。
     * @return 无返回值
     * @details 关闭状态通过原子变量发布，可与发送、接收及其他 close() 调用并发执行。
     * @note 操作幂等；关闭后发送失败，接收仍会先排空 ring 中的残留消息。
     * @note 分片 token 模式下，必须先停止并 join 所有 producer；
     *       旧的共享 ring 模式仍支持与发送并发。
     */
    void close() noexcept
    {
        if (uses_producer_rings()) {
            if (m_producerRingsClosed.exchange(
                    true, std::memory_order_seq_cst)) {
                return;
            }
            request_pump(static_cast<uint8_t>(kRecvWork | kSendWork));
            return;
        }
        const size_t previous =
            m_tail.fetch_or(kTailClosedBit, std::memory_order_acq_rel);
        if ((previous & kTailClosedBit) != 0) {
            return;
        }
        request_pump(static_cast<uint8_t>(kRecvWork | kSendWork));
    }

    /**
     * @brief 查询通道是否已关闭。
     * @return true 表示已关闭。
     */
    bool is_closed() const noexcept
    {
        if (uses_producer_rings()) {
            return m_producerRingsClosed.load(std::memory_order_acquire);
        }
        return (m_tail.load(std::memory_order_acquire) & kTailClosedBit) != 0;
    }

    /**
     * @brief 返回实际生效容量。
     * @return 取整并钳制后的 2 的幂容量。
     */
    size_t capacity() const noexcept
    {
        return m_capacity;
    }

    /**
     * @brief 返回 ring 中的近似消息数。
     * @return 仅供诊断，不可用作同步条件。
     */
    size_t size() const noexcept
    {
        const size_t requeued = m_requeued.size();
        if (uses_producer_rings()) {
            size_t count = requeued;
            for (const auto& ring : m_producerRings) {
                const size_t consumed =
                    ring->consumerHead.load(std::memory_order_acquire);
                const size_t published =
                    ring->published.load(std::memory_order_acquire);
                const size_t pending =
                    published >= consumed ? published - consumed : 0;
                if (count >= m_capacity || pending >= m_capacity - count) {
                    return m_capacity;
                }
                count += pending;
            }
            return count;
        }
        const size_t tail =
            m_tail.load(std::memory_order_relaxed) & kTailPositionMask;
        const size_t head = m_head.load(std::memory_order_relaxed);
        if (tail < head) {
            return requeued;
        }
        const size_t count = tail - head;
        const size_t ringCount = count < m_capacity ? count : m_capacity;
        return ringCount + requeued;
    }

    /**
     * @brief 近似检查 ring 是否为空；结果不可用作同步条件。
     * @return 为空时返回 true，否则返回 false
     */
    bool empty() const noexcept
    {
        return size() == 0;
    }

    /**
     * @brief 近似检查 ring 是否已满；结果不可用作同步条件。
     * @return 近似已满时返回 true，否则返回 false；不可作为同步条件
     */
    bool full() const noexcept
    {
        return size() >= m_capacity;
    }

private:
    // 缓存行隔离大小由 galay-utils/common/cache_line.hpp 统一提供，保证公开模板布局稳定。
    static constexpr size_t kTailClosedBit =
        size_t{1} << (sizeof(size_t) * 8U - 1U);
    static constexpr size_t kTailPositionMask = kTailClosedBit - 1U;
    static constexpr size_t kMaxRingCapacity = kTailClosedBit >> 1U;

    struct Slot
    {
        alignas(T) std::byte storage[sizeof(T)];
        std::atomic<size_t> sequence{0};
        // storage 在 sequence 前，避免高对齐 T 被小成员打断。

        /**
         * @brief 获取尚未开始 T 生命周期的原始存储地址。
         * @return 仅供 std::construct_at 使用的目标地址，不得解引用。
         */
        T* raw_storage() noexcept
        {
            return reinterpret_cast<T*>(storage);
        }

        /**
         * @brief 获取已构造对象的 T 指针。
         * @return T* 指针
         */
        T* value() noexcept
        {
            return std::launder(raw_storage());
        }
    };

    using Waiter = bounded_detail::ChannelWaiter<T>;
    using WaiterPtr = bounded_detail::ChannelWaiterPtr<T>;
    using WaiterQueue = channel_detail::ChannelWaitQueue<T>;

    static constexpr uint8_t kWaiterPathUsed = 0x01;
    static constexpr uint8_t kWaiterBarrierDone = 0x02;

    void register_waiter_path(std::atomic<uint8_t>& pathState) noexcept
    {
        if ((pathState.load(std::memory_order_acquire) & kWaiterBarrierDone) != 0) {
            return;
        }
        pathState.fetch_or(kWaiterPathUsed, std::memory_order_seq_cst);
        if (m_useAsymmetricBarrier.load(std::memory_order_acquire)) {
            if (!channel_detail::channel_asymmetric_heavy_barrier()) {
                m_useAsymmetricBarrier.store(false, std::memory_order_release);
                std::atomic_thread_fence(std::memory_order_seq_cst);
            }
        } else {
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }
        pathState.fetch_or(kWaiterBarrierDone, std::memory_order_release);
    }

    [[nodiscard]] bool should_notify_recv_waiters() const noexcept
    {
        if (m_useAsymmetricBarrier.load(std::memory_order_relaxed)) {
            channel_detail::channel_asymmetric_light_barrier();
            if ((m_recvWaiterPathUsed.load(std::memory_order_relaxed) &
                 kWaiterPathUsed) == 0) [[likely]] {
                return false;
            }
            std::atomic_thread_fence(std::memory_order_seq_cst);
            return m_recvWaiterCount.load(std::memory_order_seq_cst) != 0;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return m_recvWaiterCount.load(std::memory_order_seq_cst) != 0;
    }

    [[nodiscard]] bool should_notify_send_waiters() const noexcept
    {
        if (uses_producer_rings()) {
            return false;
        }
        if (m_useAsymmetricBarrier.load(std::memory_order_relaxed)) {
            channel_detail::channel_asymmetric_light_barrier();
            if ((m_sendWaiterPathUsed.load(std::memory_order_relaxed) &
                 kWaiterPathUsed) == 0) [[likely]] {
                return false;
            }
            std::atomic_thread_fence(std::memory_order_seq_cst);
            return m_sendWaiterCount.load(std::memory_order_seq_cst) != 0;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return m_sendWaiterCount.load(std::memory_order_seq_cst) != 0;
    }

    void requeue_unconsumed_value(T&& value) noexcept
    {
        if (!m_requeued.push(std::move(value))) {
            return;
        }
        if (should_notify_recv_waiters()) {
            request_pump(kRecvWork);
        }
    }

    static void decrement_waiter_count(
        std::atomic<size_t>& activeCount) noexcept
    {
        size_t current = activeCount.load(std::memory_order_seq_cst);
        while (current != 0) {
            if (activeCount.compare_exchange_weak(current,
                                                  current - 1,
                                                  std::memory_order_seq_cst,
                                                  std::memory_order_seq_cst)) {
                return;
            }
        }
    }

    static constexpr uint8_t kPumpRunning = 0x01;
    static constexpr uint8_t kRecvWork = 0x02;
    static constexpr uint8_t kSendWork = 0x04;

    enum class RingEnqueueResult : uint8_t {
        kSent,
        kFull,
        kClosed,
        kClosedAndNotify,
        kUnsupported,
    };

    static void append_deferred_wake(WaiterPtr& wakeHead,
                                   Waiter*& wakeTail,
                                   const WaiterPtr& waiter,
                                   bool timeoutWinner) noexcept
    {
        channel_detail::append_deferred_channel_wake(wakeHead, wakeTail, waiter, timeoutWinner);
    }

    static void issue_deferred_wakes(WaiterPtr wakeHead) noexcept
    {
        channel_detail::issue_deferred_channel_wakes(std::move(wakeHead));
    }

    /**
     * @brief 尝试由唯一 pump owner 认领等待中的 waiter。
     * @param waiter 等待节点
     * @return 成功认领等待节点时返回 true，否则返回 false
     */
    bool claim_waiter(const WaiterPtr& waiter) noexcept
    {
        channel_detail::ChannelWaiterState expected = channel_detail::ChannelWaiterState::kWaiting;
        return waiter->state.compare_exchange_strong(
            expected,
            channel_detail::ChannelWaiterState::kFulfilling,
            std::memory_order_acq_rel,
            std::memory_order_acquire);
    }

    bool enqueue_waiter(WaiterQueue& waiters,
                       std::atomic<size_t>& activeCount,
                       const WaiterPtr& waiter) noexcept
    {
        if (!waiter) {
            return false;
        }
        bool expected = false;
        if (!waiter->queued.compare_exchange_strong(expected,
                                                    true,
                                                    std::memory_order_acq_rel,
                                                    std::memory_order_acquire)) {
            return true;
        }
        if (waiters.enqueue(waiter, activeCount)) {
            if (&activeCount == &m_recvWaiterCount) {
                register_waiter_path(m_recvWaiterPathUsed);
            } else {
                register_waiter_path(m_sendWaiterPathUsed);
            }
            return true;
        }
        waiter->queued.store(false, std::memory_order_release);
        return false;
    }

    bool try_dequeue_waiter(WaiterQueue& waiters, WaiterPtr& waiter) noexcept
    {
        while (waiters.try_dequeue(waiter)) {
            if (waiter && waiter->queued.exchange(false, std::memory_order_acq_rel)) {
                return true;
            }
        }
        return false;
    }

    void synchronize_recv_waiter_path() noexcept
    {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (uses_producer_rings()) {
            for (const auto& ring : m_producerRings) {
                [[maybe_unused]] const size_t published =
                    ring->published.load(std::memory_order_acquire);
            }
            return;
        }
        const size_t position = m_head.load(std::memory_order_relaxed);
        [[maybe_unused]] const size_t published =
            m_slots[position & m_mask].sequence.load(std::memory_order_acquire);
    }

    void synchronize_send_waiter_path() noexcept
    {
        if (uses_producer_rings()) {
            return;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const size_t tail = m_tail.load(std::memory_order_relaxed);
        const size_t position = tail & kTailPositionMask;
        [[maybe_unused]] const size_t released =
            m_slots[position & m_mask].sequence.load(std::memory_order_acquire);
    }

    static size_t normalize_capacity(size_t capacity) noexcept
    {
        if (capacity <= 2) {
            return 2;
        }
        // sequence 差值按有符号半区间解释；同时避免 bit_ceil 在最高位以上溢出。
        if (capacity >= kMaxRingCapacity) {
            return kMaxRingCapacity;
        }
        return std::bit_ceil(capacity);
    }

    [[nodiscard]] bool uses_producer_rings() const noexcept
    {
        return m_perProducerMode;
    }

    RingEnqueueResult producer_ring_enqueue_result(ProducerRing& ring,
                                                T&& value) noexcept
    {
        if (m_producerRingsClosed.load(std::memory_order_acquire)) {
            return RingEnqueueResult::kClosed;
        }

        const size_t position = ring.producerTail;
        if (position - ring.cachedReleased >= ring.capacity) {
            ring.cachedReleased =
                ring.released.load(std::memory_order_acquire);
            if (position - ring.cachedReleased >= ring.capacity) {
                return RingEnqueueResult::kFull;
            }
        }

        ProducerSlot& slot = ring.slotData[position & ring.mask];
        [[maybe_unused]] T* const stored =
            std::construct_at(slot.raw_storage(), std::move(value));
        ring.producerTail = position + 1;
        ring.published.store(position + 1, std::memory_order_release);
        return RingEnqueueResult::kSent;
    }

    RingEnqueueResult ring_enqueue_result(T&& value) noexcept
    {
        if (uses_producer_rings()) {
            return RingEnqueueResult::kUnsupported;
        }
        size_t tail = m_tail.load(std::memory_order_relaxed);
        Slot* slot = nullptr;
        size_t position = 0;
        channel_detail::ChannelBackoff backoff;

        for (;;) {
            // 1. 检查通道是否已关闭
            if ((tail & kTailClosedBit) != 0) {
                return RingEnqueueResult::kClosed;
            }

            // 2. 检查是否达到位置上限
            position = tail;
            if (position == kTailPositionMask) {
                size_t expected = position;
                if (m_tail.compare_exchange_weak(
                        expected,
                        position | kTailClosedBit,
                        std::memory_order_acq_rel,
                        std::memory_order_relaxed)) {
                    return RingEnqueueResult::kClosedAndNotify;
                }
                tail = expected;
                continue;
            }

            // 3. 获取目标 slot 并检查 sequence
            slot = &m_slots[position & m_mask];
            const size_t sequence = slot->sequence.load(std::memory_order_acquire);
            using SignedSize = std::make_signed_t<size_t>;
            const SignedSize difference =
                std::bit_cast<SignedSize>(sequence - position);

            if (difference == 0) {
                // 4. Slot 可用，尝试 CAS 认领
                if (m_tail.compare_exchange_weak(tail,
                                                 position + 1,
                                                 std::memory_order_relaxed,
                                                 std::memory_order_relaxed)) {
                    break; // 成功认领
                }
                // CAS 失败：短自旋退避（同槽位竞争不进入 yield）
                backoff.spin();

            } else if (difference < 0) {
                // 5. Ring 已满
                return RingEnqueueResult::kFull;

            } else {
                // 6. 观察到更新的 tail，重新加载并退避
                tail = m_tail.load(std::memory_order_relaxed);
                backoff.snooze();
            }
        }

        // 7. 写入值并发布
        [[maybe_unused]] T* const stored =
            std::construct_at(slot->raw_storage(), std::move(value));
        slot->sequence.store(position + 1, std::memory_order_release);
        return RingEnqueueResult::kSent;
    }

    /**
     * @brief 白盒测试兼容入口；公开快路径使用 ring_enqueue_result() 区分关闭。
     * @param value 待设置或处理的值
     * @return 消息成功写入 ring 时返回 true，否则返回 false
     */
    bool ring_enqueue(T&& value) noexcept
    {
        const auto result = ring_enqueue_result(std::move(value));
        if (result == RingEnqueueResult::kClosedAndNotify) {
            request_pump(static_cast<uint8_t>(kRecvWork | kSendWork));
        }
        return result == RingEnqueueResult::kSent;
    }

    bool is_closed_and_drained() const noexcept
    {
        if (!m_requeued.empty()) {
            return false;
        }
        if (uses_producer_rings()) {
            if (!m_producerRingsClosed.load(std::memory_order_acquire)) {
                return false;
            }
            for (const auto& ring : m_producerRings) {
                const size_t consumed =
                    ring->consumerHead.load(std::memory_order_acquire);
                const size_t published =
                    ring->published.load(std::memory_order_acquire);
                if (consumed != published) {
                    return false;
                }
            }
            return true;
        }
        const size_t tail = m_tail.load(std::memory_order_acquire);
        if ((tail & kTailClosedBit) == 0) {
            return false;
        }
        return (tail & kTailPositionMask) ==
            m_head.load(std::memory_order_acquire);
    }

    template <typename Consume>
    bool ring_dequeue_to(Consume&& consume) noexcept
    {
        if (uses_producer_rings()) {
            return producer_ring_dequeue_to(std::forward<Consume>(consume));
        }
        const size_t position = m_head.load(std::memory_order_relaxed);
        Slot& slot = m_slots[position & m_mask];
        const size_t sequence = slot.sequence.load(std::memory_order_acquire);
        if (sequence != position + 1) {
            return false;
        }

        consume(std::move(*slot.value()));
        std::destroy_at(slot.value());
        slot.sequence.store(position + m_capacity, std::memory_order_release);
        m_head.store(position + 1, std::memory_order_release);
        return true;
    }

    static void commit_producer_ring_release(ProducerRing& ring,
                                             size_t head) noexcept
    {
        if (head != ring.lastReleased) {
            ring.lastReleased = head;
            ring.released.store(head, std::memory_order_release);
        }
    }

    void advance_consumer_ring() noexcept
    {
        const size_t producerCount = m_producerRings.size();
        const size_t nextIndex =
            m_consumerRingIndex + 1 == producerCount ? 0 : m_consumerRingIndex + 1;
        m_consumerRingIndex = nextIndex;
        m_activeConsumerRing = m_producerRings[nextIndex].get();
        m_consumerQuotaUsed = 0;
    }

    template <typename Consume>
    bool producer_ring_dequeue_to(Consume&& consume) noexcept
    {
        ProducerRing* const activeRing = m_activeConsumerRing;
        if (activeRing == nullptr) [[unlikely]] {
            return false;
        }
        const size_t fastPos =
            activeRing->consumerHead.load(std::memory_order_relaxed);
        if (fastPos != activeRing->cachedPublished) [[likely]] {
            ProducerSlot& slot = activeRing->slotData[fastPos & activeRing->mask];
            consume(std::move(*slot.value()));
            std::destroy_at(slot.value());
            const size_t nextHead = fastPos + 1;
            activeRing->consumerHead.store(nextHead, std::memory_order_relaxed);
            const size_t quotaUsed = m_consumerQuotaUsed + 1;
            const bool rotateRing = (quotaUsed == kConsumerQuota);
            m_consumerQuotaUsed = quotaUsed;
            if (nextHead - activeRing->lastReleased >= activeRing->releaseStep ||
                nextHead == activeRing->cachedPublished ||
                rotateRing) {
                activeRing->lastReleased = nextHead;
                activeRing->released.store(nextHead, std::memory_order_release);
            }
            if (rotateRing) [[unlikely]] {
                advance_consumer_ring();
            }
            return true;
        }
        return producer_ring_dequeue_slow(std::forward<Consume>(consume));
    }

    template <typename Consume>
    bool producer_ring_dequeue_slow(Consume&& consume) noexcept
    {
        const size_t producerCount = m_producerRings.size();
        for (size_t scanned = 0; scanned < producerCount; ++scanned) {
            ProducerRing& ring = *m_activeConsumerRing;
            const size_t position =
                ring.consumerHead.load(std::memory_order_relaxed);
            if (position == ring.cachedPublished) {
                commit_producer_ring_release(ring, position);
                ring.cachedPublished =
                    ring.published.load(std::memory_order_acquire);
                if (position == ring.cachedPublished) {
                    advance_consumer_ring();
                    continue;
                }
            }

            ProducerSlot& slot = ring.slotData[position & ring.mask];
            consume(std::move(*slot.value()));
            std::destroy_at(slot.value());
            const size_t nextHead = position + 1;
            ring.consumerHead.store(nextHead, std::memory_order_relaxed);
            ++m_consumerQuotaUsed;
            const bool rotateRing = (m_consumerQuotaUsed == kConsumerQuota);
            if (nextHead - ring.lastReleased >= ring.releaseStep ||
                nextHead == ring.cachedPublished ||
                rotateRing) {
                ring.lastReleased = nextHead;
                ring.released.store(nextHead, std::memory_order_release);
            }
            if (rotateRing) {
                advance_consumer_ring();
            }
            return true;
        }
        return false;
    }

    size_t producer_ring_drain_to(std::vector<T>& destination,
                                  size_t maxItems) noexcept
    {
        if (maxItems == 0 || m_activeConsumerRing == nullptr) {
            return 0;
        }
        const size_t producerCount = m_producerRings.size();
        size_t totalDrained = 0;
        size_t emptyScanned = 0;
        while (totalDrained < maxItems && emptyScanned < producerCount) {
            ProducerRing& ring = *m_activeConsumerRing;
            const size_t position =
                ring.consumerHead.load(std::memory_order_relaxed);
            if (position == ring.cachedPublished) {
                commit_producer_ring_release(ring, position);
                ring.cachedPublished =
                    ring.published.load(std::memory_order_acquire);
                if (position == ring.cachedPublished) {
                    advance_consumer_ring();
                    ++emptyScanned;
                    continue;
                }
            }
            emptyScanned = 0;
            const size_t available = ring.cachedPublished - position;
            const size_t quotaRemaining = kConsumerQuota - m_consumerQuotaUsed;
            const size_t budget =
                std::min({maxItems - totalDrained, available, quotaRemaining});
            const size_t mask = ring.mask;
            ProducerSlot* const slotData = ring.slotData;
            for (size_t i = 0; i < budget; ++i) {
                ProducerSlot& slot = slotData[(position + i) & mask];
                destination.push_back(std::move(*slot.value()));
                std::destroy_at(slot.value());
            }
            const size_t nextHead = position + budget;
            ring.consumerHead.store(nextHead, std::memory_order_relaxed);
            m_consumerQuotaUsed += budget;
            const bool rotateRing = (m_consumerQuotaUsed >= kConsumerQuota);
            if (nextHead - ring.lastReleased >= ring.releaseStep ||
                nextHead == ring.cachedPublished ||
                rotateRing) {
                ring.lastReleased = nextHead;
                ring.released.store(nextHead, std::memory_order_release);
            }
            if (rotateRing) {
                advance_consumer_ring();
            }
            totalDrained += budget;
        }
        return totalDrained;
    }

    bounded_detail::WaiterProgress try_complete_send_waiter(
        const WaiterPtr& waiter,
        WaiterPtr& wakeHead,
        Waiter*& wakeTail) noexcept
    {
        if (!waiter) {
            return bounded_detail::WaiterProgress::kSkipped;
        }

        TimeoutTimer* const timeoutTimer = waiter->timeoutTimer.get();
        bool timeoutOperationStarted = false;
        if (timeoutTimer != nullptr) {
            const auto start = timeoutTimer->try_begin_operation();
            if (start == TimeoutTimer::OperationStart::kBusy) {
                if (waiter->state.load(std::memory_order_acquire) ==
                        channel_detail::ChannelWaiterState::kWaiting &&
                    enqueue_waiter(m_sendWaiters,
                                  m_sendWaiterCount,
                                  waiter)) {
                    return bounded_detail::WaiterProgress::kWaiting;
                }
                return bounded_detail::WaiterProgress::kSkipped;
            }
            if (start == TimeoutTimer::OperationStart::kTimeoutWon) {
                channel_detail::ChannelWaiterState expected =
                    channel_detail::ChannelWaiterState::kWaiting;
                if (waiter->state.compare_exchange_strong(
                        expected,
                        channel_detail::ChannelWaiterState::kCancelled,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    waiter->value.reset();
                }
                return bounded_detail::WaiterProgress::kSkipped;
            }
            if (start == TimeoutTimer::OperationStart::kOperationWon) {
                return bounded_detail::WaiterProgress::kSkipped;
            }
            timeoutOperationStarted = true;
        }

        if (!claim_waiter(waiter)) {
            if (timeoutOperationStarted) {
                const auto aborted = timeoutTimer->abort_operation();
                if (aborted == TimeoutTimer::OperationAbort::kTimeoutWon) {
                    channel_detail::ChannelWaiterState expected =
                        channel_detail::ChannelWaiterState::kWaiting;
                    if (waiter->state.compare_exchange_strong(
                            expected,
                            channel_detail::ChannelWaiterState::kCancelled,
                            std::memory_order_acq_rel,
                            std::memory_order_acquire)) {
                        waiter->value.reset();
                    }
                    append_deferred_wake(wakeHead, wakeTail, waiter, true);
                }
            }
            return bounded_detail::WaiterProgress::kSkipped;
        }

        if (!waiter->value.has_value()) {
            const bool committed = !timeoutOperationStarted ||
                timeoutTimer->commit_operation();
            waiter->state.store(
                committed ? channel_detail::ChannelWaiterState::kFailed
                          : channel_detail::ChannelWaiterState::kCancelled,
                std::memory_order_release);
            if (committed) {
                append_deferred_wake(wakeHead, wakeTail, waiter, false);
            }
            return bounded_detail::WaiterProgress::kCompleted;
        }

        const auto result = ring_enqueue_result(std::move(*waiter->value));
        if (result == RingEnqueueResult::kSent) {
            waiter->value.reset();
            const bool committed = !timeoutOperationStarted ||
                timeoutTimer->commit_operation();
            waiter->state.store(
                committed ? channel_detail::ChannelWaiterState::kFulfilled
                          : channel_detail::ChannelWaiterState::kCancelled,
                std::memory_order_release);
            if (committed) {
                append_deferred_wake(wakeHead, wakeTail, waiter, false);
                if (should_notify_recv_waiters()) {
                    request_pump(kRecvWork);
                }
            }
            return bounded_detail::WaiterProgress::kCompleted;
        }
        if (result == RingEnqueueResult::kClosed ||
            result == RingEnqueueResult::kClosedAndNotify) {
            if (result == RingEnqueueResult::kClosedAndNotify) {
                request_pump(static_cast<uint8_t>(kRecvWork | kSendWork));
            }
            waiter->value.reset();
            const bool committed = !timeoutOperationStarted ||
                timeoutTimer->commit_operation();
            waiter->state.store(
                committed ? channel_detail::ChannelWaiterState::kClosed
                          : channel_detail::ChannelWaiterState::kCancelled,
                std::memory_order_release);
            if (committed) {
                append_deferred_wake(wakeHead, wakeTail, waiter, false);
            }
            return bounded_detail::WaiterProgress::kCompleted;
        }
        if (result == RingEnqueueResult::kUnsupported) {
            waiter->value.reset();
            const bool committed = !timeoutOperationStarted ||
                timeoutTimer->commit_operation();
            waiter->state.store(
                committed ? channel_detail::ChannelWaiterState::kFailed
                          : channel_detail::ChannelWaiterState::kCancelled,
                std::memory_order_release);
            if (committed) {
                append_deferred_wake(wakeHead, wakeTail, waiter, false);
            }
            return bounded_detail::WaiterProgress::kCompleted;
        }

        if (!enqueue_waiter(m_sendWaiters, m_sendWaiterCount, waiter)) {
            const bool committed = !timeoutOperationStarted ||
                timeoutTimer->commit_operation();
            waiter->state.store(
                committed ? channel_detail::ChannelWaiterState::kFailed
                          : channel_detail::ChannelWaiterState::kCancelled,
                std::memory_order_release);
            if (committed) {
                append_deferred_wake(wakeHead, wakeTail, waiter, false);
            }
            return bounded_detail::WaiterProgress::kCompleted;
        }
        waiter->state.store(channel_detail::ChannelWaiterState::kWaiting,
                            std::memory_order_release);
        if (!timeoutOperationStarted) {
            return bounded_detail::WaiterProgress::kWaiting;
        }

        const auto aborted = timeoutTimer->abort_operation();
        if (aborted == TimeoutTimer::OperationAbort::kRearmed) {
            return bounded_detail::WaiterProgress::kWaiting;
        }
        if (aborted == TimeoutTimer::OperationAbort::kTimeoutWon) {
            channel_detail::ChannelWaiterState expected =
                channel_detail::ChannelWaiterState::kWaiting;
            if (waiter->state.compare_exchange_strong(
                    expected,
                    channel_detail::ChannelWaiterState::kCancelled,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                waiter->value.reset();
            }
            append_deferred_wake(wakeHead, wakeTail, waiter, true);
        }
        return bounded_detail::WaiterProgress::kSkipped;
    }

    bounded_detail::WaiterProgress try_complete_recv_waiter(
        const WaiterPtr& waiter,
        WaiterPtr& wakeHead,
        Waiter*& wakeTail) noexcept
    {
        if (!waiter) {
            return bounded_detail::WaiterProgress::kSkipped;
        }

        TimeoutTimer* const timeoutTimer = waiter->timeoutTimer.get();
        bool timeoutOperationStarted = false;
        if (timeoutTimer != nullptr) {
            const auto start = timeoutTimer->try_begin_operation();
            if (start == TimeoutTimer::OperationStart::kBusy) {
                if (waiter->state.load(std::memory_order_acquire) ==
                        channel_detail::ChannelWaiterState::kWaiting &&
                    enqueue_waiter(m_recvWaiters,
                                  m_recvWaiterCount,
                                  waiter)) {
                    return bounded_detail::WaiterProgress::kWaiting;
                }
                return bounded_detail::WaiterProgress::kSkipped;
            }
            if (start == TimeoutTimer::OperationStart::kTimeoutWon) {
                channel_detail::ChannelWaiterState expected =
                    channel_detail::ChannelWaiterState::kWaiting;
                [[maybe_unused]] const bool cancelled =
                    waiter->state.compare_exchange_strong(
                        expected,
                        channel_detail::ChannelWaiterState::kCancelled,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire);
                return bounded_detail::WaiterProgress::kSkipped;
            }
            if (start == TimeoutTimer::OperationStart::kOperationWon) {
                return bounded_detail::WaiterProgress::kSkipped;
            }
            timeoutOperationStarted = true;
        }

        if (!claim_waiter(waiter)) {
            if (timeoutOperationStarted) {
                const auto aborted = timeoutTimer->abort_operation();
                if (aborted == TimeoutTimer::OperationAbort::kTimeoutWon) {
                    channel_detail::ChannelWaiterState expected =
                        channel_detail::ChannelWaiterState::kWaiting;
                    [[maybe_unused]] const bool cancelled =
                        waiter->state.compare_exchange_strong(
                            expected,
                            channel_detail::ChannelWaiterState::kCancelled,
                            std::memory_order_acq_rel,
                            std::memory_order_acquire);
                    append_deferred_wake(wakeHead, wakeTail, waiter, true);
                }
            }
            return bounded_detail::WaiterProgress::kSkipped;
        }

        if (m_requeued.try_pop_to([&waiter](T&& value) noexcept {
                waiter->value.emplace(std::move(value));
            })) {
            const bool committed = !timeoutOperationStarted ||
                timeoutTimer->commit_operation();
            waiter->state.store(
                committed ? channel_detail::ChannelWaiterState::kFulfilled
                          : channel_detail::ChannelWaiterState::kCancelled,
                std::memory_order_release);
            if (committed) {
                append_deferred_wake(wakeHead, wakeTail, waiter, false);
            }
            return bounded_detail::WaiterProgress::kCompleted;
        }

        if (ring_dequeue_to([&waiter](T&& value) {
                waiter->value.emplace(std::move(value));
            })) {
            const bool committed = !timeoutOperationStarted ||
                timeoutTimer->commit_operation();
            waiter->state.store(
                committed ? channel_detail::ChannelWaiterState::kFulfilled
                          : channel_detail::ChannelWaiterState::kCancelled,
                std::memory_order_release);
            if (committed) {
                append_deferred_wake(wakeHead, wakeTail, waiter, false);
                if (should_notify_send_waiters()) {
                    request_pump(kSendWork);
                }
            }
            return bounded_detail::WaiterProgress::kCompleted;
        }

        if (is_closed_and_drained()) {
            const bool committed = !timeoutOperationStarted ||
                timeoutTimer->commit_operation();
            waiter->state.store(
                committed ? channel_detail::ChannelWaiterState::kClosed
                          : channel_detail::ChannelWaiterState::kCancelled,
                std::memory_order_release);
            if (committed) {
                append_deferred_wake(wakeHead, wakeTail, waiter, false);
            }
            return bounded_detail::WaiterProgress::kCompleted;
        }

        if (!enqueue_waiter(m_recvWaiters, m_recvWaiterCount, waiter)) {
            const bool committed = !timeoutOperationStarted ||
                timeoutTimer->commit_operation();
            waiter->state.store(
                committed ? channel_detail::ChannelWaiterState::kFailed
                          : channel_detail::ChannelWaiterState::kCancelled,
                std::memory_order_release);
            if (committed) {
                append_deferred_wake(wakeHead, wakeTail, waiter, false);
            }
            return bounded_detail::WaiterProgress::kCompleted;
        }
        waiter->state.store(channel_detail::ChannelWaiterState::kWaiting,
                            std::memory_order_release);
        if (!timeoutOperationStarted) {
            return bounded_detail::WaiterProgress::kWaiting;
        }

        const auto aborted = timeoutTimer->abort_operation();
        if (aborted == TimeoutTimer::OperationAbort::kRearmed) {
            return bounded_detail::WaiterProgress::kWaiting;
        }
        if (aborted == TimeoutTimer::OperationAbort::kTimeoutWon) {
            channel_detail::ChannelWaiterState expected =
                channel_detail::ChannelWaiterState::kWaiting;
            [[maybe_unused]] const bool cancelled =
                waiter->state.compare_exchange_strong(
                    expected,
                    channel_detail::ChannelWaiterState::kCancelled,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire);
            append_deferred_wake(wakeHead, wakeTail, waiter, true);
        }
        return bounded_detail::WaiterProgress::kSkipped;
    }

    /**
     * @brief 保留旧白盒签名；生产路径只通过唯一 pump 调用三参数版本。
     * @param waiter 等待节点
     * @param wake 唤醒操作
     * @return 等待节点的推进状态：已完成、继续等待或已跳过
     */
    bounded_detail::WaiterProgress try_complete_send_waiter(
        const WaiterPtr& waiter, bool wake) noexcept
    {
        WaiterPtr wakeHead;
        Waiter* wakeTail = nullptr;
        const auto progress =
            try_complete_send_waiter(waiter, wakeHead, wakeTail);
        if (wake) {
            issue_deferred_wakes(std::move(wakeHead));
        }
        return progress;
    }

    /**
     * @brief 保留旧白盒签名；生产路径只通过唯一 pump 调用三参数版本。
     * @param waiter 等待节点
     * @param wake 唤醒操作
     * @return 等待节点的推进状态：已完成、继续等待或已跳过
     */
    bounded_detail::WaiterProgress try_complete_recv_waiter(
        const WaiterPtr& waiter, bool wake) noexcept
    {
        WaiterPtr wakeHead;
        Waiter* wakeTail = nullptr;
        const auto progress =
            try_complete_recv_waiter(waiter, wakeHead, wakeTail);
        if (wake) {
            issue_deferred_wakes(std::move(wakeHead));
        }
        return progress;
    }

    void request_pump(uint8_t work) noexcept
    {
        uint8_t state = static_cast<uint8_t>(
            m_pumpState.fetch_or(work, std::memory_order_release) | work);
        for (;;) {
            if ((state & kPumpRunning) != 0) {
                return;
            }
            uint8_t expected = state;
            const uint8_t desired = static_cast<uint8_t>(state | kPumpRunning);
            if (m_pumpState.compare_exchange_weak(expected,
                                                  desired,
                                                  std::memory_order_acq_rel,
                                                  std::memory_order_acquire)) {
                run_pump();
                return;
            }
            state = expected;
        }
    }

    void drain_recv_waiters(WaiterPtr& wakeHead, Waiter*& wakeTail) noexcept
    {
        WaiterPtr waiter;
        while (try_dequeue_waiter(m_recvWaiters, waiter)) {
            const auto progress =
                try_complete_recv_waiter(waiter, wakeHead, wakeTail);
            // 重排队先增加新入口，再释放旧入口，避免计数出现零窗口。
            decrement_waiter_count(m_recvWaiterCount);
            if (progress == bounded_detail::WaiterProgress::kWaiting) {
                return;
            }
        }
    }

    void drain_send_waiters(WaiterPtr& wakeHead, Waiter*& wakeTail) noexcept
    {
        WaiterPtr waiter;
        while (try_dequeue_waiter(m_sendWaiters, waiter)) {
            const auto progress =
                try_complete_send_waiter(waiter, wakeHead, wakeTail);
            // 重排队先增加新入口，再释放旧入口，避免计数出现零窗口。
            decrement_waiter_count(m_sendWaiterCount);
            if (progress == bounded_detail::WaiterProgress::kWaiting) {
                return;
            }
        }
    }

    /**
     * @note ownership 释放后只访问本地 waiter 链，inline resume 可安全销毁 channel。
     * @return 无返回值
     */
    void run_pump() noexcept
    {
        WaiterPtr wakeHead;
        Waiter* wakeTail = nullptr;
        for (;;) {
            const uint8_t claimed =
                m_pumpState.fetch_and(kPumpRunning, std::memory_order_acq_rel);
            if ((claimed & kRecvWork) != 0) {
                drain_recv_waiters(wakeHead, wakeTail);
            }
            if ((claimed & kSendWork) != 0) {
                drain_send_waiters(wakeHead, wakeTail);
            }

            bounded_detail::invoke_test_hook(
                bounded_detail::TestHookPoint::kPumpBeforeRelease);
            uint8_t expected = kPumpRunning;
            if (m_pumpState.compare_exchange_strong(expected,
                                                    0,
                                                    std::memory_order_release,
                                                    std::memory_order_acquire)) {
                break;
            }
        }
        issue_deferred_wakes(std::move(wakeHead));
    }

    template <BoundedValue U>
    friend class BoundedSendAwaitable;
    template <BoundedValue U>
    friend class BoundedRecvAwaitable;
    template <BoundedValue U>
    friend class BoundedRecvBatchAwaitable;
    friend struct BoundedChannelTestAccess;

    // 生产者写 tail，唯一逻辑消费者写 head；分离缓存行避免一致性流量互相干扰。
    alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> m_tail{0};
    alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> m_head{0};
    alignas(::galay::utils::kCacheLineSize) std::atomic<uint8_t> m_pumpState{0};
    // 计数覆盖已排队及 pump 正在处理的入口，重排队期间不会短暂降为零。
    alignas(::galay::utils::kCacheLineSize)
        std::atomic<size_t> m_recvWaiterCount{0};
    std::atomic<uint8_t> m_recvWaiterPathUsed{0};
    alignas(::galay::utils::kCacheLineSize)
        std::atomic<size_t> m_sendWaiterCount{0};
    std::atomic<uint8_t> m_sendWaiterPathUsed{0};
    std::atomic<bool> m_useAsymmetricBarrier{
        channel_detail::channel_asymmetric_barrier_supported()};
    const bool m_perProducerMode;
    const size_t m_capacity;
    const size_t m_mask;
    std::vector<Slot> m_slots;
    std::vector<std::unique_ptr<ProducerRing>> m_producerRings;
    alignas(::galay::utils::kCacheLineSize)
        std::atomic<size_t> m_nextProducer{0};
    alignas(::galay::utils::kCacheLineSize)
        std::atomic<bool> m_producerRingsClosed{false};
    alignas(::galay::utils::kCacheLineSize)
        ProducerRing* m_activeConsumerRing = nullptr;
    size_t m_consumerRingIndex = 0;
    size_t m_consumerQuotaUsed = 0;
    channel_detail::ChannelRequeueList<T> m_requeued;
    alignas(::galay::utils::kCacheLineSize)
        WaiterQueue m_recvWaiters;
    WaiterQueue m_sendWaiters;
};

template <BoundedValue T>
inline BoundedSendAwaitable<T> BoundedChannel<T>::send(T&& value)
{
    return BoundedSendAwaitable<T>(this, std::move(value));
}

template <BoundedValue T>
inline BoundedRecvAwaitable<T> BoundedChannel<T>::recv()
{
    return BoundedRecvAwaitable<T>(this);
}

template <BoundedValue T>
inline BoundedRecvBatchAwaitable<T> BoundedChannel<T>::recv_batch(size_t count)
{
    return BoundedRecvBatchAwaitable<T>(this, count);
}

template <BoundedValue T>
inline bool BoundedSendAwaitable<T>::await_ready() noexcept
{
    if (m_channel->uses_producer_rings()) {
        m_notReady = !m_channel->is_closed();
        return true;
    }
    if (m_channel->try_send(std::move(m_value))) {
        m_sent = true;
        return true;
    }
    return m_channel->is_closed();
}

template <BoundedValue T>
template <typename Promise>
inline bool BoundedSendAwaitable<T>::await_suspend(
    std::coroutine_handle<Promise> handle) noexcept
{
    auto* channel = m_channel;
    if (channel->uses_producer_rings()) {
        m_notReady = !channel->is_closed();
        return false;
    }
    if (channel->try_send(std::move(m_value))) {
        m_sent = true;
        return false;
    }
    if (channel->is_closed()) {
        return false;
    }

    TimeoutTimer::ptr timeoutTimer = std::move(m_timeoutTimer);
    const bool hasTimeout = (timeoutTimer != nullptr);
    m_waiter = bounded_detail::ChannelWaiterPtr<T>::make_pooled(
        Waker(handle), std::move(timeoutTimer));
    if (!m_waiter) {
        m_notReady = true;
        return false;
    }
    m_waiter->value.emplace(std::move(m_value));
    auto waiter = m_waiter;
    if (!channel->enqueue_waiter(channel->m_sendWaiters,
                                channel->m_sendWaiterCount,
                                waiter)) {
        waiter->state.store(channel_detail::ChannelWaiterState::kFailed,
                            std::memory_order_release);
        return false;
    }
    channel->synchronize_send_waiter_path();
    if (channel->m_sendWaiterCount.load(std::memory_order_seq_cst) != 0) {
        channel->request_pump(BoundedChannel<T>::kSendWork);
    }
    bounded_detail::invoke_test_hook(
        bounded_detail::TestHookPoint::kSendBeforeArm);
    if (hasTimeout) {
        return true;
    }
    return waiter->completionWaker->arm();
}

template <BoundedValue T>
inline std::expected<void, IOError> BoundedSendAwaitable<T>::await_resume() noexcept
{
    m_resumed = true;
    if (m_sent) {
        return {};
    }
    if (m_waiter) {
        bounded_detail::wait_for_fulfillment(*m_waiter);
        const auto state = m_waiter->state.load(std::memory_order_acquire);
        m_waiter->completionWaker->clear_waker();
        if (state == channel_detail::ChannelWaiterState::kFulfilled) {
            return {};
        }
        if (state == channel_detail::ChannelWaiterState::kClosed) {
            return std::unexpected(IOError(kClosed, 0));
        }
        if (state == channel_detail::ChannelWaiterState::kFailed) {
            return std::unexpected(IOError(kNotReady, 0));
        }
    }
    if (m_timedOut) {
        return std::unexpected(IOError(kTimeout, 0));
    }
    if (m_notReady) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    if (m_channel->is_closed()) {
        return std::unexpected(IOError(kClosed, 0));
    }
    return std::unexpected(IOError(kTimeout, 0));
}

template <BoundedValue T>
inline void BoundedSendAwaitable<T>::cancel_pending_on_destroy() noexcept
{
    if (m_resumed || m_channel == nullptr) {
        return;
    }
    if (!m_waiter) {
        return;
    }
    for (;;) {
        channel_detail::ChannelWaiterState expected =
            channel_detail::ChannelWaiterState::kWaiting;
        if (m_waiter->state.compare_exchange_strong(
                expected,
                channel_detail::ChannelWaiterState::kCancelled,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            m_waiter->value.reset();
            m_waiter->completionWaker->clear_waker();
            if (m_channel->m_sendWaiterCount.load(std::memory_order_seq_cst) != 0) {
                m_channel->request_pump(BoundedChannel<T>::kSendWork);
            }
            break;
        }
        if (expected == channel_detail::ChannelWaiterState::kFulfilling) {
            bounded_detail::wait_for_fulfillment(*m_waiter);
            continue;
        }
        m_waiter->completionWaker->clear_waker();
        break;
    }
    m_waiter.reset();
}

template <BoundedValue T>
inline void BoundedSendAwaitable<T>::mark_timeout() noexcept
{
    m_timedOut = true;
    if (!m_waiter) {
        return;
    }
    channel_detail::ChannelWaiterState expected = channel_detail::ChannelWaiterState::kWaiting;
    bool cancelled = false;
    if (m_waiter->state.compare_exchange_strong(
            expected,
            channel_detail::ChannelWaiterState::kCancelled,
            std::memory_order_acq_rel,
            std::memory_order_acquire)) {
        cancelled = true;
        m_waiter->value.reset();
        m_waiter->completionWaker->clear_waker();
    } else if (expected == channel_detail::ChannelWaiterState::kCancelled) {
        cancelled = true;
        m_waiter->completionWaker->clear_waker();
    }
    if (cancelled) {
        if (m_channel->m_sendWaiterCount.load(std::memory_order_seq_cst) != 0) {
            m_channel->request_pump(BoundedChannel<T>::kSendWork);
        }
    }
}

template <BoundedValue T>
inline bool BoundedRecvAwaitable<T>::await_ready() noexcept
{
    if (auto value = m_channel->try_recv(); value.has_value()) {
        m_ready.emplace(std::move(*value));
        return true;
    }
    return m_channel->is_closed_and_drained();
}

template <BoundedValue T>
template <typename Promise>
inline bool BoundedRecvAwaitable<T>::await_suspend(
    std::coroutine_handle<Promise> handle) noexcept
{
    auto* channel = m_channel;
    if (auto value = channel->try_recv(); value.has_value()) {
        m_ready.emplace(std::move(*value));
        return false;
    }

    TimeoutTimer::ptr timeoutTimer = std::move(m_timeoutTimer);
    const bool hasTimeout = (timeoutTimer != nullptr);
    m_waiter = bounded_detail::ChannelWaiterPtr<T>::make_pooled(
        Waker(handle), std::move(timeoutTimer));
    if (!m_waiter) {
        m_failed = true;
        return false;
    }
    auto waiter = m_waiter;
    if (!channel->enqueue_waiter(channel->m_recvWaiters,
                                channel->m_recvWaiterCount,
                                waiter)) {
        waiter->state.store(channel_detail::ChannelWaiterState::kFailed,
                            std::memory_order_release);
        return false;
    }
    channel->synchronize_recv_waiter_path();
    if (channel->m_recvWaiterCount.load(std::memory_order_seq_cst) != 0) {
        channel->request_pump(BoundedChannel<T>::kRecvWork);
    }
    bounded_detail::invoke_test_hook(
        bounded_detail::TestHookPoint::kRecvBeforeArm);
    if (hasTimeout) {
        return true;
    }
    return waiter->completionWaker->arm();
}

template <BoundedValue T>
inline std::expected<T, IOError> BoundedRecvAwaitable<T>::await_resume() noexcept
{
    m_resumed = true;
    if (m_ready.has_value()) {
        return std::move(*m_ready);
    }
    if (m_failed) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    if (m_waiter) {
        bounded_detail::wait_for_fulfillment(*m_waiter);
        const auto state = m_waiter->state.load(std::memory_order_acquire);
        if (state == channel_detail::ChannelWaiterState::kFulfilled &&
            m_waiter->value.has_value()) {
            T value = std::move(*m_waiter->value);
            m_waiter->value.reset();
            m_waiter->completionWaker->clear_waker();
            return value;
        }
        m_waiter->completionWaker->clear_waker();
        if (state == channel_detail::ChannelWaiterState::kClosed) {
            return std::unexpected(IOError(kClosed, 0));
        }
        if (state == channel_detail::ChannelWaiterState::kFailed) {
            return std::unexpected(IOError(kNotReady, 0));
        }
        if (state == channel_detail::ChannelWaiterState::kFulfilled) {
            return std::unexpected(IOError(kClosed, 0));
        }
    }
    if (m_timedOut) {
        return std::unexpected(IOError(kTimeout, 0));
    }
    if (m_channel->is_closed_and_drained()) {
        return std::unexpected(IOError(kClosed, 0));
    }
    if (auto value = m_channel->try_recv(); value.has_value()) {
        return std::move(*value);
    }
    return std::unexpected(IOError(kTimeout, 0));
}

template <BoundedValue T>
inline void BoundedRecvAwaitable<T>::cancel_pending_on_destroy() noexcept
{
    if (m_resumed || m_channel == nullptr) {
        return;
    }
    if (m_ready.has_value()) {
        m_channel->requeue_unconsumed_value(std::move(*m_ready));
        m_ready.reset();
    }
    if (!m_waiter) {
        return;
    }
    for (;;) {
        channel_detail::ChannelWaiterState expected =
            channel_detail::ChannelWaiterState::kWaiting;
        if (m_waiter->state.compare_exchange_strong(
                expected,
                channel_detail::ChannelWaiterState::kCancelled,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            m_waiter->completionWaker->clear_waker();
            if (m_channel->m_recvWaiterCount.load(std::memory_order_seq_cst) != 0) {
                m_channel->request_pump(BoundedChannel<T>::kRecvWork);
            }
            break;
        }
        if (expected == channel_detail::ChannelWaiterState::kFulfilling) {
            bounded_detail::wait_for_fulfillment(*m_waiter);
            continue;
        }
        m_waiter->completionWaker->clear_waker();
        if (m_waiter->state.load(std::memory_order_acquire) ==
                channel_detail::ChannelWaiterState::kFulfilled &&
            m_waiter->value.has_value()) {
            m_channel->requeue_unconsumed_value(std::move(*m_waiter->value));
            m_waiter->value.reset();
        }
        break;
    }
    m_waiter.reset();
}

template <BoundedValue T>
inline void BoundedRecvAwaitable<T>::mark_timeout() noexcept
{
    m_timedOut = true;
    if (!m_waiter) {
        return;
    }
    channel_detail::ChannelWaiterState expected = channel_detail::ChannelWaiterState::kWaiting;
    bool cancelled = false;
    if (m_waiter->state.compare_exchange_strong(
            expected,
            channel_detail::ChannelWaiterState::kCancelled,
            std::memory_order_acq_rel,
            std::memory_order_acquire)) {
        cancelled = true;
        m_waiter->completionWaker->clear_waker();
    } else if (expected == channel_detail::ChannelWaiterState::kCancelled) {
        cancelled = true;
        m_waiter->completionWaker->clear_waker();
    }
    if (cancelled) {
        if (m_channel->m_recvWaiterCount.load(std::memory_order_seq_cst) != 0) {
            m_channel->request_pump(BoundedChannel<T>::kRecvWork);
        }
    }
}

template <BoundedValue T>
inline bool BoundedRecvBatchAwaitable<T>::await_ready()
{
    if (auto values = m_channel->try_recv_batch(m_count); values.has_value()) {
        m_ready.emplace(std::move(*values));
        return true;
    }
    return m_channel->is_closed_and_drained();
}

template <BoundedValue T>
template <typename Promise>
inline bool BoundedRecvBatchAwaitable<T>::await_suspend(
    std::coroutine_handle<Promise> handle)
{
    auto* channel = m_channel;
    if (auto values = channel->try_recv_batch(m_count); values.has_value()) {
        m_ready.emplace(std::move(*values));
        return false;
    }

    TimeoutTimer::ptr timeoutTimer = std::move(m_timeoutTimer);
    const bool hasTimeout = (timeoutTimer != nullptr);
    m_waiter = bounded_detail::ChannelWaiterPtr<T>::make_pooled(
        Waker(handle), std::move(timeoutTimer));
    if (!m_waiter) {
        m_failed = true;
        return false;
    }
    auto waiter = m_waiter;
    if (!channel->enqueue_waiter(channel->m_recvWaiters,
                                channel->m_recvWaiterCount,
                                waiter)) {
        waiter->state.store(channel_detail::ChannelWaiterState::kFailed,
                            std::memory_order_release);
        return false;
    }
    channel->synchronize_recv_waiter_path();
    if (channel->m_recvWaiterCount.load(std::memory_order_seq_cst) != 0) {
        channel->request_pump(BoundedChannel<T>::kRecvWork);
    }
    bounded_detail::invoke_test_hook(
        bounded_detail::TestHookPoint::kRecvBeforeArm);
    if (hasTimeout) {
        return true;
    }
    return waiter->completionWaker->arm();
}

template <BoundedValue T>
inline std::expected<std::vector<T>, IOError>
BoundedRecvBatchAwaitable<T>::await_resume()
{
    m_resumed = true;
    if (m_ready.has_value()) {
        return std::move(*m_ready);
    }
    if (m_failed) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    if (m_waiter) {
        bounded_detail::wait_for_fulfillment(*m_waiter);
        const auto state = m_waiter->state.load(std::memory_order_acquire);
        if (state == channel_detail::ChannelWaiterState::kFulfilled &&
            m_waiter->value.has_value()) {
            std::vector<T> values;
            values.reserve(std::min<size_t>(m_count, m_channel->capacity() + 1));
            values.push_back(std::move(*m_waiter->value));
            m_waiter->value.reset();
            while (values.size() < m_count) {
                auto value = m_channel->try_recv();
                if (!value.has_value()) {
                    break;
                }
                values.push_back(std::move(*value));
            }
            m_waiter->completionWaker->clear_waker();
            return values;
        }
        m_waiter->completionWaker->clear_waker();
        if (state == channel_detail::ChannelWaiterState::kClosed ||
            state == channel_detail::ChannelWaiterState::kFulfilled) {
            return std::unexpected(IOError(kClosed, 0));
        }
        if (state == channel_detail::ChannelWaiterState::kFailed) {
            return std::unexpected(IOError(kNotReady, 0));
        }
    }
    if (m_timedOut) {
        return std::unexpected(IOError(kTimeout, 0));
    }
    if (m_channel->is_closed_and_drained()) {
        return std::unexpected(IOError(kClosed, 0));
    }
    if (auto values = m_channel->try_recv_batch(m_count); values.has_value()) {
        return std::move(*values);
    }
    return std::unexpected(IOError(kTimeout, 0));
}

template <BoundedValue T>
inline void BoundedRecvBatchAwaitable<T>::cancel_pending_on_destroy() noexcept
{
    if (m_resumed || m_channel == nullptr) {
        return;
    }
    if (m_ready.has_value()) {
        for (auto& item : *m_ready) {
            m_channel->requeue_unconsumed_value(std::move(item));
        }
        m_ready.reset();
    }
    if (!m_waiter) {
        return;
    }
    for (;;) {
        channel_detail::ChannelWaiterState expected =
            channel_detail::ChannelWaiterState::kWaiting;
        if (m_waiter->state.compare_exchange_strong(
                expected,
                channel_detail::ChannelWaiterState::kCancelled,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            m_waiter->completionWaker->clear_waker();
            if (m_channel->m_recvWaiterCount.load(std::memory_order_seq_cst) != 0) {
                m_channel->request_pump(BoundedChannel<T>::kRecvWork);
            }
            break;
        }
        if (expected == channel_detail::ChannelWaiterState::kFulfilling) {
            bounded_detail::wait_for_fulfillment(*m_waiter);
            continue;
        }
        m_waiter->completionWaker->clear_waker();
        if (m_waiter->state.load(std::memory_order_acquire) ==
                channel_detail::ChannelWaiterState::kFulfilled &&
            m_waiter->value.has_value()) {
            m_channel->requeue_unconsumed_value(std::move(*m_waiter->value));
            m_waiter->value.reset();
        }
        break;
    }
    m_waiter.reset();
}

template <BoundedValue T>
inline void BoundedRecvBatchAwaitable<T>::mark_timeout() noexcept
{
    m_timedOut = true;
    if (!m_waiter) {
        return;
    }
    channel_detail::ChannelWaiterState expected = channel_detail::ChannelWaiterState::kWaiting;
    bool cancelled = false;
    if (m_waiter->state.compare_exchange_strong(
            expected,
            channel_detail::ChannelWaiterState::kCancelled,
            std::memory_order_acq_rel,
            std::memory_order_acquire)) {
        cancelled = true;
        m_waiter->completionWaker->clear_waker();
    } else if (expected == channel_detail::ChannelWaiterState::kCancelled) {
        cancelled = true;
        m_waiter->completionWaker->clear_waker();
    }
    if (cancelled) {
        if (m_channel->m_recvWaiterCount.load(std::memory_order_seq_cst) != 0) {
            m_channel->request_pump(BoundedChannel<T>::kRecvWork);
        }
    }
}

} // namespace galay::mpsc

#endif // GALAY_CONCURRENCY_MPSC_BOUNDED_CHANNEL_H
