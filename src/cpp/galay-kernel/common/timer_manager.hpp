/**
 * @file timer_manager.hpp
 * @brief 非线程安全的多层时间轮定时器管理器
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 实现受时钟机制启发的五层时间轮（时/分/秒类比）。
 * 插入和取消操作为 O(1)。单线程：所有公共方法必须从同一线程调用。
 *
 * 默认 tick 粒度为 1 毫秒，tick 时长可在构造时配置。超出最高层跨度的定时器
 * 在最高层循环挂载，不会被拒绝或丢弃。
 *
 * @note 多线程场景请使用 ThreadSafeTimerManager（timer_manager_mt.hpp）。
 */

#ifndef GALAY_KERNEL_TIMERMANAGER_HPP
#define GALAY_KERNEL_TIMERMANAGER_HPP

#include "timer.hpp"
#include "timer_wheel.hpp"
#include "timer_wheel_core.hpp"
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <optional>

namespace galay::kernel
{

    /**
     * @brief 非线程安全的多层侵入式时间轮定时器管理器
     *
     * @details 实现五层时间轮。插入、取消与级联均为零堆分配 O(1) 操作。
     * 单线程：所有公共方法必须从同一 owner 线程调用；owner 线程调用 Timer::cancel()
     * 会立即 O(1) 从对应槽位摘链并释放共享引用。
     *
     * 默认 tick 粒度为 1 毫秒，tick 时长可在构造时配置。定时器只会在其截止时刻
     * 之后的第一个 tick 边界或更晚触发，不会提前。
     *
     * @note 多线程场景请使用 ThreadSafeTimerManager（timer_manager_mt.hpp）。
     */
    class TimingWheelTimerManager
        : public detail::TimerWheelGeometry
    {
    public:
        using ptr = std::shared_ptr<TimingWheelTimerManager>;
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
         * @param tickDuration 每 tick 的纳秒数；决定定时器精度与 tick() 推进开销
         */
        explicit TimingWheelTimerManager(uint64_t tickDuration = 1000000ULL)
            : m_tickDuration(tickDuration > 0 ? tickDuration : 1ULL)
            , m_size(0)
            , m_owner_tag(detail::current_thread_timer_tag())
            , m_startTime(std::chrono::steady_clock::now())
        {
        }

        TimingWheelTimerManager(TimingWheelTimerManager&& other) noexcept
            : m_core(std::move(other.m_core))
            , m_tickDuration(other.m_tickDuration)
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
                m_core = std::move(other.m_core);
                m_tickDuration = other.m_tickDuration;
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

        void begin_ready_pass() noexcept
        {
            m_ready_pass_active = true;
            m_now_ns = 0;
        }

        void end_ready_pass() noexcept
        {
            m_ready_pass_active = false;
            m_now_ns = 0;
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
            m_core.drain([this](Timer* node) {
                release_owner(node);
                Timer::ptr self = std::move(node->m_wheel_self);
                if (m_size > 0) {
                    --m_size;
                }
                node->on_wheel_clear();
                self.reset();
            });
            m_size = 0;
        }

        /**
         * @brief 向时间轮添加定时器
         * @param timer Timer 的共享指针
         * @return 若已添加（或已过期并执行）则返回 true；空指针、已完成或已取消时返回 false
         *
         * @details 若定时器已过期，立即调用 handle_timeout() 并返回 true。
         * 若时间轮为空，重置起始时间以避免过期的 tick 推进。
         */
        bool push(Timer::ptr timer)
        {
            if (!timer || timer->done() || timer->cancelled()) {
                return false;
            }

            // 单次时钟采样同时用于懒计算过期时间和计算目标槽位；ready pass 内对常规超时复用 m_now_ns。
            const uint64_t nowNs = sample_now_ns_for_push(timer->get_delay());
            const uint64_t expireTimeNs = timer->get_expire_time(nowNs);

            // 计算剩余时间（纳秒）
            if (expireTimeNs <= nowNs) {
                // 已经过期，立即执行
                timer->handle_timeout();
                return true;
            }

            const uint64_t expiryTick = expiry_tick_for(expireTimeNs);
            insert_timer(std::move(timer), expiryTick);
            ++m_size;
            return true;
        }

        /**
         * @brief 向时间轮添加非拥有裸指针定时器（仅限 owner 线程、帧内联生命周期）
         * @param timer 非空裸定时器指针；到期或取消摘链前必须保持存活
         * @return 若已添加（或已过期并立即执行）则返回 true；空指针、已完成或已取消时返回 false
         */
        bool push_raw(Timer* timer)
        {
            if (timer == nullptr || timer->done() || timer->cancelled()) {
                return false;
            }

            const uint64_t nowNs = sample_now_ns_for_push(timer->get_delay());
            const uint64_t expireTimeNs = timer->get_expire_time(nowNs);

            if (expireTimeNs <= nowNs) {
                timer->handle_timeout();
                return true;
            }

            insert_raw_timer(timer, expiry_tick_for(expireTimeNs));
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
         * @brief 距下一个需要处理的 tick 边界的纳秒数
         * @return 真实时间到达下一个到期槽位或非空级联点的剩余纳秒；已到达时为 0，
         *         没有定时器时为 UINT64_MAX
         * @details 空 tick 不会唤醒事件循环，细 tick 在空闲时也不空转。
         */
        uint64_t ns_to_next_event() const noexcept
        {
            const std::optional<uint64_t> next = m_core.next_event_tick();
            if (!next) {
                return UINT64_MAX;
            }
            const uint64_t boundary = detail::saturating_tick_offset(*next, m_tickDuration);
            const uint64_t elapsed = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - m_startTime).count());
            return boundary > elapsed ? boundary - elapsed : 0;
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
            const uint64_t targetTick = elapsed / m_tickDuration;

            // tick T 的边界不早于其槽位中所有定时器的截止时刻，真实时间到达该
            // 边界（targetTick >= T）即可处理；游标已越过 targetTick 时无事可做。
            if (targetTick < m_core.cursor()) {
                return;
            }

            m_advancing = true;
            m_core.advance(
                targetTick,
                [this](Timer* node) { expire_timer(node); },
                [](const Timer* node) { return node->done() || node->cancelled(); },
                [this](Timer* node) { drop_timer(node); });
            m_advancing = false;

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

        static void release_owner(Timer* node) noexcept
        {
            node->m_wheel_owner_tag.store(0, std::memory_order_release);
            node->m_wheel_owner = nullptr;
            node->m_wheel_unlink = nullptr;
        }

        void unlink_timer(Timer* timer) noexcept
        {
            if (timer == nullptr || timer->m_wheel_slot == nullptr) {
                return;
            }
            m_core.unlink(timer);
            release_owner(timer);
            --m_size;
            Timer::ptr keep_alive = std::move(timer->m_wheel_self);
            keep_alive.reset();
        }

        void rebind_all_nodes() noexcept
        {
            if (m_size == 0) {
                return;
            }
            m_core.for_each([this](Timer* node) {
                node->m_wheel_owner = this;
                node->m_wheel_unlink = &TimingWheelTimerManager::unlink_if_owner_thread;
                node->m_wheel_owner_tag.store(m_owner_tag, std::memory_order_release);
            });
        }

        /**
         * @brief 触发一个从到期槽位取出的定时器
         * @param node 已摘链的定时器
         * @return 无返回值
         */
        void expire_timer(Timer* node)
        {
            release_owner(node);
            Timer::ptr timer = std::move(node->m_wheel_self);
            --m_size;

            // 取消/已完成的 timer 仍可能由跨线程 cancel 留在槽中；
            // 直接丢弃，避免再次进入虚调用和超时裁决热路径。
            if (!node->done() && !node->cancelled()) {
                node->handle_timeout();
            }
            timer.reset();
        }

        /**
         * @brief 丢弃级联时发现的已取消或已完成定时器
         * @param node 已摘链的定时器
         * @return 无返回值
         */
        void drop_timer(Timer* node) noexcept
        {
            release_owner(node);
            Timer::ptr timer = std::move(node->m_wheel_self);
            --m_size;
            timer.reset();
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

        void insert_timer(Timer::ptr timer, uint64_t expiryTick) noexcept
        {
            Timer* raw = timer.get();
            raw->m_wheel_self = std::move(timer);
            m_core.insert(raw, expiryTick);
            raw->m_wheel_owner = this;
            raw->m_wheel_unlink = &TimingWheelTimerManager::unlink_if_owner_thread;
            raw->m_wheel_owner_tag.store(m_owner_tag, std::memory_order_release);
        }

        void insert_raw_timer(Timer* raw, uint64_t expiryTick) noexcept
        {
            raw->m_wheel_self.reset();
            m_core.insert(raw, expiryTick);
            raw->m_wheel_owner = this;
            raw->m_wheel_unlink = &TimingWheelTimerManager::unlink_if_owner_thread;
            raw->m_wheel_owner_tag.store(m_owner_tag, std::memory_order_release);
        }

        void reset()
        {
            m_startTime = std::chrono::steady_clock::now();
            m_core.reset(0);
        }

        uint64_t sample_now_ns_for_push(uint64_t delay_ns) noexcept
        {
            const bool can_reuse_cached =
                m_ready_pass_active &&
                m_now_ns != 0 &&
                !(m_size == 0 && !m_advancing) &&
                delay_ns >= 2'000'000ULL &&
                delay_ns >= m_tickDuration * 2ULL;
            if (can_reuse_cached) {
                return m_now_ns;
            }
            const auto now = std::chrono::steady_clock::now();
            const uint64_t now_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now.time_since_epoch()).count());
            if (m_size == 0 && !m_advancing) {
                m_startTime = now;
                m_core.reset(0);
            }
            if (m_ready_pass_active) {
                m_now_ns = now_ns;
            }
            return now_ns;
        }

        detail::TimerWheelCore m_core;                         ///< 分层时间轮引擎
        uint64_t m_tickDuration;                               ///< 每 tick 的纳秒数
        size_t m_size;                                         ///< 活跃定时器总数
        uint64_t m_now_ns = 0;                                 ///< 当前 ready pass 缓存的纳秒时钟采样
        bool m_advancing = false;                              ///< tick() 正在推进游标
        bool m_ready_pass_active = false;                      ///< 当前是否处于调度器 ready pass 内
        uint64_t m_owner_tag;                                  ///< owner 线程唯一标签
        std::chrono::steady_clock::time_point m_startTime;     ///< 时间轮纪元时间点
    };

}


#endif
