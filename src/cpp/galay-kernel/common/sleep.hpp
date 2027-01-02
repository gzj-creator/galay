/**
 * @file sleep.hpp
 * @brief 基于协程的异步休眠
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 提供 sleep() 函数，返回一个在给定时长内挂起调用协程的 Awaitable。
 * 内部创建 SleepTimer 并注册到全局 TimerScheduler；超时时 Waker
 * 恢复挂起的协程。
 *
 * @code
 * co_await sleep(std::chrono::milliseconds(100));
 * @endcode
 */

#ifndef GALAY_KERNEL_SLEEP_HPP
#define GALAY_KERNEL_SLEEP_HPP

#include "timer.hpp"
#include "kernel_config.h"
#include <algorithm>
#include <cstdint>
#include <memory>
#include <new>
#include <thread>
#include <utility>
#include <vector>
#include "concepts.h"
#include "../core/scheduler_dispatch.hpp"
#include "../core/waker.h"
#include "../core/timer_scheduler.h"

namespace galay::kernel
{

namespace detail
{

struct SleepTimerPoolAccessor
{
    template <size_t Bytes, size_t Align>
    static TimerSharedBlockPool& pool() noexcept
    {
        thread_local TimerSharedBlockPool instance;
        return instance;
    }
};

template <typename T>
using SleepTimerPoolAllocator = TimerSharedBlockAllocator<T, SleepTimerPoolAccessor>;

}  // namespace detail

/**
 * @brief 在到期时唤醒挂起协程的定时器
 *
 * @details 通过 Waker 扩展 Timer。超时时 Waker 恢复与
 * Waker 中存储的 coroutine_handle 关联的协程。
 */
class SleepTimer final: public Timer
{
public:
    using ptr = std::shared_ptr<SleepTimer>;

    template<concepts::ChronoDuration Duration>
    SleepTimer(Duration duration)
        : Timer(duration) {}

    template<concepts::ChronoDuration Duration>
    SleepTimer(Duration duration, Waker waker) noexcept
        : Timer(duration), m_waker(std::move(waker)) {}

    template<concepts::ChronoDuration Duration>
    static ptr create(Duration duration, Waker waker) {
        return std::allocate_shared<SleepTimer>(
            detail::SleepTimerPoolAllocator<SleepTimer>(detail::current_thread_timer_tag()),
            duration,
            std::move(waker));
    }

private:
    SleepTimer(const SleepTimer&) = delete;
    SleepTimer& operator=(const SleepTimer&) = delete;
public:

    void set_waker(Waker waker) { m_waker = std::move(waker); }

    void handle_timeout() override {
        m_waker.wake_up();
        Timer::handle_timeout();
    }

private:
    Waker m_waker;
};

/**
 * @brief sleep() 返回的 Awaitable；将调用者挂起一段时长
 *
 * @details 在 IOScheduler owner 线程上直接使用内联定时器零分配挂入当前调度器的本地时间轮
 * （默认 1µs tick），零堆分配、零共享引用计数、零跨线程唤醒开销；
 * 其他线程或 ParallelScheduler 上回退到全局 TimerScheduler。
 */
struct SleepAwaitable
{
    class InlineSleepTimer final : public Timer
    {
    public:
        InlineSleepTimer() noexcept
            : Timer(std::chrono::nanoseconds(0)) {}

        void set_waker(Waker waker) noexcept { m_waker = std::move(waker); }
        Waker take_waker() noexcept { return std::move(m_waker); }

        void handle_timeout() override {
            Waker waker = std::move(m_waker);
            Timer::handle_timeout();
            waker.wake_up();
        }

        void on_wheel_clear() noexcept override {
            // 先搬移到栈变量再重置，避免释放 TaskRef 销毁协程帧后继续写成员
            Waker detached = std::move(m_waker);
            detached.reset();
        }

    private:
        Waker m_waker;
    };

    uint64_t m_delay_ns = 0;
    InlineSleepTimer m_inline_timer{};
    bool m_use_inline = false;

    template<concepts::ChronoDuration Duration>
    explicit SleepAwaitable(Duration duration) noexcept
        : m_delay_ns(detail::clamp_timer_delay_ns(duration)) {}

    SleepAwaitable(SleepAwaitable&& other) noexcept
        : m_delay_ns(other.m_delay_ns)
        , m_use_inline(false) {}

    SleepAwaitable& operator=(SleepAwaitable&& other) noexcept {
        if (this != &other) {
            if (m_use_inline && m_inline_timer.is_linked_in_wheel_owner()) [[unlikely]] {
                m_inline_timer.cancel();
            }
            m_inline_timer.set_waker(Waker{});
            m_delay_ns = other.m_delay_ns;
            m_use_inline = false;
        }
        return *this;
    }

    ~SleepAwaitable() {
        if (m_use_inline && m_inline_timer.is_linked_in_wheel_owner()) [[unlikely]] {
            m_inline_timer.cancel();
        }
    }

    bool await_ready() const noexcept { return m_delay_ns == 0; }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) {
        Waker waker(handle);
        Scheduler* scheduler = waker.get_scheduler();
        if (scheduler != nullptr &&
            scheduler->type() == kIOScheduler &&
            detail::current_scheduler() == scheduler) {
            m_inline_timer.reset_inline_owner(m_delay_ns);
            m_inline_timer.set_waker(std::move(waker));
            m_use_inline = true;
            if (scheduler->add_raw_timer(&m_inline_timer)) {
                return true;
            }
            waker = m_inline_timer.take_waker();
            m_use_inline = false;
            try {
                auto timer = SleepTimer::create(std::chrono::nanoseconds(m_delay_ns), std::move(waker));
                return scheduler->add_timer(std::move(timer));
            } catch (...) {
                return false;
            }
        }
        try {
            auto timer = SleepTimer::create(std::chrono::nanoseconds(m_delay_ns), std::move(waker));
            if (scheduler != nullptr) {
                return scheduler->add_timer(std::move(timer));
            }
            return TimerScheduler::get_instance()->add_timer(std::move(timer));
        } catch (...) {
            return false;
        }
    }

    void await_resume() noexcept {
        m_inline_timer.set_waker(Waker{});
        m_use_inline = false;
    }

private:
    SleepAwaitable(const SleepAwaitable&) = delete;
    SleepAwaitable& operator=(const SleepAwaitable&) = delete;
};

/**
 * @brief 创建休眠指定时长的 awaitable
 * @tparam Duration ChronoDuration 类型（如 std::chrono::milliseconds）
 * @param duration 休眠时长
 * @return 可被 co_await 的 SleepAwaitable
 *
 * @code
 * co_await sleep(std::chrono::seconds(5));
 * @endcode
 */
template<concepts::ChronoDuration Duration>
SleepAwaitable sleep(Duration duration) {
    return SleepAwaitable(duration);
}

}
#endif
