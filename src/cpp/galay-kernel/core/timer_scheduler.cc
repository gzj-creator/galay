/**
 * @file timer_scheduler.cc
 * @brief 全局定时轮调度器实现
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 实现 TimerScheduler 的单例获取、启停控制、定时器添加和定时轮主循环。
 * 定时轮在独立线程中运行，阻塞等到下一个需要处理的 tick 边界后驱动时间轮。
 */

#include "timer_scheduler.h"
#include <algorithm>
#include <chrono>
#include <limits>

namespace galay::kernel
{

namespace {

uint64_t steady_now_ns() noexcept
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

} // namespace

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
    {
        const std::lock_guard wake_lock(m_wake_mutex);
        m_stopFlag.store(false, std::memory_order_release);
        m_wake_requested = false;
    }
    m_planned_wake_ns.store(kAwake, std::memory_order_relaxed);
    m_running.store(true, std::memory_order_release);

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

    m_planned_wake_ns.store(kAwake, std::memory_order_relaxed);
    m_timerManager.clear();
}

void TimerScheduler::wake_if_earlier(uint64_t deadline_ns) noexcept
{
    // 与定时器线程的“发布计划唤醒时刻 → 检查待处理队列”配对：本线程先入队再读取
    // 计划唤醒时刻，两侧之间各有一个 seq_cst 栅栏，至少一方能看到另一方的写入。
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (deadline_ns >= m_planned_wake_ns.load(std::memory_order_relaxed)) {
        return;
    }
    {
        const std::lock_guard wake_lock(m_wake_mutex);
        m_wake_requested = true;
    }
    m_wake_cv.notify_one();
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

    // 入队后定时器线程可能立即处理并释放它，截止时刻必须先取出。
    const uint64_t deadline_ns = timer->get_expire_time();
    if (!m_timerManager.push(std::move(timer))) {
        return false;
    }
    wake_if_earlier(deadline_ns);
    return true;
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

    uint64_t earliest_ns = std::numeric_limits<uint64_t>::max();
    for (const auto& timer : timers) {
        if (timer) {
            earliest_ns = std::min(earliest_ns, timer->get_expire_time());
        }
    }
    const size_t pushed = m_timerManager.push_batch(timers);
    if (pushed > 0) {
        wake_if_earlier(earliest_ns);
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
 * @details 每轮先推进时间轮，再阻塞到下一个到期槽位或非空级联点的 tick 边界；
 *          真实时间一到 tick 边界即处理该 tick。时间轮为空时无限期等待（0% 空闲 CPU），
 *          非空时单次等待不超过 GALAY_KERNEL_TIMER_SCHEDULER_WAIT_MAX_MS，以便定期排空
 *          待处理队列并渐进回收已取消的长定时器。提交更早的定时器会提前唤醒线程。
 */
void TimerScheduler::timer_loop()
{
    constexpr uint64_t kWaitCapNs =
        static_cast<uint64_t>(GALAY_KERNEL_TIMER_SCHEDULER_WAIT_MAX_MS) * 1'000'000ULL;
    const auto ready = [this]() {
        return m_wake_requested || m_stopFlag.load(std::memory_order_acquire);
    };

    while (!m_stopFlag.load(std::memory_order_acquire)) {
        m_timerManager.tick();

        uint64_t wake_ns = kNoDeadline;
        if (m_timerManager.wheel_size() != 0) {
            wake_ns = std::min(m_timerManager.next_event_time_ns(), steady_now_ns() + kWaitCapNs);
        }

        std::unique_lock wake_lock(m_wake_mutex);
        // 先发布计划唤醒时刻，再检查待处理队列；与 wake_if_earlier() 的“入队 → 比较”配对。
        m_planned_wake_ns.store(wake_ns, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (m_timerManager.pending_size() == 0 && !ready()) {
            if (wake_ns == kNoDeadline) {
                m_wake_cv.wait(wake_lock, ready);
            } else {
                const std::chrono::steady_clock::time_point deadline{
                    std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                        std::chrono::nanoseconds(wake_ns))};
                // 超时与被唤醒都回到循环开头推进时间轮，返回值无需区分。
                (void)m_wake_cv.wait_until(wake_lock, deadline, ready);
            }
        }
        m_wake_requested = false;
        m_planned_wake_ns.store(kAwake, std::memory_order_relaxed);
    }

    // 退出前最后处理一次
    m_timerManager.tick();
}

} // namespace galay::kernel
