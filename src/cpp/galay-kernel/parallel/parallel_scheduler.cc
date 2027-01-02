/**
 * @file parallel_scheduler.cc
 * @brief 计算密集型任务调度器实现
 * @author galay-kernel
 * @version 2.0.0
 *
 * @details 实现单线程 ParallelScheduler，使用无锁队列与统一原子等待序列（futex/ulock）
 * 在专用工作线程上零延迟响应任务提交、同步工作项和跨线程恢复请求（空闲 0 Hz 轮询）。
 */

#include "parallel_scheduler.h"

namespace galay::kernel
{

ParallelScheduler::ParallelScheduler()
{
    m_resumeQueue.close();
}

ParallelScheduler::~ParallelScheduler()
{
    stop();
}

std::expected<void, IOError> ParallelScheduler::start_impl()
{
    std::lock_guard<std::mutex> lock(m_lifecycle_mutex);
    if (m_running.load(std::memory_order_acquire)) {
        return {};  // 已经在运行
    }

    // 不指定配置：沿用正在运行的 TimerScheduler，未运行时以默认阻塞模式启动。
    if (const auto timer_started = TimerScheduler::get_instance()->start(); !timer_started) {
        return std::unexpected(
            IOError(kNotReady, static_cast<uint32_t>(timer_started.error().system_code())));
    }

    if (!m_resumeQueue.reopen()) {
        TimerScheduler::get_instance()->stop();
        return std::unexpected(IOError(kNotReady, 0));
    }

    m_worker_active.store(false, std::memory_order_relaxed);
    m_running.store(true, std::memory_order_release);
    const uint32_t expected_gen = m_worker_start_gen.load(std::memory_order_relaxed);
    try {
        m_thread = std::thread([this]() {
            detail::SchedulerThreadScope scheduler_thread_scope(this);
            m_threadId = std::this_thread::get_id();
            m_worker_active.store(true, std::memory_order_release);
            m_worker_start_gen.fetch_add(1, std::memory_order_release);
            m_worker_start_gen.notify_one();
            (void)apply_configured_affinity();
            worker_loop();
            m_worker_active.store(false, std::memory_order_release);
        });
    } catch (...) {
        m_running.store(false, std::memory_order_release);
        m_resumeQueue.close();
        TimerScheduler::get_instance()->stop();
        return std::unexpected(IOError(kNotReady, ENOMEM));
    }
    m_worker_start_gen.wait(expected_gen, std::memory_order_acquire);
    return {};
}

void ParallelScheduler::stop_impl()
{
    std::lock_guard<std::mutex> lock(m_lifecycle_mutex);
    if (!m_running.exchange(false, std::memory_order_acq_rel)) {
        return;  // 已经停止
    }
    m_resumeQueue.close();

    notify_worker();

    if (m_thread.joinable()) {
        m_thread.join();
    }
    m_sleeping.store(false, std::memory_order_relaxed);
    TimerScheduler::get_instance()->stop();
}

bool ParallelScheduler::schedule_work(ParallelWorkItem work) noexcept
{
    if (!work.valid()) {
        return false;
    }

    m_submission_count.fetch_add(1, std::memory_order_acq_rel);
    const bool owner_worker = detail::current_scheduler() == this &&
        m_worker_active.load(std::memory_order_acquire);
    if (!m_running.load(std::memory_order_acquire) && !owner_worker) {
        m_submission_count.fetch_sub(1, std::memory_order_release);
        return false;
    }

    const bool accepted = m_workQueue.enqueue(std::move(work));
    m_submission_count.fetch_sub(1, std::memory_order_release);
    if (accepted && !owner_worker) {
        notify_worker();
    }
    return accepted;
}

void ParallelScheduler::worker_loop()
{
    ParallelTask task;
    ParallelWorkItem work;

    while (m_running.load(std::memory_order_acquire)) {
        drain_resume_queue();
        if (m_queue.try_dequeue(task)) {
            Scheduler::resume(task.task);
            continue;
        }
        if (m_workQueue.try_dequeue(work)) {
            work.run(work.context, work.index);
            work.reset();
            continue;
        }
        if (!m_resumeQueue.empty()) {
            continue;
        }

        const uint32_t observed_seq = m_wake_seq.load(std::memory_order_acquire);
        m_sleeping.store(true, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (!m_running.load(std::memory_order_acquire) || !m_resumeQueue.empty()) {
            m_sleeping.store(false, std::memory_order_relaxed);
            continue;
        }
        if (m_queue.try_dequeue(task)) {
            m_sleeping.store(false, std::memory_order_relaxed);
            Scheduler::resume(task.task);
            continue;
        }
        if (m_workQueue.try_dequeue(work)) {
            m_sleeping.store(false, std::memory_order_relaxed);
            work.run(work.context, work.index);
            work.reset();
            continue;
        }

        // 双边 seq_cst fence 保证 m_sleeping=true 对生产者可见或新入队任务对上方复查可见；
        // 活跃态 m_sleeping==false 时生产者零 RMW 跳过 m_wake_seq.fetch_add。
        m_wake_seq.wait(observed_seq, std::memory_order_acquire);
        m_sleeping.store(false, std::memory_order_relaxed);
    }

    while (m_submission_count.load(std::memory_order_acquire) != 0) {
        std::this_thread::yield();
    }

    for (;;) {
        drain_resume_queue();
        if (m_queue.try_dequeue(task)) {
            Scheduler::resume(task.task);
            continue;
        }
        if (m_workQueue.try_dequeue(work)) {
            work.run(work.context, work.index);
            work.reset();
            continue;
        }
        if (!m_resumeQueue.empty()) {
            continue;
        }

        if (m_submission_count.load(std::memory_order_acquire) != 0) {
            std::this_thread::yield();
            continue;
        }
        break;
    }
}

void ParallelScheduler::drain_resume_queue()
{
    TaskState* ready = detail::TaskResumeQueue::reverse(
        m_resumeQueue.take_all());
    while (ready != nullptr) {
        TaskRef task = detail::TaskResumeQueue::pop_front(ready);
        Scheduler::resume(task);
    }
}

}  // namespace galay::kernel
