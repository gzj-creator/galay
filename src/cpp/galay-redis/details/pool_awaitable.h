#ifndef GALAY_REDIS_DETAILS_POOL_AWAITABLE_H
#define GALAY_REDIS_DETAILS_POOL_AWAITABLE_H

#include "../async/conn_pool.h"

namespace galay::redis
{
    namespace detail
    {
        /**
         * @brief 通用连接池初始化等待体基类
         */
        template <typename PoolT, typename DerivedT>
        class BasicPoolInitializeAwaitable : public galay::kernel::TimeoutSupport<DerivedT>
        {
        public:
            using Result = RedisVoidResult;
            static constexpr bool kAlwaysReady = true;

            BasicPoolInitializeAwaitable(const BasicPoolInitializeAwaitable&) = delete;
            BasicPoolInitializeAwaitable& operator=(const BasicPoolInitializeAwaitable&) = delete;
            BasicPoolInitializeAwaitable(BasicPoolInitializeAwaitable&&) noexcept = default;
            BasicPoolInitializeAwaitable& operator=(BasicPoolInitializeAwaitable&&) noexcept = default;

            bool await_ready() const noexcept { return true; }
            template <typename Promise>
            bool await_suspend(std::coroutine_handle<Promise>)
            {
                return false;
            }
            Result await_resume() { return std::move(m_result); }

        protected:
            explicit BasicPoolInitializeAwaitable(Result result) noexcept
                : m_result(std::move(result))
            {
            }

        private:
            Result m_result;
        };

        /**
         * @brief 通用连接池获取连接等待体基类（TCP 与 TLS 共用同一无锁状态机）
         */
        template <typename PoolT, typename DerivedT>
        class BasicPoolAcquireAwaitable : public galay::kernel::TimeoutTimerBinding
        {
        public:
            using PooledConnectionType = typename PoolT::PooledConnectionType;
            using WaiterType = typename PoolT::WaiterType;
            using ConnectOperationType = typename PoolT::ConnectOperationType;
            using Result = std::expected<std::shared_ptr<PooledConnectionType>, RedisError>;
            static constexpr bool kSupportsPostSuspendTimeoutBind = true;

            explicit BasicPoolAcquireAwaitable(PoolT& pool) noexcept;
            BasicPoolAcquireAwaitable(const BasicPoolAcquireAwaitable&) = delete;
            BasicPoolAcquireAwaitable& operator=(const BasicPoolAcquireAwaitable&) = delete;
            BasicPoolAcquireAwaitable(BasicPoolAcquireAwaitable&& other) noexcept;
            BasicPoolAcquireAwaitable& operator=(BasicPoolAcquireAwaitable&& other) noexcept;
            ~BasicPoolAcquireAwaitable() noexcept;

            [[nodiscard("timeout() moves the awaitable into a returned timed awaitable")]]
            DerivedT timeout(std::chrono::milliseconds t) && noexcept
            {
                m_has_timeout_override = true;
                m_timeout_override = t;
                return std::move(static_cast<DerivedT&>(*this));
            }

            [[nodiscard("timeout() moves the awaitable into a returned timed awaitable")]]
            DerivedT timeout(std::chrono::milliseconds t) & noexcept
            {
                m_has_timeout_override = true;
                m_timeout_override = t;
                return std::move(static_cast<DerivedT&>(*this));
            }

            bool await_ready() noexcept;
            template <typename Promise>
            requires requires(const Promise& promise) {
                { promise.task_ref_view() } -> std::same_as<const galay::kernel::TaskRef&>;
            }
            bool await_suspend(std::coroutine_handle<Promise> handle)
            {
                const auto action = static_cast<DerivedT*>(this)->prepare_suspend(
                    galay::kernel::Waker(handle));
                bool suspended = false;
                if (action == SuspendAction::Wait) {
                    suspended = true;
                } else if (action == SuspendAction::Connect && m_connect_awaitable.has_value()) {
                    suspended = m_connect_awaitable->await_suspend(handle);
                }
                if (!suspended) {
                    return false;
                }
                auto* waiter_state = handle.promise().task_ref_view().state();
                galay::kernel::Scheduler* scheduler =
                    waiter_state != nullptr ? waiter_state->m_scheduler : nullptr;
                if (!arm_config_timeout(scheduler, waiter_state, galay::kernel::Waker(handle))) {
                    return false;
                }
                return finalize_wait_suspend();
            }

            bool owns_io_registration() noexcept;
            galay::kernel::IOController* io_registration_controller() noexcept;
            uint8_t owned_io_slot_mask() noexcept;
            void bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept;
            void bind_inline_timeout_timer(galay::kernel::InlineIoTimeoutTimer* timer) noexcept;
            void cancel_bound_timeout_timer() noexcept;

        protected:
            enum class SuspendAction
            {
                Ready,
                Connect,
                Wait,
                Error,
            };

            enum class State
            {
                Invalid,
                Ready,
                Creating,
                Waiting,
                EnqueueFailed,
                TimedOut,
                Error,
            };

            SuspendAction prepare_suspend_impl(galay::kernel::Waker waiter_waker);
            Result await_resume_impl();
            void mark_timeout_impl();

        private:
            bool abort_for_immediate_timeout(galay::kernel::Scheduler* scheduler) noexcept;
            bool arm_config_timeout(galay::kernel::Scheduler* scheduler,
                                    galay::kernel::TaskState* waiter_state,
                                    galay::kernel::Waker fallback_waker);
            bool finalize_wait_suspend() noexcept;
            void cancel_armed_config_timeout() noexcept;
            void cancel_pending_on_destroy() noexcept;
            void check_and_apply_config_timeout() noexcept;

            std::optional<ConnectOperationType> m_connect_awaitable;
            std::optional<RedisError> m_error;
            std::shared_ptr<PooledConnectionType> m_connection;
            std::shared_ptr<WaiterType> m_waiter;
            galay::kernel::InlineIoTimeoutTimer m_config_inline_timer{};
            galay::kernel::TimeoutTimer::ptr m_config_fallback_timer{};
            galay::kernel::Timer::ptr m_wait_fallback_timer{};
            galay::kernel::Scheduler* m_config_scheduler = nullptr;
            std::shared_ptr<typename PoolT::State> m_pool;
            std::chrono::steady_clock::time_point m_start_time{};
            std::chrono::milliseconds m_timeout_override{-1};
            State m_state = State::Invalid;
            bool m_wait_counted = false;
            bool m_has_timeout_override = false;
            bool m_using_config_inline_timer = false;
        };
    } // namespace detail

    /**
     * @brief Redis 连接池初始化等待体
     */
    class PoolInitializeAwaitable
        : public detail::BasicPoolInitializeAwaitable<RedisConnectionPool, PoolInitializeAwaitable>
    {
    public:
        explicit PoolInitializeAwaitable(RedisConnectionPool& pool);
    };

    /**
     * @brief Redis 连接池获取连接等待体
     */
    class PoolAcquireAwaitable
        : public detail::BasicPoolAcquireAwaitable<RedisConnectionPool, PoolAcquireAwaitable>
    {
        using Base = detail::BasicPoolAcquireAwaitable<RedisConnectionPool, PoolAcquireAwaitable>;
        friend Base;

    public:
        using Base::Base;
        Result await_resume();
        void mark_timeout();

    private:
        SuspendAction prepare_suspend(galay::kernel::Waker waiter_waker);
    };

#ifdef GALAY_SSL_FEATURE_ENABLED
    /**
     * @brief Rediss 连接池初始化等待体
     */
    class RedissPoolInitializeAwaitable
        : public detail::BasicPoolInitializeAwaitable<RedissConnectionPool, RedissPoolInitializeAwaitable>
    {
    public:
        explicit RedissPoolInitializeAwaitable(RedissConnectionPool& pool);
    };

    /**
     * @brief Rediss 连接池获取连接等待体
     */
    class RedissPoolAcquireAwaitable
        : public detail::BasicPoolAcquireAwaitable<RedissConnectionPool, RedissPoolAcquireAwaitable>
    {
        using Base = detail::BasicPoolAcquireAwaitable<RedissConnectionPool, RedissPoolAcquireAwaitable>;
        friend Base;

    public:
        using Base::Base;
        Result await_resume();
        void mark_timeout();

    private:
        SuspendAction prepare_suspend(galay::kernel::Waker waiter_waker);
    };
#endif

} // namespace galay::redis

#endif // GALAY_REDIS_DETAILS_POOL_AWAITABLE_H
