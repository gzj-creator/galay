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
#include "timer_wheel_core.hpp"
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
        , m_tickDuration(tickDuration > 0 ? tickDuration : 1ULL)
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

        // 先递增计数再入队，避免消费者先出队 fetch_sub 造成无符号下溢；失败时回滚
        m_pendingSize.fetch_add(1, std::memory_order_acq_rel);
        if (m_pendingQueue.enqueue(std::move(timer))) {
            return true;
        }
        m_pendingSize.fetch_sub(1, std::memory_order_acq_rel);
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
                m_pendingSize.fetch_add(1, std::memory_order_acq_rel);
                if (m_pendingQueue.enqueue(timer)) {
                    ++count;
                } else {
                    m_pendingSize.fetch_sub(1, std::memory_order_acq_rel);
                }
            }
        }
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
     * @brief 修改 tick 间隔并重置纪元
     * @param tickDuration 每个 tick 的时间间隔（纳秒），必须大于 0
     * @return 无返回值
     * @note 只能在时间轮与待处理队列都为空、且没有并发 tick()/push() 时调用，
     *       典型场景是定时器线程启动前。
     */
    void set_tick_duration(uint64_t tickDuration) noexcept
    {
        m_tickDuration = tickDuration > 0 ? tickDuration : 1ULL;
        reset();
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
            if (timer) {
                timer->on_wheel_clear();
                timer.reset();
            }
        }

        m_core.drain([](Timer* node) {
            Timer::ptr self = std::move(node->m_wheel_self);
            node->on_wheel_clear();
            self.reset();
        });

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
        const auto now = std::chrono::steady_clock::now();
        sweep_cancelled_higher_wheel_slots(now);

        // 2. 快速路径：如果没有定时器，直接返回
        if (m_wheelSize.load(std::memory_order_relaxed) == 0) {
            return;
        }

        // 3. 计算目标 tick
        uint64_t elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            now - m_startTime).count();
        uint64_t targetTick = elapsed / m_tickDuration;

        // tick T 的边界不早于其槽位中所有定时器的截止时刻，真实时间到达该
        // 边界（targetTick >= T）即可处理；游标已越过 targetTick 时无事可做。
        if (targetTick < m_core.cursor()) {
            return;
        }

        // 4. 处理所有应该执行的 tick（只访问到期槽位和非空级联点）
        m_core.advance(
            targetTick,
            [this](Timer* node) { expire_timer(node); },
            [](const Timer* node) { return node->done() || node->cancelled(); },
            [this](Timer* node) { drop_timer(node); });

        // 5. 当所有定时器都处理完时自动重置
        if (m_wheelSize.load(std::memory_order_relaxed) == 0) {
            reset();
        }
    }

    /**
     * @brief 下一个需要处理的 tick 边界（steady-clock 纳秒）
     * @return 到期槽位或非空级联点所在 tick 的边界时刻；时间轮为空时为 UINT64_MAX
     * @note 只能由定时器线程调用；不含待处理队列中尚未入轮的定时器。
     */
    uint64_t next_event_time_ns() const noexcept
    {
        const std::optional<uint64_t> next = m_core.next_event_tick();
        if (!next) {
            return UINT64_MAX;
        }
        const uint64_t epochNs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                m_startTime.time_since_epoch()).count());
        const uint64_t offset = detail::saturating_tick_offset(*next, m_tickDuration);
        return offset > UINT64_MAX - epochNs ? UINT64_MAX : epochNs + offset;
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

            const uint64_t nowNs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());

            for (size_t i = 0; i < count; ++i) {
                add_timer_to_wheel(std::move(timers[i]), nowNs);
            }
        }
    }

    /**
     * @brief 将定时器添加到时间轮的合适位置
     * @param timer 定时器
     * @param nowNs 当前时间，单位为纳秒
     * @return 无返回值
     */
    void add_timer_to_wheel(Timer::ptr timer, uint64_t nowNs)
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

        // push() 已向调用方返回成功，这里必须入轮；超出最高层跨度的定时器由
        // 引擎在最高层循环挂载，不能丢弃。
        const uint64_t expiryTick = expiry_tick_for(expireTimeNs);
        insert_timer(std::move(timer), expiryTick);
        m_wheelSize.fetch_add(1, std::memory_order_relaxed);
    }

    /**
     * @brief 触发一个从到期槽位取出的定时器
     * @param node 已摘链的定时器
     * @return 无返回值
     */
    void expire_timer(Timer* node)
    {
        Timer::ptr timer = std::move(node->m_wheel_self);
        m_wheelSize.fetch_sub(1, std::memory_order_relaxed);
        if (!timer->done() && !timer->cancelled()) {
            timer->handle_timeout();
        }
    }

    /**
     * @brief 丢弃已取消或已完成的定时器
     * @param node 已摘链的定时器
     * @return 无返回值
     */
    void drop_timer(Timer* node) noexcept
    {
        Timer::ptr dropped = std::move(node->m_wheel_self);
        (void)dropped;
        m_wheelSize.fetch_sub(1, std::memory_order_relaxed);
    }

    /**
     * @brief 计算绝对截止时刻在当前纪元下的到期 tick
     * @param expireTimeNs 绝对截止时刻（steady-clock 纳秒）
     * @return 不早于截止时刻的第一个 tick 边界
     */
    uint64_t expiry_tick_for(uint64_t expireTimeNs) const noexcept
    {
        const uint64_t epochNs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                m_startTime.time_since_epoch()).count());
        return Wheel::deadline_tick(expireTimeNs, epochNs, m_tickDuration);
    }

    /**
     * @brief 把定时器按到期 tick 写入时间轮
     * @param timer 要写入的定时器
     * @param expiryTick 绝对到期 tick
     * @return 无返回值
     */
    void insert_timer(Timer::ptr timer, uint64_t expiryTick) noexcept
    {
        Timer* raw = timer.get();
        raw->m_wheel_self = std::move(timer);
        m_core.insert(raw, expiryTick);
    }

    /**
     * @brief 重置时间轮
     * @return 无返回值
     */
    void reset()
    {
        m_startTime = std::chrono::steady_clock::now();
        m_core.reset(0);
    }

    /**
     * @brief 渐进扫描高层时间轮槽位，及时摘除已取消的长周期定时器，避免长期钉住内存。
     * @param now 本次 tick 的时钟采样
     * @return 无返回值
     * @details 按真实时间每毫秒扫描 4 个槽位，与调用频率无关：定时器线程按下一事件
     *          休眠、调用间隔变长时一次补足，全部 256 个高层槽位仍约 64ms 扫完一轮。
     */
    void sweep_cancelled_higher_wheel_slots(std::chrono::steady_clock::time_point now) noexcept
    {
        static constexpr size_t kTotalHigherSlots =
            WHEEL2_SIZE + WHEEL3_SIZE + WHEEL4_SIZE + WHEEL5_SIZE;
        static constexpr size_t kSlotsPerMillisecond = 4;
        static constexpr int64_t kFullCycleMs =
            static_cast<int64_t>(kTotalHigherSlots / kSlotsPerMillisecond);

        if (m_wheelSize.load(std::memory_order_relaxed) == 0) {
            m_lastSweep = now;
            return;
        }
        const int64_t elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - m_lastSweep).count();
        if (elapsed_ms <= 0) {
            return;
        }
        size_t budget = kTotalHigherSlots;
        if (elapsed_ms >= kFullCycleMs) {
            m_lastSweep = now;
        } else {
            // 只消耗整毫秒，不足 1ms 的部分留到下次。
            budget = static_cast<size_t>(elapsed_ms) * kSlotsPerMillisecond;
            m_lastSweep += std::chrono::milliseconds(elapsed_ms);
        }

        for (size_t step = 0; step < budget; ++step) {
            const size_t cursor = (m_sweepCursor + step) % kTotalHigherSlots;
            // 高层每层 64 个槽位，按层依次扫描。
            const size_t layer = 1 + cursor / WHEEL2_SIZE;
            const size_t slot = cursor % WHEEL2_SIZE;
            m_core.drop_dead(
                layer,
                slot,
                [](const Timer* node) { return node->done() || node->cancelled(); },
                [this](Timer* node) { drop_timer(node); });
        }
        m_sweepCursor = (m_sweepCursor + budget) % kTotalHigherSlots;
    }

private:
    static_assert(WHEEL2_SIZE == WHEEL3_SIZE && WHEEL3_SIZE == WHEEL4_SIZE &&
                  WHEEL4_SIZE == WHEEL5_SIZE,
                  "渐进扫描按每层相同的槽位数换算层号");

    // 计数器（原子操作，用于监控）
    alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> m_wheelSize;
    alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> m_pendingSize;

    uint64_t m_tickDuration;
    size_t m_sweepCursor = 0;
    std::chrono::steady_clock::time_point m_lastSweep{};  ///< 上次渐进扫描的时钟采样

    // 时间轮（只由定时器线程访问，无需加锁）
    detail::TimerWheelCore m_core;

    // 待处理队列（无锁 MPSC）
    moodycamel::ConcurrentQueue<Timer::ptr> m_pendingQueue;

    std::chrono::steady_clock::time_point m_startTime;
};

} // namespace galay::kernel

#endif // GALAY_KERNEL_THREAD_SAFE_TIMER_MANAGER_HPP
