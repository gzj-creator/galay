/**
 * @file blocking_executor.cc
 * @brief 自适应阻塞任务执行器实现（无锁提交队列 + SBO 闭包）
 * @author galay-kernel
 * @version 2.0.0
 */

#include "blocking_executor.h"
#include <cerrno>
#include <climits>
#include <thread>
#include <utility>

#if defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#endif

namespace galay::kernel
{

namespace
{

constexpr auto kDefaultBlockingKeepAlive = std::chrono::milliseconds(5000);

#if defined(__linux__)
void futex_wake(std::atomic<uint32_t>& word, int count) noexcept
{
    const long rc = ::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&word),
                              FUTEX_WAKE_PRIVATE, count, nullptr, nullptr, 0);
    (void)rc; // 无等待线程时返回 0 属预期行为
}

bool futex_wait_optional_timeout(std::atomic<uint32_t>& word,
                                 uint32_t expected,
                                 std::chrono::milliseconds timeout,
                                 bool use_timeout) noexcept
{
    struct timespec ts{};
    struct timespec* ts_ptr = nullptr;
    if (use_timeout) {
        const auto clamped_ms = std::max<int64_t>(0, timeout.count());
        ts.tv_sec = static_cast<time_t>(clamped_ms / 1000);
        ts.tv_nsec = static_cast<long>((clamped_ms % 1000) * 1'000'000L);
        ts_ptr = &ts;
    }
    const long rc = ::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&word),
                              FUTEX_WAIT_PRIVATE, expected, ts_ptr, nullptr, 0);
    return !(rc == -1 && errno == ETIMEDOUT);
}
#endif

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

    m_wake_seq.fetch_add(1, std::memory_order_release);
#if defined(__linux__)
    futex_wake(m_wake_seq, INT_MAX);
#else
    const size_t current_workers = m_workerCount.load(std::memory_order_acquire);
    if (current_workers > 0) {
        m_wake_sem.release(static_cast<std::ptrdiff_t>(current_workers));
    }
#endif

    size_t remaining = m_workerCount.load(std::memory_order_acquire);
    while (remaining != 0) {
        m_workerCount.wait(remaining, std::memory_order_acquire);
        remaining = m_workerCount.load(std::memory_order_acquire);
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
    std::atomic_thread_fence(std::memory_order_seq_cst);
    const bool any_idle = m_idleWorkers.load(std::memory_order_seq_cst) > 0;
    m_activeSubmits.fetch_sub(1, std::memory_order_release);
    if (any_idle) {
        notify_parked_worker();
    }
    return {};
}

void BlockingExecutor::notify_parked_worker()
{
    m_wake_seq.fetch_add(1, std::memory_order_release);
#if defined(__linux__)
    futex_wake(m_wake_seq, 1);
#else
    m_wake_sem.release();
#endif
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

        const uint32_t observed_seq = m_wake_seq.load(std::memory_order_seq_cst);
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
            retire_worker();
            return;
        }

        const bool can_time_out = m_workerCount.load(std::memory_order_relaxed) > m_minWorkers;
        bool woke_for_work = true;
        if (m_pendingTasks.load(std::memory_order_seq_cst) == 0 &&
            !m_stopping.load(std::memory_order_acquire)) {
#if defined(__linux__)
            woke_for_work = futex_wait_optional_timeout(
                m_wake_seq, observed_seq, m_keepAlive, can_time_out);
#else
            if (can_time_out) {
                woke_for_work = m_wake_sem.try_acquire_for(m_keepAlive);
            } else {
                m_wake_sem.acquire();
            }
#endif
        }

        m_idleWorkers.fetch_sub(1, std::memory_order_relaxed);

        if (m_tasks.try_dequeue(task)) {
            m_pendingTasks.fetch_sub(1, std::memory_order_relaxed);
            continue;
        }

        if (m_stopping.load(std::memory_order_acquire)) {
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
                    if (cur - 1 == 0) {
                        m_workerCount.notify_all();
                    }
                    return;
                }
            }
        }
    }
}

void BlockingExecutor::retire_worker()
{
    const size_t remaining = m_workerCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining == 0) {
        m_workerCount.notify_all();
    }
}

}  // namespace galay::kernel
