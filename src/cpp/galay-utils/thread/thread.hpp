#ifndef GALAY_UTILS_THREAD_HPP
#define GALAY_UTILS_THREAD_HPP

#include "../common/defn.hpp"
#include <galay/thirdparty/concurrentqueue/moodycamel/blockingconcurrentqueue.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <expected>
#include <functional>
#include <future>
#include <memory>
#include <new>
#include <semaphore>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace galay::utils {

/**
 * @file thread.hpp
 * @brief 线程池和任务等待器
 * @author galay-utils
 * @version 2.0.0
 *
 * @details 提供零异常高性能线程池（ThreadPool）和共享状态任务等待器（TaskWaiter）。
 */

/// 线程池提交错误码
enum class ThreadPoolError {
    kStopped,       ///< 线程池已停止，拒绝新任务
    kEnqueueFailed, ///< 无锁队列分配或入队失败
};

/**
 * @brief 获取 ThreadPoolError 的静态描述字符串
 */
[[nodiscard]] inline constexpr const char* thread_pool_error_string(ThreadPoolError error) noexcept {
    switch (error) {
    case ThreadPoolError::kStopped:
        return "thread pool is stopped";
    case ThreadPoolError::kEnqueueFailed:
        return "thread pool task enqueue failed";
    }
    return "unknown thread pool error";
}

/**
 * @brief 高性能线程池
 * @details 使用 moodycamel::BlockingConcurrentQueue 传递任务，提交路径不使用互斥锁或条件变量；
 *          wait_all()/stop()/stop_now() 仍是阻塞线程 API。
 */
class ThreadPool {
public:
    explicit ThreadPool(size_t numThreads = 0) {
        if (numThreads == 0) {
            numThreads = std::thread::hardware_concurrency();
            if (numThreads == 0) {
                numThreads = 4;
            }
        }

        m_workers.reserve(numThreads);
        try {
            for (size_t i = 0; i < numThreads; ++i) {
                m_workers.emplace_back([this] { worker_loop(); });
            }
        } catch (...) {
            stop_now();
            throw;
        }
    }

    ~ThreadPool() {
        stop();
    }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    /**
     * @brief 提交带返回值的异步任务
     * @return 成功返回 std::future，失败返回 ThreadPoolError
     */
    template<typename F, typename... Args>
    [[nodiscard]] auto add_task(F&& f, Args&&... args) noexcept
        -> std::expected<std::future<std::invoke_result_t<F, Args...>>, ThreadPoolError> {
        using ReturnType = std::invoke_result_t<F, Args...>;

        if (!m_accepting.load(std::memory_order_acquire)) {
            return std::unexpected(ThreadPoolError::kStopped);
        }

        try {
            std::packaged_task<ReturnType()> task = [&]() {
                if constexpr (sizeof...(Args) == 0) {
                    return std::packaged_task<ReturnType()>(std::forward<F>(f));
                } else {
                    return std::packaged_task<ReturnType()>(
                        [fn = std::forward<F>(f), ...bound = std::forward<Args>(args)]() mutable -> ReturnType {
                            return std::invoke(std::forward<F>(fn), std::forward<Args>(bound)...);
                        });
                }
            }();

            std::future<ReturnType> result = task.get_future();

            auto enqueued = enqueue_task(TaskFn(std::move(task)));
            if (!enqueued) {
                return std::unexpected(enqueued.error());
            }

            return result;
        } catch (...) {
            return std::unexpected(ThreadPoolError::kEnqueueFailed);
        }
    }

    /**
     * @brief 执行无返回值的异步任务
     * @return 入队成功返回 true，线程池已停止或入队失败返回 false
     */
    template<typename F>
    bool execute(F&& f) noexcept {
        return submit(std::forward<F>(f)).has_value();
    }

    /**
     * @brief 提交无返回值的异步任务并返回显式错误原因
     */
    template<typename F>
    [[nodiscard]] std::expected<void, ThreadPoolError> submit(F&& f) noexcept {
        if (!m_accepting.load(std::memory_order_acquire)) {
            return std::unexpected(ThreadPoolError::kStopped);
        }
        try {
            return enqueue_task(TaskFn(std::forward<F>(f)));
        } catch (...) {
            return std::unexpected(ThreadPoolError::kEnqueueFailed);
        }
    }

    size_t thread_count() const noexcept { return m_workers.size(); }

    size_t pending_tasks() const noexcept {
        return m_pendingTasks.load(std::memory_order_acquire);
    }

    bool is_stopped() const noexcept {
        return m_stopped.load(std::memory_order_acquire);
    }

    /**
     * @brief 阻塞等待所有任务完成
     * @warning 会阻塞当前线程，不要在协程中使用
     */
    void wait_all() {
        size_t unfinished = m_unfinishedTasks.load(std::memory_order_acquire);
        while (unfinished != 0) {
            m_unfinishedTasks.wait(unfinished, std::memory_order_acquire);
            unfinished = m_unfinishedTasks.load(std::memory_order_acquire);
        }
    }

    /**
     * @brief 优雅停止线程池（等待所有任务完成后停止）
     */
    void stop() {
        if (m_stopped.exchange(true, std::memory_order_acq_rel)) {
            return;
        }

        m_accepting.store(false, std::memory_order_release);
        wait_for_submitters();
        wait_all();
        m_workersExit.store(true, std::memory_order_release);
        enqueue_stop_signals();

        for (auto& worker : m_workers) {
            if (worker.joinable()) {
                worker.join();
            }
        }
    }

    /**
     * @brief 立即停止线程池（丢弃所有未完成任务）
     */
    void stop_now() {
        if (m_stopped.exchange(true, std::memory_order_acq_rel)) {
            return;
        }

        m_accepting.store(false, std::memory_order_release);
        wait_for_submitters();

        QueueItem discarded;
        while (m_tasks.try_dequeue(discarded)) {
            if (!discarded.is_stop) {
                discarded.fn.reset();
                m_pendingTasks.fetch_sub(1, std::memory_order_acq_rel);
                finish_queued_task();
            }
        }

        m_workersExit.store(true, std::memory_order_release);
        enqueue_stop_signals();

        for (auto& worker : m_workers) {
            if (worker.joinable()) {
                worker.join();
            }
        }
    }

private:
    bool begin_submit() noexcept {
        while (true) {
            if (!m_accepting.load(std::memory_order_acquire)) {
                return false;
            }

            m_submitters.fetch_add(1, std::memory_order_acq_rel);
            if (m_accepting.load(std::memory_order_acquire)) {
                return true;
            }

            end_submit();
        }
    }

    void end_submit() noexcept {
        if (m_submitters.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            m_submitters.notify_all();
        }
    }

    void wait_for_submitters() noexcept {
        size_t submitters = m_submitters.load(std::memory_order_acquire);
        while (submitters != 0) {
            m_submitters.wait(submitters, std::memory_order_acquire);
            submitters = m_submitters.load(std::memory_order_acquire);
        }
    }

    template<typename>
    struct IsStdFunction : std::false_type {};

    template<typename Sig>
    struct IsStdFunction<std::function<Sig>> : std::true_type {};

    template<typename>
    struct IsPackagedTask : std::false_type {};

    template<typename Sig>
    struct IsPackagedTask<std::packaged_task<Sig>> : std::true_type {};

#if defined(__cpp_lib_move_only_function) && (__cpp_lib_move_only_function >= 202110L)
    template<typename...>
    struct IsMoveOnlyFunction : std::false_type {};

    template<typename... Sig>
    struct IsMoveOnlyFunction<std::move_only_function<Sig...>> : std::true_type {};
#endif

    class TaskFn {
    public:
        TaskFn() noexcept = default;
        TaskFn(std::nullptr_t) noexcept {}

        template<typename F>
        requires (!std::is_same_v<std::remove_cvref_t<F>, TaskFn> &&
                  std::is_invocable_r_v<void, std::decay_t<F>&>)
        explicit TaskFn(F&& f) {
            using Decayed = std::decay_t<F>;
            if (is_empty_callable(f)) {
                return;
            }
            if constexpr (kStoreInline<Decayed>) {
                std::construct_at(reinterpret_cast<Decayed*>(m_storage), std::forward<F>(f));
                m_ops = &kInlineOps<Decayed>;
            } else {
                auto* heap_fn = new (std::nothrow) Decayed(std::forward<F>(f));
                if (heap_fn == nullptr) {
                    m_ops = &kAllocFailedOps;
                    return;
                }
                *reinterpret_cast<Decayed**>(m_storage) = heap_fn;
                m_ops = &kHeapOps<Decayed>;
            }
        }

        TaskFn(const TaskFn&) = delete;
        TaskFn& operator=(const TaskFn&) = delete;

        TaskFn(TaskFn&& other) noexcept {
            if (other.m_ops != nullptr) {
                other.m_ops->move_to(other.m_storage, m_storage);
                m_ops = std::exchange(other.m_ops, nullptr);
            }
        }

        TaskFn& operator=(TaskFn&& other) noexcept {
            if (this != &other) {
                reset();
                if (other.m_ops != nullptr) {
                    other.m_ops->move_to(other.m_storage, m_storage);
                    m_ops = std::exchange(other.m_ops, nullptr);
                }
            }
            return *this;
        }

        ~TaskFn() {
            reset();
        }

        void reset() noexcept {
            if (const auto* ops = std::exchange(m_ops, nullptr)) {
                ops->destroy(m_storage);
            }
        }

        [[nodiscard]] bool alloc_failed() const noexcept {
            return m_ops == &kAllocFailedOps;
        }

        [[nodiscard]] explicit operator bool() const noexcept {
            return m_ops != nullptr && m_ops != &kAllocFailedOps;
        }

        void operator()() {
            if (m_ops != nullptr) {
                m_ops->call(m_storage);
            }
        }

    private:
        static constexpr size_t kInlineSize =
            std::max(4 * sizeof(void*), sizeof(std::packaged_task<void()>));
        using Storage = std::byte[kInlineSize];

        template<typename T>
        static constexpr bool kStoreInline =
            sizeof(T) <= kInlineSize &&
            alignof(T) <= alignof(std::max_align_t) &&
            std::is_nothrow_move_constructible_v<T>;

        struct Ops {
            void (*call)(Storage&);
            void (*move_to)(Storage& src, Storage& dst) noexcept;
            void (*destroy)(Storage&) noexcept;
        };

        static constexpr Ops kAllocFailedOps = {
            [](Storage&) {},
            [](Storage&, Storage&) noexcept {},
            [](Storage&) noexcept {},
        };

        template<typename T>
        static constexpr Ops kInlineOps = {
            [](Storage& storage) {
                (void)std::invoke(*std::launder(reinterpret_cast<T*>(storage)));
            },
            [](Storage& src, Storage& dst) noexcept {
                T* src_ptr = std::launder(reinterpret_cast<T*>(src));
                std::construct_at(reinterpret_cast<T*>(dst), std::move(*src_ptr));
                std::destroy_at(src_ptr);
            },
            [](Storage& storage) noexcept {
                std::destroy_at(std::launder(reinterpret_cast<T*>(storage)));
            },
        };

        template<typename T>
        static constexpr Ops kHeapOps = {
            [](Storage& storage) {
                (void)std::invoke(**reinterpret_cast<T**>(storage));
            },
            [](Storage& src, Storage& dst) noexcept {
                *reinterpret_cast<T**>(dst) = *reinterpret_cast<T**>(src);
                *reinterpret_cast<T**>(src) = nullptr;
            },
            [](Storage& storage) noexcept {
                delete *reinterpret_cast<T**>(storage);
                *reinterpret_cast<T**>(storage) = nullptr;
            },
        };

        template<typename F>
        static bool is_empty_callable(const F& f) noexcept {
            using Decayed = std::decay_t<F>;
            if constexpr (std::is_pointer_v<Decayed> || std::is_member_pointer_v<Decayed>) {
                return f == nullptr;
            } else if constexpr (IsPackagedTask<Decayed>::value) {
                return !f.valid();
            } else if constexpr (IsStdFunction<Decayed>::value) {
                return !static_cast<bool>(f);
            }
#if defined(__cpp_lib_move_only_function) && (__cpp_lib_move_only_function >= 202110L)
            else if constexpr (IsMoveOnlyFunction<Decayed>::value) {
                return !static_cast<bool>(f);
            }
#endif
            else {
                return false;
            }
        }

        alignas(std::max_align_t) Storage m_storage{};
        const Ops* m_ops = nullptr;
    };

    struct QueueItem {
        TaskFn fn;
        bool is_stop = false;
    };

    std::expected<void, ThreadPoolError> enqueue_task(TaskFn task) {
        if (task.alloc_failed()) {
            return std::unexpected(ThreadPoolError::kEnqueueFailed);
        }
        if (!begin_submit()) {
            return std::unexpected(ThreadPoolError::kStopped);
        }

        m_pendingTasks.fetch_add(1, std::memory_order_acq_rel);
        m_unfinishedTasks.fetch_add(1, std::memory_order_acq_rel);

        const bool enqueued = m_tasks.enqueue(QueueItem{std::move(task), false});
        if (!enqueued) {
            m_pendingTasks.fetch_sub(1, std::memory_order_acq_rel);
            finish_queued_task();
        }
        end_submit();
        if (!enqueued) {
            return std::unexpected(ThreadPoolError::kEnqueueFailed);
        }

        return {};
    }

    void enqueue_stop_signals() noexcept {
        for (size_t i = 0; i < m_workers.size(); ++i) {
            if (!m_tasks.enqueue(QueueItem{{}, true})) {
                // OOM fallback: workers use wait_dequeue_timed and observe m_stopped without hanging.
                break;
            }
        }
    }

    void finish_queued_task() noexcept {
        if (m_unfinishedTasks.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            m_unfinishedTasks.notify_all();
        }
    }

    void worker_loop() {
        while (true) {
            QueueItem item;
            if (!m_tasks.wait_dequeue_timed(item, std::chrono::milliseconds(20))) {
                if (m_workersExit.load(std::memory_order_acquire)) {
                    return;
                }
                continue;
            }

            if (item.is_stop) {
                if (m_workersExit.load(std::memory_order_acquire)) {
                    return;
                }
                continue;
            }

            m_pendingTasks.fetch_sub(1, std::memory_order_acq_rel);

            if (item.fn) {
                try {
                    item.fn();
                } catch (...) {
                    // 后台线程绝不逃逸用户回调异常；保证完成计数归还。
                }
                item.fn.reset();
            }
            finish_queued_task();
        }
    }

    std::vector<std::thread> m_workers;
    moodycamel::BlockingConcurrentQueue<QueueItem> m_tasks;
    std::atomic<bool> m_accepting{true};
    std::atomic<bool> m_stopped{false};
    std::atomic<bool> m_workersExit{false};
    std::atomic<size_t> m_submitters{0};
    std::atomic<size_t> m_pendingTasks{0};
    std::atomic<size_t> m_unfinishedTasks{0};
};

/**
 * @brief 任务等待器
 * @details 使用 shared_ptr 状态持有引用计数与信号量，即使 wait_for 超时后销毁 TaskWaiter
 *          也不会在后台任务完成时触发 UAF，同时消除 wait_for 的 100% CPU 自旋。
 */
class TaskWaiter {
public:
    TaskWaiter() : m_state(std::make_shared<State>()) {}

    /**
     * @brief 向线程池添加任务并跟踪计数
     * @return 成功返回空 expected，失败返回 ThreadPoolError
     */
    template<typename F>
    std::expected<void, ThreadPoolError> add_task(ThreadPool& pool, F&& f) {
        // 队列条目可能被拒绝或在 stop_now 时丢弃。让唯一的闭包负责归还计数。
        return pool.submit([done = Completion(m_state), func = std::forward<F>(f)]() mutable {
            func();
        });
    }

    /**
     * @brief 阻塞等待所有任务完成
     * @warning 会阻塞当前线程，不要在协程中使用
     */
    void wait() {
        size_t count = m_state->count.load(std::memory_order_acquire);
        while (count != 0) {
            m_state->count.wait(count, std::memory_order_acquire);
            count = m_state->count.load(std::memory_order_acquire);
        }
    }

    /**
     * @brief 带超时的低功耗阻塞等待（无忙等自旋）
     * @warning 会阻塞当前线程，不要在协程中使用
     */
    template<typename Rep, typename Period>
    bool wait_for(const std::chrono::duration<Rep, Period>& timeout) {
        if (m_state->count.load(std::memory_order_acquire) == 0) {
            return true;
        }
        if (timeout <= std::chrono::duration<Rep, Period>::zero()) {
            return m_state->count.load(std::memory_order_acquire) == 0;
        }

        const auto now = std::chrono::steady_clock::now();
        const auto clamped = std::chrono::duration_cast<std::chrono::steady_clock::duration>(timeout);
        const auto deadline = (clamped > std::chrono::steady_clock::time_point::max() - now)
            ? std::chrono::steady_clock::time_point::max()
            : (now + clamped);

        while (m_state->count.load(std::memory_order_acquire) != 0) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }

            m_state->timed_waiters.fetch_add(1, std::memory_order_seq_cst);
            if (m_state->count.load(std::memory_order_seq_cst) == 0) {
                m_state->cancel_timed_waiter();
                return true;
            }

            if (!m_state->sem.try_acquire_until(deadline)) {
                m_state->cancel_timed_waiter(/*drain_permit=*/true);
                return m_state->count.load(std::memory_order_acquire) == 0;
            }
            if (m_state->count.load(std::memory_order_acquire) == 0) {
                return true;
            }
            // 消费到残留许可或跨批次重入，先撤销本次计数再重新注册，避免 timed_waiters 重复累加。
            m_state->cancel_timed_waiter(/*drain_permit=*/false);
        }
        return true;
    }

private:
    struct State {
        std::atomic<size_t> count{0};
        std::atomic<size_t> timed_waiters{0};
        std::counting_semaphore<> sem{0};

        void finish_one() noexcept {
            if (count.fetch_sub(1, std::memory_order_seq_cst) == 1) {
                count.notify_all();
                const size_t waiters = timed_waiters.exchange(0, std::memory_order_seq_cst);
                if (waiters > 0) {
                    sem.release(static_cast<std::ptrdiff_t>(waiters));
                }
            }
        }

        void cancel_timed_waiter(bool drain_permit = true) noexcept {
            size_t observed = timed_waiters.load(std::memory_order_acquire);
            while (observed > 0) {
                if (timed_waiters.compare_exchange_weak(
                        observed, observed - 1,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    return;
                }
            }
            // finish_one() 已将 timed_waiters 清零并释放许可；仅做非阻塞回收，避免并发超时阻塞卡死。
            if (drain_permit) {
                (void)sem.try_acquire();
            }
        }
    };

    struct Completion {
        explicit Completion(std::shared_ptr<State> owner) : state(std::move(owner)) {
            state->count.fetch_add(1, std::memory_order_acq_rel);
        }
        Completion(Completion&&) noexcept = default;
        ~Completion() {
            if (state) state->finish_one();
        }
        std::shared_ptr<State> state;
    };

    std::shared_ptr<State> m_state;
};

} // namespace galay::utils

#endif // GALAY_UTILS_THREAD_HPP
