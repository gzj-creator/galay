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

#include <future>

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
    bool expected = false;
    if (!m_running.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return {};  // 已经在运行
    }
    if (!m_resumeQueue.reopen()) {
        m_running.store(false, std::memory_order_release);
        return std::unexpected(IOError(kNotReady, 0));
    }

    // 不指定配置：沿用正在运行的 TimerScheduler，未运行时以默认阻塞模式启动。
    if (const auto timer_started = TimerScheduler::get_instance()->start(); !timer_started) {
        m_resumeQueue.close();
        m_running.store(false, std::memory_order_release);
        return std::unexpected(
            IOError(kNotReady, static_cast<uint32_t>(timer_started.error().system_code())));
    }

    std::promise<void> thread_ready;
    auto ready = thread_ready.get_future();
    m_thread = std::thread([this, thread_ready = std::move(thread_ready)]() mutable {
        detail::SchedulerThreadScope scheduler_thread_scope(this);
        m_threadId = std::this_thread::get_id();
        m_worker_active.store(true, std::memory_order_release);
        thread_ready.set_value();
        (void)apply_configured_affinity();
        worker_loop();
        m_worker_active.store(false, std::memory_order_release);
    });
    ready.wait();
    return {};
}

void ParallelScheduler::stop_impl()
{
    m_resumeQueue.close();
    bool expected = true;
    if (!m_running.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
        return;  // 已经停止
    }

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
        m_sleeping.store(true, std::memory_order_seq_cst);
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

        // seq_cst 保证等待时的读取在全序上晚于上方的 m_sleeping.store(true, seq_cst)，
        // 与 notify_worker() 的 fetch_add(seq_cst) + m_sleeping.load(seq_cst) 构成完整 Dekker 握手。
        m_wake_seq.wait(observed_seq, std::memory_order_seq_cst);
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
