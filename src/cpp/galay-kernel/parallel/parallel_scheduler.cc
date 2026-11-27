/**
 * @file parallel_scheduler.cc
 * @brief 计算密集型任务调度器实现
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 实现单线程 ParallelScheduler，通过阻塞并发队列在专用工作线程上
 * 驱动 CPU 密集型协程。
 */

#include "parallel_scheduler.h"

#include <future>

namespace galay::kernel
{

/**
 * @brief 默认构造函数；初始化延迟到 start() 执行
 */
ParallelScheduler::ParallelScheduler()
{
    m_resumeQueue.close();
}

/**
 * @brief 析构函数，确保调度器在销毁前已停止
 */
ParallelScheduler::~ParallelScheduler()
{
    stop();
}

/**
 * @brief 启动计算工作线程
 *
 * @return 成功时返回空值，失败时返回 IOError 错误
 * @details 原子地切换到运行状态并创建工作线程，线程在进入主循环前
 * 应用已配置的 CPU 亲和性。若已在运行则不做任何操作。
 */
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

    std::promise<void> thread_ready;
    auto ready = thread_ready.get_future();
    m_thread = std::thread([this, thread_ready = std::move(thread_ready)]() mutable {
        detail::SchedulerThreadScope scheduler_thread_scope(this);
        m_threadId = std::this_thread::get_id();  // 设置调度器线程ID
        m_worker_active.store(true, std::memory_order_release);
        thread_ready.set_value();
        (void)apply_configured_affinity();
        worker_loop();
        m_worker_active.store(false, std::memory_order_release);
    });
    ready.wait();
    return {};
}

/**
 * @brief 停止计算工作线程
 *
 * @return 无返回值
 * @details 先关闭专用恢复接纳，再切换运行状态并等待工作线程结束。
 * 线程在退出前会排空已接纳恢复和普通任务。若已停止则保持接纳关闭。
 */
void ParallelScheduler::stop_impl()
{
    m_resumeQueue.close();
    bool expected = true;
    if (!m_running.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
        return;  // 已经停止
    }

    // 等待线程结束
    if (m_thread.joinable()) {
        m_thread.join();
    }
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
    return accepted;
}

/**
 * @brief 工作线程主循环
 *
 * @return 无返回值
 * @details 阻塞在并发队列上等待任务，通过恢复协程处理每个任务。
 * 收到停止信号后排空剩余队列任务后退出。
 */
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
        // 两条队列都为空时短暂阻塞，避免空闲线程持续自旋。
        if (!m_queue.wait_dequeue_timed(task, std::chrono::milliseconds(1))) {
            continue;
        }
        // 执行协程
        Scheduler::resume(task.task);
    }

    // stop() 可能在提交者完成运行状态检查、尚未写入队列时发生竞态。
    // 获取最终队列快照前先等待这些提交者；观察到已停止状态的提交会被拒绝。
    while (m_submission_count.load(std::memory_order_acquire) != 0) {
        std::this_thread::yield();
    }

    // 排空任务完成过程中产生的所有工作。特别是 owner-only resume 可能在其
    // 协程内部提交普通工作项；将这些工作项纳入同一停机循环，避免只获取
    // resume 队列的最终快照后立即退出。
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
        // 协程恢复后可能在本次排空获取快照之后再次加入 owner-only resume。
        // 在确认普通队列静默前，先让这次后续恢复获得执行机会。
        if (!m_resumeQueue.empty()) {
            continue;
        }

        // 与 stop() 发生竞态的非 owner 提交者，要么计入该计数并在上方排空，
        // 要么观察到 m_running == false，在不接触两个普通队列的情况下拒绝提交。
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

} // namespace galay::kernel
