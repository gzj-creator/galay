/**
 * @file blocking_executor.cc
 * @brief 自适应阻塞任务执行器实现（无锁提交队列 + SBO 闭包 + 共享状态生命周期）
 * @author galay-kernel
 * @version 2.1.0
 */

#include "blocking_executor.h"
#include "../common/log_macro.h"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <new>
#include <thread>
#include <utility>

#if defined(__unix__) || defined(__APPLE__)
#include <pthread.h>
#endif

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
constexpr uint64_t kIdleMask = 0xffffffffULL;
constexpr uint64_t kClaimedOne = 1ULL << 32;

#if defined(__unix__) || defined(__APPLE__)
void destroy_thread_attr(pthread_attr_t& attr) noexcept
{
    const int rc = ::pthread_attr_destroy(&attr);
    if (rc != 0) {
        GALAY_KERNEL_LOG_WARN("[blocking] [pthread]",
                              "pthread_attr_destroy failed rc={}", rc);
    }
}
#endif

#if defined(__linux__)
void futex_wake(std::atomic<uint32_t>& word, int count) noexcept
{
    const long rc = ::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&word),
                              FUTEX_WAKE_PRIVATE, count, nullptr, nullptr, 0);
    if (rc < 0) {
        GALAY_KERNEL_LOG_WARN("[blocking] [futex]",
                              "futex_wake failed errno={}", errno);
    }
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

BlockingExecutor::BlockingExecutor(size_t min_workers,
                                   size_t max_workers,
                                   std::chrono::milliseconds keep_alive)
{
    const size_t clamped_max = max_workers > 0 ? max_workers : 1;
    const size_t clamped_min = min_workers > clamped_max ? clamped_max : min_workers;
    m_state = std::make_shared<SharedState>(clamped_min, clamped_max, keep_alive);
}

BlockingExecutor::~BlockingExecutor()
{
    stop();
}

void BlockingExecutor::stop() noexcept
{
    if (!m_state) {
        return;
    }

    SharedState& state = *m_state;
    state.stopping.store(true, std::memory_order_seq_cst);
    while (state.active_submits.load(std::memory_order_acquire) != 0) {
        std::this_thread::yield();
    }

    state.wake_seq.fetch_add(1, std::memory_order_seq_cst);
#if defined(__linux__)
    futex_wake(state.wake_seq, INT_MAX);
#else
    const size_t current_threads = state.live_threads.load(std::memory_order_acquire);
    if (current_threads > 0) {
        state.wake_sem.release(static_cast<std::ptrdiff_t>(current_threads));
    }
#endif

    size_t remaining = state.live_threads.load(std::memory_order_acquire);
    while (remaining != 0) {
        state.wake_seq.fetch_add(1, std::memory_order_seq_cst);
#if defined(__linux__)
        futex_wake(state.wake_seq, INT_MAX);
#else
        state.wake_sem.release(static_cast<std::ptrdiff_t>(remaining));
#endif
        state.live_threads.wait(remaining, std::memory_order_acquire);
        remaining = state.live_threads.load(std::memory_order_acquire);
    }

    // 排空停机前入队但尚未被工作线程消费的尾留任务。
    BlockingTask leftover;
    while (state.tasks.try_dequeue(leftover)) {
        state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
        leftover();
        leftover.reset();
    }
}

size_t BlockingExecutor::default_max_workers()
{
    const size_t hardware = std::thread::hardware_concurrency();
    return hardware > 0 ? hardware : 4;
}

void BlockingExecutor::run_worker_bootstrap(WorkerBootstrap* bootstrap) noexcept
{
    std::shared_ptr<SharedState> state = std::move(bootstrap->state);
    BlockingTask initial_task = std::move(bootstrap->initial_task);
    delete bootstrap;
    worker_loop(*state, std::move(initial_task));
}

void* BlockingExecutor::worker_thread_entry(void* arg) noexcept
{
    run_worker_bootstrap(static_cast<WorkerBootstrap*>(arg));
    return nullptr;
}

bool BlockingExecutor::spawn_worker(const std::shared_ptr<SharedState>& state,
                                    BlockingTask& initial_task) noexcept
{
    if (!state) {
        return false;
    }

    state->live_threads.fetch_add(1, std::memory_order_acq_rel);

#if defined(__unix__) || defined(__APPLE__)
    pthread_attr_t attr;
    if (::pthread_attr_init(&attr) != 0) {
        finish_worker_thread(*state);
        return false;
    }
    if (::pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0) {
        destroy_thread_attr(attr);
        finish_worker_thread(*state);
        return false;
    }

    auto* bootstrap = new (std::nothrow) WorkerBootstrap{state, std::move(initial_task)};
    if (bootstrap == nullptr) {
        destroy_thread_attr(attr);
        finish_worker_thread(*state);
        return false;
    }

    pthread_t tid{};
    const int rc = ::pthread_create(&tid, &attr, &BlockingExecutor::worker_thread_entry, bootstrap);
    destroy_thread_attr(attr);
    if (rc != 0) {
        initial_task = std::move(bootstrap->initial_task);
        delete bootstrap;
        finish_worker_thread(*state);
        return false;
    }
    return true;
#else
    auto* bootstrap = new (std::nothrow) WorkerBootstrap{state, std::move(initial_task)};
    if (bootstrap == nullptr) {
        finish_worker_thread(*state);
        return false;
    }
    std::thread([bootstrap]() noexcept {
        BlockingExecutor::run_worker_bootstrap(bootstrap);
    }).detach();
    return true;
#endif
}

bool BlockingExecutor::try_claim_idle_worker(SharedState& state) noexcept
{
    uint64_t cur = state.park_state.load(std::memory_order_acquire);
    while ((cur & kIdleMask) != 0) {
        const uint64_t next = (cur - 1ULL) + kClaimedOne;
        if (state.park_state.compare_exchange_weak(
                cur, next, std::memory_order_seq_cst, std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

void BlockingExecutor::park_add_idle(SharedState& state) noexcept
{
    state.park_state.fetch_add(1ULL, std::memory_order_seq_cst);
}

bool BlockingExecutor::unpark_worker(SharedState& state, bool prefer_claimed) noexcept
{
    uint64_t cur = state.park_state.load(std::memory_order_acquire);
    for (;;) {
        const uint64_t idle = cur & kIdleMask;
        const uint64_t claimed = cur >> 32;
        const bool consume_claimed = prefer_claimed ? (claimed > 0) : (idle == 0 && claimed > 0);
        const uint64_t next = consume_claimed ? (cur - kClaimedOne) : (cur - 1ULL);
        if (state.park_state.compare_exchange_weak(
                cur, next, std::memory_order_seq_cst, std::memory_order_acquire)) {
            return consume_claimed;
        }
    }
}

std::expected<void, BlockingExecutorError> BlockingExecutor::submit(BlockingTask task)
{
    if (!task) {
        return {};
    }
    if (!m_state) {
        return std::unexpected(BlockingExecutorError(BlockingExecutorErrorCode::kStopping));
    }

    SharedState& state = *m_state;
    state.active_submits.fetch_add(1, std::memory_order_acq_rel);
    if (state.stopping.load(std::memory_order_acquire)) {
        state.active_submits.fetch_sub(1, std::memory_order_release);
        return std::unexpected(BlockingExecutorError(BlockingExecutorErrorCode::kStopping));
    }

    // 快速路径：原子认领一个空闲停靠线程，杜绝与超时退役竞争及并发突发提交漏扩容。
    state.pending_claims.fetch_add(1, std::memory_order_acq_rel);
    if (try_claim_idle_worker(state)) {
        state.pending_tasks.fetch_add(1, std::memory_order_seq_cst);
        if (!state.tasks.enqueue(std::move(task))) {
            state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
            state.pending_claims.fetch_sub(1, std::memory_order_release);
            state.active_submits.fetch_sub(1, std::memory_order_release);
            notify_parked_worker(state);
            return std::unexpected(BlockingExecutorError(BlockingExecutorErrorCode::kSpawnFailed));
        }
        state.pending_claims.fetch_sub(1, std::memory_order_release);
        state.active_submits.fetch_sub(1, std::memory_order_release);
        notify_parked_worker(state);
        return {};
    }
    state.pending_claims.fetch_sub(1, std::memory_order_release);

    // 无可认领空闲线程时，在不超过 max_workers 的前提下原子扩容工作线程。
    size_t workers = state.worker_count.load(std::memory_order_acquire);
    while (workers < state.max_workers) {
        if (state.worker_count.compare_exchange_weak(workers,
                                                    workers + 1,
                                                    std::memory_order_acq_rel,
                                                    std::memory_order_acquire)) {
            if (spawn_worker(m_state, task)) {
                state.active_submits.fetch_sub(1, std::memory_order_release);
                return {};
            }
            state.worker_count.fetch_sub(1, std::memory_order_acq_rel);
            if (state.worker_count.load(std::memory_order_acquire) == 0) {
                state.active_submits.fetch_sub(1, std::memory_order_release);
                return std::unexpected(
                    BlockingExecutorError(BlockingExecutorErrorCode::kSpawnFailed));
            }
            break;
        }
    }

    // 线程池已满（或扩容失败但仍有活跃线程）：无锁入队并唤醒刚进入停靠区的线程。
    state.pending_tasks.fetch_add(1, std::memory_order_seq_cst);
    if (!state.tasks.enqueue(std::move(task))) {
        state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
        state.active_submits.fetch_sub(1, std::memory_order_release);
        return std::unexpected(BlockingExecutorError(BlockingExecutorErrorCode::kSpawnFailed));
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);

    if (try_claim_idle_worker(state)) {
        state.active_submits.fetch_sub(1, std::memory_order_release);
        notify_parked_worker(state);
        return {};
    }

    // 防止全部工作线程恰好在容量检查之后、任务入队之前同时超时退役（min_workers == 0）。
    size_t cur_workers = state.worker_count.load(std::memory_order_seq_cst);
    while (cur_workers == 0 &&
           state.pending_tasks.load(std::memory_order_acquire) > 0 &&
           !state.stopping.load(std::memory_order_acquire)) {
        if (state.worker_count.compare_exchange_weak(cur_workers,
                                                    1,
                                                    std::memory_order_acq_rel,
                                                    std::memory_order_acquire)) {
            BlockingTask empty_task;
            if (!spawn_worker(m_state, empty_task)) {
                state.worker_count.fetch_sub(1, std::memory_order_acq_rel);
            }
            break;
        }
    }

    state.active_submits.fetch_sub(1, std::memory_order_release);
    return {};
}

void BlockingExecutor::notify_parked_worker(SharedState& state) noexcept
{
    state.wake_seq.fetch_add(1, std::memory_order_seq_cst);
#if defined(__linux__)
    futex_wake(state.wake_seq, 1);
#else
    state.wake_sem.release();
#endif
}

void BlockingExecutor::worker_loop(SharedState& state, BlockingTask initial_task)
{
    BlockingTask task = std::move(initial_task);

    for (;;) {
        if (task) {
            task();
            task.reset();
        }

        while (state.tasks.try_dequeue(task)) {
            state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
            task();
            task.reset();
        }

        const uint32_t observed_seq = state.wake_seq.load(std::memory_order_seq_cst);
        park_add_idle(state);

        if (state.tasks.try_dequeue(task)) {
            const bool was_claimed = unpark_worker(state, false);
            state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
            if (was_claimed && (state.park_state.load(std::memory_order_acquire) & kIdleMask) != 0) {
                notify_parked_worker(state);
            }
            continue;
        }

        if (state.stopping.load(std::memory_order_seq_cst)) {
            const bool was_claimed = unpark_worker(state, true);
            while (was_claimed && state.pending_claims.load(std::memory_order_acquire) != 0) {
                std::this_thread::yield();
            }
            if (state.tasks.try_dequeue(task)) {
                state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
                continue;
            }
            state.worker_count.fetch_sub(1, std::memory_order_acq_rel);
            finish_worker_thread(state);
            return;
        }

        const bool can_time_out =
            state.worker_count.load(std::memory_order_relaxed) > state.min_workers;
        bool woke_for_work = true;
        bool skipped_wait_for_pending = false;
        if (state.pending_tasks.load(std::memory_order_seq_cst) == 0 &&
            !state.stopping.load(std::memory_order_acquire)) {
#if defined(__linux__)
            woke_for_work = futex_wait_optional_timeout(
                state.wake_seq, observed_seq, state.keep_alive, can_time_out);
#else
            if (can_time_out) {
                woke_for_work = state.wake_sem.try_acquire_for(state.keep_alive);
            } else {
                state.wake_sem.acquire();
            }
#endif
        } else {
            skipped_wait_for_pending = true;
        }

        const bool was_claimed = unpark_worker(state, woke_for_work);

        if (state.tasks.try_dequeue(task)) {
            state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
            continue;
        }

        // 若已被快速路径提交方认领，等待提交方完成无锁入队后消费该任务，不得提前退役或重入停靠。
        while (was_claimed && !task) {
            if (state.tasks.try_dequeue(task)) {
                state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
                break;
            }
            if (state.pending_claims.load(std::memory_order_acquire) == 0) {
                if (state.tasks.try_dequeue(task)) {
                    state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
                }
                break;
            }
            std::this_thread::yield();
        }
        if (task) {
            continue;
        }

        if (state.stopping.load(std::memory_order_acquire)) {
            if (state.tasks.try_dequeue(task)) {
                state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
                continue;
            }
            state.worker_count.fetch_sub(1, std::memory_order_acq_rel);
            finish_worker_thread(state);
            return;
        }

        if (skipped_wait_for_pending) {
            std::this_thread::yield();
            continue;
        }

        if (!woke_for_work && !was_claimed) {
            size_t cur = state.worker_count.load(std::memory_order_acquire);
            while (cur > state.min_workers) {
                if (state.worker_count.compare_exchange_weak(cur,
                                                            cur - 1,
                                                            std::memory_order_seq_cst,
                                                            std::memory_order_acquire)) {
                    if (state.pending_tasks.load(std::memory_order_seq_cst) > 0 &&
                        !state.stopping.load(std::memory_order_acquire)) {
                        size_t wc = state.worker_count.load(std::memory_order_acquire);
                        bool reentered = false;
                        while (wc < state.max_workers) {
                            if (state.worker_count.compare_exchange_weak(
                                    wc,
                                    wc + 1,
                                    std::memory_order_acq_rel,
                                    std::memory_order_acquire)) {
                                reentered = true;
                                break;
                            }
                        }
                        if (reentered) {
                            break;
                        }
                    }
                    finish_worker_thread(state);
                    return;
                }
            }
        }
    }
}

void BlockingExecutor::finish_worker_thread(SharedState& state) noexcept
{
    const size_t remaining = state.live_threads.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining == 0) {
        state.live_threads.notify_all();
    }
}

}  // namespace galay::kernel
