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
#include "../common/log_macro.h"
#include "../concurrency/detail/channel_cpu_pause.h"
#include "../../galay-utils/system/cpu.hpp"
#include <algorithm>
#include <chrono>
#include <future>
#include <limits>
#include <new>
#include <system_error>
#include <utility>

#include <cerrno>
#include <optional>

#if defined(__linux__)
#include <climits>
#include <linux/futex.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#endif

namespace galay::kernel
{

namespace
{

#if defined(__linux__)
void timer_futex_wake(std::atomic<uint32_t>& word, int count) noexcept
{
    const long rc = ::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&word),
                              FUTEX_WAKE_PRIVATE, count, nullptr, nullptr, 0);
    if (rc < 0) {
        GALAY_KERNEL_LOG_WARN("[timer] [futex]",
                              "futex_wake failed errno={}", errno);
    }
}

void timer_futex_wait_until_steady(std::atomic<uint32_t>& word,
                                   uint32_t expected,
                                   uint64_t wake_ns,
                                   bool has_deadline) noexcept
{
    struct timespec ts{};
    struct timespec* ts_ptr = nullptr;
    if (has_deadline) {
        const uint64_t now_ns = detail::steady_now_ns();
        if (wake_ns <= now_ns) {
            return;
        }
        const uint64_t delta_ns = wake_ns - now_ns;
        ts.tv_sec = static_cast<time_t>(delta_ns / 1'000'000'000ULL);
        ts.tv_nsec = static_cast<long>(delta_ns % 1'000'000'000ULL);
        ts_ptr = &ts;
    }
    const long rc = ::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&word),
                              FUTEX_WAIT_PRIVATE, expected, ts_ptr, nullptr, 0);
    if (rc < 0 && errno != EAGAIN && errno != EINTR && errno != ETIMEDOUT) {
        GALAY_KERNEL_LOG_WARN("[timer] [futex]",
                              "futex_wait failed errno={}", errno);
    }
}
#endif

} // namespace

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
    if (config.cpu_policy == TimerSchedulerCpuPolicy::kUnbound) {
        return std::vector<unsigned>{};  // 不绑核：没有候选核。
    }
    if (config.require_isolated_cpu && !isolated) {
        return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kCpuBindFailed,
                                                   isolated.error().value()));
    }
    if (config.cpu_policy == TimerSchedulerCpuPolicy::kBind) {
        if (!config.cpu) {
            return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kInvalidConfig));
        }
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

/** timer slack 的上限（1 秒）；超过它的值没有调优意义，按配置错误拒绝。 */
constexpr uint64_t kMaxTimerSlackNs = 1'000'000'000ULL;

/**
 * @brief 按配置设置调用线程的 timer slack
 * @param slack_ns 配置值；为空时不做任何修改，保持内核默认
 * @return 设置成功或无需设置时返回空；平台不支持或内核拒绝时返回 kTimerSlackUnavailable
 * @details timer slack 只影响超时等待（nanosleep、futex 超时，即 condition_variable::wait_until）
 *          的唤醒时刻，是线程属性，只作用于调用线程。
 */
std::expected<void, TimerSchedulerError> apply_timer_slack(std::optional<uint64_t> slack_ns)
{
    if (!slack_ns) {
        return {};
    }
#if defined(__linux__)
    if (prctl(PR_SET_TIMERSLACK, static_cast<unsigned long>(*slack_ns), 0UL, 0UL, 0UL) != 0) {
        return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kTimerSlackUnavailable, errno));
    }
    return {};
#else
    return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kTimerSlackUnavailable, ENOTSUP));
#endif
}

/**
 * @brief 为忙轮询线程按绑核方式认领并绑定一个核（kBind 或 kAuto）
 * @param config 忙轮询配置
 * @param avoid 调用方自己的调度器绑定的核
 * @return 绑定守卫；析构时在本线程恢复原亲和性并释放认领
 */
std::expected<utils::CpuAffinityGuard, TimerSchedulerError>
bind_timer_cpu(const TimerSchedulerConfig& config, std::span<const unsigned> avoid)
{
    using Topology = std::expected<std::vector<unsigned>, std::error_code>;
    const bool fixed = config.cpu_policy == TimerSchedulerCpuPolicy::kBind;
    // 只读取本次选择真正用到的拓扑。
    const Topology isolated = config.require_isolated_cpu ? utils::CPU::isolated_cpus()
                                                          : Topology(std::vector<unsigned>{});
    const Topology allowed = !fixed && !config.require_isolated_cpu
        ? utils::CPU::cpu_affinity()
        : Topology(std::vector<unsigned>{});
    const auto candidates = detail::timer_cpu_candidates(config, isolated, allowed, avoid);
    if (!candidates) {
        return std::unexpected(candidates.error());
    }

    auto claimed = fixed ? utils::CPU::claim_and_bind(*config.cpu)
                         : utils::CPU::claim_first_available(*candidates, true);
    if (claimed) {
        return std::move(*claimed);
    }
    const std::error_code error = claimed.error();
    if (error == std::errc::device_or_resource_busy) {
        return std::unexpected(TimerSchedulerError(
            fixed ? TimerSchedulerErrorCode::kCpuBusy : TimerSchedulerErrorCode::kNoCpuAvailable,
            error.value()));
    }
    if (!fixed && error == std::errc::invalid_argument) {
        // 候选核都不在进程允许运行的核里。
        return std::unexpected(
            TimerSchedulerError(TimerSchedulerErrorCode::kNoCpuAvailable, error.value()));
    }
    return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kCpuBindFailed, error.value()));
}

/**
 * @brief 配置是否自相矛盾或超出范围
 * @details 阻塞模式只按 steady_clock 等待、不绑核，因此计数器时钟与 kBind（必须带 cpu）按配置错误
 *          拒绝；阻塞模式下的其他绑核方式不生效，不做拒绝。
 */
bool invalid_config(const TimerSchedulerConfig& config) noexcept
{
    if (config.tick_ns == 0) {
        return true;
    }
    if (config.timer_slack_ns && (*config.timer_slack_ns == 0 || *config.timer_slack_ns > kMaxTimerSlackNs)) {
        return true;
    }
    // 绑核必须给出核；其他方式不能给出核。
    const bool fixed = config.cpu_policy == TimerSchedulerCpuPolicy::kBind;
    if (fixed != config.cpu.has_value()) {
        return true;
    }
    return config.mode == TimerSchedulerMode::kBlocking &&
           (config.clock_source != TimerClockSource::kSteady || fixed);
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
    m_stopFlag.store(false, std::memory_order_release);
    m_wake_seq.store(0, std::memory_order_release);
    m_planned_wake_ns.store(kAwake, std::memory_order_relaxed);

    auto cleanup_thread = [this]() noexcept {
        if (!m_thread.joinable()) {
            return;
        }
        m_stopFlag.store(true, std::memory_order_release);
        m_wake_seq.fetch_or(1u, std::memory_order_release);
#if defined(__linux__)
        timer_futex_wake(m_wake_seq, INT_MAX);
#else
        m_wake_sem.signal();
#endif
        m_thread.join();
    };

    std::expected<void, TimerSchedulerError> started;
    try {
        std::promise<std::expected<void, TimerSchedulerError>> thread_ready;
        auto ready = thread_ready.get_future();
        m_thread = std::thread([this, effective,
                                avoid = std::vector<unsigned>(avoid_cpus.begin(), avoid_cpus.end()),
                                thread_ready = std::move(thread_ready)]() mutable {
            if (const auto slack = apply_timer_slack(effective.timer_slack_ns); !slack) {
                thread_ready.set_value(std::unexpected(slack.error()));
                return;
            }
            if (effective.mode == TimerSchedulerMode::kBlocking) {
                thread_ready.set_value({});
                timer_loop();
            } else {
                run_busy_poll(effective, std::move(avoid),
                              [&thread_ready](std::expected<void, TimerSchedulerError> result) {
                                  thread_ready.set_value(result);
                              });
            }
        });
        started = ready.get();
    } catch (const std::system_error& ex) {
        cleanup_thread();
        const int err = ex.code().value() != 0 ? ex.code().value() : EAGAIN;
        return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kCpuBindFailed, err));
    } catch (const std::bad_alloc&) {
        cleanup_thread();
        return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kCpuBindFailed, ENOMEM));
    } catch (...) {
        cleanup_thread();
        return std::unexpected(TimerSchedulerError(TimerSchedulerErrorCode::kCpuBindFailed, EAGAIN));
    }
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
    m_stopFlag.store(true, std::memory_order_release);
    m_wake_seq.fetch_or(1u, std::memory_order_release);
#if defined(__linux__)
    timer_futex_wake(m_wake_seq, INT_MAX);
#else
    m_wake_sem.signal();
#endif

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
    const uint32_t prev = m_wake_seq.fetch_or(1u, std::memory_order_release);
    if ((prev & 1u) == 0u) {
#if defined(__linux__)
        timer_futex_wake(m_wake_seq, 1);
#else
        m_wake_sem.signal();
#endif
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
    while (!m_stopFlag.load(std::memory_order_acquire)) {
        uint32_t cur = m_wake_seq.load(std::memory_order_relaxed);
        uint32_t expected_seq = 0;
        do {
            expected_seq = ((cur >> 1) + 1u) << 1;
        } while (!m_wake_seq.compare_exchange_weak(
            cur, expected_seq, std::memory_order_acq_rel, std::memory_order_relaxed));

        m_timerManager.tick();
        const uint64_t wake_ns = next_wake_ns();

        // 先发布计划唤醒时刻，再检查待处理队列与唤醒计数；与 wake_if_earlier() 的“入队 → 比较”配对。
        m_planned_wake_ns.store(wake_ns, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (m_timerManager.pending_size() == 0 &&
            !m_stopFlag.load(std::memory_order_acquire) &&
            m_wake_seq.load(std::memory_order_acquire) == expected_seq) {
#if defined(__linux__)
            timer_futex_wait_until_steady(
                m_wake_seq, expected_seq, wake_ns, wake_ns != kNoDeadline);
#else
            if (wake_ns == kNoDeadline) {
                m_wake_sem.wait();
            } else {
                const std::chrono::steady_clock::time_point deadline{
                    std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                        std::chrono::nanoseconds(wake_ns))};
                const bool acquired = m_wake_sem.wait_until(deadline);
                if (!acquired && m_stopFlag.load(std::memory_order_acquire)) {
                    m_planned_wake_ns.store(kAwake, std::memory_order_relaxed);
                    break;
                }
            }
#endif
        }
        m_planned_wake_ns.store(kAwake, std::memory_order_relaxed);
    }

    // 退出前最后处理一次
    m_timerManager.tick();
}

template <typename Report>
void TimerScheduler::run_busy_poll(const TimerSchedulerConfig& config,
                                   std::vector<unsigned> avoid_cpus, Report&& report)
{
    // 守卫在本线程析构，恢复原亲和性并释放认领；不绑核时没有守卫，线程由内核调度。
    std::optional<utils::CpuAffinityGuard> guard;
    if (config.cpu_policy != TimerSchedulerCpuPolicy::kUnbound) {
        auto bound = bind_timer_cpu(config, avoid_cpus);
        if (!bound) {
            report(std::unexpected(bound.error()));
            return;
        }
        guard.emplace(std::move(*bound));
    }
    const std::optional<unsigned> cpu = guard ? guard->claimed_cpu() : std::nullopt;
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
