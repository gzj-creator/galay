/**
 * @file timeout.hpp
 * @brief 异步 IO awaitable 的超时支持
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 提供：
 * - TimeoutTimer：定时器子类，在超时时唤醒关联协程
 * - TimeoutSupport<Derived>：CRTP 混入，为任意 awaitable 添加 .timeout(ms) 方法
 * - WithTimeout<Awaitable>：组合 awaitable 与定时器的包装器，
 *   当内部操作未在规定时间内完成时注入超时错误
 */

#ifndef GALAY_KERNEL_TIMEOUT_HPP
#define GALAY_KERNEL_TIMEOUT_HPP

#include "../common/error.h"
#include "../common/timer.hpp"
#include "../common/concepts.h"
#include "io_controller.hpp"
#include "waker.h"
#include "scheduler.hpp"
#include "scheduler_dispatch.hpp"
#include "../common/kernel_config.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <new>
#include <vector>
#include <expected>
#include <type_traits>
#include <thread>
#include <utility>

namespace galay::kernel 
{

class IOController;
class TimeoutTimer;

namespace detail {

/**
 * @brief 将完成唤醒延迟到 await_suspend 最后发布之后。
 * @details 完成方在注册尚处于 arming 阶段时只记录 pending；注册方随后通过
 *          arm() 决定真正挂起，或在已有 pending 完成时同步继续。该状态机保证
 *          协程不会在 await_suspend 仍访问 awaiter/channel 时被恢复并销毁。
 * @note set_waker() 只能在对象发布给并发完成方之前调用；arm() 只能调用一次。
 */
class DeferredWaker
{
public:
    DeferredWaker() noexcept = default;

    explicit DeferredWaker(Waker waker) noexcept
        : m_waker(std::move(waker))
    {
    }

    DeferredWaker(const DeferredWaker&) = delete;
    DeferredWaker& operator=(const DeferredWaker&) = delete;
    DeferredWaker(DeferredWaker&&) = delete;
    DeferredWaker& operator=(DeferredWaker&&) = delete;

    /**
     * @brief 在发布给完成方之前设置目标协程唤醒器。
     * @param waker 协程唤醒器
     * @return 无返回值
     */
    void set_waker(Waker waker) noexcept
    {
        m_waker = std::move(waker);
    }

    /**
     * @brief 发布 await_suspend 已完成所有相关对象访问。
     * @return true 表示尚无完成事件，调用方应保持挂起；false 表示完成已提前到达，
     *         调用方应同步继续且不会再收到该 gate 的异步唤醒。
     */
    [[nodiscard]] bool arm() noexcept
    {
        State expected = State::kArming;
        if (m_state.compare_exchange_strong(expected,
                                            State::kArmed,
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
            return true;
        }
        if (expected == State::kPending) {
            // request_wake() / take_wake() 不会离开 kPending，只有注册方在这里通过 clear_waker() 消费该状态并释放引用。
            clear_waker();
        }
        return false;
    }

    /**
     * @brief 请求完成当前等待。
     * @return 当前调用首次发布 pending 或实际发出唤醒时返回 true；重复请求返回 false。
     * @note 实际 wake_up() 是成功路径的最后一步，调用前已释放本对象持有的 TaskRef。
     */
    [[nodiscard]] bool request_wake() noexcept
    {
        State state = m_state.load(std::memory_order_acquire);
        for (;;) {
            if (state == State::kArming) {
                if (m_state.compare_exchange_weak(state,
                                                  State::kPending,
                                                  std::memory_order_acq_rel,
                                                  std::memory_order_acquire)) {
                    return true;
                }
                continue;
            }
            if (state != State::kArmed) {
                return false;
            }

            if (m_state.compare_exchange_weak(state,
                                              State::kClaiming,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
                Waker waker = std::move(m_waker);
                m_waker.reset();
                m_state.store(State::kIssued, std::memory_order_release);
                waker.wake_up();
                return true;
            }
        }
    }

    /**
     * @brief 原子认领完成唤醒并移走内部 Waker，打破 TaskState <-> WaiterNode 循环引用。
     * @return 若由当前调用从 kArmed 转为 kIssued 则返回有效 Waker；若仍处 kArming
     *         则记录 kPending 并返回空 Waker；若已发布则返回空 Waker。
     */
    [[nodiscard]] Waker take_wake() noexcept
    {
        State state = m_state.load(std::memory_order_acquire);
        for (;;) {
            if (state == State::kArming) {
                if (m_state.compare_exchange_weak(state,
                                                  State::kPending,
                                                  std::memory_order_acq_rel,
                                                  std::memory_order_acquire)) {
                    return Waker();
                }
                continue;
            }
            if (state != State::kArmed) {
                return Waker();
            }

            if (m_state.compare_exchange_weak(state,
                                              State::kClaiming,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
                Waker waker = std::move(m_waker);
                m_waker.reset();
                m_state.store(State::kIssued, std::memory_order_release);
                return waker;
            }
        }
    }

    /**
     * @brief awaiter 恢复后释放 gate 持有的任务引用。
     * @return 无返回值
     */
    void clear_waker() noexcept
    {
        State state = m_state.load(std::memory_order_acquire);
        for (;;) {
            if (state == State::kIssued) {
                return;
            }
            if (state == State::kClaiming) {
#if defined(__x86_64__) || defined(__i386__)
                __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
                asm volatile("yield" ::: "memory");
#endif
                state = m_state.load(std::memory_order_acquire);
                continue;
            }
            if (m_state.compare_exchange_weak(state,
                                              State::kClaiming,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
                Waker detached = std::move(m_waker);
                m_waker.reset();
                m_state.store(State::kIssued, std::memory_order_release);
                detached.reset();
                return;
            }
        }
    }

private:
    enum class State : uint8_t {
        kArming,
        kArmed,
        kPending,
        kClaiming,
        kIssued,
    };

    Waker m_waker;
    std::atomic<State> m_state{State::kArming};
};

std::expected<void, IOError> remove_timed_out_io_registration(
    Scheduler* scheduler, IOController* controller, uint8_t slot_mask) noexcept;

template <typename Awaitable>
IOController* io_registration_controller(Awaitable& awaitable) noexcept
{
    if constexpr (requires(Awaitable& value) {
        { value.io_registration_controller() } -> std::convertible_to<IOController*>;
    }) {
        return awaitable.io_registration_controller();
    } else if constexpr (requires(Awaitable& value) {
        { value.m_controller } -> std::convertible_to<IOController*>;
    }) {
        return awaitable.m_controller;
    } else {
        return nullptr;
    }
}

template <typename Awaitable>
uint8_t owned_io_slot_mask(Awaitable& awaitable) noexcept
{
    if constexpr (requires(Awaitable& value) {
        { value.owned_io_slot_mask() } -> std::convertible_to<uint8_t>;
    }) {
        return static_cast<uint8_t>(awaitable.owned_io_slot_mask());
    } else if constexpr (requires(Awaitable& value) {
        { value.m_controller } -> std::convertible_to<IOController*>;
    }) {
        auto* controller = awaitable.m_controller;
        if (controller == nullptr) {
            return 0;
        }
        uint8_t mask = 0;
        const void* self = static_cast<const void*>(&awaitable);
        if constexpr (requires(Awaitable& value) { value.m_registered; }) {
            if (controller->m_sequence_owner[IOController::READ] == self) {
                mask |= static_cast<uint8_t>(1u << IOController::READ);
            }
            if (controller->m_sequence_owner[IOController::WRITE] == self) {
                mask |= static_cast<uint8_t>(1u << IOController::WRITE);
            }
        }
        if (controller->m_awaitable[IOController::READ] == self) {
            mask |= static_cast<uint8_t>(1u << IOController::READ);
        }
        if (controller->m_awaitable[IOController::WRITE] == self) {
            mask |= static_cast<uint8_t>(1u << IOController::WRITE);
        }
        return mask;
    } else {
        return 0;
    }
}

template <typename Awaitable>
bool awaitable_still_owns_io_registration(Awaitable& awaitable) noexcept
{
    if constexpr (requires(Awaitable& value) {
        { value.owns_io_registration() } -> std::convertible_to<bool>;
    }) {
        // 显式定制点优先：inner 自身最清楚是否仍持有 IO 注册
        return awaitable.owns_io_registration();
    } else if constexpr (requires(Awaitable& value) { value.m_controller; }) {
        auto* controller = awaitable.m_controller;
        if (controller == nullptr) {
            return false;
        }
        if constexpr (requires(Awaitable& value) { value.m_registered; }) {
            if (awaitable.m_registered) {
                return true;
            }
        }
        const void* self = static_cast<const void*>(&awaitable);
        return controller->m_awaitable[IOController::READ] == self ||
               controller->m_awaitable[IOController::WRITE] == self;
    } else {
        return true;
    }
}

template <typename T>
struct timeout_expected_traits;

template <typename ValueT, typename ErrorT>
struct timeout_expected_traits<std::expected<ValueT, ErrorT>> {
    using error_type = ErrorT;
};

template <typename T>
inline constexpr bool timeout_always_false = false;

/**
 * @brief Compile-time timeout behavior for an awaitable.
 *
 * A policy is an empty type with a static `inject(Awaitable&)` function.  It
 * keeps custom timeout semantics explicit while allowing the compiler to
 * inline the operation completely.  The default policy is an empty tag; its
 * legacy adaptation is implemented inside the befriended `WithTimeout` wrapper
 * so existing private channel markers remain accessible without exposing them.
 */
template <typename Awaitable>
struct DefaultTimeoutPolicy {};

template <typename Policy, typename Awaitable>
concept TimeoutPolicy = requires(Awaitable& awaitable) {
    Policy::inject(awaitable);
};

}  // namespace detail

namespace detail {

/**
 * @brief TimeoutTimer 的调度线程本地块回收池（配合 std::allocate_shared 实现零堆分配复用）。
 *
 * 将控制块与 TimeoutTimer 本体合并在单块连续内存中，属主线程释放时直接归还
 * 线程本地 free-list，跨线程最后释放则直接交回全局分配器，避免跨线程污染。
 */
class TimeoutTimerPool
{
public:
    TimeoutTimerPool()
    {
        // release_block() 是不抛异常路径，一次性预留有界空闲列表，避免释放时扩容。
        m_free.reserve(GALAY_KERNEL_TIMEOUT_TIMER_POOL_MAX_CACHED);
    }

    void* acquire_block(size_t bytes, size_t alignment)
    {
        if (m_block_size == bytes && m_block_align == alignment && !m_free.empty()) {
            void* block = m_free.back();
            m_free.pop_back();
            return block;
        }
        return ::operator new(bytes, std::align_val_t{alignment});
    }

    void release_block(void* block, size_t bytes, size_t alignment) noexcept
    {
        if (block == nullptr) {
            return;
        }
        if (m_block_size == 0) {
            m_block_size = bytes;
            m_block_align = alignment;
        }
        if (m_alive &&
            m_block_size == bytes &&
            m_block_align == alignment &&
            m_free.size() < GALAY_KERNEL_TIMEOUT_TIMER_POOL_MAX_CACHED &&
            m_free.size() < m_free.capacity()) {
            m_free.push_back(block);
        } else {
            ::operator delete(block, std::align_val_t{alignment});
        }
    }

    void release(TimeoutTimer* timer) noexcept;
    ~TimeoutTimerPool();

private:
    std::vector<void*> m_free;
    size_t m_block_size = 0;
    size_t m_block_align = 0;
    bool m_alive = true;
};

template <size_t Bytes, size_t Align>
inline TimeoutTimerPool& timeout_timer_pool_local() noexcept
{
    thread_local TimeoutTimerPool pool;
    return pool;
}

template <typename T>
struct TimeoutTimerPoolAllocator
{
    using value_type = T;

    uint64_t owner_tag = 0;

    explicit constexpr TimeoutTimerPoolAllocator(uint64_t tag) noexcept
        : owner_tag(tag)
    {
    }

    template <typename U>
    constexpr TimeoutTimerPoolAllocator(const TimeoutTimerPoolAllocator<U>& other) noexcept
        : owner_tag(other.owner_tag)
    {
    }

    T* allocate(size_t count)
    {
        if (count == 1) {
            return static_cast<T*>(
                timeout_timer_pool_local<sizeof(T), alignof(T)>().acquire_block(sizeof(T), alignof(T)));
        }
        return static_cast<T*>(
            ::operator new(count * sizeof(T), std::align_val_t{alignof(T)}));
    }

    void deallocate(T* ptr, size_t count) noexcept
    {
        if (ptr == nullptr) {
            return;
        }
        if (count == 1 && current_thread_timer_tag() == owner_tag) {
            timeout_timer_pool_local<sizeof(T), alignof(T)>().release_block(ptr, sizeof(T), alignof(T));
        } else {
            ::operator delete(ptr, std::align_val_t{alignof(T)});
        }
    }

    template <typename U>
    bool operator==(const TimeoutTimerPoolAllocator<U>& other) const noexcept
    {
        return owner_tag == other.owner_tag;
    }
};

}  // namespace detail

class TimeoutTimer final: public Timer
{
public:
    using ptr = std::shared_ptr<TimeoutTimer>;

    /**
     * @brief 从调度线程本地对象池获取定时器，避免每操作堆分配。
     *
     * 正常创建与释放都发生在拥有该定时器的 IO 调度线程上；若 shared_ptr
     * 最后在外部线程释放，则直接析构而不进入外部线程的池。
     * @param duration 持续时间
     * @return 从线程本地对象池取得并完成初始化的定时器
     */
    static ptr create(std::chrono::milliseconds duration);

    /**
     * @brief 复用前清零上一轮使用的全部状态。
     *
     * 只有在最后一个 shared_ptr 已释放、且时间轮不再持有该 timer 时才能
     * 调用；此时 DeferredWaker 不会再收到完成通知，原地重建只负责释放上一轮
     * 可能仍持有的 TaskRef 并恢复初始状态。
     * @param duration 持续时间
     * @return 无返回值
     */
    void reset_for_reuse(std::chrono::milliseconds duration) noexcept
    {
        m_delay = detail::clamp_timer_delay_ns(duration);
        m_expireTime.store(0, std::memory_order_relaxed);
        m_flag.store(0, std::memory_order_relaxed);
        m_completion.store(Completion::kPending, std::memory_order_relaxed);
        // DeferredWaker 禁止移动赋值，原地重建恢复初始 kArming 状态。
        m_waker.~DeferredWaker();
        new (&m_waker) detail::DeferredWaker{};
    }

    /** @brief 破坏性异步操作尝试取得事务式完成权的结果。 */
    enum class OperationStart : uint8_t {
        kStarted,       ///< 当前调用方已取得完成权，timeout 将延迟裁决。
        kBusy,          ///< 另一操作正在持有事务式完成权。
        kTimeoutWon,    ///< timeout 已先完成，调用方不得修改 channel 数据。
        kOperationWon,  ///< 操作已完成，当前 waiter 是过期入口。
    };

    /** @brief 事务式操作未提交时释放完成权的结果。 */
    enum class OperationAbort : uint8_t {
        kRearmed,     ///< 未发生 timeout，完成权已恢复为 Pending。
        kTimeoutWon,  ///< timeout 曾在操作期间到达，调用方必须最后唤醒 timer waker。
        kCompleted,   ///< 完成权此前已经终结，无需再次唤醒。
    };

    template<concepts::ChronoDuration Duration>
    TimeoutTimer(Duration duration)
        : Timer(duration) {}

    void set_waker(Waker waker) noexcept { m_waker.set_waker(std::move(waker)); }

    /**
     * @brief awaiter 恢复后释放 timer 持有的任务引用。
     * @return 无返回值
     */
    void clear_waker() noexcept { m_waker.clear_waker(); }

    void on_wheel_clear() noexcept override { clear_waker(); }

    /**
     * @brief 发布外层 await_suspend 已完成全部注册访问。
     * @return true 表示应保持挂起；false 表示 timeout/operation 已提前完成，
     *         调用方应同步继续。
     */
    [[nodiscard]] bool arm_waker() noexcept { return m_waker.arm(); }

    /**
     * @brief 返回供 timeout-aware awaiter 共享的两阶段完成唤醒门。
     * @return detail::DeferredWaker& 引用
     */
    detail::DeferredWaker& completion_waker() noexcept { return m_waker; }

    /**
     * @brief 尝试由异步操作认领完成权并取消底层 timer。
     * @return true 表示操作已拥有完成权；false 表示 timeout 已获胜。
     */
    [[nodiscard]] bool try_complete_operation() noexcept
    {
        Completion expected = Completion::kPending;
        const bool operationWon = m_completion.compare_exchange_strong(
            expected,
            Completion::kOperationWon,
            std::memory_order_acq_rel,
            std::memory_order_acquire);
        if (operationWon) {
            Timer::cancel();
        }
        return operationWon;
    }

    /**
     * @brief 在可能失败的 dequeue/enqueue 前取得事务式完成权。
     * @return kStarted 后调用方必须且只能调用一次 commit_operation() 或
     *         abort_operation()；其他结果表示不得开始破坏性数据操作。
     */
    [[nodiscard]] OperationStart try_begin_operation() noexcept
    {
        Completion state = m_completion.load(std::memory_order_acquire);
        for (;;) {
            if (state == Completion::kPending) {
                if (m_completion.compare_exchange_weak(
                        state,
                        Completion::kOperationInFlight,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    return OperationStart::kStarted;
                }
                continue;
            }
            if (state == Completion::kOperationInFlight ||
                state == Completion::kTimeoutRequested) {
                return OperationStart::kBusy;
            }
            if (state == Completion::kTimeoutWon) {
                return OperationStart::kTimeoutWon;
            }
            return OperationStart::kOperationWon;
        }
    }

    /**
     * @brief 提交已取得完成权的破坏性操作。
     * @return 成功把 InFlight/TimeoutRequested 提交为 OperationWon 时返回 true。
     * @note timeout 在操作期间到达时由先取得完成权的操作获胜，避免回滚已移动值。
     */
    [[nodiscard]] bool commit_operation() noexcept
    {
        Completion state = m_completion.load(std::memory_order_acquire);
        while (state == Completion::kOperationInFlight ||
               state == Completion::kTimeoutRequested) {
            if (m_completion.compare_exchange_weak(
                        state,
                        Completion::kOperationWon,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                Timer::cancel();
                return true;
            }
        }
        return false;
    }

    /**
     * @brief 回滚未修改 channel 数据的事务式操作。
     * @return 未到达 timeout 时返回 kRearmed；timeout 已请求时返回 kTimeoutWon。
     * @note 返回 kTimeoutWon 的调用方必须先清理 waiter，再以 wake_timeout_winner()
     *       作为最后一次相关访问，避免恢复后访问已销毁协程帧。
     */
    [[nodiscard]] OperationAbort abort_operation() noexcept
    {
        Completion state = m_completion.load(std::memory_order_acquire);
        for (;;) {
            if (state == Completion::kOperationInFlight) {
                if (m_completion.compare_exchange_weak(
                        state,
                        Completion::kPending,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    return OperationAbort::kRearmed;
                }
                continue;
            }
            if (state == Completion::kTimeoutRequested) {
                if (m_completion.compare_exchange_weak(
                        state,
                        Completion::kTimeoutWon,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    return OperationAbort::kTimeoutWon;
                }
                continue;
            }
            return OperationAbort::kCompleted;
        }
    }

    /**
     * @brief 唤醒由 abort_operation() 最终裁决为 timeout 的任务。
     * @pre 当前调用方刚获得 OperationAbort::kTimeoutWon，且只调用一次。
     * @return 无返回值
     * @note wake_up() 可能恢复并销毁 awaiter frame，因此必须是调用方最后一步。
     */
    void wake_timeout_winner()
    {
        if (!m_waker.request_wake()) {
            // operation/timeout 的另一完成路径已经发布同一唤醒。
        }
    }

    /**
     * @brief 操作完成时取消 timeout 竞争；timer 已获胜时不会反转结果。
     * @return 无返回值
     */
    void cancel() noexcept
    {
        if (!try_complete_operation()) {
            // producer 或 timeout 已认领完成权；仍确保底层 timer 停止后续调度。
            Timer::cancel();
        }
    }

    /**
     * @brief timer 注册失败时同步标记超时并请求恢复已挂起任务。
     * @return 无返回值
     */
    void timeout_now()
    {
        if (complete_timeout()) {
            if (!m_waker.request_wake()) {
                // 完成已由另一条路径发布，无需重复唤醒。
            }
        }
    }

    /**
     * @brief 在尚未发布 inner waiter 时只标记超时，不请求恢复。
     * @return 无返回值
     */
    void mark_timeout_without_wake()
    {
        if (!complete_timeout()) {
            // 另一完成方已先获胜，无需重复写入超时结果。
        }
    }

    bool timeouted() const noexcept {
        return m_completion.load(std::memory_order_acquire) == Completion::kTimeoutWon;
    }

    /**
     * @brief 由 timer manager 或测试入口触发一次 timeout 裁决。
     * @return 无返回值
     */
    void handle_timeout() override {
        if (complete_timeout()) {
            // wake_up() 可能恢复并销毁 awaiter frame，因此必须是最后一次成员访问。
            if (!m_waker.request_wake()) {
                // 完成已由另一条路径发布，无需重复唤醒。
            }
        }
    }

private:
    TimeoutTimer(const TimeoutTimer&) = delete;
    TimeoutTimer& operator=(const TimeoutTimer&) = delete;

    enum class Completion : uint8_t {
        kPending,
        kOperationInFlight,
        kTimeoutRequested,
        kOperationWon,
        kTimeoutWon,
    };

    bool complete_timeout()
    {
        bool timeoutWon = false;
        Completion state = m_completion.load(std::memory_order_acquire);
        for (;;) {
            if (state == Completion::kPending) {
                if (m_completion.compare_exchange_weak(
                        state,
                        Completion::kTimeoutWon,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    timeoutWon = true;
                    break;
                }
                continue;
            }
            if (state == Completion::kOperationInFlight) {
                if (m_completion.compare_exchange_weak(
                        state,
                        Completion::kTimeoutRequested,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    break;
                }
                continue;
            }
            break;
        }
        Timer::handle_timeout();
        return timeoutWon;
    }

    detail::DeferredWaker m_waker;
    std::atomic<Completion> m_completion{Completion::kPending};
};

inline void detail::TimeoutTimerPool::release(TimeoutTimer* timer) noexcept
{
    delete timer;
}

inline detail::TimeoutTimerPool::~TimeoutTimerPool()
{
    m_alive = false;
    for (void* block : m_free) {
        ::operator delete(block, std::align_val_t{m_block_align});
    }
}

inline TimeoutTimer::ptr TimeoutTimer::create(std::chrono::milliseconds duration)
{
    return std::allocate_shared<TimeoutTimer>(
        detail::TimeoutTimerPoolAllocator<TimeoutTimer>(detail::current_thread_timer_tag()),
        duration);
}

/**
 * @brief 单线程 owner IOScheduler 专用的协程帧内联超时定时器（零堆分配、零 shared_ptr、零原子竞争）。
 * @details 仅当挂起、时间轮 tick、reactor 完成取消与 await_resume 均在同一所属 IO 线程串行执行时启用。
 */
class InlineIoTimeoutTimer final : public Timer
{
public:
    InlineIoTimeoutTimer() noexcept
        : Timer(std::chrono::milliseconds::zero())
    {
    }

    InlineIoTimeoutTimer(InlineIoTimeoutTimer&&) noexcept
        : Timer(std::chrono::milliseconds::zero())
    {
    }

    InlineIoTimeoutTimer& operator=(InlineIoTimeoutTimer&&) noexcept
    {
        return *this;
    }

    InlineIoTimeoutTimer(const InlineIoTimeoutTimer&) = delete;
    InlineIoTimeoutTimer& operator=(const InlineIoTimeoutTimer&) = delete;

    ~InlineIoTimeoutTimer() override
    {
        if (is_linked_in_wheel_owner()) {
            unlink_from_wheel_if_owner();
        }
    }

    void arm_on_owner(std::chrono::milliseconds duration, TaskState* waiter_state) noexcept
    {
        reset_inline_owner(detail::clamp_timer_delay_ns(duration));
        m_waiter_state = waiter_state;
        m_timed_out = false;
        m_operation_won = false;
        m_arming = true;
    }

    void finish_arming() noexcept
    {
        m_arming = false;
    }

    void cancel_on_owner() noexcept
    {
        if (!m_timed_out) {
            m_operation_won = true;
        }
        cancel_on_owner_thread();
        m_waiter_state = nullptr;
    }

    bool timed_out() const noexcept
    {
        return m_timed_out;
    }

    void handle_timeout() override
    {
        if (m_operation_won) {
            return;
        }
        m_timed_out = true;
        TaskState* waiter = std::exchange(m_waiter_state, nullptr);
        const int prev = m_flag.load(std::memory_order_relaxed);
        m_flag.store(prev | static_cast<int>(TimerFlag::kDone), std::memory_order_relaxed);
        if (!m_arming && waiter != nullptr) {
            (void)detail::request_task_resume_state(waiter);
        }
    }

private:
    TaskState* m_waiter_state = nullptr;
    bool m_timed_out = false;
    bool m_operation_won = false;
    bool m_arming = false;
};

template<typename Awaitable,
         typename TimeoutPolicyT = detail::DefaultTimeoutPolicy<Awaitable>>
struct WithTimeout;

/**
 * @brief 保存完成路径观察的超时定时器绑定（支持共享 TimeoutTimer* 与帧内联 InlineIoTimeoutTimer*）。
 */
struct TimeoutTimerBinding {
    static constexpr uintptr_t kInlineTagBit = 1U;

    void bind_timeout_timer(TimeoutTimer* timer) noexcept {
        m_bound_timeout_encoded = reinterpret_cast<uintptr_t>(timer);
    }

    void bind_inline_timeout_timer(InlineIoTimeoutTimer* timer) noexcept {
        m_bound_timeout_encoded = timer != nullptr
            ? (reinterpret_cast<uintptr_t>(timer) | kInlineTagBit)
            : uintptr_t{0};
    }

    void bind_encoded_timeout_timer(uintptr_t encoded) noexcept {
        m_bound_timeout_encoded = encoded;
    }

protected:
    template <typename AwaitableT>
    requires requires(AwaitableT& awaitable, TimeoutTimer* timer) {
        { awaitable.bind_timeout_timer(timer) } noexcept;
    }
    void forward_bound_timeout_timer(AwaitableT& awaitable) noexcept {
        const uintptr_t encoded = std::exchange(m_bound_timeout_encoded, uintptr_t{0});
        if (encoded == 0) {
            return;
        }
        if constexpr (requires { { awaitable.bind_encoded_timeout_timer(encoded) } noexcept; }) {
            awaitable.bind_encoded_timeout_timer(encoded);
        } else if ((encoded & kInlineTagBit) == 0) {
            awaitable.bind_timeout_timer(reinterpret_cast<TimeoutTimer*>(encoded));
        }
    }

public:
    void cancel_bound_timeout_timer() noexcept {
        const uintptr_t encoded = std::exchange(m_bound_timeout_encoded, uintptr_t{0});
        if (encoded == 0) {
            return;
        }
        if ((encoded & kInlineTagBit) != 0) {
            auto* inline_timer = reinterpret_cast<InlineIoTimeoutTimer*>(encoded & ~kInlineTagBit);
            inline_timer->cancel_on_owner();
        } else {
            auto* timer = reinterpret_cast<TimeoutTimer*>(encoded);
            timer->cancel();
        }
    }

private:
    uintptr_t m_bound_timeout_encoded = 0;
};

/**
 * @brief 仅提供 `.timeout()` API 的 CRTP mixin。
 *
 * 与 TimeoutSupport 的区别是它不保存完成路径状态，供已经通过其他基类
 * 提供 TimeoutTimerBinding 的组合式 awaitable 使用。
 */
template<typename Derived,
         typename TimeoutPolicyT = detail::DefaultTimeoutPolicy<Derived>>
struct TimeoutMethods {
    using timeout_policy = TimeoutPolicyT;

    template<typename D = Derived>
    requires concepts::Awaitable<D>
    [[nodiscard("timeout() moves the awaitable into a returned WithTimeout wrapper")]]
    auto timeout(std::chrono::milliseconds t) && {
        return WithTimeout<Derived, TimeoutPolicyT>{
            std::move(static_cast<Derived&>(*this)), t};
    }

    template<typename D = Derived>
    requires concepts::Awaitable<D>
    [[nodiscard("timeout() moves the awaitable into a returned WithTimeout wrapper")]]
    auto timeout(std::chrono::milliseconds t) & {
        return WithTimeout<Derived, TimeoutPolicyT>{static_cast<Derived&>(*this), t};
    }
};

/**
* @brief CRTP 基类，为 Awaitable 提供 timeout() 方法
*/
template<typename Derived,
         typename TimeoutPolicyT = detail::DefaultTimeoutPolicy<Derived>>
struct TimeoutSupport
    : public TimeoutTimerBinding
    , public TimeoutMethods<Derived, TimeoutPolicyT> {
    using timeout_policy = TimeoutPolicyT;
};

/**
 * @brief 超时包装器
 *
 * @details 对于 io_uring，使用独立的 timeout 操作；对于 epoll/kqueue，使用 timerfd。
 * 定时器状态存储在 IOController 中，生命周期与 AsyncTcpSocket 绑定。
 * @note TimeoutTimer 在真正进入 await_suspend 前惰性创建；await_ready() 为真的路径
 *       不分配。Timer manager 继续通过 shared_ptr 管理跨线程取消生命周期，避免把
 *       awaiter frame 与时间轮节点耦合。超时结果由 TimeoutPolicyT 静态分发。
 */
template<typename Awaitable, typename TimeoutPolicyT>
struct WithTimeout {
    static_assert(
        std::same_as<TimeoutPolicyT, detail::DefaultTimeoutPolicy<Awaitable>>
            ? concepts::TimeoutInjectable<Awaitable>
            : (detail::TimeoutPolicy<TimeoutPolicyT, Awaitable> ||
               concepts::AlwaysReadyAwaitable<Awaitable>),
        "timeout policy must provide static inject(awaitable&), or the default "
        "policy requires markTimeout(), setTimeout(), m_result, or kAlwaysReady");

    std::chrono::milliseconds m_duration{};
    Awaitable m_inner;
    TimeoutTimer::ptr m_timer;
    InlineIoTimeoutTimer m_inline_timer{};
    Scheduler* m_scheduler = nullptr;
    bool m_using_inline_timer = false;

    WithTimeout(Awaitable&& inner, std::chrono::milliseconds timeout)
        : m_inner(std::move(inner)), m_duration(timeout) {}

    WithTimeout(Awaitable& inner, std::chrono::milliseconds timeout)
        : m_inner(std::move(inner)), m_duration(timeout) {}

    WithTimeout(WithTimeout&&) noexcept = default;
    WithTimeout& operator=(WithTimeout&&) noexcept = default;

    [[nodiscard("timeout() moves the awaitable into a returned WithTimeout wrapper")]]
    auto timeout(std::chrono::milliseconds t) && {
        return WithTimeout<Awaitable, TimeoutPolicyT>{std::move(m_inner), t};
    }

    [[nodiscard("timeout() moves the awaitable into a returned WithTimeout wrapper")]]
    auto timeout(std::chrono::milliseconds t) & {
        return WithTimeout<Awaitable, TimeoutPolicyT>{m_inner, t};
    }

    bool await_ready() { return m_inner.await_ready(); }

    template<typename Promise>
    requires concepts::AwaitableWith<Awaitable, Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) {
        // 叶子与状态机 IO awaitable 仅在 owner 线程上向 reactor 登记；先尝试非阻塞提交，
        // 同步完成时彻底跳过定时器与 Waker 构造，挂起时在 owner IO 线程使用零分配内联定时器。
        if constexpr (requires {
            requires Awaitable::kSupportsPostSuspendTimeoutBind;
        }) {
            return suspend_post_bind(handle);
        }

        ensure_timer();
        auto timer = m_timer;
        auto waker = Waker(handle);
        Scheduler* scheduler = waker.get_scheduler();
        m_scheduler = scheduler;
        timer->set_waker(std::move(waker));
        if (scheduler == nullptr) {
            timer->mark_timeout_without_wake();
            inject_timeout_result();
            return false;
        }

        if constexpr (requires(Awaitable& awaitable, TimeoutTimer* rawTimer) {
            awaitable.bind_timeout_timer(rawTimer);
        }) {
            // 核心 IO awaitable 只观察共享完成 timer，不延长其生命周期；
            // WithTimeout 仍是唯一所有者。
            m_inner.bind_timeout_timer(timer.get());
        } else if constexpr (requires(Awaitable& awaitable,
                                      const TimeoutTimer::ptr& sharedTimer) {
            awaitable.bind_timeout_timer(sharedTimer);
        }) {
            // channel awaitable 保留同一个共享 timer 对象，使 waiter 与超时
            // 路径共同仲裁一个完成状态。
            m_inner.bind_timeout_timer(timer);
        }

        const bool suspended = m_inner.await_suspend(handle);
        if (!suspended) {
            // 同步完成没有 reactor 派发回调；wrapper 销毁前仍需取消 timer，
            // CloseAwaitable 也会在此路径消费其裸绑定。
            timer->cancel();
            return false;
        }
        const bool timerAdded = scheduler->add_timer(timer);
        if (!timerAdded) {
            timer->timeout_now();
        }
        // arm_waker() 之后完成方可能立即恢复并销毁当前 awaiter，因此必须直接返回。
        return timer->arm_waker();
    }

    auto await_resume() -> decltype(m_inner.await_resume()) {
        if (m_using_inline_timer) {
            m_using_inline_timer = false;
            const bool timed_out = m_inline_timer.timed_out();
            m_inline_timer.cancel_on_owner();
            if (timed_out) [[unlikely]] {
                if (!check_owns_io_registration()) {
                    return m_inner.await_resume();
                }
                remove_timed_out_registration(m_scheduler);
                inject_timeout_result();
            }
            return m_inner.await_resume();
        }

        auto timer = std::move(m_timer);
        if (!timer) {
            return m_inner.await_resume();
        }
        const bool timedOut = timer->timeouted();
        if (timedOut) [[unlikely]] {
            if (!check_owns_io_registration()) {
                timer->cancel();
                timer->clear_waker();
                return m_inner.await_resume();
            }
            remove_timed_out_registration(m_scheduler);
            inject_timeout_result();
            timer->cancel();
            timer->clear_waker();
        } else {
            // reactor 通常会在唤醒协程前取消绑定 timer。同步或跨线程完成路径
            // 可能尚未在 owner 线程摘链，cancel() 保证此处 O(1) 摘链回收。
            timer->cancel();
            timer->clear_waker();
        }
        return m_inner.await_resume();
    }

    /**
     * @brief 显式为源码级测试或手工驱动 timer 的调用方创建定时器。
     * @return 无返回值
     */
    void ensure_timer() {
        if (!m_timer) {
            m_timer = TimeoutTimer::create(m_duration);
        }
    }

    /**
     * @brief 将嵌套 timeout 包装器的超时结果继续传给 inner。
     * @return 无返回值
     */
    void mark_timeout() { inject_timeout_result(); }

    bool owns_io_registration() noexcept { return check_owns_io_registration(); }
    IOController* io_registration_controller() noexcept {
        return detail::io_registration_controller(m_inner);
    }
    uint8_t owned_io_slot_mask() noexcept {
        return detail::owned_io_slot_mask(m_inner);
    }

private:
    void remove_timed_out_registration(Scheduler* scheduler) noexcept
    {
        auto* controller = detail::io_registration_controller(m_inner);
        if (controller == nullptr) {
            return;
        }
        const uint8_t slot_mask = detail::owned_io_slot_mask(m_inner);
        if (slot_mask == 0) {
            return;
        }
        const auto removed =
            detail::remove_timed_out_io_registration(scheduler, controller, slot_mask);
        if (!removed) {
            // 后端已把失败原因写入 last_error()；操作确实已超时，结果仍为 kTimeout。
        }
    }

    bool check_owns_io_registration() noexcept
    {
        if constexpr (requires(Awaitable& awaitable) {
            { TimeoutPolicyT::owns_io_registration(awaitable) } -> std::convertible_to<bool>;
        }) {
            return static_cast<bool>(TimeoutPolicyT::owns_io_registration(m_inner));
        } else {
            return detail::awaitable_still_owns_io_registration(m_inner);
        }
    }

    template <typename Promise>
    bool suspend_post_bind(std::coroutine_handle<Promise> handle)
    {
        auto* waiter_state = handle.promise().task_ref_view().state();
        Scheduler* scheduler = waiter_state != nullptr ? waiter_state->m_scheduler : nullptr;
        m_scheduler = scheduler;
        if (scheduler == nullptr) {
            inject_timeout_result();
            return false;
        }
        const bool suspended = m_inner.await_suspend(handle);
        if (!suspended) {
            return false;
        }

        // Owner IO 调度器本地快速路径：零堆分配、零 shared_ptr、零原子竞争的帧内联定时器。
        if (scheduler->type() == kIOScheduler && detail::current_scheduler() == scheduler) {
            m_inline_timer.arm_on_owner(m_duration, waiter_state);
            m_inner.bind_inline_timeout_timer(&m_inline_timer);
            const bool added = scheduler->add_raw_timer(&m_inline_timer);
            m_inline_timer.finish_arming();
            if (!added || m_inline_timer.timed_out()) [[unlikely]] {
                m_inner.cancel_bound_timeout_timer();
                m_inline_timer.cancel_on_owner();
                if (!check_owns_io_registration()) {
                    return true;
                }
                remove_timed_out_registration(scheduler);
                inject_timeout_result();
                return false;
            }
            m_using_inline_timer = true;
            return true;
        }

        // 跨线程或测试手动调度器回退路径。
        ensure_timer();
        auto timer = m_timer;
        raw_bind_fallback(timer.get(), handle);
        const bool timer_added = scheduler->add_timer(timer);
        if (!timer_added) {
            timer->timeout_now();
        }
        if (!timer->arm_waker()) {
            return false;
        }
        return true;
    }

    template <typename Promise>
    void raw_bind_fallback(TimeoutTimer* raw_timer, std::coroutine_handle<Promise> handle)
    {
        raw_timer->set_waker(Waker(handle));
        m_inner.bind_timeout_timer(raw_timer);
    }

    void inject_timeout_result()
    {
        if constexpr (std::same_as<TimeoutPolicyT, detail::DefaultTimeoutPolicy<Awaitable>>) {
            // This member is the friendship boundary retained by the low-level
            // channel awaiters.  New awaitables should use an explicit policy
            // and keep their result state private behind set_timeout().
            if constexpr (concepts::TimeoutMarkable<Awaitable>) {
                m_inner.mark_timeout();
            } else if constexpr (concepts::TimeoutSettable<Awaitable>) {
                m_inner.set_timeout();
            } else if constexpr (requires(Awaitable& value) {
                value.m_result = std::unexpected(IOError(kTimeout, 0));
            }) {
                m_inner.m_result = std::unexpected(IOError(kTimeout, 0));
            } else {
                using result_type = std::remove_cvref_t<decltype(m_inner.await_resume())>;
                if constexpr (requires {
                    typename detail::timeout_expected_traits<result_type>::error_type;
                }) {
                    using error_type =
                        typename detail::timeout_expected_traits<result_type>::error_type;
                    if constexpr (std::is_constructible_v<error_type, IOError> &&
                                  requires(Awaitable& value) {
                                      value.m_result = std::unexpected(
                                          error_type(IOError(kTimeout, 0)));
                                  }) {
                        m_inner.m_result = std::unexpected(error_type(IOError(kTimeout, 0)));
                    } else if constexpr (!concepts::AlwaysReadyAwaitable<Awaitable>) {
                        static_assert(detail::timeout_always_false<Awaitable>,
                                      "default timeout policy has no injectable result");
                    }
                } else if constexpr (!concepts::AlwaysReadyAwaitable<Awaitable>) {
                    static_assert(detail::timeout_always_false<Awaitable>,
                                  "default timeout policy has no injectable result");
                }
            }
        } else {
            TimeoutPolicyT::inject(m_inner);
        }
    }

    WithTimeout(const WithTimeout&) = delete;
    WithTimeout& operator=(const WithTimeout&) = delete;
};

}



#endif
