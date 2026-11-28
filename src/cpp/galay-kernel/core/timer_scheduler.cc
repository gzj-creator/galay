/**
 * @file timer_scheduler.cc
 * @brief 全局定时轮调度器实现
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 实现 TimerScheduler 的单例获取、启停控制、定时器添加和两种定时轮主循环：
 * 阻塞模式等到下一个需要处理的 tick 边界；忙轮询模式独占一个核循环检查。
 */

#include "timer_scheduler.h"
#include "timer_clock.h"
#include "../concurrency/detail/channel_cpu_pause.h"
#include "../../galay-utils/system/cpu.hpp"
#include <algorithm>
#include <chrono>
#include <future>
#include <limits>
#include <utility>

namespace galay::kernel
{

namespace detail {

std::expected<std::vector<unsigned>, TimerSchedulerError>
timer_cpu_candidates(const TimerSchedulerConfig& config,
                     const std::expected<std::vector<unsigned>, std::error_code>& isolated,
                     const std::expected<std::vector<unsigned>, std::error_code>& allowed,
                     std::span<const unsigned> avoid)
{
    const auto avoided = [avoid](unsigned cpu) {
        return std::find(avoid.begin(), avoid.end(), cpu) != avoid.end();
    };
    if (config.require_isolated_cpu && !isolated) {
        return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kCpuBindFailed,
                                                   isolated.error().value()));
    }
    if (config.cpu) {
        const unsigned cpu = *config.cpu;
        if (avoided(cpu)) {
            return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kCpuBusy));
        }
        if (config.require_isolated_cpu &&
            std::find(isolated->begin(), isolated->end(), cpu) == isolated->end()) {
            return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kCpuNotIsolated));
        }
        return std::vector<unsigned>{cpu};
    }
    const auto& pool = config.require_isolated_cpu ? isolated : allowed;
    if (!pool) {
        return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kCpuBindFailed,
                                                   pool.error().value()));
    }
    std::vector<unsigned> candidates;
    for (const unsigned cpu : *pool) {
        if (!avoided(cpu)) {
            candidates.push_back(cpu);
        }
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    if (candidates.empty()) {
        return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kNoCpuAvailable));
    }
    return candidates;
}

} // namespace detail

namespace {

/**
 * @brief 为忙轮询线程认领并绑定一个核
 * @param config 忙轮询配置
 * @param avoid 调用方自己的调度器绑定的核
 * @return 绑定守卫；析构时在本线程恢复原亲和性并释放认领
 */
std::expected<utils::CpuAffinityGuard, TimerSchedulerError>
bind_timer_cpu(const TimerSchedulerConfig& config, std::span<const unsigned> avoid)
{
    using Topology = std::expected<std::vector<unsigned>, std::error_code>;
    // 只读取本次选择真正用到的拓扑。
    const Topology isolated = config.require_isolated_cpu ? utils::CPU::isolated_cpus()
                                                          : Topology(std::vector<unsigned>{});
    const Topology allowed = !config.cpu && !config.require_isolated_cpu
        ? utils::CPU::cpu_affinity()
        : Topology(std::vector<unsigned>{});
    const auto candidates = detail::timer_cpu_candidates(config, isolated, allowed, avoid);
    if (!candidates) {
        return std::unexpected(candidates.error());
    }

    auto claimed = config.cpu ? utils::CPU::claim_and_bind(*config.cpu)
                              : utils::CPU::claim_first_available(*candidates, true);
    if (claimed) {
        return std::move(*claimed);
    }
    const std::error_code error = claimed.error();
    if (error == std::errc::device_or_resource_busy) {
        return std::unexpected(TimerSchedulerError(
            config.cpu ? TimerSchedulerErrorCode::kCpuBusy : TimerSchedulerErrorCode::kNoCpuAvailable,
            error.value()));
    }
    if (!config.cpu && error == std::errc::invalid_argument) {
        // 候选核都不在进程允许运行的核里。
        return std::unexpected(
            TimerSchedulerError(TimerSchedulerErrorCode::kNoCpuAvailable, error.value()));
    }
    return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kCpuBindFailed, error.value()));
}

bool invalid_config(const TimerSchedulerConfig& config) noexcept
{
    if (config.tick_ns == 0) {
        return true;
    }
    // 阻塞模式不绑核，也只按 steady_clock 等待；设置这些选项不会生效，按配置错误拒绝。
    return config.mode == TimerSchedulerMode::kBlocking &&
           (config.clock_source != TimerClockSource::kSteady || config.cpu.has_value());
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
 * @brief 获取定时轮使用权，首个使用者按配置启动线程
 * @param config 启动配置；为空时沿用正在运行的配置，未运行时使用默认配置
 * @param avoid_cpus 忙轮询自动选核时避开的核
 * @return 成功时持有一份使用权
 * @details 线程报告就绪后才把 m_running 置为 true：启动失败时没有定时器被接纳，
 *          不会出现 add_timer() 返回成功后又被丢弃。
 */
std::expected<void, TimerSchedulerError>
TimerScheduler::start(const std::optional<TimerSchedulerConfig>& config,
                      std::span<const unsigned> avoid_cpus)
{
    const std::lock_guard lock(m_lifecycle_mutex);
    if (m_users != 0) {
        if (config && *config != m_config) {
            return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kConfigConflict));
        }
        ++m_users;
        return {};
    }

    const TimerSchedulerConfig effective = config.value_or(TimerSchedulerConfig{});
    if (invalid_config(effective)) {
        return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kInvalidConfig));
    }
    m_timerManager.set_tick_duration(effective.tick_ns);
    {
        const std::lock_guard wake_lock(m_wake_mutex);
        m_stopFlag.store(false, std::memory_order_release);
        m_wake_requested = false;
    }
    m_planned_wake_ns.store(kAwake, std::memory_order_relaxed);

    std::promise<std::expected<void, TimerSchedulerError>> thread_ready;
    auto ready = thread_ready.get_future();
    if (effective.mode == TimerSchedulerMode::kBlocking) {
        m_thread = std::thread([this, thread_ready = std::move(thread_ready)]() mutable {
            thread_ready.set_value({});
            timer_loop();
        });
    } else {
        m_thread = std::thread([this, effective,
                                avoid = std::vector<unsigned>(avoid_cpus.begin(), avoid_cpus.end()),
                                thread_ready = std::move(thread_ready)]() mutable {
            run_busy_poll(effective, std::move(avoid),
                          [&thread_ready](std::expected<void, TimerSchedulerError> result) {
                              thread_ready.set_value(result);
                          });
        });
    }
    const auto started = ready.get();
    if (!started) {
        m_thread.join();
        return std::unexpected(started.error());
    }
    m_config = effective;
    m_users = 1;
    m_running.store(true, std::memory_order_release);
    return {};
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
    // 忙轮询线程的计划唤醒时刻恒为 kAwake，这里不会唤醒它。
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

uint64_t TimerScheduler::next_wake_ns() const noexcept
{
    constexpr uint64_t kWaitCapNs =
        static_cast<uint64_t>(GALAY_KERNEL_TIMER_SCHEDULER_WAIT_MAX_MS) * 1'000'000ULL;
    if (m_timerManager.wheel_size() == 0) {
        return kNoDeadline;
    }
    return std::min(m_timerManager.next_event_time_ns(), detail::steady_now_ns() + kWaitCapNs);
}

/**
 * @brief 阻塞模式的定时轮主循环（运行在后台线程）
 * @return 无返回值
 * @details 每轮先推进时间轮，再阻塞到下一个到期槽位或非空级联点的 tick 边界；
 *          真实时间一到 tick 边界即处理该 tick。时间轮为空时无限期等待（0% 空闲 CPU），
 *          非空时单次等待不超过 GALAY_KERNEL_TIMER_SCHEDULER_WAIT_MAX_MS，以便定期排空
 *          待处理队列并渐进回收已取消的长定时器。提交更早的定时器会提前唤醒线程。
 */
void TimerScheduler::timer_loop()
{
    const auto ready = [this]() {
        return m_wake_requested || m_stopFlag.load(std::memory_order_acquire);
    };

    while (!m_stopFlag.load(std::memory_order_acquire)) {
        m_timerManager.tick();
        const uint64_t wake_ns = next_wake_ns();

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

template <typename Report>
void TimerScheduler::run_busy_poll(const TimerSchedulerConfig& config,
                                   std::vector<unsigned> avoid_cpus, Report&& report)
{
    // 守卫在本线程析构，恢复原亲和性并释放认领。
    auto guard = bind_timer_cpu(config, avoid_cpus);
    if (!guard) {
        report(std::unexpected(guard.error()));
        return;
    }
    const std::optional<unsigned> cpu = guard->claimed_cpu();
    m_bound_cpu.store(cpu ? static_cast<int32_t>(*cpu) : -1, std::memory_order_release);
    if (config.clock_source == TimerClockSource::kCpuCounter) {
        auto clock = detail::CounterPollClock::create();
        if (!clock) {
            m_bound_cpu.store(-1, std::memory_order_release);
            report(std::unexpected(clock.error()));
            return;
        }
        report({});
        busy_poll_loop(*clock);
    } else {
        report({});
        busy_poll_loop(detail::SteadyPollClock{});
    }
    m_bound_cpu.store(-1, std::memory_order_release);
}

/**
 * @brief 忙轮询模式的定时轮主循环
 * @param clock 判断下一事件是否到达的时钟
 * @return 无返回值
 * @details 循环内先 relaxed 读取待处理计数，非空才回到 tick() 批量出队；下一事件到达时
 *          推进时间轮，否则执行 CPU 自旋提示。不做系统调用，提交方也不需要唤醒本线程。
 */
template <typename Clock>
void TimerScheduler::busy_poll_loop(const Clock& clock)
{
    while (!m_stopFlag.load(std::memory_order_acquire)) {
        m_timerManager.tick();
        const uint64_t wake_ns = next_wake_ns();
        const bool has_deadline = wake_ns != kNoDeadline;
        const uint64_t now_ns = detail::steady_now_ns();
        const auto deadline = clock.arm(has_deadline && wake_ns > now_ns ? wake_ns - now_ns : 0);
        while (!m_stopFlag.load(std::memory_order_relaxed) &&
               m_timerManager.pending_size() == 0 &&
               (!has_deadline || !clock.reached(deadline))) {
            detail::channel_cpu_pause();
        }
    }

    // 退出前最后处理一次
    m_timerManager.tick();
}

} // namespace galay::kernel
