/**
 * @file timer_manager.hpp
 * @brief 非线程安全的多层时间轮定时器管理器
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 实现受时钟机制启发的五层时间轮（时/分/秒类比）。
 * 插入和取消操作为 O(1)。单线程：所有公共方法必须从同一线程调用。
 *
 * 默认 tick 粒度为 50 毫秒，覆盖范围约 6.8 年。
 * tick 时长可在构造时配置。
 *
 * @note 多线程场景请使用 ThreadSafeTimerManager（timer_manager_mt.hpp）。
 */

#ifndef GALAY_KERNEL_TIMERMANAGER_HPP
#define GALAY_KERNEL_TIMERMANAGER_HPP

#include "timer.hpp"
#include "timer_wheel.hpp"
#include <cstddef>
#include <cstdint>
#include <vector>
#include <chrono>

namespace galay::kernel
{

    /**
     * @brief 非线程安全的多层侵入式时间轮定时器管理器
     *
     * @details 实现五层时间轮。插入、取消与级联均为零堆分配 O(1) 操作。
     * 单线程：所有公共方法必须从同一 owner 线程调用；owner 线程调用 Timer::cancel()
     * 会立即 O(1) 从对应槽位摘链并释放共享引用。
     *
     * 默认 tick 粒度为 1 毫秒，覆盖约 48 天。
     * tick 时长可在构造时配置。
     *
     * @note 多线程场景请使用 ThreadSafeTimerManager（timer_manager_mt.hpp）。
     */
    class TimingWheelTimerManager
        : public detail::TimerWheelGeometry
    {
    public:
        using ptr = std::shared_ptr<TimingWheelTimerManager>;
        using TimerList = detail::IntrusiveTimerList;
        using Wheel = detail::TimerWheelGeometry;

        // 时间轮配置
        static constexpr size_t WHEEL1_SIZE = Wheel::kWheel1Size;  ///< 第1层：256 个槽
        static constexpr size_t WHEEL2_SIZE = Wheel::kWheel2Size;  ///< 第2层：64 个槽
        static constexpr size_t WHEEL3_SIZE = Wheel::kWheel3Size;  ///< 第3层：64 个槽
        static constexpr size_t WHEEL4_SIZE = Wheel::kWheel4Size;  ///< 第4层：64 个槽
        static constexpr size_t WHEEL5_SIZE = Wheel::kWheel5Size;  ///< 第5层：64 个槽

        // 每层的时间跨度（以 tick 为单位）
        static constexpr uint64_t WHEEL1_SPAN = Wheel::kWheel1Span;  ///< 256 ticks
        static constexpr uint64_t WHEEL2_SPAN = Wheel::kWheel2Span;  ///< 16384 ticks
        static constexpr uint64_t WHEEL3_SPAN = Wheel::kWheel3Span;  ///< 1048576 ticks
        static constexpr uint64_t WHEEL4_SPAN = Wheel::kWheel4Span;  ///< 67108864 ticks
        static constexpr uint64_t WHEEL5_SPAN = Wheel::kWheel5Span;  ///< 4294967296 ticks

        /**
         * @brief 以可配置的 tick 间隔构造时间轮管理器
         *
         * @param tickDuration 每 tick 的纳秒数；控制定时器精度和最大范围
         */
        explicit TimingWheelTimerManager(uint64_t tickDuration = 1000000ULL)
            : m_tickDuration(tickDuration)
            , m_currentTick(0)
            , m_wheel1(WHEEL1_SIZE)
            , m_wheel2(WHEEL2_SIZE)
            , m_wheel3(WHEEL3_SIZE)
            , m_wheel4(WHEEL4_SIZE)
            , m_wheel5(WHEEL5_SIZE)
            , m_size(0)
            , m_owner_tag(detail::current_thread_timer_tag())
            , m_startTime(std::chrono::steady_clock::now())
        {
        }

        TimingWheelTimerManager(TimingWheelTimerManager&& other) noexcept
            : m_tickDuration(other.m_tickDuration)
            , m_currentTick(other.m_currentTick)
            , m_wheel1(std::move(other.m_wheel1))
            , m_wheel2(std::move(other.m_wheel2))
            , m_wheel3(std::move(other.m_wheel3))
            , m_wheel4(std::move(other.m_wheel4))
            , m_wheel5(std::move(other.m_wheel5))
            , m_size(other.m_size)
            , m_owner_tag(other.m_owner_tag)
            , m_startTime(other.m_startTime)
        {
            other.m_size = 0;
            rebind_all_nodes();
        }

        TimingWheelTimerManager& operator=(TimingWheelTimerManager&& other) noexcept
        {
            if (this != &other) {
                clear();
                m_tickDuration = other.m_tickDuration;
                m_currentTick = other.m_currentTick;
                m_wheel1 = std::move(other.m_wheel1);
                m_wheel2 = std::move(other.m_wheel2);
                m_wheel3 = std::move(other.m_wheel3);
                m_wheel4 = std::move(other.m_wheel4);
                m_wheel5 = std::move(other.m_wheel5);
                m_size = other.m_size;
                m_owner_tag = other.m_owner_tag;
                m_startTime = other.m_startTime;
                other.m_size = 0;
                rebind_all_nodes();
            }
            return *this;
        }

        /**
         * @brief 将时间轮的所有权线程绑定到当前线程
         * @return 无返回值
         * @note 仅在所有权线程切换（如调度器线程启动/退出后）且无并发访问时调用。
         */
        void bind_current_thread() noexcept
        {
            m_owner_tag = detail::current_thread_timer_tag();
            rebind_all_nodes();
        }

        /**
         * @brief 清空时间轮并释放所有持有的定时器引用
         * @return 无返回值
         */
        void clear() noexcept
        {
            if (m_size == 0) {
                return;
            }
            for (auto* wheel : {&m_wheel1, &m_wheel2, &m_wheel3, &m_wheel4, &m_wheel5}) {
                for (auto& slot : *wheel) {
                    while (Timer* node = slot.pop_front()) {
                        node->m_wheel_owner_tag.store(0, std::memory_order_release);
                        node->m_wheel_owner = nullptr;
                        node->m_wheel_unlink = nullptr;
                        Timer::ptr self = std::move(node->m_wheel_self);
                        (void)self;
                    }
                }
            }
            m_size = 0;
        }

        /**
         * @brief 向时间轮添加定时器
         * @param timer Timer 的共享指针
         * @return 若已添加（或已过期并执行）则返回 true，若超出范围或为空则返回 false
         *
         * @details 若定时器已过期，立即调用 handle_timeout() 并返回 true。
         * 若时间轮为空，重置起始时间以避免过期的 tick 推进。
         */
        bool push(Timer::ptr timer)
        {
            if (!timer || timer->done() || timer->cancelled()) {
                return false;
            }

            // 单次时钟采样同时用于懒计算过期时间和计算目标槽位。
            const auto now = std::chrono::steady_clock::now();
            const uint64_t nowNs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now.time_since_epoch()).count());
            const uint64_t expireTimeNs = timer->get_expire_time(nowNs);

            // 空闲时间轮重新以当前时刻作为基准，避免首个新定时器被历史 tick 立即冲刷。
            if (m_size == 0) {
                m_startTime = now;
                m_currentTick = 0;
            }

            // 计算剩余时间（纳秒）
            if (expireTimeNs <= nowNs) {
                // 已经过期，立即执行
                timer->handle_timeout();
                return true;
            }

            const uint64_t remainingNs = expireTimeNs - nowNs;

            // 向上取整到下一个 tick，避免边界定时器因少量调度开销被立即触发。
            const uint64_t delayTicks = Wheel::ceil_ticks(remainingNs, m_tickDuration);

            // 检查是否超出最大范围
            if (delayTicks >= WHEEL5_SPAN) {
                return false;  // 超出范围
            }

            // 计算绝对到期 tick（使用与 tick() 相同的计算方式）
            const uint64_t elapsed = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now - m_startTime).count());
            const uint64_t currentTickFromStart = elapsed / m_tickDuration;
            const uint64_t absoluteTick = Wheel::expiry_tick(currentTickFromStart, delayTicks);

            insert_timer(Wheel::layer_for_delay(delayTicks), absoluteTick, std::move(timer));

            ++m_size;

            return true;
        }

        /**
         * @brief 向时间轮添加非拥有裸指针定时器（仅限 owner 线程、帧内联生命周期）
         * @param timer 非空裸定时器指针；到期或取消摘链前必须保持存活
         * @return 若已添加（或已过期并立即执行）则返回 true，超出范围或无效返回 false
         */
        bool push_raw(Timer* timer)
        {
            if (timer == nullptr || timer->done() || timer->cancelled()) {
                return false;
            }

            const auto now = std::chrono::steady_clock::now();
            const uint64_t nowNs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now.time_since_epoch()).count());
            const uint64_t expireTimeNs = timer->get_expire_time(nowNs);

            if (m_size == 0) {
                m_startTime = now;
                m_currentTick = 0;
            }

            if (expireTimeNs <= nowNs) {
                timer->handle_timeout();
                return true;
            }

            const uint64_t remainingNs = expireTimeNs - nowNs;
            const uint64_t delayTicks = Wheel::ceil_ticks(remainingNs, m_tickDuration);
            if (delayTicks >= WHEEL5_SPAN) {
                return false;
            }

            const uint64_t elapsed = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now - m_startTime).count());
            const uint64_t currentTickFromStart = elapsed / m_tickDuration;
            const uint64_t absoluteTick = Wheel::expiry_tick(currentTickFromStart, delayTicks);

            insert_raw_timer(Wheel::layer_for_delay(delayTicks), absoluteTick, timer);
            ++m_size;
            return true;
        }

        /**
         * @brief 检查时间轮是否包含任何活跃定时器
         * @return 若没有待处理的定时器则返回 true
         */
        bool empty() const
        {
            return m_size == 0;
        }

        /**
         * @brief 获取活跃定时器数量
         * @return 定时器数量
         */
        size_t size() const
        {
            return m_size;
        }

        /**
         * @brief 距下一个时间轮 tick 边界的纳秒数
         * @return 下一次 tick 处理的到期时刻与当前时刻的差值
         */
        uint64_t ns_to_next_tick_boundary() const noexcept
        {
            auto now = std::chrono::steady_clock::now();
            const uint64_t elapsed = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now - m_startTime).count());
            const uint64_t next_boundary =
                (elapsed / m_tickDuration + 1) * m_tickDuration;
            return next_boundary > elapsed ? next_boundary - elapsed : m_tickDuration;
        }

        /**
         * @brief 获取配置的 tick 时长（纳秒）
         * @return 每 tick 的纳秒数
         */
        uint64_t during() const noexcept {
            return m_tickDuration;
        }

        /**
         * @brief 推进时间轮并触发过期定时器
         *
         * @return 无返回值
         * @note 必须仅从单线程调用。
         */
        void tick()
        {
            // 快速路径：如果没有定时器，直接返回
            if (m_size == 0) {
                return;
            }

            const auto now = std::chrono::steady_clock::now();
            const uint64_t elapsed = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now - m_startTime).count());
            const uint64_t nowNs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now.time_since_epoch()).count());
            const uint64_t targetTick = elapsed / m_tickDuration;

            // 快速路径：如果还没到下一个 tick，直接返回
            if (targetTick <= m_currentTick) {
                return;
            }

            // 处理所有应该执行的 tick
            while (m_currentTick <= targetTick && m_size > 0) {
                // 级联必须在处理当前槽之前执行
                if (Wheel::is_cascade_tick(0, m_currentTick)) {
                    cascade_wheel2(nowNs);
                }
                if (Wheel::is_cascade_tick(1, m_currentTick)) {
                    cascade_wheel3(nowNs);
                }
                if (Wheel::is_cascade_tick(2, m_currentTick)) {
                    cascade_wheel4(nowNs);
                }
                if (Wheel::is_cascade_tick(3, m_currentTick)) {
                    cascade_wheel5(nowNs);
                }

                // 处理第1层当前槽
                process_wheel1();

                ++m_currentTick;
            }

            // 当所有定时器都处理完时自动重置，防止 tick 溢出
            if (m_size == 0) {
                reset();
            }
        }

        ~TimingWheelTimerManager()
        {
            clear();
        }

    private:
        TimingWheelTimerManager(const TimingWheelTimerManager&) = delete;
        TimingWheelTimerManager& operator=(const TimingWheelTimerManager&) = delete;

        static void unlink_if_owner_thread(void* owner, Timer* timer) noexcept
        {
            auto* self = static_cast<TimingWheelTimerManager*>(owner);
            self->unlink_timer(timer);
        }

        void unlink_timer(Timer* timer) noexcept
        {
            if (timer == nullptr || timer->m_wheel_slot == nullptr) {
                return;
            }
            timer->m_wheel_slot->unlink(timer);
            timer->m_wheel_owner_tag.store(0, std::memory_order_release);
            timer->m_wheel_owner = nullptr;
            timer->m_wheel_unlink = nullptr;
            --m_size;
            Timer::ptr keep_alive = std::move(timer->m_wheel_self);
            (void)keep_alive;
        }

        void rebind_all_nodes() noexcept
        {
            if (m_size == 0) {
                return;
            }
            for (auto* wheel : {&m_wheel1, &m_wheel2, &m_wheel3, &m_wheel4, &m_wheel5}) {
                for (auto& slot : *wheel) {
                    for (Timer* node = slot.head; node != nullptr; node = node->m_wheel_next) {
                        node->m_wheel_owner = this;
                        node->m_wheel_unlink = &TimingWheelTimerManager::unlink_if_owner_thread;
                        node->m_wheel_owner_tag.store(m_owner_tag, std::memory_order_release);
                    }
                }
            }
        }

        /**
         * @brief 触发第1层当前槽中的所有定时器
         * @return 无返回值
         */
        void process_wheel1()
        {
            const size_t idx = Wheel::slot_index(0, m_currentTick);
            TimerList ready = std::move(m_wheel1[idx]);

            while (Timer* node = ready.pop_front()) {
                node->m_wheel_owner_tag.store(0, std::memory_order_release);
                node->m_wheel_owner = nullptr;
                node->m_wheel_unlink = nullptr;
                Timer::ptr timer = std::move(node->m_wheel_self);
                --m_size;

                // 取消/已完成的 timer 仍可能由跨线程 cancel 留在槽中；
                // 直接丢弃，避免再次进入虚调用和超时裁决热路径。
                if (!node->done() && !node->cancelled()) {
                    node->handle_timeout();
                }
                (void)timer;
            }
        }

        void cascade_wheel2(uint64_t nowNs)
        {
            const size_t idx = Wheel::slot_index(1, m_currentTick);
            cascade_slot(m_wheel2[idx], nowNs);
        }

        void cascade_wheel3(uint64_t nowNs)
        {
            const size_t idx = Wheel::slot_index(2, m_currentTick);
            cascade_slot(m_wheel3[idx], nowNs);
        }

        void cascade_wheel4(uint64_t nowNs)
        {
            const size_t idx = Wheel::slot_index(3, m_currentTick);
            cascade_slot(m_wheel4[idx], nowNs);
        }

        void cascade_wheel5(uint64_t nowNs)
        {
            const size_t idx = Wheel::slot_index(4, m_currentTick);
            cascade_slot(m_wheel5[idx], nowNs);
        }

        void cascade_slot(TimerList& slot, uint64_t nowNs)
        {
            TimerList temp = std::move(slot);

            while (Timer* node = temp.pop_front()) {
                node->m_wheel_owner_tag.store(0, std::memory_order_release);
                node->m_wheel_owner = nullptr;
                node->m_wheel_unlink = nullptr;
                Timer::ptr timer = std::move(node->m_wheel_self);

                if (node->done() || node->cancelled()) {
                    --m_size;
                    continue;
                }

                const uint64_t expireTimeNs = node->get_expire_time(nowNs);
                if (expireTimeNs <= nowNs) {
                    --m_size;
                    node->handle_timeout();
                    continue;
                }

                const uint64_t remainingNs = expireTimeNs - nowNs;
                const uint64_t remainingTicks = Wheel::floor_ticks(remainingNs, m_tickDuration);

                if (remainingTicks == 0) {
                    --m_size;
                    node->handle_timeout();
                    continue;
                }

                const uint64_t absoluteTick = Wheel::expiry_tick(m_currentTick, remainingTicks);

                if (remainingTicks < WHEEL5_SPAN) {
                    if (timer) {
                        insert_timer(Wheel::layer_for_delay(remainingTicks), absoluteTick, std::move(timer));
                    } else {
                        insert_raw_timer(Wheel::layer_for_delay(remainingTicks), absoluteTick, node);
                    }
                } else {
                    --m_size;
                }
            }
        }

        TimerList* target_slot_for(size_t layer, uint64_t absoluteTick) noexcept
        {
            const size_t slot_idx = Wheel::slot_index(layer, absoluteTick);
            if (layer == 0) {
                return &m_wheel1[slot_idx];
            }
            if (layer == 1) {
                return &m_wheel2[slot_idx];
            }
            if (layer == 2) {
                return &m_wheel3[slot_idx];
            }
            if (layer == 3) {
                return &m_wheel4[slot_idx];
            }
            return &m_wheel5[slot_idx];
        }

        void insert_timer(size_t layer, uint64_t absoluteTick, Timer::ptr timer) noexcept
        {
            TimerList* target = target_slot_for(layer, absoluteTick);
            Timer* raw = timer.get();
            raw->m_wheel_self = std::move(timer);
            target->push_back(raw);
            raw->m_wheel_owner = this;
            raw->m_wheel_unlink = &TimingWheelTimerManager::unlink_if_owner_thread;
            raw->m_wheel_owner_tag.store(m_owner_tag, std::memory_order_release);
        }

        void insert_raw_timer(size_t layer, uint64_t absoluteTick, Timer* raw) noexcept
        {
            TimerList* target = target_slot_for(layer, absoluteTick);
            raw->m_wheel_self.reset();
            target->push_back(raw);
            raw->m_wheel_owner = this;
            raw->m_wheel_unlink = &TimingWheelTimerManager::unlink_if_owner_thread;
            raw->m_wheel_owner_tag.store(m_owner_tag, std::memory_order_relaxed);
        }

        void reset()
        {
            m_startTime = std::chrono::steady_clock::now();
            m_currentTick = 0;
        }

        uint64_t m_tickDuration;                               ///< 每 tick 的纳秒数
        uint64_t m_currentTick;                                ///< 当前 tick 位置

        std::vector<TimerList> m_wheel1;                       ///< 第1层时间轮
        std::vector<TimerList> m_wheel2;                       ///< 第2层时间轮
        std::vector<TimerList> m_wheel3;                       ///< 第3层时间轮
        std::vector<TimerList> m_wheel4;                       ///< 第4层时间轮
        std::vector<TimerList> m_wheel5;                       ///< 第5层时间轮

        size_t m_size;                                         ///< 活跃定时器总数
        uint64_t m_owner_tag;                                  ///< owner 线程唯一标签
        std::chrono::steady_clock::time_point m_startTime;     ///< 时间轮纪元时间点
    };

}


#endif
