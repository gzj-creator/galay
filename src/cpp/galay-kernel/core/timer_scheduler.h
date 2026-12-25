/**
 * @file timer_scheduler.h
 * @brief 全局定时轮调度器
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 提供全局的定时轮线程，用于处理 ParallelScheduler 的定时任务和跨线程提交的定时器。
 * IOScheduler 的 IO 超时仍由各自的定时轮处理。
 *
 * 使用方式：
 * @code
 * // 启动全局定时轮（程序初始化时）；Runtime::start() 会自动完成
 * if (auto started = TimerScheduler::get_instance()->start(); !started) {
 *     // started.error().message()
 * }
 *
 * // 添加定时器
 * auto timer = std::make_shared<CBTimer>(100ms, []() {
 *     // 超时回调
 * });
 * TimerScheduler::get_instance()->add_timer(timer);
 *
 * // 停止（程序退出时）
 * TimerScheduler::get_instance()->stop();
 * @endcode
 */

#ifndef GALAY_KERNEL_TIMER_SCHEDULER_H
#define GALAY_KERNEL_TIMER_SCHEDULER_H

#include "../common/kernel_config.h"
#include "../common/timer_manager_mt.hpp"
#include <array>
#include <thread>
#include <atomic>
#include <cstdint>
#include <expected>
#include <mutex>
#include <optional>
#include <semaphore>
#include <span>
#include <string_view>
#include <system_error>
#include <vector>

namespace galay::kernel
{

namespace detail {

// The wake sequence can advance without a wait. Account for the semaphore
// token independently and clear it only after the timer thread acquires it.
class TimerWakeSemaphore {
public:
    void signal() noexcept {
        if (!m_pending.exchange(true, std::memory_order_acq_rel)) {
            m_semaphore.release();
        }
    }

    void wait() noexcept {
        m_semaphore.acquire();
        m_pending.store(false, std::memory_order_release);
    }

    bool wait_until(std::chrono::steady_clock::time_point deadline) noexcept {
        if (!m_semaphore.try_acquire_until(deadline)) {
            return false;
        }
        m_pending.store(false, std::memory_order_release);
        return true;
    }

private:
    std::binary_semaphore m_semaphore{0};
    std::atomic<bool> m_pending{false};
};

} // namespace detail

/** @brief TimerScheduler 线程的等待方式。 */
enum class TimerSchedulerMode : uint8_t {
    kBlocking,  ///< 阻塞到下一事件，空闲不占 CPU（默认）
    kBusyPoll,  ///< 独占一个核忙轮询：回调延迟最低，持续占满该核
};

/** @brief 忙轮询判断是否到达下一事件时读取的时钟。 */
enum class TimerClockSource : uint8_t {
    kSteady,      ///< std::chrono::steady_clock（默认）
    kCpuCounter,  ///< x86 TSC 或 AArch64 CNTVCT_EL0；x86 要求 invariant TSC，不满足时启动失败
};

/** @brief 忙轮询线程的绑核方式。 */
enum class TimerSchedulerCpuPolicy : uint8_t {
    kBind,     ///< 绑核：独占 TimerSchedulerConfig::cpu 指定的核
    kAuto,     ///< 自动绑核：在候选核中认领第一个可用的物理核（默认）
    kUnbound,  ///< 不绑核：不认领核、不修改亲和性，线程由内核调度到任意核上运行
};

/**
 * @brief TimerScheduler 的启动配置
 * @details 进程内只有一个 TimerScheduler：第一次启动的配置生效，之后以不同配置启动返回
 *          TimerSchedulerErrorCode::kConfigConflict，不传配置则沿用。是否到期始终按 steady_clock
 *          裁决，CPU 计数器只决定忙轮询何时去检查，因此不会提前触发。
 */
struct TimerSchedulerConfig {
    TimerSchedulerMode mode = TimerSchedulerMode::kBlocking;  ///< 等待方式
    TimerClockSource clock_source = TimerClockSource::kSteady;  ///< 只用于忙轮询
    uint64_t tick_ns = GALAY_KERNEL_TIMER_SCHEDULER_TICK_NS;  ///< 时间轮 tick（纳秒），必须大于 0
    /**
     * @brief 忙轮询的绑核方式，阻塞模式下不生效
     * @details kBind 必须同时给出 cpu；kAuto 与 kUnbound 不能给出 cpu。
     */
    TimerSchedulerCpuPolicy cpu_policy = TimerSchedulerCpuPolicy::kAuto;
    /**
     * @brief kBind 指定的核
     * @details kAuto 下候选核在 require_isolated_cpu 为 true 时是 isolcpus 列表，否则是进程允许运行的全部核；
     *          自动选择时同一物理核只取最小的逻辑 CPU，并避开调用方自己的调度器绑定的核。
     */
    std::optional<unsigned> cpu;
    /// kBind 与 kAuto 有效：候选核必须在 isolcpus 列表中；容器内看不到 isolcpus 时关闭。kUnbound 忽略。
    bool require_isolated_cpu = true;
    /**
     * @brief 定时器线程的 timer slack（纳秒，仅 Linux）
     * @details 内核对普通线程的超时等待默认允许晚 50µs 才醒，以便合并唤醒；设置后改为指定值，
     *          较小的值降低晚触发、增加唤醒次数。为空保持内核默认。非 Linux 设置则启动失败。
     *          有效范围为 1 到 1e9 纳秒。
     */
    std::optional<uint64_t> timer_slack_ns;

    bool operator==(const TimerSchedulerConfig&) const = default;
};

/** @brief TimerScheduler 启动失败的原因。 */
enum class TimerSchedulerErrorCode : uint8_t {
    kConfigConflict,    ///< 已按另一份配置运行
    kInvalidConfig,     ///< tick 为 0；绑核方式与 cpu 不匹配；阻塞模式下设置了 CPU 计数器或绑核方式；timer slack 超出范围
    kClockUnavailable,  ///< CPU 计数器不可用：平台不支持、无用户态读取权限，或 x86 不具备 invariant TSC
    kCpuNotIsolated,    ///< 指定的核不在 isolcpus 列表中
    kCpuBusy,           ///< 指定的核已被进程内其他组件认领，或已绑定调用方自己的调度器
    kNoCpuAvailable,    ///< 自动选择时没有可认领的候选核
    kCpuBindFailed,     ///< 读取 CPU 拓扑或绑核失败，含平台不支持绑核（macOS）
    kTimerSlackUnavailable,  ///< 无法设置定时器线程的 timer slack：非 Linux 平台，或内核拒绝
};

/**
 * @brief TimerScheduler 启动错误：错误类别加上触发它的系统错误码
 */
class TimerSchedulerError
{
public:
    explicit TimerSchedulerError(TimerSchedulerErrorCode code, int system_code = 0) noexcept
        : m_code(code)
        , m_system_code(system_code)
    {
    }

    /**
     * @brief 错误类别
     * @return 启动失败的原因
     */
    TimerSchedulerErrorCode code() const noexcept { return m_code; }

    /**
     * @brief 触发错误的系统错误码（errno），没有时为 0
     * @return generic_category 下的错误码值
     */
    int system_code() const noexcept { return m_system_code; }

    /**
     * @brief 错误类别的说明文字
     * @return 静态字符串
     */
    std::string_view message() const noexcept
    {
        static constexpr std::array<std::string_view,
                                    static_cast<size_t>(TimerSchedulerErrorCode::kTimerSlackUnavailable) + 1>
            kMessages = {{
                "timer scheduler is already running with a different configuration",
                "invalid timer scheduler configuration",
                "cpu counter clock is unavailable or not invariant",
                "timer cpu is not in the isolated cpu list",
                "timer cpu is already claimed or used by the caller's schedulers",
                "no cpu is available for the busy-poll timer thread",
                "failed to query cpu topology or bind the timer thread",
                "timer slack cannot be set on this platform or thread",
            }};
        const auto index = static_cast<size_t>(m_code);
        return index < kMessages.size() ? kMessages[index] : "unknown timer scheduler error";
    }

    bool operator==(const TimerSchedulerError&) const = default;

private:
    TimerSchedulerErrorCode m_code;
    int m_system_code;
};

namespace detail {

/**
 * @brief 计算忙轮询线程的候选核
 * @param config 忙轮询配置
 * @param isolated isolcpus 列表；只在 require_isolated_cpu 为 true 时使用
 * @param allowed 进程允许运行的核；只在自动选择且不要求隔离核时使用
 * @param avoid 调用方自己的调度器绑定的核
 * @return 指定核时为只含该核的列表；自动选择时为升序、去掉 avoid 后的候选列表
 * @details 只做选择，不读 sysfs、不认领、不绑核，便于注入各种拓扑测试错误路径。
 */
std::expected<std::vector<unsigned>, TimerSchedulerError>
timer_cpu_candidates(const TimerSchedulerConfig& config,
                     const std::expected<std::vector<unsigned>, std::error_code>& isolated,
                     const std::expected<std::vector<unsigned>, std::error_code>& allowed,
                     std::span<const unsigned> avoid);

} // namespace detail

/**
 * @brief 全局定时轮调度器（单例）
 *
 * @details 独立线程运行定时轮，用于处理非 IO 相关的定时任务。
 * 特点：
 * - 单例模式，全局唯一；第一次启动的配置生效
 * - 阻塞模式：等到下一个到期槽位或非空级联点的 tick 边界；时间轮非空时单次等待不超过
 *   GALAY_KERNEL_TIMER_SCHEDULER_WAIT_MAX_MS，为空时不唤醒；新定时器早于计划唤醒时刻时才唤醒线程
 * - 忙轮询模式：独占并绑定一个核，循环检查待处理队列和下一事件，不做系统调用
 * - 回调型定时器（CBTimer）直接在定时器线程上执行，回调必须很短，否则推迟后续定时器
 */
class TimerScheduler
{
public:
    /**
     * @brief 获取单例实例
     * @return 全局定时轮调度器指针
     */
    static TimerScheduler* get_instance();

    // 禁止拷贝和移动
    TimerScheduler(const TimerScheduler&) = delete;
    TimerScheduler& operator=(const TimerScheduler&) = delete;
    TimerScheduler(TimerScheduler&&) = delete;
    TimerScheduler& operator=(TimerScheduler&&) = delete;

    /**
     * @brief 获取定时轮使用权，首个使用者按配置启动线程
     * @param config 启动配置；为空时沿用正在运行的配置，未运行时使用默认配置
     * @param avoid_cpus 忙轮询自动选核时避开的核，通常是调用方自己的调度器绑定的核；
     *                   指定核落在其中时返回 kCpuBusy
     * @return 成功时调用方持有一份使用权；失败时不持有，不需要调用 stop()
     * @note 成功的每次调用必须与 stop() 配对，在控制线程调用。已在运行时以不同配置启动
     *       返回 kConfigConflict。
     */
    [[nodiscard]] std::expected<void, TimerSchedulerError>
    start(const std::optional<TimerSchedulerConfig>& config = std::nullopt,
          std::span<const unsigned> avoid_cpus = {});

    /**
     * @brief 释放定时轮使用权，最后一个使用者停止线程
     * @return 无返回值
     * @note 在控制线程调用
     */
    void stop();

    /**
     * @brief 添加定时器（线程安全，无锁）
     * @param timer 定时器共享指针
     * @return true 添加成功，false 添加失败
     */
    bool add_timer(Timer::ptr timer);

    /**
     * @brief 批量添加定时器（线程安全，无锁）
     * @param timers 定时器列表
     * @return 成功添加的数量
     */
    size_t add_timer_batch(const std::vector<Timer::ptr>& timers);

    /**
     * @brief 检查是否正在运行
     * @return true 正在运行
     */
    bool is_running() const { return m_running.load(std::memory_order_acquire); }

    /**
     * @brief 获取定时轮 tick 间隔（纳秒）
     * @return tick 间隔
     */
    uint64_t tick_duration() const { return m_timerManager.during(); }

    /**
     * @brief 获取定时器总数（近似值）
     * @return 当前时间轮中挂起的定时器数量近似值
     */
    size_t size() const { return m_timerManager.size(); }

    /**
     * @brief 忙轮询线程绑定的核
     * @return 运行在忙轮询模式时返回绑定的核，否则为空
     */
    std::optional<unsigned> bound_cpu() const noexcept
    {
        const int32_t cpu = m_bound_cpu.load(std::memory_order_acquire);
        return cpu < 0 ? std::nullopt : std::optional<unsigned>(static_cast<unsigned>(cpu));
    }

private:
    /**
     * @brief 构造单例对象
     * @note 只能通过 get_instance() 获取实例
     */
    TimerScheduler();

    /**
     * @brief 析构单例对象
     * @note 销毁前应先调用 stop() 停止后台线程
     */
    ~TimerScheduler();

    /**
     * @brief 阻塞模式的定时轮线程主循环
     * @return 无返回值
     */
    void timer_loop();

    /**
     * @brief 忙轮询模式的定时轮线程主循环
     * @param clock 判断下一事件是否到达的时钟
     * @return 无返回值
     */
    template <typename Clock>
    void busy_poll_loop(const Clock& clock);

    /**
     * @brief 忙轮询线程：绑核、准备时钟后进入循环
     * @param config 本次启动的配置
     * @param avoid_cpus 自动选核时避开的核
     * @param report 线程就绪或失败时调用一次
     * @return 无返回值
     */
    template <typename Report>
    void run_busy_poll(const TimerSchedulerConfig& config, std::vector<unsigned> avoid_cpus,
                       Report&& report);

    /**
     * @brief 下一次需要处理的时刻（steady-clock 纳秒）
     * @return 时间轮非空时取下一事件与等待上限的较早者；为空时为 kNoDeadline
     */
    uint64_t next_wake_ns() const noexcept;

private:
    /**
     * @brief 截止时刻早于定时器线程的计划唤醒时刻时唤醒它
     * @param deadline_ns 新定时器的截止时刻（steady-clock 纳秒）
     * @return 无返回值
     * @note 必须在定时器入队之后调用。
     */
    void wake_if_earlier(uint64_t deadline_ns) noexcept;

    /** 定时器线程正在处理、不需要提交方唤醒时的计划唤醒时刻。 */
    static constexpr uint64_t kAwake = 0;
    /** 时间轮为空、无限期等待时的计划唤醒时刻。 */
    static constexpr uint64_t kNoDeadline = UINT64_MAX;

    // Runtime lifecycle calls already join worker threads; serialize only that path.
    std::mutex m_lifecycle_mutex;
    size_t m_users = 0;
    TimerSchedulerConfig m_config;                  ///< 当前生效的配置；受 m_lifecycle_mutex 保护
    std::atomic<int32_t> m_bound_cpu{-1};           ///< 忙轮询线程绑定的核，-1 表示未绑定
    std::thread m_thread;                           ///< 定时轮线程
    ThreadSafeTimerManager m_timerManager{GALAY_KERNEL_TIMER_SCHEDULER_TICK_NS};  ///< 线程安全定时轮管理器
    std::atomic<uint32_t> m_wake_seq{0};            ///< 低位为待唤醒合并标志，高 31 位为唤醒代数
#if !defined(__linux__)
    detail::TimerWakeSemaphore m_wake_sem;
#endif
    std::atomic<uint64_t> m_planned_wake_ns{kAwake}; ///< 定时器线程计划醒来的 steady-clock 纳秒
    std::atomic<bool> m_running{false};             ///< 运行状态
    std::atomic<bool> m_stopFlag{false};            ///< 停止标志
};

namespace detail {
bool add_timer_cross_thread_fallback(Timer::ptr timer);
} // namespace detail

} // namespace galay::kernel

#endif // GALAY_KERNEL_TIMER_SCHEDULER_H
