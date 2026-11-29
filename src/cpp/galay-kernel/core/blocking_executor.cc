/**
 * @file blocking_executor.cc
 * @brief 自适应阻塞任务执行器实现（无锁提交队列 + SBO 闭包）
 * @author galay-kernel
 * @version 2.0.0
 */

#include "blocking_executor.h"
#include <thread>
#include <utility>

namespace galay::kernel
{

namespace
{

constexpr auto kDefaultBlockingKeepAlive = std::chrono::milliseconds(5000);

}  // namespace

BlockingExecutor::BlockingExecutor()
    : BlockingExecutor(1, default_max_workers(), kDefaultBlockingKeepAlive)
{
}

BlockingExecutor::BlockingExecutor(size_t minWorkers,
                                   size_t maxWorkers,
                                   std::chrono::milliseconds keepAlive)
    : m_minWorkers(minWorkers)
    , m_maxWorkers(maxWorkers > 0 ? maxWorkers : 1)
    , m_keepAlive(keepAlive)
{
    if (m_minWorkers > m_maxWorkers) {
        m_minWorkers = m_maxWorkers;
    }
}

BlockingExecutor::~BlockingExecutor()
{
    stop();
}

void BlockingExecutor::stop() noexcept
{
    m_stopping.store(true, std::memory_order_seq_cst);
    while (m_activeSubmits.load(std::memory_order_acquire) != 0) {
        std::this_thread::yield();
    }

    {
        std::unique_lock<std::mutex> lock(m_parkMutex);
        m_taskCv.notify_all();
        m_shutdownCv.wait(lock, [this]() {
            return m_workerCount.load(std::memory_order_acquire) == 0;
        });
    }

    // Drain any tasks that were enqueued before stop when workerCount was still 0.
    BlockingTask leftover;
    while (m_tasks.try_dequeue(leftover)) {
        m_pendingTasks.fetch_sub(1, std::memory_order_relaxed);
        leftover();
    }
}

size_t BlockingExecutor::default_max_workers()
{
    const size_t hardware = std::thread::hardware_concurrency();
    return hardware > 0 ? hardware : 4;
}

std::expected<void, BlockingExecutorError> BlockingExecutor::submit(BlockingTask task)
{
    if (!task) {
        return {};
    }

    m_activeSubmits.fetch_add(1, std::memory_order_acq_rel);
    if (m_stopping.load(std::memory_order_acquire)) {
        m_activeSubmits.fetch_sub(1, std::memory_order_release);
        return std::unexpected(BlockingExecutorError(BlockingExecutorErrorCode::kStopping));
    }

    // Fast path: if at least one idle worker exists, enqueue lock-free and notify one parked worker.
    if (m_idleWorkers.load(std::memory_order_acquire) > 0) {
        m_pendingTasks.fetch_add(1, std::memory_order_release);
        m_tasks.enqueue(std::move(task));
        m_activeSubmits.fetch_sub(1, std::memory_order_release);
        notify_parked_worker();
        return {};
    }

    // 否则在不超过 m_maxWorkers 的前提下原子扩容工作线程。
    size_t workers = m_workerCount.load(std::memory_order_acquire);
    while (workers < m_maxWorkers) {
        if (m_workerCount.compare_exchange_weak(workers,
                                                workers + 1,
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
            m_activeSubmits.fetch_sub(1, std::memory_order_release);
            std::thread([this, initial_task = std::move(task)]() mutable {
                worker_loop(std::move(initial_task));
            }).detach();
            return {};
        }
    }

    // Pool is at max capacity: enqueue lock-free; if a worker just parked, wake it.
    m_pendingTasks.fetch_add(1, std::memory_order_seq_cst);
    m_tasks.enqueue(std::move(task));
    const bool any_idle = m_idleWorkers.load(std::memory_order_seq_cst) > 0;
    m_activeSubmits.fetch_sub(1, std::memory_order_release);
    if (any_idle) {
        notify_parked_worker();
    }
    return {};
}

void BlockingExecutor::notify_parked_worker()
{
    // A parking worker checks m_pendingTasks under m_parkMutex and then waits.
    // Passing through the mutex orders this notify after that check or before
    // it, so the increment above is either seen or the worker is waiting.
    { std::lock_guard<std::mutex> lock(m_parkMutex); }
    m_taskCv.notify_one();
}

void BlockingExecutor::worker_loop(BlockingTask initial_task)
{
    BlockingTask task = std::move(initial_task);

    for (;;) {
        if (task) {
            task();
            task.reset();
        }

        while (m_tasks.try_dequeue(task)) {
            m_pendingTasks.fetch_sub(1, std::memory_order_relaxed);
            task();
            task.reset();
        }

        std::unique_lock<std::mutex> lock(m_parkMutex);
        m_idleWorkers.fetch_add(1, std::memory_order_seq_cst);

        if (m_tasks.try_dequeue(task)) {
            m_idleWorkers.fetch_sub(1, std::memory_order_relaxed);
            m_pendingTasks.fetch_sub(1, std::memory_order_relaxed);
            continue;
        }

        if (m_stopping.load(std::memory_order_acquire)) {
            m_idleWorkers.fetch_sub(1, std::memory_order_relaxed);
            if (m_tasks.try_dequeue(task)) {
                m_pendingTasks.fetch_sub(1, std::memory_order_relaxed);
                continue;
            }
            lock.unlock();
            retire_worker();
            return;
        }

        const bool can_time_out = m_workerCount.load(std::memory_order_relaxed) > m_minWorkers;
        bool woke_for_work = true;
        if (can_time_out) {
            woke_for_work = m_taskCv.wait_for(lock, m_keepAlive, [this]() {
                return m_stopping.load(std::memory_order_acquire) ||
                       m_pendingTasks.load(std::memory_order_acquire) > 0;
            });
        } else {
            m_taskCv.wait(lock, [this]() {
                return m_stopping.load(std::memory_order_acquire) ||
                       m_pendingTasks.load(std::memory_order_acquire) > 0;
            });
        }

        m_idleWorkers.fetch_sub(1, std::memory_order_relaxed);

        if (m_tasks.try_dequeue(task)) {
            m_pendingTasks.fetch_sub(1, std::memory_order_relaxed);
            continue;
        }

        if (m_stopping.load(std::memory_order_acquire)) {
            lock.unlock();
            retire_worker();
            return;
        }

        if (!woke_for_work) {
            size_t cur = m_workerCount.load(std::memory_order_acquire);
            while (cur > m_minWorkers) {
                if (m_workerCount.compare_exchange_weak(cur,
                                                        cur - 1,
                                                        std::memory_order_acq_rel,
                                                        std::memory_order_acquire)) {
                    if (m_stopping.load(std::memory_order_acquire) && cur - 1 == 0) {
                        m_shutdownCv.notify_all();
                    }
                    return;
                }
            }
        }
    }
}

void BlockingExecutor::retire_worker()
{
    std::lock_guard<std::mutex> lock(m_parkMutex);
    const size_t remaining = m_workerCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining == 0) {
        m_shutdownCv.notify_all();
    }
}

}  // namespace galay::kernel
