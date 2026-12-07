#ifndef GALAY_REDIS_DETAILS_POOL_AWAITABLE_H
#define GALAY_REDIS_DETAILS_POOL_AWAITABLE_H

#include "../async/conn_pool.h"

namespace galay::redis
{

    /**
     * @brief 连接池初始化等待体
     */
    class PoolInitializeAwaitable : public galay::kernel::TimeoutSupport<PoolInitializeAwaitable>
    {
    public:
        using Result = RedisVoidResult;
        static constexpr bool kAlwaysReady = true;

        PoolInitializeAwaitable(RedisConnectionPool& pool);
        PoolInitializeAwaitable(const PoolInitializeAwaitable&) = delete;
        PoolInitializeAwaitable& operator=(const PoolInitializeAwaitable&) = delete;
        PoolInitializeAwaitable(PoolInitializeAwaitable&&) noexcept = default;
        PoolInitializeAwaitable& operator=(PoolInitializeAwaitable&&) noexcept = default;

        bool await_ready() const noexcept { return true; }
        template <typename Promise>
        bool await_suspend(std::coroutine_handle<Promise>)
        {
            return false;
        }
        Result await_resume() { return std::move(m_result); }

    private:
        Result m_result;
    };

    /**
     * @brief 连接池获取连接等待体（支持 InlineIoTimeoutTimer 零分配超时与配置级 acquire/connect 超时）
     */
    class PoolAcquireAwaitable : public galay::kernel::TimeoutTimerBinding
    {
    public:
        using Result = std::expected<std::shared_ptr<PooledConnection>, RedisError>;
        static constexpr bool kSupportsPostSuspendTimeoutBind = true;

        PoolAcquireAwaitable(RedisConnectionPool& pool);
        PoolAcquireAwaitable(const PoolAcquireAwaitable&) = delete;
        PoolAcquireAwaitable& operator=(const PoolAcquireAwaitable&) = delete;
        PoolAcquireAwaitable(PoolAcquireAwaitable&&) noexcept = default;
        PoolAcquireAwaitable& operator=(PoolAcquireAwaitable&&) noexcept = default;

        [[nodiscard("timeout() moves the awaitable into a returned WithTimeout wrapper")]]
        auto timeout(std::chrono::milliseconds t) &&
        {
            m_use_config_timeout = false;
            return galay::kernel::WithTimeout<PoolAcquireAwaitable>{std::move(*this), t};
        }

        [[nodiscard("timeout() moves the awaitable into a returned WithTimeout wrapper")]]
        auto timeout(std::chrono::milliseconds t) &
        {
            m_use_config_timeout = false;
            return galay::kernel::WithTimeout<PoolAcquireAwaitable>{*this, t};
        }

        bool await_ready() noexcept;
        template <typename Promise>
        requires requires(const Promise& promise) {
            { promise.task_ref_view() } -> std::same_as<const galay::kernel::TaskRef&>;
        }
        bool await_suspend(std::coroutine_handle<Promise> handle)
        {
            const auto action = prepare_suspend(galay::kernel::Waker(handle));
            bool suspended = false;
            if (action == SuspendAction::Wait) {
                suspended = true;
            } else if (action == SuspendAction::Connect && m_connect_awaitable.has_value()) {
                suspended = m_connect_awaitable->await_suspend(handle);
            }
            if (!suspended) {
                return false;
            }
            if (m_use_config_timeout) {
                auto* waiter_state = handle.promise().task_ref_view().state();
                galay::kernel::Scheduler* scheduler =
                    waiter_state != nullptr ? waiter_state->m_scheduler : nullptr;
                return arm_config_timeout(scheduler, waiter_state, galay::kernel::Waker(handle));
            }
            return true;
        }
        Result await_resume();
        void mark_timeout();

        bool owns_io_registration() noexcept;
        galay::kernel::IOController* io_registration_controller() noexcept;
        uint8_t owned_io_slot_mask() noexcept;
        void bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept;
        void bind_inline_timeout_timer(galay::kernel::InlineIoTimeoutTimer* timer) noexcept;
        void cancel_bound_timeout_timer() noexcept;

    private:
        enum class SuspendAction {
            Ready,
            Connect,
            Wait,
            Error,
        };

        enum class State {
            Invalid,
            Ready,
            Creating,
            Waiting,
            EnqueueFailed,
            TimedOut,
            Error,
        };

        SuspendAction prepare_suspend(galay::kernel::Waker waiter_waker);
        bool arm_config_timeout(galay::kernel::Scheduler* scheduler,
                                galay::kernel::TaskState* waiter_state,
                                galay::kernel::Waker fallback_waker);
        void check_and_apply_config_timeout() noexcept;

        std::optional<RedisConnectOperation> m_connect_awaitable;
        std::optional<RedisError> m_error;
        std::shared_ptr<PooledConnection> m_connection;
        std::shared_ptr<detail::RedisPoolWaiter> m_waiter;
        galay::kernel::InlineIoTimeoutTimer m_config_inline_timer{};
        galay::kernel::TimeoutTimer::ptr m_config_fallback_timer{};
        galay::kernel::Scheduler* m_config_scheduler = nullptr;
        RedisConnectionPool* m_pool = nullptr;
        std::chrono::steady_clock::time_point m_start_time;
        State m_state = State::Invalid;
        bool m_wait_counted = false;
        bool m_use_config_timeout = true;
        bool m_using_config_inline_timer = false;
    };

#ifdef GALAY_SSL_FEATURE_ENABLED
    /**
     * @brief Rediss 连接池初始化等待体
     */
    class RedissPoolInitializeAwaitable
        : public galay::kernel::TimeoutSupport<RedissPoolInitializeAwaitable>
    {
    public:
        using Result = RedisVoidResult;
        static constexpr bool kAlwaysReady = true;

        explicit RedissPoolInitializeAwaitable(RedissConnectionPool& pool);
        RedissPoolInitializeAwaitable(const RedissPoolInitializeAwaitable&) = delete;
        RedissPoolInitializeAwaitable& operator=(const RedissPoolInitializeAwaitable&) = delete;
        RedissPoolInitializeAwaitable(RedissPoolInitializeAwaitable&&) noexcept = default;
        RedissPoolInitializeAwaitable& operator=(RedissPoolInitializeAwaitable&&) noexcept = default;

        bool await_ready() const noexcept { return true; }
        template <typename Promise>
        bool await_suspend(std::coroutine_handle<Promise>)
        {
            return false;
        }
        Result await_resume() { return std::move(m_result); }

    private:
        Result m_result;
    };

    /**
     * @brief Rediss 连接池获取连接等待体
     */
    class RedissPoolAcquireAwaitable : public galay::kernel::TimeoutTimerBinding
    {
    public:
        using Result = std::expected<std::shared_ptr<PooledRedissConnection>, RedisError>;
        static constexpr bool kSupportsPostSuspendTimeoutBind = true;

        explicit RedissPoolAcquireAwaitable(RedissConnectionPool& pool);
        RedissPoolAcquireAwaitable(const RedissPoolAcquireAwaitable&) = delete;
        RedissPoolAcquireAwaitable& operator=(const RedissPoolAcquireAwaitable&) = delete;
        RedissPoolAcquireAwaitable(RedissPoolAcquireAwaitable&&) noexcept = default;
        RedissPoolAcquireAwaitable& operator=(RedissPoolAcquireAwaitable&&) noexcept = default;

        [[nodiscard("timeout() moves the awaitable into a returned WithTimeout wrapper")]]
        auto timeout(std::chrono::milliseconds t) &&
        {
            m_use_config_timeout = false;
            return galay::kernel::WithTimeout<RedissPoolAcquireAwaitable>{std::move(*this), t};
        }

        [[nodiscard("timeout() moves the awaitable into a returned WithTimeout wrapper")]]
        auto timeout(std::chrono::milliseconds t) &
        {
            m_use_config_timeout = false;
            return galay::kernel::WithTimeout<RedissPoolAcquireAwaitable>{*this, t};
        }

        bool await_ready() noexcept;
        template <typename Promise>
        requires requires(const Promise& promise) {
            { promise.task_ref_view() } -> std::same_as<const galay::kernel::TaskRef&>;
        }
        bool await_suspend(std::coroutine_handle<Promise> handle)
        {
            const auto action = prepare_suspend(galay::kernel::Waker(handle));
            bool suspended = false;
            if (action == SuspendAction::Wait) {
                suspended = true;
            } else if (action == SuspendAction::Connect && m_connect_awaitable.has_value()) {
                suspended = m_connect_awaitable->await_suspend(handle);
            }
            if (!suspended) {
                return false;
            }
            if (m_use_config_timeout) {
                auto* waiter_state = handle.promise().task_ref_view().state();
                galay::kernel::Scheduler* scheduler =
                    waiter_state != nullptr ? waiter_state->m_scheduler : nullptr;
                return arm_config_timeout(scheduler, waiter_state, galay::kernel::Waker(handle));
            }
            return true;
        }
        Result await_resume();
        void mark_timeout();

        bool owns_io_registration() noexcept;
        galay::kernel::IOController* io_registration_controller() noexcept;
        uint8_t owned_io_slot_mask() noexcept;
        void bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept;
        void bind_inline_timeout_timer(galay::kernel::InlineIoTimeoutTimer* timer) noexcept;
        void cancel_bound_timeout_timer() noexcept;

    private:
        enum class SuspendAction {
            Ready,
            Connect,
            Wait,
            Error,
        };

        enum class State {
            Invalid,
            Ready,
            Creating,
            Waiting,
            EnqueueFailed,
            TimedOut,
            Error,
        };

        SuspendAction prepare_suspend(galay::kernel::Waker waiter_waker);
        bool arm_config_timeout(galay::kernel::Scheduler* scheduler,
                                galay::kernel::TaskState* waiter_state,
                                galay::kernel::Waker fallback_waker);
        void check_and_apply_config_timeout() noexcept;

        std::optional<detail::RedissConnectOperation> m_connect_awaitable;
        std::optional<RedisError> m_error;
        std::shared_ptr<PooledRedissConnection> m_connection;
        std::shared_ptr<detail::RedissPoolWaiter> m_waiter;
        galay::kernel::InlineIoTimeoutTimer m_config_inline_timer{};
        galay::kernel::TimeoutTimer::ptr m_config_fallback_timer{};
        galay::kernel::Scheduler* m_config_scheduler = nullptr;
        RedissConnectionPool* m_pool = nullptr;
        std::chrono::steady_clock::time_point m_start_time;
        State m_state = State::Invalid;
        bool m_wait_counted = false;
        bool m_use_config_timeout = true;
        bool m_using_config_inline_timer = false;
    };
#endif

} // namespace galay::redis

#endif // GALAY_REDIS_DETAILS_POOL_AWAITABLE_H
