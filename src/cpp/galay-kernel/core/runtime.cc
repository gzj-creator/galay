/**
 * @file runtime.cc
 * @brief 运行时调度器管理实现
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 实现 Runtime 生命周期管理、默认调度器创建、亲和性配置以及
 * 线程局部 RuntimeHandle 访问器。
 */

#include "runtime.h"
#include "timer_scheduler.h"
#include "../common/log_macro.h"
#include <thread>

#if defined(__APPLE__) || defined(__FreeBSD__)
#include "kqueue_scheduler.h"
using DefaultIOScheduler = galay::kernel::KqueueScheduler;
#elif defined(__linux__)
#ifdef USE_IOURING
#include "uring_scheduler.h"
using DefaultIOScheduler = galay::kernel::IOUringScheduler;
#else
#include "epoll_scheduler.h"
using DefaultIOScheduler = galay::kernel::EpollScheduler;
#endif
#endif

namespace galay::kernel
{

Runtime::Runtime(const RuntimeConfig& config)
    : m_config(config)
{
}

Runtime::~Runtime()
{
    stop();
}

std::expected<void, RuntimeError> Runtime::start()
{
    const auto self_tid = std::this_thread::get_id();
    for (;;) {
        LifecycleState state = m_lifecycle_state.load(std::memory_order_acquire);
        if (state == LifecycleState::kRunning) {
            return {};
        }
        if (state == LifecycleState::kStarting || state == LifecycleState::kStopping) {
            if (m_transition_thread.load(std::memory_order_acquire) == self_tid) {
                return {};
            }
            std::this_thread::yield();
            continue;
        }
        if (m_lifecycle_state.compare_exchange_weak(
                state,
                LifecycleState::kStarting,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            m_transition_thread.store(self_tid, std::memory_order_release);
            break;
        }
    }

    auto fail_start = [this](RuntimeError err) -> std::expected<void, RuntimeError> {
        m_transition_thread.store(std::thread::id{}, std::memory_order_release);
        m_lifecycle_state.store(LifecycleState::kStopped, std::memory_order_release);
        return std::unexpected(err);
    };

    if (m_config.io_timer_tick_ns == 0) {
        return fail_start(RuntimeError(RuntimeErrorCode::kInvalidConfig));
    }

    try {
        if (m_io_schedulers.empty() && m_parallel_schedulers.empty()) {
            create_default_schedulers();
        }

        auto blocking_started = m_blockingExecutor.start();
        if (!blocking_started.has_value()) {
            return fail_start(RuntimeError(RuntimeErrorCode::kSchedulerStartFailed));
        }

        apply_affinity_config();
        const std::vector<unsigned> scheduler_cpus = scheduler_affinity_cpus();
        auto timer_started =
            TimerScheduler::get_instance()->start(m_config.timer_scheduler, scheduler_cpus);
        if (!timer_started) {
            m_blockingExecutor.stop();
            return fail_start(
                RuntimeError(RuntimeErrorCode::kTimerSchedulerStartFailed, timer_started.error()));
        }
        m_timer_scheduler_acquired = true;
        for (auto& scheduler : m_io_schedulers) {
            auto started = scheduler->start();
            if (!started.has_value()) {
                stop_started_components();
                return fail_start(RuntimeError(RuntimeErrorCode::kSchedulerStartFailed));
            }
        }
        for (auto& scheduler : m_parallel_schedulers) {
            auto started = scheduler->start();
            if (!started.has_value()) {
                stop_started_components();
                return fail_start(RuntimeError(RuntimeErrorCode::kSchedulerStartFailed));
            }
        }
    } catch (...) {
        stop_started_components();
        return fail_start(RuntimeError(RuntimeErrorCode::kSchedulerStartFailed));
    }

    m_transition_thread.store(std::thread::id{}, std::memory_order_release);
    m_lifecycle_state.store(LifecycleState::kRunning, std::memory_order_release);
    return {};
}

void Runtime::stop_started_components() noexcept
{
    // 在 scheduler 仍存活时排空阻塞任务，避免停机期间丢失完成唤醒。
    m_blockingExecutor.stop();

    for (auto it = m_parallel_schedulers.rbegin(); it != m_parallel_schedulers.rend(); ++it) {
        (*it)->stop();
    }
    for (auto it = m_io_schedulers.rbegin(); it != m_io_schedulers.rend(); ++it) {
        (*it)->stop();
    }
    if (m_timer_scheduler_acquired) {
        m_timer_scheduler_acquired = false;
        TimerScheduler::get_instance()->stop();
    }
}

void Runtime::stop()
{
    const auto self_tid = std::this_thread::get_id();
    for (;;) {
        LifecycleState state = m_lifecycle_state.load(std::memory_order_acquire);
        if (state == LifecycleState::kStopped) {
            return;
        }
        if (state == LifecycleState::kStarting || state == LifecycleState::kStopping) {
            if (m_transition_thread.load(std::memory_order_acquire) == self_tid) {
                return;
            }
            std::this_thread::yield();
            continue;
        }
        if (m_lifecycle_state.compare_exchange_weak(
                state,
                LifecycleState::kStopping,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            m_transition_thread.store(self_tid, std::memory_order_release);
            break;
        }
    }

    stop_started_components();
    m_transition_thread.store(std::thread::id{}, std::memory_order_release);
    m_lifecycle_state.store(LifecycleState::kStopped, std::memory_order_release);
}

std::vector<unsigned> Runtime::scheduler_affinity_cpus() const
{
    std::vector<unsigned> cpus;
    for (const auto& scheduler : m_io_schedulers) {
        if (const auto cpu = scheduler->affinity()) {
            cpus.push_back(*cpu);
        }
    }
    for (const auto& scheduler : m_parallel_schedulers) {
        if (const auto cpu = scheduler->affinity()) {
            cpus.push_back(*cpu);
        }
    }
    return cpus;
}

RuntimeHandle Runtime::handle() noexcept
{
    return RuntimeHandle(this);
}

IOScheduler* Runtime::get_io_scheduler(size_t index)
{
    return index < m_io_schedulers.size() ? m_io_schedulers[index].get() : nullptr;
}

ParallelScheduler* Runtime::get_parallel_scheduler(size_t index)
{
    return index < m_parallel_schedulers.size() ? m_parallel_schedulers[index].get() : nullptr;
}

IOScheduler* Runtime::get_next_io_scheduler()
{
    if (m_io_schedulers.empty()) {
        return nullptr;
    }
    return m_io_schedulers[m_io_index.fetch_add(1, std::memory_order_relaxed) % m_io_schedulers.size()].get();
}

ParallelScheduler* Runtime::get_next_parallel_scheduler()
{
    if (m_parallel_schedulers.empty()) {
        return nullptr;
    }
    return m_parallel_schedulers[m_parallel_index.fetch_add(1, std::memory_order_relaxed) % m_parallel_schedulers.size()].get();
}

std::expected<void, RuntimeError> Runtime::ensure_started()
{
    if (!is_running()) {
        return start();
    }
    return {};
}

std::expected<IOScheduler*, RuntimeError> Runtime::acquire_io_scheduler()
{
    auto started = ensure_started();
    if (!started.has_value()) {
        return std::unexpected(started.error());
    }
    return get_next_io_scheduler();
}

std::expected<ParallelScheduler*, RuntimeError> Runtime::acquire_parallel_scheduler()
{
    auto started = ensure_started();
    if (!started.has_value()) {
        return std::unexpected(started.error());
    }
    return get_next_parallel_scheduler();
}

void Runtime::bind_task_to_runtime(const TaskRef& task, Scheduler* scheduler)
{
    detail::set_task_runtime(task, this);
    detail::set_task_scheduler(task, scheduler);
}

RuntimeError Runtime::map_task_result_error(const detail::TaskResultError& error) noexcept
{
    if (error.code() == detail::TaskResultErrorCode::kTaskException) {
        return RuntimeError(RuntimeErrorCode::kTaskException);
    }
    if (error.code() == detail::TaskResultErrorCode::kResumeFailed) {
        return RuntimeError(RuntimeErrorCode::kResumeFailed);
    }
    return RuntimeError(RuntimeErrorCode::kSubmitFailed);
}

std::expected<RuntimeHandle, RuntimeError> RuntimeHandle::current()
{
    auto* runtime = detail::current_runtime();
    if (runtime == nullptr) {
        return std::unexpected(RuntimeError(RuntimeErrorCode::kNoCurrentRuntime));
    }
    return RuntimeHandle(runtime);
}

std::optional<RuntimeHandle> RuntimeHandle::try_current()
{
    if (auto* runtime = detail::current_runtime()) {
        return RuntimeHandle(runtime);
    }
    return std::nullopt;
}

size_t Runtime::get_cpu_count()
{
    size_t count = std::thread::hardware_concurrency();
    return count > 0 ? count : 4;
}

void Runtime::create_default_schedulers()
{
    size_t cpu = get_cpu_count();
    const size_t ioCount = m_config.io_scheduler_count == GALAY_RUNTIME_SCHEDULER_COUNT_AUTO
        ? cpu
        : m_config.io_scheduler_count;
    const size_t parallelCount = m_config.parallel_scheduler_count == GALAY_RUNTIME_SCHEDULER_COUNT_AUTO
        ? cpu
        : m_config.parallel_scheduler_count;

    for (size_t i = 0; i < ioCount; ++i) {
        auto scheduler = std::make_unique<DefaultIOScheduler>();
        // 替换只能在启动前进行；调度器创建后、首次 start 前完成。
        scheduler->replace_timer_manager(TimingWheelTimerManager(m_config.io_timer_tick_ns));
        m_io_schedulers.push_back(std::move(scheduler));
    }
    for (size_t i = 0; i < parallelCount; ++i) {
        m_parallel_schedulers.push_back(std::make_unique<ParallelScheduler>());
    }
}

void Runtime::apply_affinity_config()
{
    const auto& affinity = m_config.affinity;
    if (affinity.mode == RuntimeAffinityConfig::Mode::None) {
        return;
    }

    const uint32_t cpuCount = static_cast<uint32_t>(get_cpu_count());

    if (affinity.mode == RuntimeAffinityConfig::Mode::Sequential) {
        uint32_t cpu = 0;
        for (size_t i = 0; i < affinity.seq_io_count && i < m_io_schedulers.size(); ++i) {
            const uint32_t target_cpu = cpu % cpuCount;
            if (!m_io_schedulers[i]->set_affinity(target_cpu)) {
                GALAY_KERNEL_LOG_WARN("[runtime] [affinity]",
                                      "io scheduler {} set_affinity cpu={} failed",
                                      i, target_cpu);
            }
            ++cpu;
        }
        for (size_t i = 0; i < affinity.seq_parallel_count && i < m_parallel_schedulers.size(); ++i) {
            const uint32_t target_cpu = cpu % cpuCount;
            if (!m_parallel_schedulers[i]->set_affinity(target_cpu)) {
                GALAY_KERNEL_LOG_WARN("[runtime] [affinity]",
                                      "parallel scheduler {} set_affinity cpu={} failed",
                                      i, target_cpu);
            }
            ++cpu;
        }
        return;
    }

    if (affinity.custom_io_cpus.size() != m_io_schedulers.size() ||
        affinity.custom_parallel_cpus.size() != m_parallel_schedulers.size()) {
        return;
    }

    for (size_t i = 0; i < m_io_schedulers.size(); ++i) {
        const uint32_t target_cpu = affinity.custom_io_cpus[i];
        if (!m_io_schedulers[i]->set_affinity(target_cpu)) {
            GALAY_KERNEL_LOG_WARN("[runtime] [affinity]",
                                  "io scheduler {} set_affinity cpu={} failed",
                                  i, target_cpu);
        }
    }
    for (size_t i = 0; i < m_parallel_schedulers.size(); ++i) {
        const uint32_t target_cpu = affinity.custom_parallel_cpus[i];
        if (!m_parallel_schedulers[i]->set_affinity(target_cpu)) {
            GALAY_KERNEL_LOG_WARN("[runtime] [affinity]",
                                  "parallel scheduler {} set_affinity cpu={} failed",
                                  i, target_cpu);
        }
    }
}

} // namespace galay::kernel
