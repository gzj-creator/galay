/**
 * @file unbounded_channel.h
 * @brief 无界 MPMC 异步通道。
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 使用可回收分段保存消息，并使用无锁等待队列管理挂起的多个
 * 消费者。发送不会因容量不足挂起；空队列接收只挂起协程，不阻塞调度器线程。
 */

#ifndef GALAY_CONCURRENCY_MPMC_UNBOUNDED_CHANNEL_H
#define GALAY_CONCURRENCY_MPMC_UNBOUNDED_CHANNEL_H

#include "../../common/error.h"
#include "../../core/timeout.hpp"
#include "../../core/waker.h"
#include "../detail/channel_cpu_pause.h"
#include "../detail/channel_waiter.h"
#include "../detail/channel_waiter_state.h"
#include "../../../galay-utils/common/defn.hpp"

#include <algorithm>
#include <atomic>
#include <array>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <iterator>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace galay::mpmc
{

using kernel::IOError;
using kernel::TimeoutSupport;
using kernel::TimeoutTimer;
using kernel::Waker;
using kernel::WithTimeout;
using kernel::kClosed;
using kernel::kNotReady;
using kernel::kTimeout;

namespace channel_detail = ::galay::kernel::detail;

/**
 * @brief 约束 MPMC 无界通道可存储的元素类型。
 * @tparam T 元素类型；底层无界队列要求可移动且可默认构造，所有数据搬运操作
 *           必须不抛异常，避免 producer active publication 无法收尾。
 */
template <typename T>
concept UnboundedValue = std::movable<T> && std::default_initializable<T> &&
    std::is_nothrow_default_constructible_v<T> &&
    std::is_nothrow_move_constructible_v<T> &&
    std::is_nothrow_move_assignable_v<T>;

enum class UnboundedWaiterProgress : uint8_t {
    kBlocked,    ///< waiter 仍存活但当前没有消息可交付。
    kProgressed, ///< waiter 已完成并消费一次消息或关闭事件。
    kSkipped     ///< stale/timeout waiter 未消费当前消息事件。
};

template <UnboundedValue T>
using UnboundedChannelWaiter = channel_detail::IntrusiveChannelWaiter<T>;

template <UnboundedValue T>
using UnboundedChannelWaiterPtr = channel_detail::IntrusiveChannelWaiterPtr<T>;

namespace detail {

inline void unbounded_channel_backoff(uint32_t& step) noexcept
{
    const uint32_t count = uint32_t{1} << (step < 6 ? step : 6);
    for (uint32_t index = 0; index < count; ++index) {
        channel_detail::channel_cpu_pause();
    }
    if (step < 6) {
        ++step;
    }
}

template <UnboundedValue T>
void wait_for_unbounded_channel_fulfillment(UnboundedChannelWaiter<T>& waiter) noexcept
{
    while (waiter.state.load(std::memory_order_acquire) ==
           channel_detail::ChannelWaiterState::kFulfilling) {
        channel_detail::channel_cpu_pause();
    }
}

} // namespace detail

template <UnboundedValue T>
class UnboundedChannel;

struct UnboundedChannelTestAccess;

template <UnboundedValue T>
class UnboundedRecvAwaitable;

template <UnboundedValue T>
class UnboundedRecvBatchAwaitable;

/**
 * @brief MPMC 无界通道的异步单条接收等待体。
 * @tparam T 通道元素类型。
 * @details 空队列时挂起协程；关闭和超时通过 std::expected 的 IOError 返回。
 */
template <UnboundedValue T>
class UnboundedRecvAwaitable : public TimeoutSupport<UnboundedRecvAwaitable<T>>
{
public:
    /**
     * @brief 创建绑定指定通道的异步接收等待体。
     * @param channel 通道对象
     */
    explicit UnboundedRecvAwaitable(UnboundedChannel<T>* channel)
        : m_channel(channel)
    {
    }

    UnboundedRecvAwaitable(const UnboundedRecvAwaitable&) = delete;
    UnboundedRecvAwaitable& operator=(const UnboundedRecvAwaitable&) = delete;

    UnboundedRecvAwaitable(UnboundedRecvAwaitable&& other) noexcept
        : m_channel(std::exchange(other.m_channel, nullptr))
        , m_timeoutTimer(std::move(other.m_timeoutTimer))
        , m_ready(std::move(other.m_ready))
        , m_waiter(std::move(other.m_waiter))
        , m_timedOut(other.m_timedOut)
        , m_failed(other.m_failed)
        , m_resumed(std::exchange(other.m_resumed, true))
    {
    }

    UnboundedRecvAwaitable& operator=(UnboundedRecvAwaitable&& other) noexcept
    {
        if (this != &other) {
            cancel_pending_on_destroy();
            m_channel = std::exchange(other.m_channel, nullptr);
            m_timeoutTimer = std::move(other.m_timeoutTimer);
            m_ready = std::move(other.m_ready);
            m_waiter = std::move(other.m_waiter);
            m_timedOut = other.m_timedOut;
            m_failed = other.m_failed;
            m_resumed = std::exchange(other.m_resumed, true);
        }
        return *this;
    }

    ~UnboundedRecvAwaitable() noexcept
    {
        cancel_pending_on_destroy();
    }

    /**
     * @brief 已有消息或通道已关闭时返回 true。
     * @return 无需挂起时返回 true，否则返回 false
     */
    bool await_ready() noexcept;

    /**
     * @brief 注册当前协程为接收等待者。
     * @param handle 句柄
     * @return 需要等待消息时返回 true；已同步完成或注册失败时返回 false。
     * @note 该函数只挂起协程，不阻塞调度器线程。
     */
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept;

    /**
     * @brief 返回消息；关闭、超时或等待队列失败通过 IOError 返回。
     * @return 成功时返回 T，失败时返回 IOError 错误
     */
    std::expected<T, IOError> await_resume() noexcept;

    /**
     * @brief 尝试取消尚未被发送或关闭路径认领的等待者。
     * @return 无返回值
     */
    void mark_timeout() noexcept;

private:
    friend struct WithTimeout<UnboundedRecvAwaitable<T>>;

    void bind_timeout_timer(const TimeoutTimer::ptr& timer) noexcept
    {
        m_timeoutTimer = timer;
    }

    void cancel_pending_on_destroy() noexcept;

    UnboundedChannel<T>* m_channel;
    TimeoutTimer::ptr m_timeoutTimer;
    std::optional<T> m_ready;
    UnboundedChannelWaiterPtr<T> m_waiter;
    bool m_timedOut = false;
    bool m_failed = false;
    bool m_resumed = false;
};

/**
 * @brief MPMC 无界通道的异步批量接收等待体。
 * @tparam T 通道元素类型。
 * @details 至少等待一条消息，恢复后尽量补齐到 count；不会阻塞调度器线程。
 */
template <UnboundedValue T>
class UnboundedRecvBatchAwaitable : public TimeoutSupport<UnboundedRecvBatchAwaitable<T>>
{
public:
    /**
     * @brief 创建异步批量接收等待体。
     * @param channel 目标通道，等待完成前必须保持有效。
     * @param count 单次最多接收的消息数；0 表示立即返回空批次。
     */
    UnboundedRecvBatchAwaitable(UnboundedChannel<T>* channel, size_t count)
        : m_channel(channel), m_count(count)
    {
    }

    UnboundedRecvBatchAwaitable(const UnboundedRecvBatchAwaitable&) = delete;
    UnboundedRecvBatchAwaitable& operator=(const UnboundedRecvBatchAwaitable&) = delete;

    UnboundedRecvBatchAwaitable(UnboundedRecvBatchAwaitable&& other) noexcept
        : m_channel(std::exchange(other.m_channel, nullptr))
        , m_timeoutTimer(std::move(other.m_timeoutTimer))
        , m_count(other.m_count)
        , m_ready(std::move(other.m_ready))
        , m_waiter(std::move(other.m_waiter))
        , m_timedOut(other.m_timedOut)
        , m_failed(other.m_failed)
        , m_resumed(std::exchange(other.m_resumed, true))
    {
    }

    UnboundedRecvBatchAwaitable& operator=(UnboundedRecvBatchAwaitable&& other) noexcept
    {
        if (this != &other) {
            cancel_pending_on_destroy();
            m_channel = std::exchange(other.m_channel, nullptr);
            m_timeoutTimer = std::move(other.m_timeoutTimer);
            m_count = other.m_count;
            m_ready = std::move(other.m_ready);
            m_waiter = std::move(other.m_waiter);
            m_timedOut = other.m_timedOut;
            m_failed = other.m_failed;
            m_resumed = std::exchange(other.m_resumed, true);
        }
        return *this;
    }

    ~UnboundedRecvBatchAwaitable() noexcept
    {
        cancel_pending_on_destroy();
    }

    /**
     * @brief 已取得批次或通道已关闭时返回 true。
     * @return 无需挂起时返回 true，否则返回 false
     */
    bool await_ready();

    /**
     * @brief 注册当前协程为接收等待者。
     * @param handle 句柄
     * @return 需要等待消息时返回 true；已同步完成或注册失败时返回 false。
     * @note 该函数只挂起协程，不阻塞调度器线程。
     */
    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle);

    /**
     * @brief 返回消息批次；关闭、超时或等待队列失败通过 IOError 返回。
     * @return 成功时返回 std::vector<T>，失败时返回 IOError 错误
     */
    std::expected<std::vector<T>, IOError> await_resume();

    /**
     * @brief 尝试取消尚未被发送或关闭路径认领的等待者。
     * @return 无返回值
     */
    void mark_timeout() noexcept;

private:
    friend struct WithTimeout<UnboundedRecvBatchAwaitable<T>>;

    void bind_timeout_timer(const TimeoutTimer::ptr& timer) noexcept
    {
        m_timeoutTimer = timer;
    }

    void cancel_pending_on_destroy() noexcept;

    UnboundedChannel<T>* m_channel;
    TimeoutTimer::ptr m_timeoutTimer;
    size_t m_count;
    std::optional<std::vector<T>> m_ready;
    UnboundedChannelWaiterPtr<T> m_waiter;
    bool m_timedOut = false;
    bool m_failed = false;
    bool m_resumed = false;
};

/**
 * @brief 线程安全的无界 MPMC 异步通道。
 * @tparam T 元素类型，要求默认构造、移动构造和移动赋值均不抛异常。
 * @details 多个生产者和多个消费者可以并发访问。发送只会在底层队列内存申请失败时
 *          返回 false；接收为空时可通过 recv()/recv_batch() 挂起协程。
 * @note 通道具有唯一身份，不可复制或移动；必须存活到所有挂起操作完成或超时。
 */
template <UnboundedValue T>
class UnboundedChannel
{
private:
    // AArch64 平台按 128B 隔离 producer publication 与 waiter 热状态；
    // 其他当前支持平台使用 64B。固定值由 galay-utils/common/cache_line.hpp 统一提供。
    static constexpr uint8_t kPumpRunning = 1U;
    static constexpr uint8_t kRecvWork = 1U << 1U;
    static constexpr uint8_t kRecvWaiterPathUsed = 1U;
    static constexpr uint8_t kRecvCleanupPending = 1U << 1U;
    static constexpr uint64_t kSlotsPerBlock = 4096;
    static constexpr uint64_t kClosedBit = uint64_t{1} << 63U;
    static constexpr uint64_t kPositionMask = kClosedBit - 1;
    static constexpr uint64_t kInvalidBlockBase = UINT64_MAX;

    enum class BlockState : uint8_t {
        kActive,
        kRetired,
    };

    struct Slot
    {
        T* value() noexcept
        {
            return std::launder(reinterpret_cast<T*>(storage));
        }

        std::atomic<uint64_t> sequence{0};
        alignas(T) std::byte storage[sizeof(T)];
    };

    struct alignas(::galay::utils::kCacheLineSize) Block
    {
        std::atomic<Block*> next{nullptr};
        std::atomic<uint64_t> base{kInvalidBlockBase};
        std::atomic<BlockState> state{BlockState::kActive};
        Block* poolNext = nullptr;
        Block* allNext = nullptr;
        std::array<Slot, kSlotsPerBlock> slots;
    };

    static constexpr size_t kMaxDefaultProducerCacheEntries = 64;

    struct DefaultProducerLifetime
    {
        std::atomic<uint32_t> refs{1};
        std::atomic<bool> detached{false};

        void add_ref() noexcept
        {
            refs.fetch_add(1, std::memory_order_relaxed);
        }

        void release_ref() noexcept
        {
            if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                delete this;
            }
        }
    };

    struct DefaultProducerCacheEntry
    {
        const UnboundedChannel* channel = nullptr;
        DefaultProducerLifetime* lifetime = nullptr;
        Block* block = nullptr;
        DefaultProducerCacheEntry* next = nullptr;
        uint64_t generation = 0;
        uint64_t blockBase = kInvalidBlockBase;
    };

    /**
     * @brief 默认 send() 的线程本地 producer 缓存。
     * @note 析构只释放缓存节点与引用计数存活标记，绝不访问已销毁的 channel。
     */
    struct DefaultProducerCache
    {
        DefaultProducerCache() = default;
        ~DefaultProducerCache() noexcept
        {
            while (head != nullptr) {
                DefaultProducerCacheEntry* next = head->next;
                if (head->lifetime != nullptr) {
                    head->lifetime->release_ref();
                }
                delete head;
                head = next;
            }
            size = 0;
        }
        DefaultProducerCache(const DefaultProducerCache&) = delete;
        DefaultProducerCache& operator=(const DefaultProducerCache&) = delete;
        DefaultProducerCache(DefaultProducerCache&&) = delete;
        DefaultProducerCache& operator=(DefaultProducerCache&&) = delete;

        DefaultProducerCacheEntry* head = nullptr;
        size_t size = 0;
    };

public:
    /**
     * @brief 绑定当前通道和单个生产线程的显式生产者 token。
     * @details token 复用 moodycamel 的显式 producer，避免每次发送查找隐式 producer。
     *          同一 token 不得被多个线程并发使用，且通道必须比 token 存活更久。
     */
    class ProducerToken
    {
    public:
        ProducerToken(const ProducerToken&) = delete;
        ProducerToken& operator=(const ProducerToken&) = delete;

        ProducerToken(ProducerToken&& other) noexcept
            : m_block(std::exchange(other.m_block, nullptr)),
              m_channel(std::exchange(other.m_channel, nullptr)),
              m_generation(std::exchange(other.m_generation, 0)),
              m_blockBase(std::exchange(other.m_blockBase, kInvalidBlockBase))
        {
        }

        ProducerToken& operator=(ProducerToken&& other) noexcept
        {
            if (this != &other) {
                std::swap(m_block, other.m_block);
                std::swap(m_channel, other.m_channel);
                std::swap(m_generation, other.m_generation);
                std::swap(m_blockBase, other.m_blockBase);
            }
            return *this;
        }

        /**
         * @brief 返回 token 是否仍绑定有效通道 producer。
         * @return 对象有效时返回 true，否则返回 false
         */
        bool valid() const noexcept
        {
            return m_channel != nullptr && m_generation != 0;
        }

    private:
        friend class UnboundedChannel;
        friend struct UnboundedChannelTestAccess;

        explicit ProducerToken(UnboundedChannel& channel)
            : m_block(channel.m_tailBlock.load(std::memory_order_acquire)),
              m_channel(&channel),
              m_generation(channel.m_generation),
              m_blockBase(m_block != nullptr
                    ? m_block->base.load(std::memory_order_acquire)
                    : kInvalidBlockBase)
        {
        }

        bool valid_for(const UnboundedChannel& channel) const noexcept
        {
            return m_channel == &channel && m_generation == channel.m_generation;
        }

        Block* m_block;
        UnboundedChannel* m_channel;
        uint64_t m_generation;
        uint64_t m_blockBase;
    };

    /**
     * @brief 绑定当前通道和单个消费线程的显式消费者 token。
     * @details token 缓存 producer 扫描位置；同一 token 不得被多个线程并发使用，
     *          且通道必须比 token 存活更久。异步 recv 不接受 token，因为协程可能换线程恢复。
     */
    class ConsumerToken
    {
    public:
        ConsumerToken(const ConsumerToken&) = delete;
        ConsumerToken& operator=(const ConsumerToken&) = delete;

        ConsumerToken(ConsumerToken&& other) noexcept
            : m_block(std::exchange(other.m_block, nullptr)),
              m_channel(std::exchange(other.m_channel, nullptr)),
              m_blockBase(std::exchange(other.m_blockBase, kInvalidBlockBase))
        {
        }

        ConsumerToken& operator=(ConsumerToken&& other) noexcept
        {
            if (this != &other) {
                std::swap(m_block, other.m_block);
                std::swap(m_channel, other.m_channel);
                std::swap(m_blockBase, other.m_blockBase);
            }
            return *this;
        }

        /**
         * @brief 返回 token 是否仍绑定有效通道。
         * @return 对象有效时返回 true，否则返回 false
         */
        bool valid() const noexcept
        {
            return m_channel != nullptr;
        }

    private:
        friend class UnboundedChannel;
        friend struct UnboundedChannelTestAccess;

        explicit ConsumerToken(UnboundedChannel& channel)
            : m_block(channel.m_headBlock.load(std::memory_order_acquire)),
              m_channel(&channel),
              m_blockBase(m_block != nullptr
                    ? m_block->base.load(std::memory_order_acquire)
                    : kInvalidBlockBase)
        {
        }

        bool valid_for(const UnboundedChannel& channel) const noexcept
        {
            return m_channel == &channel;
        }

        Block* m_block;
        UnboundedChannel* m_channel;
        uint64_t m_blockBase;
    };

    UnboundedChannel() noexcept
        : m_generation(next_generation())
    {
        Block* initial = allocate_block(0);
        m_headBlock.store(initial, std::memory_order_relaxed);
        m_tailBlock.store(initial, std::memory_order_relaxed);
    }
    ~UnboundedChannel() noexcept
    {
        if (auto* lifetime = m_defaultProducerLifetime.exchange(
                nullptr, std::memory_order_acq_rel)) {
            lifetime->detached.store(true, std::memory_order_release);
            lifetime->release_ref();
        }
        Block* block = m_allBlocks;
        while (block != nullptr) {
            Block* next = block->allNext;
            const uint64_t base = block->base.load(std::memory_order_relaxed);
            if (base != kInvalidBlockBase) {
                for (uint64_t offset = 0; offset < kSlotsPerBlock; ++offset) {
                    Slot& slot = block->slots[static_cast<size_t>(offset)];
                    if (slot.sequence.load(std::memory_order_relaxed) ==
                        base + offset + 1) {
                        std::destroy_at(slot.value());
                    }
                }
            }
            delete block;
            block = next;
        }
    }
    UnboundedChannel(const UnboundedChannel&) = delete;
    UnboundedChannel& operator=(const UnboundedChannel&) = delete;
    UnboundedChannel(UnboundedChannel&&) = delete;
    UnboundedChannel& operator=(UnboundedChannel&&) = delete;

    /**
     * @brief 为当前生产线程创建显式 producer token。
     * @return 绑定当前通道的生产者令牌
     */
    [[nodiscard]] ProducerToken make_producer_token()
    {
        return ProducerToken(*this);
    }

    /**
     * @brief 为当前消费线程创建显式 consumer token。
     * @return 绑定当前通道的消费者令牌
     */
    [[nodiscard]] ConsumerToken make_consumer_token()
    {
        return ConsumerToken(*this);
    }

    /**
     * @brief 发送一条消息。
     * @param value 待发送消息；成功交接或入队时移动。
     * @return true 表示发送成功；false 表示通道已关闭或底层队列拒绝入队。
     */
    bool send(T&& value)
    {
        return send_impl(nullptr, std::move(value));
    }

    /**
     * @brief 使用线程独占 producer token 发送一条消息。
     * @param token 操作令牌
     * @param value 待设置或处理的值
     * @return true 表示发送成功；token 不属于当前通道、通道关闭或入队失败时返回 false。
     */
    bool send(ProducerToken& token, T&& value)
    {
        if (!token.valid_for(*this)) {
            return false;
        }
        return send_token_fast<true>(token, std::move(value));
    }

    /**
     * @brief 复制并发送一条消息。
     * @param value 待设置或处理的值
     * @return 消息入队成功时返回 true，通道关闭、令牌无效或入队失败时返回 false
     */
    bool send(const T& value)
        requires std::copy_constructible<T> &&
            std::is_nothrow_copy_constructible_v<T>
    {
        T copy = value;
        return send(std::move(copy));
    }

    /**
     * @brief 使用线程独占 producer token 复制并发送一条消息。
     * @param token 操作令牌
     * @param value 待设置或处理的值
     * @return 消息入队成功时返回 true，通道关闭、令牌无效或入队失败时返回 false
     */
    bool send(ProducerToken& token, const T& value)
        requires std::copy_constructible<T> &&
            std::is_nothrow_copy_constructible_v<T>
    {
        T copy = value;
        return send(token, std::move(copy));
    }

    /**
     * @brief 复制发送一批消息。
     * @param values 值集合
     * @return 全部入队成功返回 true；失败时返回 false 且本批次未入队。
     */
    bool send_batch(const std::vector<T>& values)
        requires std::copy_constructible<T> &&
            std::is_nothrow_copy_constructible_v<T>
    {
        return send_batch_impl(nullptr, values.data(), values.size());
    }

    /**
     * @brief 使用线程独占 producer token 复制发送一批消息。
     * @param token 操作令牌
     * @param values 值集合
     * @return 消息入队成功时返回 true，通道关闭、令牌无效或入队失败时返回 false
     */
    bool send_batch(ProducerToken& token,
                   const std::vector<T>& values)
        requires std::copy_constructible<T> &&
            std::is_nothrow_copy_constructible_v<T>
    {
        if (!token.valid_for(*this)) {
            return false;
        }
        return send_batch_impl(&token, values.data(), values.size());
    }

    /**
     * @brief 移动发送一批消息。
     * @param values 值集合
     * @return 全部入队成功返回 true；失败时返回 false。
     */
    bool send_batch(std::vector<T>&& values)
    {
        return send_batch_impl(
            nullptr, std::make_move_iterator(values.begin()), values.size());
    }

    /**
     * @brief 使用线程独占 producer token 移动发送一批消息。
     * @param token 操作令牌
     * @param values 值集合
     * @return 消息入队成功时返回 true，通道关闭、令牌无效或入队失败时返回 false
     */
    bool send_batch(ProducerToken& token, std::vector<T>&& values)
    {
        if (!token.valid_for(*this)) {
            return false;
        }
        return send_batch_impl(
            &token, std::make_move_iterator(values.begin()), values.size());
    }

    /**
     * @brief 尝试立即接收一条消息；为空时返回 std::nullopt。
     * @return 接收到的消息；无消息时为 std::nullopt
     */
    std::optional<T> try_recv()
    {
        return try_recv_impl(nullptr);
    }

    /**
     * @brief 使用线程独占 consumer token 尝试立即接收一条消息。
     * @param token 操作令牌
     * @return 取到消息时返回该值；队列为空或 token 不属于当前通道时返回 std::nullopt。
     */
    std::optional<T> try_recv(ConsumerToken& token)
    {
        if (!token.valid_for(*this)) {
            return std::nullopt;
        }
        return try_recv_token_fast(token);
    }

    /**
     * @brief 异步接收一条消息；空时挂起协程。
     * @return UnboundedRecvAwaitable<T> 等待体，通过 co_await 执行并取得操作结果
     */
    UnboundedRecvAwaitable<T> recv()
    {
        return UnboundedRecvAwaitable<T>(this);
    }

    /**
     * @brief 尝试接收最多 count 条消息；无消息时返回 std::nullopt。
     * @param count 元素数量
     * @return 接收到的消息批次；无消息时为 std::nullopt
     */
    std::optional<std::vector<T>> try_recv_batch(size_t count)
    {
        return try_recv_batch_impl(nullptr, count);
    }

    /**
     * @brief 使用线程独占 consumer token 尝试接收最多 count 条消息。
     * @param token 操作令牌
     * @param count 元素数量
     * @return 取到消息时返回批次；队列为空或 token 不属于当前通道时返回 std::nullopt。
     */
    std::optional<std::vector<T>> try_recv_batch(ConsumerToken& token, size_t count)
    {
        if (!token.valid_for(*this)) {
            return std::nullopt;
        }
        return try_recv_batch_impl(&token, count);
    }

    /**
     * @brief 异步接收最多 count 条消息；空时等待至少一条。
     * @param count 元素数量
     * @return UnboundedRecvBatchAwaitable<T> 等待体，通过 co_await 执行并取得操作结果
     */
    UnboundedRecvBatchAwaitable<T> recv_batch(size_t count)
    {
        return UnboundedRecvBatchAwaitable<T>(this, count);
    }

    /**
     * @brief 关闭通道并唤醒所有等待接收者。
     * @return 无返回值
     * @details close 在线性化点之后拒绝新的发送许可。已经取得许可的发送仍可完成；
     *          接收方会等待这些 producer 恢复静止，二次判空并排空队列后才返回 kClosed。
     * @note 可与发送、接收及其他 close() 并发执行，且操作幂等。
     */
    void close() noexcept
    {
        const uint64_t previous =
            m_tail.fetch_or(kClosedBit, std::memory_order_acq_rel);
        if ((previous & kClosedBit) != 0) {
            return;
        }
        request_recv_pump();
    }

    /**
     * @brief 查询 close 是否已经发布。
     * @return true 表示已拒绝新的发送许可，但在先发送仍可能尚未完成入队。
     * @note 存在并发发送时，不可用 try_recv() 为空且 is_closed() 为 true 推断 drain 完成；
     *       异步 recv()/recv_batch() 会等待 producer 静止、二次判空后返回 kClosed。
     */
    bool is_closed() const noexcept
    {
        return (m_tail.load(std::memory_order_acquire) & kClosedBit) != 0;
    }

    /**
     * @brief 返回当前待消费消息的近似数量，仅供诊断。
     * @return 对应的大小或数量
     */
    size_t size() const noexcept
    {
        const size_t requeued = m_requeued.size();
        const uint64_t tail =
            m_tail.load(std::memory_order_relaxed) & kPositionMask;
        const uint64_t head = m_head.load(std::memory_order_relaxed);
        return requeued + static_cast<size_t>(tail >= head ? tail - head : 0);
    }

    /**
     * @brief 近似检查通道是否为空。
     * @return 为空时返回 true，否则返回 false
     */
    bool empty() const noexcept
    {
        return size() == 0;
    }

private:
    using Waiter = UnboundedChannelWaiter<T>;
    using WaiterPtr = UnboundedChannelWaiterPtr<T>;
    using WaiterQueue = channel_detail::ChannelWaitQueue<T>;

    enum class ClosedRecvProbe : uint8_t {
        kOpen,
        kValue,
        kClosed,
    };

    inline static std::atomic<uint64_t> s_generationSeed{1};

    static uint64_t next_generation() noexcept
    {
        uint64_t generation =
            s_generationSeed.fetch_add(1, std::memory_order_relaxed);
        if (generation == 0) {
            generation = s_generationSeed.fetch_add(1, std::memory_order_relaxed);
        }
        return generation;
    }

    static DefaultProducerCache& default_producer_cache() noexcept
    {
        static thread_local DefaultProducerCache cache;
        return cache;
    }

    void lock_block_pool() noexcept
    {
        while (m_blockPoolLock.test_and_set(std::memory_order_acquire)) {
            channel_detail::channel_cpu_pause();
        }
    }

    void unlock_block_pool() noexcept
    {
        m_blockPoolLock.clear(std::memory_order_release);
    }

    bool block_slots_are_free(const Block& block) const noexcept
    {
        const uint64_t base = block.base.load(std::memory_order_acquire);
        // 新退役 block 的高位 slot 更可能仍由晚认领的 consumer 处理。
        for (uint64_t end = kSlotsPerBlock; end != 0; --end) {
            const uint64_t offset = end - 1;
            if (block.slots[static_cast<size_t>(offset)].sequence.load(
                    std::memory_order_acquire) !=
                base + offset + kSlotsPerBlock) {
                return false;
            }
        }
        return true;
    }

    static void mark_block_slots_retired(Block& block, uint64_t base) noexcept
    {
        for (uint64_t offset = 0; offset < kSlotsPerBlock; ++offset) {
            block.slots[static_cast<size_t>(offset)].sequence.store(
                base + offset + kSlotsPerBlock, std::memory_order_relaxed);
        }
        block.state.store(BlockState::kRetired, std::memory_order_release);
    }

    Block* try_take_recycled_block() noexcept
    {
        lock_block_pool();
        Block* list = std::exchange(m_retiredBlocks, nullptr);
        Block* tail = std::exchange(m_retired_tail, nullptr);
        unlock_block_pool();
        if (list == nullptr) {
            return nullptr;
        }

        // 在 m_blockPoolLock 之外扫描 4,096 槽位，将自旋锁临界区压缩至 O(1) 指针拼接。
        Block* previous = nullptr;
        Block* chosen = list;
        while (chosen != nullptr && !block_slots_are_free(*chosen)) {
            previous = chosen;
            chosen = chosen->poolNext;
        }
        if (chosen != nullptr) {
            (previous == nullptr ? list : previous->poolNext) = chosen->poolNext;
            if (tail == chosen) tail = previous;
            chosen->poolNext = nullptr;
            chosen->next.store(nullptr, std::memory_order_relaxed);
            chosen->state.store(BlockState::kActive, std::memory_order_relaxed);
        }

        if (list != nullptr) {
            lock_block_pool();
            tail->poolNext = m_retiredBlocks;
            if (m_retiredBlocks == nullptr) m_retired_tail = tail;
            m_retiredBlocks = list;
            unlock_block_pool();
        }
        return chosen;
    }

    static void initialize_block_slots(Block& block, uint64_t base) noexcept
    {
        block.next.store(nullptr, std::memory_order_relaxed);
        block.state.store(BlockState::kActive, std::memory_order_relaxed);
        for (uint64_t offset = 0; offset < kSlotsPerBlock; ++offset) {
            block.slots[static_cast<size_t>(offset)].sequence.store(
                base + offset, std::memory_order_relaxed);
        }
        block.base.store(base, std::memory_order_release);
    }

    Block* allocate_block(uint64_t base) noexcept
    {
        Block* block = try_take_recycled_block();

        bool freshly_allocated = false;
        if (block == nullptr) {
            block = ::galay::utils::make_raw_nothrow<Block>();
            if (block == nullptr) {
                return nullptr;
            }
            freshly_allocated = true;
        }

        // 在自旋锁外初始化 4,096 个槽位，消除跨块分配期间对其他并发线程的长时间阻塞。
        initialize_block_slots(*block, base);

        if (freshly_allocated) {
            lock_block_pool();
            block->allNext = m_allBlocks;
            m_allBlocks = block;
            unlock_block_pool();
        }
        return block;
    }

    Block* ensure_next_block(Block& block, uint64_t nextBase) noexcept
    {
        const uint64_t expectedBase = nextBase - kSlotsPerBlock;
        if (block.base.load(std::memory_order_acquire) != expectedBase ||
            block.state.load(std::memory_order_acquire) != BlockState::kActive) {
            return nullptr;
        }
        Block* next = block.next.load(std::memory_order_acquire);
        if (next != nullptr) {
            if (next->base.load(std::memory_order_acquire) != nextBase ||
                next->state.load(std::memory_order_acquire) !=
                    BlockState::kActive) {
                return nullptr;
            }
            if ((m_tail.load(std::memory_order_acquire) & kPositionMask) >=
                    nextBase ||
                m_head.load(std::memory_order_acquire) >= nextBase) {
                catch_up_block_anchors();
            }
            return next;
        }

        // 1. 锁外尝试从回收池快速认领空闲块（不在自旋锁内扫描 4,096 槽位）。
        Block* candidate = try_take_recycled_block();

        // 2. 锁外分配新块并初始化 4,096 个 sequence 槽位。
        bool freshly_allocated = false;
        if (candidate == nullptr) {
            candidate = ::galay::utils::make_raw_nothrow<Block>();
            if (candidate == nullptr) {
                return nullptr;
            }
            freshly_allocated = true;
        }
        initialize_block_slots(*candidate, nextBase);

        // 3. 重新加锁安装 block.next；若并发线程已先行安装，则在锁外重置候选块后归还回收池。
        bool recycle_unused_candidate = false;
        lock_block_pool();
        if (freshly_allocated) {
            candidate->allNext = m_allBlocks;
            m_allBlocks = candidate;
        }
        if (block.base.load(std::memory_order_acquire) != expectedBase ||
            block.state.load(std::memory_order_acquire) != BlockState::kActive) {
            recycle_unused_candidate = true;
            next = nullptr;
        } else {
            next = block.next.load(std::memory_order_acquire);
            if (next == nullptr) {
                block.next.store(candidate, std::memory_order_release);
                next = candidate;
            } else {
                recycle_unused_candidate = true;
                if (next->base.load(std::memory_order_acquire) != nextBase ||
                    next->state.load(std::memory_order_acquire) != BlockState::kActive) {
                    next = nullptr;
                }
            }
        }
        unlock_block_pool();

        if (recycle_unused_candidate) {
            mark_block_slots_retired(*candidate, nextBase);
            lock_block_pool();
            retire_block_locked(candidate);
            unlock_block_pool();
        }

        if (next != nullptr) {
            if ((m_tail.load(std::memory_order_acquire) & kPositionMask) >=
                    nextBase ||
                m_head.load(std::memory_order_acquire) >= nextBase) {
                catch_up_block_anchors();
            }
        }
        return next;
    }

    void retire_block_locked(Block* block) noexcept
    {
        if (m_retiredBlocks == nullptr) m_retired_tail = block;
        block->poolNext = m_retiredBlocks;
        m_retiredBlocks = block;
    }

    void catch_up_block_anchors() noexcept
    {
        lock_block_pool();
        const uint64_t tailPosition =
            m_tail.load(std::memory_order_acquire) & kPositionMask;
        Block* tailBlock = m_tailBlock.load(std::memory_order_acquire);
        while (tailBlock != nullptr) {
            const uint64_t base =
                tailBlock->base.load(std::memory_order_acquire);
            if (base > kPositionMask - kSlotsPerBlock ||
                base + kSlotsPerBlock > tailPosition) {
                break;
            }
            Block* next = tailBlock->next.load(std::memory_order_acquire);
            if (next == nullptr ||
                next->base.load(std::memory_order_acquire) !=
                    base + kSlotsPerBlock ||
                next->state.load(std::memory_order_acquire) !=
                    BlockState::kActive) {
                break;
            }
            tailBlock = next;
            m_tailBlock.store(tailBlock, std::memory_order_release);
        }

        const uint64_t headPosition = m_head.load(std::memory_order_acquire);
        Block* headBlock = m_headBlock.load(std::memory_order_acquire);
        while (headBlock != nullptr) {
            const uint64_t base =
                headBlock->base.load(std::memory_order_acquire);
            if (base > kPositionMask - kSlotsPerBlock ||
                base + kSlotsPerBlock > headPosition) {
                break;
            }
            Block* next = headBlock->next.load(std::memory_order_acquire);
            if (next == nullptr ||
                next->base.load(std::memory_order_acquire) !=
                    base + kSlotsPerBlock ||
                next->state.load(std::memory_order_acquire) !=
                    BlockState::kActive) {
                break;
            }
            m_headBlock.store(next, std::memory_order_release);
            if (m_tailBlock.load(std::memory_order_acquire) != headBlock &&
                headBlock->state.load(std::memory_order_acquire) ==
                    BlockState::kActive) {
                headBlock->state.store(BlockState::kRetired,
                                       std::memory_order_release);
                retire_block_locked(headBlock);
            }
            headBlock = next;
        }
        unlock_block_pool();
    }

#if defined(_MSC_VER)
    __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
    __attribute__((noinline, cold))
#endif
    Block* tail_block_for(Block*& cached,
                        uint64_t& cachedBase,
                        uint64_t position) noexcept
    {
        const uint64_t targetBase =
            position & ~(kSlotsPerBlock - 1);
        if (cached != nullptr && cachedBase == targetBase &&
            cached->base.load(std::memory_order_acquire) == targetBase &&
            cached->state.load(std::memory_order_acquire) == BlockState::kActive) {
            return cached;
        }

        Block* block = m_tailBlock.load(std::memory_order_acquire);
        while (block != nullptr) {
            const uint64_t base = block->base.load(std::memory_order_acquire);
            if (base == targetBase &&
                block->state.load(std::memory_order_acquire) ==
                    BlockState::kActive) {
                cached = block;
                cachedBase = base;
                return block;
            }
            if (base > targetBase || base > kPositionMask - kSlotsPerBlock) {
                return nullptr;
            }
            Block* next = ensure_next_block(*block, base + kSlotsPerBlock);
            if (next == nullptr) {
                return nullptr;
            }
            block = next;
        }
        return nullptr;
    }

#if defined(_MSC_VER)
    __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
    __attribute__((noinline, cold))
#endif
    Block* head_block_for(Block*& cached,
                        uint64_t& cachedBase,
                        uint64_t position) noexcept
    {
        const uint64_t targetBase =
            position & ~(kSlotsPerBlock - 1);
        if (cached != nullptr && cachedBase == targetBase &&
            cached->base.load(std::memory_order_acquire) == targetBase &&
            cached->state.load(std::memory_order_acquire) == BlockState::kActive) {
            return cached;
        }

        Block* block = m_headBlock.load(std::memory_order_acquire);
        while (block != nullptr) {
            const uint64_t base = block->base.load(std::memory_order_acquire);
            if (base == targetBase &&
                block->state.load(std::memory_order_acquire) ==
                    BlockState::kActive) {
                cached = block;
                cachedBase = base;
                return block;
            }
            if (base > targetBase) {
                return nullptr;
            }
            Block* next = block->next.load(std::memory_order_acquire);
            if (next == nullptr) {
                return nullptr;
            }
            block = next;
        }
        return nullptr;
    }

    DefaultProducerLifetime* ensure_default_producer_lifetime() noexcept
    {
        DefaultProducerLifetime* existing =
            m_defaultProducerLifetime.load(std::memory_order_acquire);
        if (existing != nullptr) [[likely]] {
            return existing;
        }
        auto* candidate = ::galay::utils::make_raw_nothrow<DefaultProducerLifetime>();
        if (candidate == nullptr) {
            return nullptr;
        }
        if (m_defaultProducerLifetime.compare_exchange_strong(
                existing,
                candidate,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return candidate;
        }
        delete candidate;
        return existing;
    }

    DefaultProducerCacheEntry* default_producer_entry() noexcept
    {
        DefaultProducerCache& cache = default_producer_cache();
        DefaultProducerCacheEntry** link = &cache.head;
        DefaultProducerCacheEntry* found = nullptr;
        while (*link != nullptr) {
            DefaultProducerCacheEntry* entry = *link;
            if (entry->lifetime != nullptr &&
                entry->lifetime->detached.load(std::memory_order_acquire)) {
                *link = entry->next;
                entry->lifetime->release_ref();
                delete entry;
                if (cache.size > 0) {
                    --cache.size;
                }
                continue;
            }
            if (found == nullptr &&
                entry->channel == this &&
                entry->generation == m_generation) {
                found = entry;
                if (link != &cache.head) {
                    *link = entry->next;
                    entry->next = cache.head;
                    cache.head = entry;
                    continue;
                }
            }
            link = &entry->next;
        }
        if (found != nullptr) {
            return found;
        }

        DefaultProducerLifetime* lifetime = ensure_default_producer_lifetime();
        if (lifetime == nullptr) {
            return nullptr;
        }
        auto* entry = ::galay::utils::make_raw_nothrow<DefaultProducerCacheEntry>();
        if (entry == nullptr) {
            return nullptr;
        }
        while (cache.size >= kMaxDefaultProducerCacheEntries &&
               cache.head != nullptr) {
            DefaultProducerCacheEntry** tailLink = &cache.head;
            while ((*tailLink)->next != nullptr) {
                tailLink = &(*tailLink)->next;
            }
            DefaultProducerCacheEntry* victim = *tailLink;
            *tailLink = nullptr;
            if (victim->lifetime != nullptr) {
                victim->lifetime->release_ref();
            }
            delete victim;
            --cache.size;
        }
        lifetime->add_ref();
        entry->channel = this;
        entry->lifetime = lifetime;
        entry->generation = m_generation;
        entry->block = m_tailBlock.load(std::memory_order_acquire);
        entry->blockBase = entry->block != nullptr
            ? entry->block->base.load(std::memory_order_acquire)
            : kInvalidBlockBase;
        entry->next = cache.head;
        cache.head = entry;
        ++cache.size;
        return entry;
    }

    bool reserve_range(ProducerToken* token,
                      size_t count,
                      Block*& firstBlock,
                      uint64_t& firstPosition) noexcept
    {
        DefaultProducerCacheEntry* entry =
            token == nullptr ? default_producer_entry() : nullptr;
        if (token == nullptr && entry == nullptr) {
            return false;
        }
        Block*& cachedBlock = token != nullptr ? token->m_block : entry->block;
        uint64_t& cachedBase =
            token != nullptr ? token->m_blockBase : entry->blockBase;

        uint64_t tail = m_tail.load(std::memory_order_relaxed);
        for (;;) {
            if ((tail & kClosedBit) != 0) {
                return false;
            }
            const uint64_t position = tail;
            if (count > kPositionMask - position) {
                return false;
            }
            Block* first = tail_block_for(cachedBlock, cachedBase, position);
            if (first == nullptr) {
                const uint64_t latest =
                    m_tail.load(std::memory_order_relaxed);
                if (latest != tail) {
                    tail = latest;
                    channel_detail::channel_cpu_pause();
                    continue;
                }
                return false;
            }
            Block* last = first;
            const uint64_t lastPosition = position + count - 1;
            uint64_t lastBase = first->base.load(std::memory_order_acquire);
            while (lastPosition >= lastBase + kSlotsPerBlock) {
                last = ensure_next_block(*last, lastBase + kSlotsPerBlock);
                if (last == nullptr) {
                    const uint64_t latest =
                        m_tail.load(std::memory_order_relaxed);
                    if (latest != tail) {
                        tail = latest;
                        channel_detail::channel_cpu_pause();
                        last = nullptr;
                        break;
                    }
                    return false;
                }
                lastBase += kSlotsPerBlock;
            }
            if (last == nullptr) {
                continue;
            }

            if (m_tail.compare_exchange_weak(tail,
                                             position + count,
                                             std::memory_order_relaxed,
                                             std::memory_order_relaxed)) {
                firstBlock = first;
                firstPosition = position;
                cachedBlock = last;
                cachedBase = lastBase;
                catch_up_block_anchors();
                return true;
            }
            channel_detail::channel_cpu_pause();
        }
    }

    /**
     * @brief 发布入队完成后的 waiter work。
     * @return 无返回值
     */
    void release_send_publication() noexcept
    {
        if (waiter_path_used_after_publish()) [[unlikely]] {
            request_recv_pump_after_send();
        }
    }

    // 同步 try_recv 压测中 waiter 路径从未启用；把完整 pump 状态机留在冷函数，
    // 避免每条 send 的公共热路径因内联冷分支而膨胀。
#if defined(_MSC_VER)
    __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
    __attribute__((noinline, cold))
#endif
    void request_recv_pump_after_send() noexcept
    {
        request_recv_pump();
    }

    /**
     * @brief 仅当 close 已发布且所有保留位置均已被 consumer claim 时返回 true。
     * @return 已关闭且全部预约位置已被消费者认领时返回 true，否则返回 false
     */
    bool send_side_quiescent_after_close() const noexcept
    {
        if (!m_requeued.empty()) {
            return false;
        }
        const uint64_t tail = m_tail.load(std::memory_order_acquire);
        return (tail & kClosedBit) != 0 &&
            (tail & kPositionMask) == m_head.load(std::memory_order_acquire);
    }

    /**
     * @brief 首次 dequeue 为空后，在线性化关闭前执行 producer 扫描与二次 dequeue。
     * @param value 待设置或处理的值
     * @return 接收到值、通道已关闭或暂时无数据的探测状态
     * @details producer 可能在首次空检查后完成 enqueue 并恢复为 idle；只有
     *          quiescent scan 后的第二次 dequeue 仍为空，接收方才可发布 Closed。
     */
    ClosedRecvProbe probe_recv_after_empty(T& value) noexcept
    {
        if (auto received = try_recv_impl(nullptr); received.has_value()) {
            value = std::move(*received);
            return ClosedRecvProbe::kValue;
        }
        return send_side_quiescent_after_close()
            ? ClosedRecvProbe::kClosed
            : ClosedRecvProbe::kOpen;
    }

#if defined(_MSC_VER)
    __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
    __attribute__((noinline, cold))
#endif
    void prepare_next_block_after_reservation(Block& block,
                                          uint64_t blockBase) noexcept
    {
        if (blockBase <= kPositionMask - kSlotsPerBlock) {
            Block* prepared =
                ensure_next_block(block, blockBase + kSlotsPerBlock);
            if (prepared == nullptr) {
                // 当前 reservation 已成功；预取失败由下次 rollover 重试。
            }
        }
        catch_up_block_anchors();
    }

    template <bool NotifyWaiter>
#if defined(_MSC_VER)
    __forceinline
#elif defined(__GNUC__) || defined(__clang__)
    __attribute__((always_inline)) inline
#else
    inline
#endif
    bool send_token_fast(ProducerToken& token, T&& value)
    {
        uint64_t tail = m_tail.load(std::memory_order_relaxed);
        uint32_t backoffStep = 0;
        for (;;) {
            if ((tail & kClosedBit) != 0 || tail == kPositionMask) {
                return false;
            }
            const uint64_t position = tail;
            const uint64_t blockBase =
                position & ~(kSlotsPerBlock - 1);
            Block* block = token.m_block;
            if (block == nullptr || token.m_blockBase != blockBase ||
                block->base.load(std::memory_order_acquire) != blockBase ||
                block->state.load(std::memory_order_acquire) !=
                    BlockState::kActive) {
                Block* const anchor =
                    m_tailBlock.load(std::memory_order_acquire);
                block = tail_block_for(token.m_block, token.m_blockBase, position);
                if (block == nullptr) {
                    const uint64_t latest =
                        m_tail.load(std::memory_order_relaxed);
                    if (latest != tail ||
                        m_tailBlock.load(std::memory_order_acquire) != anchor) {
                        tail = latest;
                        detail::unbounded_channel_backoff(backoffStep);
                        continue;
                    }
                    return false;
                }
            }
            Slot& slot = block->slots[static_cast<size_t>(
                position & (kSlotsPerBlock - 1))];
            if (slot.sequence.load(std::memory_order_acquire) != position) {
                tail = m_tail.load(std::memory_order_relaxed);
                detail::unbounded_channel_backoff(backoffStep);
                continue;
            }
            if (!m_tail.compare_exchange_weak(tail,
                                              position + 1,
                                              std::memory_order_relaxed,
                                              std::memory_order_relaxed)) {
                detail::unbounded_channel_backoff(backoffStep);
                continue;
            }
            std::construct_at(slot.value(), std::move(value));
            slot.sequence.store(position + 1, std::memory_order_release);
            if constexpr (NotifyWaiter) {
                release_send_publication();
            }
            if ((position & (kSlotsPerBlock - 1)) == 0) {
                prepare_next_block_after_reservation(*block, blockBase);
            }
            return true;
        }
    }

#if defined(_MSC_VER)
    __forceinline
#elif defined(__GNUC__) || defined(__clang__)
    __attribute__((always_inline)) inline
#else
    inline
#endif
    std::optional<T> try_recv_token_fast(ConsumerToken& token)
    {
        std::optional<T> requeuedValue;
        if (m_requeued.try_pop_to([&requeuedValue](T&& item) noexcept {
                requeuedValue.emplace(std::move(item));
            })) {
            return requeuedValue;
        }
        uint64_t position = m_head.load(std::memory_order_relaxed);
        uint32_t backoffStep = 0;
        for (;;) {
            const uint64_t blockBase =
                position & ~(kSlotsPerBlock - 1);
            Block* block = token.m_block;
            if (block == nullptr || token.m_blockBase != blockBase ||
                block->base.load(std::memory_order_acquire) != blockBase ||
                block->state.load(std::memory_order_acquire) !=
                    BlockState::kActive) {
                block = head_block_for(token.m_block, token.m_blockBase, position);
                if (block == nullptr) {
                    return std::nullopt;
                }
            }
            Slot& slot = block->slots[static_cast<size_t>(
                position & (kSlotsPerBlock - 1))];
            const uint64_t sequence =
                slot.sequence.load(std::memory_order_acquire);
            if (sequence == position + 1) {
                if (!m_head.compare_exchange_weak(position,
                                                   position + 1,
                                                   std::memory_order_relaxed,
                                                   std::memory_order_relaxed)) {
                    detail::unbounded_channel_backoff(backoffStep);
                    continue;
                }
                if ((position & (kSlotsPerBlock - 1)) ==
                    kSlotsPerBlock - 1) {
                    catch_up_block_anchors();
                }
                T value = std::move(*slot.value());
                std::destroy_at(slot.value());
                slot.sequence.store(position + kSlotsPerBlock,
                                    std::memory_order_release);
                return value;
            }
            if (sequence < position + 1) {
                return std::nullopt;
            }
            position = m_head.load(std::memory_order_relaxed);
            detail::unbounded_channel_backoff(backoffStep);
        }
    }

#if defined(_MSC_VER)
    __forceinline
#elif defined(__GNUC__) || defined(__clang__)
    __attribute__((always_inline)) inline
#else
    inline
#endif
    bool send_impl(ProducerToken* token, T&& value)
    {
        DefaultProducerCacheEntry* entry =
            token == nullptr ? default_producer_entry() : nullptr;
        if (token == nullptr && entry == nullptr) {
            return false;
        }
        Block*& cachedBlock = token != nullptr ? token->m_block : entry->block;
        uint64_t& cachedBase =
            token != nullptr ? token->m_blockBase : entry->blockBase;

        uint64_t tail = m_tail.load(std::memory_order_relaxed);
        Block* block = nullptr;
        uint64_t position = 0;
        uint64_t blockBase = 0;
        for (;;) {
            if ((tail & kClosedBit) != 0) {
                return false;
            }
            position = tail;
            if (position == kPositionMask) {
                return false;
            }
            blockBase = position & ~(kSlotsPerBlock - 1);
            block = cachedBlock;
            if (block == nullptr || cachedBase != blockBase ||
                block->base.load(std::memory_order_acquire) != blockBase ||
                block->state.load(std::memory_order_acquire) !=
                    BlockState::kActive) {
                block = tail_block_for(cachedBlock, cachedBase, position);
                if (block == nullptr) {
                    const uint64_t latest =
                        m_tail.load(std::memory_order_relaxed);
                    if (latest != tail) {
                        tail = latest;
                        channel_detail::channel_cpu_pause();
                        continue;
                    }
                    return false;
                }
            }
            if (m_tail.compare_exchange_weak(tail,
                                             position + 1,
                                             std::memory_order_relaxed,
                                             std::memory_order_relaxed)) {
                break;
            }
            channel_detail::channel_cpu_pause();
        }
        Slot& slot = block->slots[static_cast<size_t>(
            position & (kSlotsPerBlock - 1))];
        std::construct_at(slot.value(), std::move(value));
        slot.sequence.store(position + 1, std::memory_order_release);
        release_send_publication();
        if ((position & (kSlotsPerBlock - 1)) == 0) {
            prepare_next_block_after_reservation(*block, blockBase);
        }
        return true;
    }

    template <typename Iterator>
    bool send_batch_impl(ProducerToken* token, Iterator first, size_t count)
    {
        if (count == 0) {
            return true;
        }
        Block* block = nullptr;
        uint64_t position = 0;
        if (!reserve_range(token, count, block, position)) {
            return false;
        }

        for (size_t index = 0; index < count; ++index, ++first, ++position) {
            const uint64_t expectedBase =
                position & ~(kSlotsPerBlock - 1);
            if (block->base.load(std::memory_order_acquire) != expectedBase) {
                block = block->next.load(std::memory_order_acquire);
            }
            const bool isLastInBlock =
                (position & (kSlotsPerBlock - 1)) == (kSlotsPerBlock - 1);
            Block* nextBlock = (isLastInBlock && (index + 1) < count)
                ? block->next.load(std::memory_order_acquire)
                : nullptr;
            T value = *first;
            Slot& slot = block->slots[static_cast<size_t>(
                position & (kSlotsPerBlock - 1))];
            std::construct_at(slot.value(), std::move(value));
            slot.sequence.store(position + 1, std::memory_order_release);
            if (nextBlock != nullptr) {
                block = nextBlock;
            }
        }
        release_send_publication();
        return true;
    }

#if defined(_MSC_VER)
    __forceinline
#elif defined(__GNUC__) || defined(__clang__)
    __attribute__((always_inline)) inline
#else
    inline
#endif
    std::optional<T> try_recv_impl(ConsumerToken* token)
    {
        std::optional<T> requeuedValue;
        if (m_requeued.try_pop_to([&requeuedValue](T&& item) noexcept {
                requeuedValue.emplace(std::move(item));
            })) {
            return requeuedValue;
        }
        Block* uncached = nullptr;
        uint64_t uncachedBase = kInvalidBlockBase;
        Block*& cachedBlock = token != nullptr ? token->m_block : uncached;
        uint64_t& cachedBase =
            token != nullptr ? token->m_blockBase : uncachedBase;
        uint64_t position = m_head.load(std::memory_order_relaxed);
        for (;;) {
            Block* block = head_block_for(cachedBlock, cachedBase, position);
            if (block == nullptr) {
                return std::nullopt;
            }
            Slot& slot = block->slots[static_cast<size_t>(
                position & (kSlotsPerBlock - 1))];
            const uint64_t expected = position + 1;
            const uint64_t sequence =
                slot.sequence.load(std::memory_order_acquire);
            if (sequence == expected) {
                if (!m_head.compare_exchange_weak(position,
                                                   position + 1,
                                                   std::memory_order_relaxed,
                                                   std::memory_order_relaxed)) {
                    channel_detail::channel_cpu_pause();
                    continue;
                }
                if ((position & (kSlotsPerBlock - 1)) ==
                    kSlotsPerBlock - 1) {
                    catch_up_block_anchors();
                }
                T value = std::move(*slot.value());
                std::destroy_at(slot.value());
                slot.sequence.store(position + kSlotsPerBlock,
                                    std::memory_order_release);
                return value;
            }
            if (sequence < expected) {
                return std::nullopt;
            }
            position = m_head.load(std::memory_order_relaxed);
            channel_detail::channel_cpu_pause();
        }
    }

    std::optional<std::vector<T>> try_recv_batch_impl(ConsumerToken* token, size_t count)
    {
        if (count == 0) {
            return std::vector<T>{};
        }
        auto first = try_recv_impl(token);
        if (!first.has_value()) {
            return std::nullopt;
        }
        std::vector<T> values;
        values.reserve(std::min<size_t>(count, 256));
        values.push_back(std::move(*first));
        while (values.size() < count) {
            auto value = try_recv_impl(token);
            if (!value.has_value()) {
                break;
            }
            values.push_back(std::move(*value));
        }
        return values;
    }

    bool claim_waiter(const WaiterPtr& waiter) noexcept
    {
        channel_detail::ChannelWaiterState expected = channel_detail::ChannelWaiterState::kWaiting;
        return waiter->state.compare_exchange_strong(
            expected,
            channel_detail::ChannelWaiterState::kFulfilling,
            std::memory_order_acq_rel,
            std::memory_order_acquire);
    }

    void enqueue_waiter_nonnull(Waiter& waiter) noexcept
    {
        bool expected = false;
        if (!waiter.queued.compare_exchange_strong(expected,
                                                   true,
                                                   std::memory_order_acq_rel,
                                                   std::memory_order_acquire)) {
            return;
        }
        m_recvWaiters.enqueue_nonnull(waiter);
    }

    bool enqueue_waiter(const WaiterPtr& waiter) noexcept
    {
        if (!waiter) {
            return false;
        }
        enqueue_waiter_nonnull(*waiter);
        return true;
    }

    bool try_dequeue_waiter(WaiterPtr& waiter) noexcept
    {
        while (m_recvWaiters.try_dequeue(waiter)) {
            if (waiter && waiter->queued.exchange(false, std::memory_order_acq_rel)) {
                return true;
            }
        }
        return false;
    }

    void requeue_unconsumed_value(T&& value) noexcept
    {
        if (!m_requeued.push(std::move(value))) {
            return;
        }
        if (waiter_path_used_after_publish()) {
            request_recv_pump_after_send();
        }
    }

    bool waiter_path_used_after_publish() noexcept
    {
        // Linux 进程级非对称屏障保证 0->1 注册前的重屏障排空所有在飞生产者的编译器屏障；
        // 不支持 membarrier 时退化为 seq_cst 全栅栏以维持严格 Dekker 顺序。
        if (m_useAsymmetricBarrier.load(std::memory_order_relaxed)) {
            channel_detail::channel_asymmetric_light_barrier();
            return (m_recvWaiterPathUsed.load(std::memory_order_relaxed) &
                    kRecvWaiterPathUsed) != 0;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return (m_recvWaiterPathUsed.load(std::memory_order_seq_cst) &
                kRecvWaiterPathUsed) != 0;
    }

    void register_recv_waiter_path() noexcept
    {
        // waiter 已先进入等待队列；0->1 首次启用时执行进程级重屏障，确保在先发布的消息不漏检。
        if (m_useAsymmetricBarrier.load(std::memory_order_acquire)) {
            if (m_recvWaiterBarrierDone.load(std::memory_order_acquire)) [[likely]] {
                return;
            }
            m_recvWaiterPathUsed.fetch_or(kRecvWaiterPathUsed,
                                          std::memory_order_seq_cst);
            if (!channel_detail::channel_asymmetric_heavy_barrier()) {
                m_useAsymmetricBarrier.store(false, std::memory_order_release);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                return;
            }
            m_recvWaiterBarrierDone.store(true, std::memory_order_release);
            return;
        }
        m_recvWaiterPathUsed.fetch_or(kRecvWaiterPathUsed,
                                      std::memory_order_seq_cst);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    bool take_recv_cleanup_request() noexcept
    {
        uint8_t observed = m_recvWaiterPathUsed.load(std::memory_order_acquire);
        while ((observed & kRecvCleanupPending) != 0) {
            const uint8_t desired =
                static_cast<uint8_t>(observed & ~kRecvCleanupPending);
            if (m_recvWaiterPathUsed.compare_exchange_weak(
                    observed,
                    desired,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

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

    UnboundedWaiterProgress try_complete_recv_waiter(const WaiterPtr& waiter,
                                                     WaiterPtr& wakeHead,
                                                     Waiter*& wakeTail) noexcept
    {
        if (!waiter) {
            return UnboundedWaiterProgress::kSkipped;
        }

        TimeoutTimer* const timeoutTimer = waiter->timeoutTimer.get();
        bool timeoutOperationStarted = false;
        if (timeoutTimer != nullptr) {
            const auto start = timeoutTimer->try_begin_operation();
            if (start == TimeoutTimer::OperationStart::kBusy) {
                const auto state = waiter->state.load(std::memory_order_acquire);
                if (state == channel_detail::ChannelWaiterState::kWaiting) {
                    enqueue_waiter_nonnull(*waiter);
                    return UnboundedWaiterProgress::kBlocked;
                }
                return UnboundedWaiterProgress::kSkipped;
            }
            if (start == TimeoutTimer::OperationStart::kTimeoutWon) {
                channel_detail::ChannelWaiterState expected = channel_detail::ChannelWaiterState::kWaiting;
                if (!waiter->state.compare_exchange_strong(
                        expected,
                        channel_detail::ChannelWaiterState::kCancelled,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    // timeout winner 或当前 operation owner 会发布最终状态。
                }
                return UnboundedWaiterProgress::kSkipped;
            }
            if (start == TimeoutTimer::OperationStart::kOperationWon) {
                return UnboundedWaiterProgress::kSkipped;
            }
            timeoutOperationStarted = true;
        }

        if (!claim_waiter(waiter)) {
            if (timeoutOperationStarted) {
                const auto aborted = timeoutTimer->abort_operation();
                if (aborted == TimeoutTimer::OperationAbort::kTimeoutWon) {
                    waiter->state.store(channel_detail::ChannelWaiterState::kCancelled,
                                        std::memory_order_release);
                    append_deferred_wake(wakeHead, wakeTail, waiter, true);
                    return UnboundedWaiterProgress::kSkipped;
                }
            }
            return UnboundedWaiterProgress::kSkipped;
        }

        T value;
        auto received = try_recv_impl(nullptr);
        bool dequeued = received.has_value();
        if (dequeued) {
            value = std::move(*received);
        }
        ClosedRecvProbe closedProbe = ClosedRecvProbe::kOpen;
        if (!dequeued) {
            closedProbe = probe_recv_after_empty(value);
            dequeued = closedProbe == ClosedRecvProbe::kValue;
        }
        if (dequeued) {
            waiter->value.emplace(std::move(value));
            const bool completionCommitted =
                !timeoutOperationStarted || timeoutTimer->commit_operation();
            waiter->state.store(completionCommitted
                                    ? channel_detail::ChannelWaiterState::kFulfilled
                                    : channel_detail::ChannelWaiterState::kFailed,
                                std::memory_order_release);
            append_deferred_wake(wakeHead, wakeTail, waiter, false);
            return UnboundedWaiterProgress::kProgressed;
        }

        if (closedProbe == ClosedRecvProbe::kClosed) {
            const bool completionCommitted =
                !timeoutOperationStarted || timeoutTimer->commit_operation();
            waiter->state.store(completionCommitted
                                    ? channel_detail::ChannelWaiterState::kClosed
                                    : channel_detail::ChannelWaiterState::kFailed,
                                std::memory_order_release);
            append_deferred_wake(wakeHead, wakeTail, waiter, false);
            return UnboundedWaiterProgress::kProgressed;
        }

        enqueue_waiter_nonnull(*waiter);
        waiter->state.store(channel_detail::ChannelWaiterState::kWaiting, std::memory_order_release);
        if (!timeoutOperationStarted) {
            return UnboundedWaiterProgress::kBlocked;
        }

        const auto aborted = timeoutTimer->abort_operation();
        if (aborted == TimeoutTimer::OperationAbort::kTimeoutWon) {
            waiter->state.store(channel_detail::ChannelWaiterState::kCancelled,
                                std::memory_order_release);
            append_deferred_wake(wakeHead, wakeTail, waiter, true);
            return UnboundedWaiterProgress::kSkipped;
        }
        if (aborted == TimeoutTimer::OperationAbort::kCompleted) {
            return UnboundedWaiterProgress::kSkipped;
        }
        return UnboundedWaiterProgress::kBlocked;
    }

    void drain_recv_waiters(bool cleanupRequested,
                            WaiterPtr& wakeHead,
                            Waiter*& wakeTail) noexcept
    {
        Waiter* blockedBoundary = nullptr;
        WaiterPtr waiter;
        while (try_dequeue_waiter(waiter)) {
            const bool reachedBoundary = waiter.get() == blockedBoundary;
            const auto progress = try_complete_recv_waiter(waiter, wakeHead, wakeTail);
            if (progress != UnboundedWaiterProgress::kBlocked) {
                if (reachedBoundary) {
                    blockedBoundary = nullptr;
                }
                continue;
            }
            if (reachedBoundary) {
                return;
            }
            if (!cleanupRequested) {
                return;
            }
            if (blockedBoundary == nullptr) {
                // 无资源时完整轮转一次，清理排在 live waiter 后面的 timeout tombstone。
                blockedBoundary = waiter.get();
            }
        }
    }

    /**
     * @brief 由唯一 owner 排空已发布的 recv work，直到退出 CAS 确认没有新事件。
     * @return 无返回值
     */
    void run_recv_pump() noexcept
    {
        WaiterPtr wakeHead;
        Waiter* wakeTail = nullptr;
        for (;;) {
            const uint8_t claimed =
                m_recvPumpState.fetch_and(kPumpRunning, std::memory_order_acq_rel);
            if ((claimed & kRecvWork) != 0) {
                drain_recv_waiters(take_recv_cleanup_request(), wakeHead, wakeTail);
            }

            uint8_t expected = kPumpRunning;
            if (m_recvPumpState.compare_exchange_strong(
                    expected,
                    0,
                    std::memory_order_release,
                    std::memory_order_acquire)) {
                break;
            }
        }
        issue_deferred_wakes(std::move(wakeHead));
    }

    /**
     * @brief 发布一次 recv work；没有现存 owner 时由当前线程同步取得 pump 所有权。
     * @return 无返回值
     * @note Running 与 RecvWork 共用一个原子，owner 退出 CAS 与并发请求互斥，
     *       因而 requester 观察到 Running 后可以直接返回而不会丢事件。
     */
    void request_recv_pump() noexcept
    {
        uint8_t observed = static_cast<uint8_t>(
            m_recvPumpState.fetch_or(kRecvWork, std::memory_order_release) |
            kRecvWork);
#ifdef GALAY_MPMC_UNBOUNDED_PUMP_PUBLISHED_TEST_POINT
        GALAY_MPMC_UNBOUNDED_PUMP_PUBLISHED_TEST_POINT();
#endif
        for (;;) {
            if ((observed & kPumpRunning) != 0) {
                return;
            }
            // A competing owner may already have drained our work and returned
            // to idle. Preserve the actual state returned by a failed CAS;
            // inventing a work bit in expected would spin forever against 0.
            const uint8_t desired =
                static_cast<uint8_t>(observed | kPumpRunning);
            if (m_recvPumpState.compare_exchange_weak(
                    observed,
                    desired,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                run_recv_pump();
                return;
            }
        }
    }

    void request_recv_cleanup() noexcept
    {
        uint8_t observed = m_recvWaiterPathUsed.load(std::memory_order_relaxed);
        while ((observed & kRecvCleanupPending) == 0 &&
               !m_recvWaiterPathUsed.compare_exchange_weak(
                   observed,
                   static_cast<uint8_t>(observed | kRecvCleanupPending),
                   std::memory_order_release,
                   std::memory_order_relaxed)) {
            channel_detail::channel_cpu_pause();
        }
        request_recv_pump();
    }

    friend class UnboundedRecvAwaitable<T>;
    friend class UnboundedRecvBatchAwaitable<T>;
    friend struct UnboundedChannelTestAccess;

    alignas(::galay::utils::kCacheLineSize) std::atomic<uint64_t> m_tail{0};
    alignas(::galay::utils::kCacheLineSize) std::atomic<uint64_t> m_head{0};
    alignas(::galay::utils::kCacheLineSize)
        std::atomic<Block*> m_tailBlock{nullptr};
    alignas(::galay::utils::kCacheLineSize)
        std::atomic<Block*> m_headBlock{nullptr};
    alignas(::galay::utils::kCacheLineSize)
        std::atomic<uint8_t> m_recvPumpState{0};
    alignas(::galay::utils::kCacheLineSize)
        std::atomic<uint8_t> m_recvWaiterPathUsed{0};
    std::atomic<bool> m_recvWaiterBarrierDone{false};
    std::atomic<bool> m_useAsymmetricBarrier{
        channel_detail::channel_asymmetric_barrier_supported()};
    std::atomic<DefaultProducerLifetime*> m_defaultProducerLifetime{nullptr};
    std::atomic_flag m_blockPoolLock = ATOMIC_FLAG_INIT;
    Block* m_retiredBlocks = nullptr;
    Block* m_retired_tail = nullptr;
    Block* m_allBlocks = nullptr;
    channel_detail::ChannelRequeueList<T> m_requeued;
    WaiterQueue m_recvWaiters;
    const uint64_t m_generation;
};

template <UnboundedValue T>
inline bool UnboundedRecvAwaitable<T>::await_ready() noexcept
{
    if (auto value = m_channel->try_recv(); value.has_value()) {
        m_ready.emplace(std::move(*value));
        return true;
    }
    T value;
    const auto probe = m_channel->probe_recv_after_empty(value);
    if (probe == UnboundedChannel<T>::ClosedRecvProbe::kValue) {
        m_ready.emplace(std::move(value));
        return true;
    }
    return probe == UnboundedChannel<T>::ClosedRecvProbe::kClosed;
}

template <UnboundedValue T>
template <typename Promise>
inline bool UnboundedRecvAwaitable<T>::await_suspend(
    std::coroutine_handle<Promise> handle) noexcept
{
    auto* channel = m_channel;
    if (auto value = channel->try_recv(); value.has_value()) {
        m_ready.emplace(std::move(*value));
        return false;
    }

    TimeoutTimer::ptr timeoutTimer = std::move(m_timeoutTimer);
    const bool hasTimeout = (timeoutTimer != nullptr);
    m_waiter = UnboundedChannelWaiterPtr<T>::make_pooled(
        Waker(handle), std::move(timeoutTimer));
    if (!m_waiter) {
        m_failed = true;
        return false;
    }
    auto waiter = m_waiter;
    channel->enqueue_waiter_nonnull(*waiter);
    channel->register_recv_waiter_path();
    channel->request_recv_pump();
    if (hasTimeout) {
        // WithTimeout 在 timer 注册完成后统一发布共享 completion gate。
        return true;
    }
    // arm() 后完成方可能立即恢复并销毁 awaiter/channel，因此必须直接返回。
    return waiter->completionWaker->arm();
}

template <UnboundedValue T>
inline std::expected<T, IOError> UnboundedRecvAwaitable<T>::await_resume() noexcept
{
    m_resumed = true;
    if (m_ready.has_value()) {
        return std::move(*m_ready);
    }
    if (m_failed) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    if (m_waiter) {
        detail::wait_for_unbounded_channel_fulfillment(*m_waiter);
        const auto state = m_waiter->state.load(std::memory_order_acquire);
        m_waiter->completionWaker->clear_waker();
        if (state == channel_detail::ChannelWaiterState::kFulfilled && m_waiter->value.has_value()) {
            T value = std::move(*m_waiter->value);
            m_waiter->value.reset();
            return value;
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
    if (auto value = m_channel->try_recv(); value.has_value()) {
        return std::move(*value);
    }
    T value;
    const auto probe = m_channel->probe_recv_after_empty(value);
    if (probe == UnboundedChannel<T>::ClosedRecvProbe::kValue) {
        return std::move(value);
    }
    return std::unexpected(IOError(
        probe == UnboundedChannel<T>::ClosedRecvProbe::kClosed
            ? kClosed
            : kTimeout,
        0));
}

template <UnboundedValue T>
inline void UnboundedRecvAwaitable<T>::cancel_pending_on_destroy() noexcept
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
            m_channel->request_recv_cleanup();
            break;
        }
        if (expected == channel_detail::ChannelWaiterState::kFulfilling) {
            detail::wait_for_unbounded_channel_fulfillment(*m_waiter);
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

template <UnboundedValue T>
inline void UnboundedRecvAwaitable<T>::mark_timeout() noexcept
{
    m_timedOut = true;
    if (!m_waiter) {
        return;
    }
    channel_detail::ChannelWaiterState expected = channel_detail::ChannelWaiterState::kWaiting;
    if (m_waiter->state.compare_exchange_strong(expected,
                                                channel_detail::ChannelWaiterState::kCancelled,
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
        m_waiter->completionWaker->clear_waker();
        m_channel->request_recv_cleanup();
    } else if (expected == channel_detail::ChannelWaiterState::kCancelled) {
        m_waiter->completionWaker->clear_waker();
    }
}

template <UnboundedValue T>
inline bool UnboundedRecvBatchAwaitable<T>::await_ready()
{
    if (auto values = m_channel->try_recv_batch(m_count); values.has_value()) {
        m_ready.emplace(std::move(*values));
        return true;
    }
    if (!m_channel->send_side_quiescent_after_close()) {
        return false;
    }
    if (auto values = m_channel->try_recv_batch(m_count); values.has_value()) {
        m_ready.emplace(std::move(*values));
    }
    return true;
}

template <UnboundedValue T>
template <typename Promise>
inline bool UnboundedRecvBatchAwaitable<T>::await_suspend(
    std::coroutine_handle<Promise> handle)
{
    auto* channel = m_channel;
    if (auto values = channel->try_recv_batch(m_count); values.has_value()) {
        m_ready.emplace(std::move(*values));
        return false;
    }

    TimeoutTimer::ptr timeoutTimer = std::move(m_timeoutTimer);
    const bool hasTimeout = (timeoutTimer != nullptr);
    m_waiter = UnboundedChannelWaiterPtr<T>::make_pooled(
        Waker(handle), std::move(timeoutTimer));
    if (!m_waiter) {
        m_failed = true;
        return false;
    }
    auto waiter = m_waiter;
    channel->enqueue_waiter_nonnull(*waiter);
    channel->register_recv_waiter_path();
    channel->request_recv_pump();
    if (hasTimeout) {
        return true;
    }
    return waiter->completionWaker->arm();
}

template <UnboundedValue T>
inline std::expected<std::vector<T>, IOError>
UnboundedRecvBatchAwaitable<T>::await_resume()
{
    m_resumed = true;
    if (m_ready.has_value()) {
        return std::move(*m_ready);
    }
    if (m_failed) {
        return std::unexpected(IOError(kNotReady, 0));
    }
    if (m_waiter) {
        detail::wait_for_unbounded_channel_fulfillment(*m_waiter);
        const auto state = m_waiter->state.load(std::memory_order_acquire);
        m_waiter->completionWaker->clear_waker();
        if (state == channel_detail::ChannelWaiterState::kFulfilled && m_waiter->value.has_value()) {
            std::vector<T> values;
            values.reserve(std::min<size_t>(m_count, 256));
            values.push_back(std::move(*m_waiter->value));
            m_waiter->value.reset();
            while (values.size() < m_count) {
                auto value = m_channel->try_recv();
                if (!value.has_value()) {
                    break;
                }
                values.push_back(std::move(*value));
            }
            return values;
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
    if (auto values = m_channel->try_recv_batch(m_count); values.has_value()) {
        return std::move(*values);
    }
    if (!m_channel->send_side_quiescent_after_close()) {
        return std::unexpected(IOError(kTimeout, 0));
    }
    if (auto values = m_channel->try_recv_batch(m_count); values.has_value()) {
        return std::move(*values);
    }
    return std::unexpected(IOError(kClosed, 0));
}

template <UnboundedValue T>
inline void UnboundedRecvBatchAwaitable<T>::cancel_pending_on_destroy() noexcept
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
            m_channel->request_recv_cleanup();
            break;
        }
        if (expected == channel_detail::ChannelWaiterState::kFulfilling) {
            detail::wait_for_unbounded_channel_fulfillment(*m_waiter);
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

template <UnboundedValue T>
inline void UnboundedRecvBatchAwaitable<T>::mark_timeout() noexcept
{
    m_timedOut = true;
    if (!m_waiter) {
        return;
    }
    channel_detail::ChannelWaiterState expected = channel_detail::ChannelWaiterState::kWaiting;
    if (m_waiter->state.compare_exchange_strong(expected,
                                                channel_detail::ChannelWaiterState::kCancelled,
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
        m_waiter->completionWaker->clear_waker();
        m_channel->request_recv_cleanup();
    } else if (expected == channel_detail::ChannelWaiterState::kCancelled) {
        m_waiter->completionWaker->clear_waker();
    }
}

} // namespace galay::mpmc

#endif // GALAY_CONCURRENCY_MPMC_UNBOUNDED_CHANNEL_H
