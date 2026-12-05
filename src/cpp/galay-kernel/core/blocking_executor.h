/**
 * @file blocking_executor.h
 * @brief 无锁提交队列与 SBO 闭包的自适应阻塞任务线程池
 * @author galay-kernel
 * @version 2.0.0
 *
 * @details 提供按需伸缩的阻塞线程池：
 * - `BlockingTask` 采用 48B 栈上 SBO 内联移动闭包，消除每次 `spawn_blocking` 的 `std::function` 堆分配；
 * - 提交热路径采用无锁 `moodycamel::ConcurrentQueue<BlockingTask>`，仅在需要唤醒空闲线程或扩容时使用原子门控；
 * - 首次使用后保留至少 1 个常驻热线程（可由显式构造函数覆盖），消除低频间歇调用反复 `pthread_create` 的抖动。
 */

#ifndef GALAY_KERNEL_BLOCKING_EXECUTOR_H
#define GALAY_KERNEL_BLOCKING_EXECUTOR_H

#include "../../galay-utils/common/cache_line.hpp"
#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>

#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <new>
#include <semaphore>
#include <string_view>
#include <type_traits>
#include <utility>

namespace galay::kernel
{

enum class BlockingExecutorErrorCode : uint8_t {
    kStopping,
    kSpawnFailed,
};

class BlockingExecutorError
{
public:
    explicit BlockingExecutorError(BlockingExecutorErrorCode error_code) noexcept
        : m_code(error_code)
    {
    }

    BlockingExecutorErrorCode code() const noexcept { return m_code; }
    std::string_view message() const noexcept
    {
        static constexpr std::array<std::string_view, static_cast<size_t>(BlockingExecutorErrorCode::kSpawnFailed) + 1> kMessages = {{
            "blocking executor is stopping and cannot accept new tasks",
            "blocking executor failed to spawn worker thread or enqueue task"
        }};

        const auto index = static_cast<size_t>(m_code);
        if (index < kMessages.size()) {
            return kMessages[index];
        }
        return "unknown blocking executor error";
    }

private:
    BlockingExecutorErrorCode m_code;
};

/**
 * @brief 48B SBO 移动闭包，避免常见 spawn_blocking 捕获在堆上分配。
 */
class BlockingTask
{
public:
    static constexpr size_t kInlineBytes = 48;

    BlockingTask() noexcept = default;
    BlockingTask(std::nullptr_t) noexcept {}

    template <typename F>
    requires (!std::same_as<std::remove_cvref_t<F>, BlockingTask> &&
              std::invocable<std::decay_t<F>&> &&
              std::move_constructible<std::decay_t<F>>)
    BlockingTask(F&& fn)
    {
        using Fn = std::decay_t<F>;
        if constexpr (requires(const Fn& f) { static_cast<bool>(f); }) {
            if (!static_cast<bool>(fn)) {
                return;
            }
        }
        init_from(Fn(std::forward<F>(fn)));
    }

    BlockingTask(const BlockingTask&) = delete;
    BlockingTask& operator=(const BlockingTask&) = delete;

    BlockingTask(BlockingTask&& other) noexcept
    {
        move_from(std::move(other));
    }

    BlockingTask& operator=(BlockingTask&& other) noexcept
    {
        if (this != &other) {
            reset();
            move_from(std::move(other));
        }
        return *this;
    }

    ~BlockingTask()
    {
        reset();
    }

    explicit operator bool() const noexcept
    {
        return m_ops != nullptr;
    }

    void operator()()
    {
        if (m_ops != nullptr) {
            m_ops->invoke(storage_ptr());
        }
    }

    void reset() noexcept
    {
        if (m_ops != nullptr) {
            m_ops->destroy(storage_ptr());
            m_ops = nullptr;
            m_heap = nullptr;
        }
    }

private:
    struct Ops
    {
        void (*invoke)(void* ptr);
        void (*destroy)(void* ptr) noexcept;
        void (*move_inline)(void* dst, void* src) noexcept;
    };

    void* storage_ptr() noexcept
    {
        return m_heap != nullptr ? m_heap : static_cast<void*>(m_inline);
    }

    template <typename Fn>
    void init_from(Fn&& fn)
    {
        constexpr bool kFitsInline =
            sizeof(Fn) <= kInlineBytes &&
            alignof(Fn) <= alignof(std::max_align_t) &&
            std::is_nothrow_move_constructible_v<Fn>;

        if constexpr (kFitsInline) {
            static constexpr Ops kOps{
                +[](void* ptr) { (*static_cast<Fn*>(ptr))(); },
                +[](void* ptr) noexcept { static_cast<Fn*>(ptr)->~Fn(); },
                +[](void* dst, void* src) noexcept {
                    new (dst) Fn(std::move(*static_cast<Fn*>(src)));
                    static_cast<Fn*>(src)->~Fn();
                },
            };
            new (m_inline) Fn(std::move(fn));
            m_heap = nullptr;
            m_ops = &kOps;
        } else {
            static constexpr Ops kOps{
                +[](void* ptr) { (*static_cast<Fn*>(ptr))(); },
                +[](void* ptr) noexcept { delete static_cast<Fn*>(ptr); },
                nullptr,
            };
            m_heap = new Fn(std::move(fn));
            m_ops = &kOps;
        }
    }

    void move_from(BlockingTask&& other) noexcept
    {
        if (other.m_ops == nullptr) {
            return;
        }
        m_ops = other.m_ops;
        if (other.m_heap != nullptr) {
            m_heap = std::exchange(other.m_heap, nullptr);
            other.m_ops = nullptr;
        } else {
            m_heap = nullptr;
            other.m_ops->move_inline(m_inline, other.m_inline);
            other.m_ops = nullptr;
        }
    }

    alignas(std::max_align_t) std::byte m_inline[kInlineBytes];
    void* m_heap = nullptr;
    const Ops* m_ops = nullptr;
};

class BlockingExecutor
{
public:
    BlockingExecutor();
    BlockingExecutor(size_t min_workers, size_t max_workers, std::chrono::milliseconds keep_alive);
    ~BlockingExecutor();

    void stop() noexcept;

    BlockingExecutor(const BlockingExecutor&) = delete;
    BlockingExecutor& operator=(const BlockingExecutor&) = delete;

    std::expected<void, BlockingExecutorError> submit(BlockingTask task);

private:
    struct SharedState
    {
        SharedState(size_t min_w, size_t max_w, std::chrono::milliseconds keep_alive_ms) noexcept
            : min_workers(min_w)
            , max_workers(max_w)
            , keep_alive(keep_alive_ms)
        {
        }

        size_t min_workers;
        size_t max_workers;
        std::chrono::milliseconds keep_alive;

        moodycamel::ConcurrentQueue<BlockingTask> tasks;
        alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> pending_tasks{0};
        alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> worker_count{0};
        std::atomic<size_t> live_threads{0};
        // 低 32 位记录未认领停靠线程数，高 32 位记录已被提交方认领但尚未出停靠区的唤醒数。
        std::atomic<uint64_t> park_state{0};
        std::atomic<size_t> pending_claims{0};
        std::atomic<size_t> active_submits{0};
        std::atomic<uint32_t> wake_seq{0};
        std::atomic<bool> stopping{false};
#if !defined(__linux__)
        std::counting_semaphore<> wake_sem{0};
#endif
    };

    struct WorkerBootstrap
    {
        std::shared_ptr<SharedState> state;
        BlockingTask initial_task;
    };

    static void run_worker_bootstrap(WorkerBootstrap* bootstrap) noexcept;
    static void* worker_thread_entry(void* arg) noexcept;
    static bool spawn_worker(const std::shared_ptr<SharedState>& state, BlockingTask& initial_task) noexcept;
    static void worker_loop(SharedState& state, BlockingTask initial_task);
    static void notify_parked_worker(SharedState& state) noexcept;
    static void finish_worker_thread(SharedState& state) noexcept;
    static bool try_claim_idle_worker(SharedState& state) noexcept;
    static void park_add_idle(SharedState& state) noexcept;
    static bool unpark_worker(SharedState& state, bool prefer_claimed) noexcept;
    static size_t default_max_workers();

    std::shared_ptr<SharedState> m_state;
};

}  // namespace galay::kernel

#endif  // GALAY_KERNEL_BLOCKING_EXECUTOR_H
