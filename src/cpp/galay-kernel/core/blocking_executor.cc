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
#elif defined(_WIN32)
#include <process.h>
#include <windows.h>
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

struct ActiveSubmitGuard {
    std::atomic<size_t>& counter;
    explicit ActiveSubmitGuard(std::atomic<size_t>& active) noexcept : counter(active)
    {
        counter.fetch_add(1, std::memory_order_acq_rel);
    }
    ~ActiveSubmitGuard()
    {
        counter.fetch_sub(1, std::memory_order_release);
    }
};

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
    : BlockingExecutor(
          1,
          [] {
              const size_t hw = std::thread::hardware_concurrency();
              return hw > 0 ? hw : size_t{4};
          }(),
          kDefaultBlockingKeepAlive)
{
}

BlockingExecutor::BlockingExecutor(size_t min_workers,
                                   size_t max_workers,
                                   std::chrono::milliseconds keep_alive)
    : m_min_workers(min_workers > (max_workers > 0 ? max_workers : 1)
                        ? (max_workers > 0 ? max_workers : 1)
                        : min_workers)
    , m_max_workers(max_workers > 0 ? max_workers : 1)
    , m_keep_alive(keep_alive)
    , m_state(std::make_shared<SharedState>(m_min_workers, m_max_workers, m_keep_alive))
{
}

BlockingExecutor::~BlockingExecutor()
{
    stop();
}

std::expected<void, BlockingExecutorError> BlockingExecutor::start() noexcept
{
    if (m_state && !m_state->stopping.load(std::memory_order_acquire)) {
        return {};
    }
    auto* raw_state = new (std::nothrow) SharedState(m_min_workers, m_max_workers, m_keep_alive);
    if (raw_state == nullptr) {
        return std::unexpected(BlockingExecutorError(BlockingExecutorErrorCode::kSpawnFailed));
    }
    m_state.reset(raw_state);
    return {};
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

    size_t remaining = state.live_threads.load(std::memory_order_acquire);
    while (remaining != 0) {
        notify_parked_workers(state, remaining);
        state.live_threads.wait(remaining, std::memory_order_acquire);
        remaining = state.live_threads.load(std::memory_order_acquire);
    }

    BlockingTask leftover;
    while (dequeue_task(state, leftover)) {
        leftover();
        leftover.reset();
    }
}

void* BlockingExecutor::worker_thread_entry(void* arg) noexcept
{
    auto* bootstrap = static_cast<WorkerBootstrap*>(arg);
    std::shared_ptr<SharedState> state = std::move(bootstrap->state);
    BlockingTask initial_task = std::move(bootstrap->initial_task);
    delete bootstrap;
    worker_loop(*state, std::move(initial_task));
    return nullptr;
}

#if defined(_WIN32)
unsigned __stdcall BlockingExecutor::worker_win_entry(void* arg) noexcept
{
    if (worker_thread_entry(arg) != nullptr) {
        return 1u;
    }
    return 0u;
}
#endif

bool BlockingExecutor::spawn_worker(const std::shared_ptr<SharedState>& state,
                                    BlockingTask& initial_task) noexcept
{
    if (!state) {
        return false;
    }

    auto* bootstrap = new (std::nothrow) WorkerBootstrap{state, BlockingTask{}};
    if (bootstrap == nullptr) {
        return false;
    }
    bootstrap->initial_task = std::move(initial_task);
    state->live_threads.fetch_add(1, std::memory_order_acq_rel);

#if defined(__unix__) || defined(__APPLE__)
    pthread_attr_t attr;
    bool spawned = false;
    if (::pthread_attr_init(&attr) == 0) {
        if (::pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) == 0) {
            pthread_t tid{};
            spawned = (::pthread_create(&tid, &attr, &BlockingExecutor::worker_thread_entry, bootstrap) == 0);
        }
        destroy_thread_attr(attr);
    }
    if (!spawned) {
        initial_task = std::move(bootstrap->initial_task);
        delete bootstrap;
        finish_worker_thread(*state);
        return false;
    }
    state->confirmed_workers.fetch_add(1, std::memory_order_seq_cst);
    return true;
#elif defined(_WIN32)
    const uintptr_t handle = ::_beginthreadex(
        nullptr,
        0,
        &BlockingExecutor::worker_win_entry,
        bootstrap,
        0,
        nullptr);
    if (handle == 0) {
        initial_task = std::move(bootstrap->initial_task);
        delete bootstrap;
        finish_worker_thread(*state);
        return false;
    }
    if (::CloseHandle(reinterpret_cast<HANDLE>(handle)) == 0) {
        GALAY_KERNEL_LOG_WARN("[blocking] [win32]", "CloseHandle failed");
    }
    state->confirmed_workers.fetch_add(1, std::memory_order_seq_cst);
    return true;
#else
    initial_task = std::move(bootstrap->initial_task);
    delete bootstrap;
    finish_worker_thread(*state);
    return false;
#endif
}

bool BlockingExecutor::dequeue_task(SharedState& state, BlockingTask& task) noexcept
{
    if (!state.tasks.try_dequeue(task)) {
        return false;
    }
    state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
    return true;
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

bool BlockingExecutor::try_retire_idle_worker(SharedState& state) noexcept
{
    size_t cur = state.worker_count.load(std::memory_order_acquire);
    while (cur > state.min_workers) {
        if (state.worker_count.compare_exchange_weak(
                cur, cur - 1, std::memory_order_seq_cst, std::memory_order_acquire)) {
            state.confirmed_workers.fetch_sub(1, std::memory_order_seq_cst);
            if (state.pending_tasks.load(std::memory_order_seq_cst) > 0 &&
                !state.stopping.load(std::memory_order_acquire)) {
                size_t wc = state.worker_count.load(std::memory_order_acquire);
                while (wc < state.max_workers) {
                    if (state.worker_count.compare_exchange_weak(
                            wc, wc + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
                        state.confirmed_workers.fetch_add(1, std::memory_order_seq_cst);
                        return false;
                    }
                }
            }
            finish_worker_thread(state);
            return true;
        }
    }
    return false;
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
    ActiveSubmitGuard submit_guard(state.active_submits);
    if (state.stopping.load(std::memory_order_acquire)) {
        return std::unexpected(BlockingExecutorError(BlockingExecutorErrorCode::kStopping));
    }

    // 快速路径：先轻量检查存在未认领停靠线程时再原子登记 pending_claims，避免全忙路径无谓 RMW。
    if ((state.park_state.load(std::memory_order_acquire) & kIdleMask) != 0) {
        state.pending_claims.fetch_add(1, std::memory_order_acq_rel);
        if (try_claim_idle_worker(state)) {
            state.pending_tasks.fetch_add(1, std::memory_order_seq_cst);
            const bool enqueued = state.tasks.enqueue(std::move(task));
            if (!enqueued) {
                state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
            }
            state.pending_claims.fetch_sub(1, std::memory_order_release);
            notify_parked_workers(state, 1);
            if (!enqueued) {
                return std::unexpected(BlockingExecutorError(BlockingExecutorErrorCode::kSpawnFailed));
            }
            return {};
        }
        state.pending_claims.fetch_sub(1, std::memory_order_release);
    }

    // 无可认领空闲线程时，在不超过 max_workers 的前提下原子扩容工作线程。
    size_t workers = state.worker_count.load(std::memory_order_acquire);
    while (workers < state.max_workers) {
        if (state.worker_count.compare_exchange_weak(
                workers, workers + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
            if (spawn_worker(m_state, task)) {
                return {};
            }
            state.worker_count.fetch_sub(1, std::memory_order_seq_cst);
            if (state.confirmed_workers.load(std::memory_order_seq_cst) <= 0 &&
                state.worker_count.load(std::memory_order_seq_cst) == 0) {
                return std::unexpected(BlockingExecutorError(BlockingExecutorErrorCode::kSpawnFailed));
            }
            break;
        }
    }

    // 先钉住 pending_tasks > 0 阻止存活工作线程退役，再确认至少存在 1 个已创建工作线程后才入队任务；
    // 若全部工作线程已退役且拉起新线程失败，直接返回错误，绝不将任务遗留在无工作线程队列中。
    state.pending_tasks.fetch_add(1, std::memory_order_seq_cst);
    while (state.confirmed_workers.load(std::memory_order_seq_cst) <= 0) {
        if (state.stopping.load(std::memory_order_acquire)) {
            state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
            return std::unexpected(BlockingExecutorError(BlockingExecutorErrorCode::kStopping));
        }
        size_t cur_workers = state.worker_count.load(std::memory_order_seq_cst);
        if (cur_workers == 0) {
            if (state.worker_count.compare_exchange_weak(
                    cur_workers, 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
                if (spawn_worker(m_state, task)) {
                    state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
                    return {};
                }
                state.worker_count.fetch_sub(1, std::memory_order_seq_cst);
                state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
                return std::unexpected(BlockingExecutorError(BlockingExecutorErrorCode::kSpawnFailed));
            }
        } else {
            std::this_thread::yield();
        }
    }

    if (!state.tasks.enqueue(std::move(task))) {
        state.pending_tasks.fetch_sub(1, std::memory_order_acq_rel);
        return std::unexpected(BlockingExecutorError(BlockingExecutorErrorCode::kSpawnFailed));
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);

    if (try_claim_idle_worker(state)) {
        notify_parked_workers(state, 1);
    }
    return {};
}

void BlockingExecutor::notify_parked_workers(SharedState& state, size_t count) noexcept
{
    if (count == 0) {
        return;
    }
    state.wake_seq.fetch_add(1, std::memory_order_seq_cst);
#if defined(__linux__)
    futex_wake(state.wake_seq, count == 1 ? 1 : INT_MAX);
#else
    state.wake_sem.release(static_cast<std::ptrdiff_t>(count));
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
        while (dequeue_task(state, task)) {
            task();
            task.reset();
        }

        const uint32_t observed_seq = state.wake_seq.load(std::memory_order_seq_cst);
        state.park_state.fetch_add(1ULL, std::memory_order_seq_cst);

        if (dequeue_task(state, task)) {
            if (unpark_worker(state, false) &&
                (state.park_state.load(std::memory_order_acquire) & kIdleMask) != 0) {
                notify_parked_workers(state, 1);
            }
            continue;
        }

        bool woke_for_work = true;
        bool skipped_wait = false;
        if (!state.stopping.load(std::memory_order_seq_cst)) {
            if (state.pending_tasks.load(std::memory_order_seq_cst) == 0) {
                const bool can_time_out =
                    state.worker_count.load(std::memory_order_relaxed) > state.min_workers;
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
                skipped_wait = true;
            }
        }

        const bool was_claimed = unpark_worker(state, woke_for_work);
        while (!dequeue_task(state, task) &&
               was_claimed &&
               state.pending_claims.load(std::memory_order_acquire) != 0) {
            std::this_thread::yield();
        }
        if (!task && was_claimed && dequeue_task(state, task)) {
            continue;
        }
        if (task) {
            continue;
        }

        if (state.stopping.load(std::memory_order_acquire)) {
            if (dequeue_task(state, task)) {
                continue;
            }
            state.confirmed_workers.fetch_sub(1, std::memory_order_seq_cst);
            state.worker_count.fetch_sub(1, std::memory_order_acq_rel);
            finish_worker_thread(state);
            return;
        }

        if (skipped_wait) {
            std::this_thread::yield();
            continue;
        }

        if (!woke_for_work && !was_claimed && try_retire_idle_worker(state)) {
            return;
        }
    }
}

void BlockingExecutor::finish_worker_thread(SharedState& state) noexcept
{
    if (state.live_threads.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        state.live_threads.notify_all();
    }
}

}  // namespace galay::kernel
