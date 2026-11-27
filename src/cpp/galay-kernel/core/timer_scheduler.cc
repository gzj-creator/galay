/**
 * @file timer_scheduler.cc
 * @brief 全局定时轮调度器实现
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 实现 TimerScheduler 的单例获取、启停控制、定时器添加和定时轮主循环。
 * 定时轮在独立线程中运行，每个 tick 驱动 TimingWheel 处理到期定时器。
 */

#include "timer_scheduler.h"
#include <chrono>

namespace galay::kernel
{

/**
 * @brief 获取全局单例实例
 * @details 使用 Meyers' Singleton 模式（C++11 保证静态局部变量初始化的线程安全）。
 * @return TimerScheduler 单例指针
 */
TimerScheduler* TimerScheduler::get_instance()
{
    static TimerScheduler instance;
    return &instance;
}

/**
 * @brief 私有构造函数
 * @details 初始化 m_running 为 false、m_stopFlag 为 false，不启动线程。
 */
TimerScheduler::TimerScheduler()
{
}

/**
 * @brief 析构函数
 * @details 自动调用 stop() 确保后台线程在对象销毁前正确退出。
 */
TimerScheduler::~TimerScheduler()
{
    stop();
}

/**
 * @brief 启动定时轮后台线程
 * @return 无返回值
 * @details 累计使用者，首次获取时创建线程执行 timer_loop()。
 */
void TimerScheduler::start()
{
    const std::lock_guard lock(m_lifecycle_mutex);
    if (m_users++ != 0) {
        return;
    }
    m_running.store(true, std::memory_order_release);
    m_stopFlag.store(false, std::memory_order_release);

    m_thread = std::thread([this]() {
        timer_loop();
    });
}

/**
 * @brief 停止定时轮后台线程
 * @return 无返回值
 * @details 最后一个使用者释放时设置停止标志并 join 等待线程退出。
 */
void TimerScheduler::stop()
{
    const std::lock_guard lock(m_lifecycle_mutex);
    if (m_users == 0 || --m_users != 0) {
        return;
    }
    m_running.store(false, std::memory_order_release);
    {
        const std::lock_guard wake_lock(m_wake_mutex);
        m_stopFlag.store(true, std::memory_order_release);
    }
    m_wake_cv.notify_all();

    // 等待线程结束
    if (m_thread.joinable()) {
        m_thread.join();
    }

    m_idle_sleeping.store(false, std::memory_order_relaxed);
    m_timerManager.clear();
}

void TimerScheduler::wake_if_idle() noexcept
{
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (m_idle_sleeping.load(std::memory_order_acquire)) {
        const std::lock_guard wake_lock(m_wake_mutex);
        m_wake_cv.notify_one();
    }
}

/**
 * @brief 添加单个定时器
 * @details 通过 ThreadSafeTimerManager 的无锁 push 将定时器加入队列。
 * 若调度器未运行或 timer 为空则返回 false。
 * @param timer 定时器共享指针
 * @return true 添加成功，false 添加失败
 */
bool TimerScheduler::add_timer(Timer::ptr timer)
{
    if (!timer || !m_running.load(std::memory_order_acquire)) {
        return false;
    }

    const bool pushed = m_timerManager.push(std::move(timer));
    if (pushed) {
        wake_if_idle();
    }
    return pushed;
}

/**
 * @brief 批量添加定时器
 * @details 通过 ThreadSafeTimerManager 的 push_batch 批量加入队列。
 * 若调度器未运行则返回 0。
 * @param timers 定时器列表
 * @return 成功添加的数量
 */
size_t TimerScheduler::add_timer_batch(const std::vector<Timer::ptr>& timers)
{
    if (!m_running.load(std::memory_order_acquire)) {
        return 0;
    }

    const size_t pushed = m_timerManager.push_batch(timers);
    if (pushed > 0) {
        wake_if_idle();
    }
    return pushed;
}

namespace detail {

bool add_timer_cross_thread_fallback(Timer::ptr timer)
{
    return TimerScheduler::get_instance()->add_timer(std::move(timer));
}

} // namespace detail

/**
 * @brief 定时轮主循环（运行在后台线程）
 * @return 无返回值
 * @details 无定时器时阻塞等待新任务唤醒（0% 空闲 CPU）；有活跃定时器时按 tick 推进。
 */
void TimerScheduler::timer_loop()
{
    auto tickMs = std::max(1ULL, m_timerManager.during() / 1000000ULL);
    auto tickDuration = std::chrono::milliseconds(tickMs);

    while (!m_stopFlag.load(std::memory_order_acquire)) {
        m_timerManager.tick();

        if (m_timerManager.empty()) {
            std::unique_lock wake_lock(m_wake_mutex);
            m_idle_sleeping.store(true, std::memory_order_seq_cst);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            m_wake_cv.wait(wake_lock, [this]() {
                return m_stopFlag.load(std::memory_order_acquire) || !m_timerManager.empty();
            });
            m_idle_sleeping.store(false, std::memory_order_release);
            continue;
        }

        std::this_thread::sleep_for(tickDuration);
    }

    // 退出前最后处理一次
    m_timerManager.tick();
}

} // namespace galay::kernel
