/**
 * @file timer_manager_mt.hpp
 * @brief 线程安全的多层时间轮定时器管理器
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 设计灵感来自 Tokio 的定时器实现：
 * - 添加路径：无锁 MPSC 队列（ConcurrentQueue）接收新定时器
 * - 处理路径：单线程批量出队和时间轮操作
 * - 取消：每个 Timer 上的原子标志
 *
 * 性能特征：
 * - 添加定时器：O(1)，无锁
 * - 取消定时器：O(1)，原子操作
 * - tick 处理：O(到期定时器数量)
 */

#ifndef GALAY_KERNEL_THREAD_SAFE_TIMER_MANAGER_HPP
#define GALAY_KERNEL_THREAD_SAFE_TIMER_MANAGER_HPP

#include "timer.hpp"
#include "timer_wheel.hpp"
#include "../../galay-utils/common/defn.hpp"
#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>
#include <cstddef>
#include <cstdint>
#include <vector>
#include <chrono>
#include <atomic>

namespace galay::kernel
{

/**
 * @brief 线程安全的多层侵入式时间轮定时器管理器
 *
 * 使用无锁 MPSC 队列接收定时器，单线程处理时间轮。
 */
class ThreadSafeTimerManager
    : public detail::TimerWheelGeometry
{
public:
    using ptr = std::shared_ptr<ThreadSafeTimerManager>;
    using TimerList = detail::IntrusiveTimerList;
    using Wheel = detail::TimerWheelGeometry;

    // 时间轮配置
    static constexpr size_t WHEEL1_SIZE = Wheel::kWheel1Size;
    static constexpr size_t WHEEL2_SIZE = Wheel::kWheel2Size;
    static constexpr size_t WHEEL3_SIZE = Wheel::kWheel3Size;
    static constexpr size_t WHEEL4_SIZE = Wheel::kWheel4Size;
    static constexpr size_t WHEEL5_SIZE = Wheel::kWheel5Size;

    // 每层的时间跨度（以 tick 为单位）
    static constexpr uint64_t WHEEL1_SPAN = Wheel::kWheel1Span;
    static constexpr uint64_t WHEEL2_SPAN = Wheel::kWheel2Span;
    static constexpr uint64_t WHEEL3_SPAN = Wheel::kWheel3Span;
    static constexpr uint64_t WHEEL4_SPAN = Wheel::kWheel4Span;
    static constexpr uint64_t WHEEL5_SPAN = Wheel::kWheel5Span;

    // 批量处理大小
    static constexpr size_t BATCH_SIZE = 256;

    /**
     * @brief 构造函数
     * @param tickDuration 每个 tick 的时间间隔（纳秒）
     */
    explicit ThreadSafeTimerManager(uint64_t tickDuration = 1000000ULL)
        : m_wheelSize(0)
        , m_pendingSize(0)
        , m_tickDuration(tickDuration)
        , m_currentTick(0)
        , m_wheel1(WHEEL1_SIZE)
        , m_wheel2(WHEEL2_SIZE)
        , m_wheel3(WHEEL3_SIZE)
        , m_wheel4(WHEEL4_SIZE)
        , m_wheel5(WHEEL5_SIZE)
        , m_startTime(std::chrono::steady_clock::now())
    {
    }

    /**
     * @brief 添加定时器（线程安全，无锁）
     *
     * 可从任意线程调用，定时器会被放入待处理队列，
     * 在下次 tick() 时被处理。
     *
     * @param timer 定时器共享指针
     * @return true 添加成功
     */
    bool push(Timer::ptr timer)
    {
        if (!timer) {
            return false;
        }

        // 触发过期时间计算（延迟计算）
        timer->get_expire_time();

        // 无锁入队
        if (m_pendingQueue.enqueue(std::move(timer))) {
            m_pendingSize.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    /**
     * @brief 批量添加定时器（线程安全，无锁）
     * @param timers 定时器列表
     * @return 成功添加的数量
     */
    size_t push_batch(const std::vector<Timer::ptr>& timers)
    {
        size_t count = 0;
        for (const auto& timer : timers) {
            if (timer) {
                timer->get_expire_time();
                if (m_pendingQueue.enqueue(timer)) {
                    ++count;
                }
            }
        }
        m_pendingSize.fetch_add(count, std::memory_order_relaxed);
        return count;
    }

    /**
     * @brief 检查是否为空（近似值）
     * @return 为空时返回 true，否则返回 false
     */
    bool empty() const
    {
        return m_wheelSize.load(std::memory_order_relaxed) == 0 &&
               m_pendingSize.load(std::memory_order_relaxed) == 0;
    }

    /**
     * @brief 获取定时器总数（近似值）
     * @return 对应的大小或数量
     */
    size_t size() const
    {
        return m_wheelSize.load(std::memory_order_relaxed) +
               m_pendingSize.load(std::memory_order_relaxed);
    }

    /**
     * @brief 获取时间轮中的定时器数量
     * @return 对应的大小或数量
     */
    size_t wheel_size() const
    {
        return m_wheelSize.load(std::memory_order_relaxed);
    }

    /**
     * @brief 获取待处理队列中的定时器数量
     * @return 对应的大小或数量
     */
    size_t pending_size() const
    {
        return m_pendingSize.load(std::memory_order_relaxed);
    }

    /**
     * @brief 获取 tick 间隔（纳秒）
     * @return tick 间隔，单位为纳秒
     */
    uint64_t during() const
    {
        return m_tickDuration;
    }

    /**
     * @brief 清空所有待处理和已入轮的定时器
     * @return 无返回值
     * @details 应在没有 tick()/push() 并发访问时调用，典型场景是调度器线程停止后重置全局定时器。
     */
    void clear()
    {
        Timer::ptr timer;
        while (m_pendingQueue.try_dequeue(timer)) {
        }

        for (auto* wheel : {&m_wheel1, &m_wheel2, &m_wheel3, &m_wheel4, &m_wheel5}) {
            for (auto& slot : *wheel) {
                while (Timer* node = slot.pop_front()) {
                    Timer::ptr self = std::move(node->m_wheel_self);
                    (void)self;
                }
            }
        }

        m_pendingSize.store(0, std::memory_order_relaxed);
        m_wheelSize.store(0, std::memory_order_relaxed);
        reset();
    }

    /**
     * @brief 推进时间轮（单线程调用）
     *
     * 该方法会：
     * 1. 批量处理待添加的定时器
     * 2. 推进时间轮到当前时间
     * 3. 执行到期的定时器回调
     *
     * @return 无返回值
     * @note 只能由定时器线程调用
     */
    void tick()
    {
        // New timers must not be swept through slots belonging to an idle past.
        if (m_wheelSize.load(std::memory_order_relaxed) == 0) {
            reset();
        }
        // 1. 处理待添加的定时器
        process_pending_timers();
        sweep_cancelled_higher_wheel_slots();

        // 2. 快速路径：如果没有定时器，直接返回
        if (m_wheelSize.load(std::memory_order_relaxed) == 0) {
            return;
        }

        // 3. 计算目标 tick
        auto now = std::chrono::steady_clock::now();
        uint64_t elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            now - m_startTime).count();
        uint64_t targetTick = elapsed / m_tickDuration;

        // 快速路径：如果还没到下一个 tick，直接返回
        if (targetTick <= m_currentTick) {
            return;
        }

        // 4. 处理所有应该执行的 tick
        while (m_currentTick < targetTick &&
               m_wheelSize.load(std::memory_order_relaxed) > 0) {

            // 级联处理
            if (Wheel::is_cascade_tick(0, m_currentTick)) {
                cascade_wheel2();
            }
            if (Wheel::is_cascade_tick(1, m_currentTick)) {
                cascade_wheel3();
            }
            if (Wheel::is_cascade_tick(2, m_currentTick)) {
                cascade_wheel4();
            }
            if (Wheel::is_cascade_tick(3, m_currentTick)) {
                cascade_wheel5();
            }

            // 处理第1层当前槽
            process_wheel1();

            ++m_currentTick;
        }

        // 5. 当所有定时器都处理完时自动重置
        if (m_wheelSize.load(std::memory_order_relaxed) == 0) {
            reset();
        }
    }

    ~ThreadSafeTimerManager()
    {
        clear();
    }

private:
    /**
     * @brief 批量处理待添加的定时器
     * @return 无返回值
     */
    void process_pending_timers()
    {
        Timer::ptr timers[BATCH_SIZE];
        size_t count;

        // 批量出队处理
        while ((count = m_pendingQueue.try_dequeue_bulk(timers, BATCH_SIZE)) > 0) {
            m_pendingSize.fetch_sub(count, std::memory_order_relaxed);

            const auto now = std::chrono::steady_clock::now();
            const uint64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                now.time_since_epoch()).count();
            const uint64_t elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                now - m_startTime).count();
            const uint64_t currentTickFromStart = elapsed / m_tickDuration;

            for (size_t i = 0; i < count; ++i) {
                add_timer_to_wheel(std::move(timers[i]), nowNs, currentTickFromStart);
            }
        }
    }

    /**
     * @brief 将定时器添加到时间轮的合适位置
     * @param timer 定时器
     * @param nowNs 当前时间，单位为纳秒
     * @param currentTickFromStart 从起点累计的 tick 数
     * @return 无返回值
     */
    void add_timer_to_wheel(Timer::ptr timer, uint64_t nowNs, uint64_t currentTickFromStart)
    {
        if (!timer || timer->done() || timer->cancelled()) {
            return;
        }

        // 获取定时器的绝对过期时间（纳秒）
        uint64_t expireTimeNs = timer->get_expire_time();

        // 计算剩余时间（纳秒）
        if (expireTimeNs <= nowNs) {
            // 已经过期，立即执行
            timer->handle_timeout();
            return;
        }

        uint64_t remainingNs = expireTimeNs - nowNs;
        // Round up so a timer is never placed in a slot before its deadline.
        uint64_t delayTicks = Wheel::ceil_ticks(remainingNs, m_tickDuration);

        // 检查是否超出最大范围
        if (delayTicks >= WHEEL5_SPAN) {
            // 超出范围，丢弃
            return;
        }

        // 计算绝对到期 tick
        uint64_t absoluteTick = Wheel::expiry_tick(currentTickFromStart, delayTicks);

        insert_timer(Wheel::layer_for_delay(delayTicks),
                     absoluteTick,
                     std::move(timer));

        m_wheelSize.fetch_add(1, std::memory_order_relaxed);
    }

    /**
     * @brief 处理第1层当前槽的定时器
     * @return 无返回值
     */
    void process_wheel1()
    {
        size_t idx = Wheel::slot_index(0, m_currentTick);
        TimerList ready = std::move(m_wheel1[idx]);

        while (Timer* node = ready.pop_front()) {
            Timer::ptr timer = std::move(node->m_wheel_self);
            m_wheelSize.fetch_sub(1, std::memory_order_relaxed);
            if (!timer->done() && !timer->cancelled()) {
                timer->handle_timeout();
            }
        }
    }

    /**
     * @brief 将第2层当前槽的定时器降级到第1层
     * @return 无返回值
     */
    void cascade_wheel2()
    {
        size_t idx = Wheel::slot_index(1, m_currentTick);
        cascade_slot(m_wheel2[idx]);
    }

    void cascade_wheel3()
    {
        size_t idx = Wheel::slot_index(2, m_currentTick);
        cascade_slot(m_wheel3[idx]);
    }

    void cascade_wheel4()
    {
        size_t idx = Wheel::slot_index(3, m_currentTick);
        cascade_slot(m_wheel4[idx]);
    }

    void cascade_wheel5()
    {
        size_t idx = Wheel::slot_index(4, m_currentTick);
        cascade_slot(m_wheel5[idx]);
    }

    /**
     * @brief 将指定槽的定时器重新分配到合适的层
     * @param slot 队列槽位
     * @return 无返回值
     */
    void cascade_slot(TimerList& slot)
    {
        TimerList temp = std::move(slot);

        const auto now = std::chrono::steady_clock::now();
        const uint64_t nowNs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                now.time_since_epoch()).count());

        while (Timer* node = temp.pop_front()) {
            Timer::ptr timer = std::move(node->m_wheel_self);

            if (timer->done() || timer->cancelled()) {
                m_wheelSize.fetch_sub(1, std::memory_order_relaxed);
                continue;
            }

            const uint64_t expireTimeNs = timer->get_expire_time(nowNs);

            if (expireTimeNs <= nowNs) {
                m_wheelSize.fetch_sub(1, std::memory_order_relaxed);
                timer->handle_timeout();
                continue;
            }

            const uint64_t remainingNs = expireTimeNs - nowNs;
            // Preserve the deadline when cascading between wheel levels.
            const uint64_t remainingTicks = Wheel::ceil_ticks(remainingNs, m_tickDuration);

            const uint64_t absoluteTick = Wheel::expiry_tick(m_currentTick, remainingTicks);

            // 重新分配到合适的层（不增加 wheel_size，因为已经在轮中）
            if (remainingTicks < WHEEL5_SPAN) {
                insert_timer(Wheel::layer_for_delay(remainingTicks),
                             absoluteTick,
                             std::move(timer));
            } else {
                // 超出范围，丢弃
                m_wheelSize.fetch_sub(1, std::memory_order_relaxed);
            }
        }
    }

    /**
     * @brief 把定时器写入指定层的槽位
     * @param layer 零基层号
     * @param absolute_tick 绝对到期 tick
     * @param timer 要写入的定时器
     * @return 无返回值
     */
    void insert_timer(size_t layer, uint64_t absolute_tick, Timer::ptr timer) noexcept
    {
        const size_t slot = Wheel::slot_index(layer, absolute_tick);
        TimerList* target = nullptr;
        if (layer == 0) {
            target = &m_wheel1[slot];
        } else if (layer == 1) {
            target = &m_wheel2[slot];
        } else if (layer == 2) {
            target = &m_wheel3[slot];
        } else if (layer == 3) {
            target = &m_wheel4[slot];
        } else {
            target = &m_wheel5[slot];
        }
        Timer* raw = timer.get();
        raw->m_wheel_self = std::move(timer);
        target->push_back(raw);
    }

    /**
     * @brief 重置时间轮
     * @return 无返回值
     */
    void reset()
    {
        m_startTime = std::chrono::steady_clock::now();
        m_currentTick = 0;
    }

    /**
     * @brief 每次 tick 渐进扫描 4 个高层时间轮槽位，及时摘除已取消的长周期定时器，避免长期钉住内存。
     */
    void sweep_cancelled_higher_wheel_slots() noexcept
    {
        if (m_wheelSize.load(std::memory_order_relaxed) == 0) {
            return;
        }
        static constexpr size_t kTotalHigherSlots =
            WHEEL2_SIZE + WHEEL3_SIZE + WHEEL4_SIZE + WHEEL5_SIZE;
        static constexpr size_t kSlotsPerTick = 4;

        for (size_t step = 0; step < kSlotsPerTick; ++step) {
            const size_t cursor = (m_sweepCursor + step) % kTotalHigherSlots;
            TimerList* slot = nullptr;
            if (cursor < WHEEL2_SIZE) {
                slot = &m_wheel2[cursor];
            } else if (cursor < WHEEL2_SIZE + WHEEL3_SIZE) {
                slot = &m_wheel3[cursor - WHEEL2_SIZE];
            } else if (cursor < WHEEL2_SIZE + WHEEL3_SIZE + WHEEL4_SIZE) {
                slot = &m_wheel4[cursor - WHEEL2_SIZE - WHEEL3_SIZE];
            } else {
                slot = &m_wheel5[cursor - WHEEL2_SIZE - WHEEL3_SIZE - WHEEL4_SIZE];
            }
            if (slot->empty()) {
                continue;
            }
            TimerList retained;
            while (Timer* node = slot->pop_front()) {
                if (node->done() || node->cancelled()) {
                    Timer::ptr dropped = std::move(node->m_wheel_self);
                    (void)dropped;
                    m_wheelSize.fetch_sub(1, std::memory_order_relaxed);
                } else {
                    retained.push_back(node);
                }
            }
            *slot = std::move(retained);
        }
        m_sweepCursor = (m_sweepCursor + kSlotsPerTick) % kTotalHigherSlots;
    }

private:
    // 计数器（原子操作，用于监控）
    alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> m_wheelSize;
    alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> m_pendingSize;

    uint64_t m_tickDuration;
    uint64_t m_currentTick;
    size_t m_sweepCursor = 0;

    // 时间轮（只由定时器线程访问，无需加锁）
    std::vector<TimerList> m_wheel1;
    std::vector<TimerList> m_wheel2;
    std::vector<TimerList> m_wheel3;
    std::vector<TimerList> m_wheel4;
    std::vector<TimerList> m_wheel5;

    // 待处理队列（无锁 MPSC）
    moodycamel::ConcurrentQueue<Timer::ptr> m_pendingQueue;

    std::chrono::steady_clock::time_point m_startTime;
};

} // namespace galay::kernel

#endif // GALAY_KERNEL_THREAD_SAFE_TIMER_MANAGER_HPP
