#ifndef GALAY_REDIS_DETAILS_POOL_AWAITABLE_INL
#define GALAY_REDIS_DETAILS_POOL_AWAITABLE_INL

/**
 * @file pool_awaitable.inl
 * @brief Redis/Rediss 连接池通用等待体模板实现
 * @details 仅由 async/conn_pool.cc 在内部计数与错误辅助函数定义后包含。
 */

    namespace detail
    {
        template <typename WaiterT>
        class PoolWaitTimeoutTimer final : public galay::kernel::Timer
        {
        public:
            PoolWaitTimeoutTimer(std::chrono::milliseconds duration,
                                 std::weak_ptr<WaiterT> waiter)
                : galay::kernel::Timer(duration)
                , m_waiter(std::move(waiter))
            {
            }

            void handle_timeout() override
            {
                if (cancelled()) {
                    return;
                }
                galay::kernel::Timer::handle_timeout();
                if (auto waiter = m_waiter.lock()) {
                    if (detail::try_complete_waiter(waiter->state,
                                                    detail::PoolWaiterState::TimedOut)) {
                        wake_pool_waiter(*waiter);
                    }
                }
            }

            void on_wheel_clear() noexcept override
            {
                m_waiter.reset();
            }

        private:
            std::weak_ptr<WaiterT> m_waiter;
        };

        template <typename PoolT, typename DerivedT>
        BasicPoolAcquireAwaitable<PoolT, DerivedT>::BasicPoolAcquireAwaitable(PoolT& pool) noexcept
            : m_pool(pool.m_state)
        {
        }

        template <typename PoolT, typename DerivedT>
        BasicPoolAcquireAwaitable<PoolT, DerivedT>::BasicPoolAcquireAwaitable(
            BasicPoolAcquireAwaitable&& other) noexcept
            : galay::kernel::TimeoutTimerBinding([&other]() noexcept -> TimeoutTimerBinding&& {
                  if (other.m_using_config_inline_timer) {
                      other.cancel_bound_timeout_timer();
                      other.m_config_inline_timer.cancel_on_owner();
                      other.m_using_config_inline_timer = false;
                  }
                  return std::move(static_cast<TimeoutTimerBinding&>(other));
              }())
            , m_connect_awaitable(std::move(other.m_connect_awaitable))
            , m_error(std::move(other.m_error))
            , m_connection(std::move(other.m_connection))
            , m_waiter(std::move(other.m_waiter))
            , m_config_fallback_timer(std::move(other.m_config_fallback_timer))
            , m_wait_fallback_timer(std::move(other.m_wait_fallback_timer))
            , m_config_scheduler(std::exchange(other.m_config_scheduler, nullptr))
            , m_pool(std::exchange(other.m_pool, nullptr))
            , m_start_time(other.m_start_time)
            , m_timeout_override(other.m_timeout_override)
            , m_state(std::exchange(other.m_state, State::Invalid))
            , m_wait_counted(std::exchange(other.m_wait_counted, false))
            , m_has_timeout_override(std::exchange(other.m_has_timeout_override, false))
            , m_using_config_inline_timer(false)
        {
            if (m_config_fallback_timer != nullptr) {
                bind_timeout_timer(m_config_fallback_timer.get());
            }
        }

        template <typename PoolT, typename DerivedT>
        BasicPoolAcquireAwaitable<PoolT, DerivedT>&
        BasicPoolAcquireAwaitable<PoolT, DerivedT>::operator=(
            BasicPoolAcquireAwaitable&& other) noexcept
        {
            if (this != &other) {
                cancel_pending_on_destroy();
                if (other.m_using_config_inline_timer) {
                    other.cancel_bound_timeout_timer();
                    other.m_config_inline_timer.cancel_on_owner();
                    other.m_using_config_inline_timer = false;
                }
                galay::kernel::TimeoutTimerBinding::operator=(std::move(other));
                m_connect_awaitable = std::move(other.m_connect_awaitable);
                m_error = std::move(other.m_error);
                m_connection = std::move(other.m_connection);
                m_waiter = std::move(other.m_waiter);
                m_config_fallback_timer = std::move(other.m_config_fallback_timer);
                m_wait_fallback_timer = std::move(other.m_wait_fallback_timer);
                m_config_scheduler = std::exchange(other.m_config_scheduler, nullptr);
                m_pool = std::exchange(other.m_pool, nullptr);
                m_start_time = other.m_start_time;
                m_timeout_override = other.m_timeout_override;
                m_state = std::exchange(other.m_state, State::Invalid);
                m_wait_counted = std::exchange(other.m_wait_counted, false);
                m_has_timeout_override = std::exchange(other.m_has_timeout_override, false);
                m_using_config_inline_timer = false;
                if (m_config_fallback_timer != nullptr) {
                    bind_timeout_timer(m_config_fallback_timer.get());
                }
            }
            return *this;
        }

        template <typename PoolT, typename DerivedT>
        BasicPoolAcquireAwaitable<PoolT, DerivedT>::~BasicPoolAcquireAwaitable() noexcept
        {
            cancel_pending_on_destroy();
        }

        template <typename PoolT, typename DerivedT>
        void BasicPoolAcquireAwaitable<PoolT, DerivedT>::cancel_armed_config_timeout() noexcept
        {
            if (m_using_config_inline_timer) {
                m_using_config_inline_timer = false;
                m_config_inline_timer.cancel_on_owner();
            }
            if (auto timer = std::move(m_config_fallback_timer)) {
                timer->clear_waker();
                timer->cancel();
            }
            if (auto wait_timer = std::move(m_wait_fallback_timer)) {
                wait_timer->cancel();
            }
            cancel_bound_timeout_timer();
        }

        template <typename PoolT, typename DerivedT>
        void BasicPoolAcquireAwaitable<PoolT, DerivedT>::cancel_pending_on_destroy() noexcept
        {
            cancel_armed_config_timeout();
            if (m_state == State::Waiting) {
                if (m_wait_counted && m_pool != nullptr) {
                    decrement_counter(m_pool->m_waiting_requests);
                    m_wait_counted = false;
                }
                if (m_waiter != nullptr) {
                    m_waiter->waker.clear_waker();
                    if (!detail::try_complete_waiter(m_waiter->state,
                                                     detail::PoolWaiterState::Cancelled)) {
                        if (m_waiter->state.load(std::memory_order_acquire) ==
                                detail::PoolWaiterState::Completed &&
                            m_waiter->connection != nullptr && m_pool != nullptr) {
                            m_pool->record_lease_acquired(m_pool->is_on_owner_scheduler());
                            m_pool->release(std::move(m_waiter->connection));
                        }
                    }
                    m_waiter.reset();
                }
                m_state = State::Invalid;
            } else if (m_state == State::Ready && m_connection != nullptr && m_pool != nullptr) {
                m_pool->release(std::move(m_connection));
                m_state = State::Invalid;
            } else if (m_state == State::Creating && m_connection != nullptr && m_pool != nullptr) {
                m_connect_awaitable.reset();
                m_pool->destroy_connection_slot(m_connection);
                m_state = State::Invalid;
            }
        }

        template <typename PoolT, typename DerivedT>
        bool BasicPoolAcquireAwaitable<PoolT, DerivedT>::await_ready() noexcept
        {
            if (m_state != State::Invalid) {
                return m_state == State::Ready;
            }
            if (m_pool == nullptr || !m_pool->m_is_initialized.load(std::memory_order_acquire) ||
                m_pool->m_is_shutting_down.load(std::memory_order_acquire)) {
                return false;
            }
            const bool on_owner = m_pool->is_on_owner_scheduler();
            if (on_owner) {
                m_connection = m_pool->try_pop_owner_lifo();
                if (m_connection) {
                    m_pool->record_lease_acquired(true);
                    m_state = State::Ready;
                    return true;
                }
                if (m_pool->m_idle_connections.load(std::memory_order_relaxed) == 0) {
                    return false;
                }
            }
            m_connection = m_pool->try_acquire_available(false);
            if (m_connection) {
                m_pool->record_lease_acquired(on_owner);
                m_state = State::Ready;
                return true;
            }
            return false;
        }

        template <typename PoolT, typename DerivedT>
        typename BasicPoolAcquireAwaitable<PoolT, DerivedT>::SuspendAction
        BasicPoolAcquireAwaitable<PoolT, DerivedT>::prepare_suspend_impl(
            galay::kernel::Waker waiter_waker)
        {
            m_start_time = std::chrono::steady_clock::now();
            if (m_pool == nullptr) {
                m_state = State::Error;
                set_acquire_error(m_error, RedisErrorType::kInternal, "Connection pool is missing");
                return SuspendAction::Error;
            }
            if (!m_pool->m_is_initialized.load(std::memory_order_acquire)) {
                m_state = State::Error;
                set_acquire_error(m_error, RedisErrorType::kInternal, "Connection pool not initialized");
                return SuspendAction::Error;
            }
            if (m_pool->m_is_shutting_down.load(std::memory_order_acquire)) {
                m_state = State::Error;
                set_acquire_error(m_error, RedisErrorType::kInternal, "Connection pool is shutting down");
                return SuspendAction::Error;
            }

            const bool on_owner = m_pool->is_on_owner_scheduler();
            if (on_owner) {
                m_connection = m_pool->try_pop_owner_lifo();
                if (m_connection) {
                    m_pool->record_lease_acquired(true);
                    m_state = State::Ready;
                    m_pool->record_acquire_stats(m_start_time);
                    return SuspendAction::Ready;
                }
            } else {
                m_pool->enable_multi_scheduler_mode();
            }

            m_connection = m_pool->try_acquire_available(true);
            if (m_connection) {
                if (m_connection->needs_connect()) {
                    m_state = State::Creating;
                } else {
                    m_pool->record_lease_acquired(on_owner);
                    m_state = State::Ready;
                }
            }

            if (m_state == State::Ready || m_state == State::Creating) {
            } else if ((m_connection = m_pool->create_connection_slot())) {
                m_state = State::Creating;
            } else {
                try {
                    m_waiter = std::make_shared<WaiterType>(std::move(waiter_waker));
                } catch (...) {
                    m_state = State::EnqueueFailed;
                    return SuspendAction::Error;
                }
                if (m_waiter == nullptr) {
                    m_state = State::EnqueueFailed;
                    return SuspendAction::Error;
                }
                if (!m_pool->enqueue_waiter(m_waiter)) {
                    m_state = State::EnqueueFailed;
                    m_waiter->waker.clear_waker();
                    m_waiter.reset();
                    return SuspendAction::Error;
                }
                increment_counter(m_pool->m_waiting_requests, size_t{1}, std::memory_order_acq_rel);
                m_wait_counted = true;
                m_state = State::Waiting;
                if (m_pool->m_idle_connections.load(std::memory_order_acquire) > 0 ||
                    m_pool->m_owner_idle_count.load(std::memory_order_acquire) > 0) {
                    if (!on_owner && m_pool->m_owner_idle_count.load(std::memory_order_acquire) > 0) {
                        m_pool->schedule_owner_lifo_flush();
                    }
                    const bool woke_waiter = m_pool->wake_one_waiter_from_available();
                    if (!woke_waiter && m_pool->m_idle_connections.load(std::memory_order_acquire) > 0) {
                        REDIS_LOG_DEBUG("[client]", "Redis pool waiter queued while idle wake raced");
                    }
                } else if (m_pool->m_live_connections.load(std::memory_order_acquire) <
                           m_pool->m_config.max_connections) {
                    m_pool->notify_waiter_on_capacity_freed();
                }
                return SuspendAction::Wait;
            }

            if (m_state == State::Ready) {
                m_pool->record_acquire_stats(m_start_time);
                return SuspendAction::Ready;
            }
            if (m_state != State::Creating || !m_connection) {
                if (m_connection) {
                    m_pool->destroy_connection_slot(m_connection);
                    m_connection.reset();
                }
                m_state = State::Error;
                set_acquire_error(m_error, RedisErrorType::kInternal, "Invalid connection acquire state");
                return SuspendAction::Error;
            }

            try {
                RedisConnectOptions options;
                options.username = m_pool->m_config.username;
                options.password = m_pool->m_config.password;
                options.db_index = m_pool->m_config.db_index;
                options.version = m_pool->m_config.version;
                m_connect_awaitable.emplace(
                    m_connection->get()->connect(
                        m_pool->m_config.host, m_pool->m_config.port, std::move(options)));
            } catch (...) {
                m_pool->destroy_connection_slot(m_connection);
                m_connection.reset();
                m_state = State::Error;
                set_acquire_error(m_error,
                                  RedisErrorType::kInternal,
                                  "Failed to initialize Redis connect awaitable");
                return SuspendAction::Error;
            }
            return SuspendAction::Connect;
        }

        template <typename PoolT, typename DerivedT>
        bool BasicPoolAcquireAwaitable<PoolT, DerivedT>::abort_for_immediate_timeout(
            galay::kernel::Scheduler* scheduler) noexcept
        {
            if (m_state == State::Waiting) {
                try {
                    static_cast<DerivedT*>(this)->mark_timeout();
                } catch (...) {
                    m_state = State::Error;
                    m_error.emplace(RedisErrorType::kInternal);
                    return false;
                }
                return m_state == State::Waiting;
            }
            if (!owns_io_registration()) {
                return true;
            }
            if (scheduler != nullptr) {
                if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
                    const uint8_t mask = owned_io_slot_mask();
                    if (mask != 0) {
                        (void)galay::kernel::detail::remove_timed_out_io_registration(
                            scheduler, ctrl, mask);
                    }
                }
            }
            try {
                static_cast<DerivedT*>(this)->mark_timeout();
            } catch (...) {
                if (m_state == State::Creating) {
                    m_connect_awaitable.reset();
                    if (m_connection != nullptr && m_pool != nullptr) {
                        m_pool->destroy_connection_slot(m_connection);
                        m_connection.reset();
                    }
                }
                m_state = State::Error;
                m_error.emplace(RedisErrorType::kInternal);
            }
            return false;
        }

        template <typename PoolT, typename DerivedT>
        bool BasicPoolAcquireAwaitable<PoolT, DerivedT>::finalize_wait_suspend() noexcept
        {
            if (m_state != State::Waiting || m_waiter == nullptr) {
                return true;
            }
            if (m_waiter->waker.arm()) {
                return true;
            }
            cancel_armed_config_timeout();
            return false;
        }

        template <typename PoolT, typename DerivedT>
        bool BasicPoolAcquireAwaitable<PoolT, DerivedT>::arm_config_timeout(
            galay::kernel::Scheduler* scheduler,
            galay::kernel::TaskState* waiter_state,
            galay::kernel::Waker fallback_waker)
        {
            if (m_pool == nullptr) {
                return true;
            }
            if (m_state == State::Waiting && m_waiter != nullptr &&
                m_waiter->state.load(std::memory_order_acquire) != detail::PoolWaiterState::Waiting) {
                return true;
            }
            const std::chrono::milliseconds duration = m_has_timeout_override
                ? m_timeout_override
                : ((m_state == State::Creating)
                       ? m_pool->m_config.connect_timeout
                       : m_pool->m_config.acquire_timeout);
            if (!m_has_timeout_override && duration < std::chrono::milliseconds(0)) {
                return true;
            }
            if (scheduler == nullptr || duration <= std::chrono::milliseconds(0)) {
                return abort_for_immediate_timeout(scheduler);
            }

            m_config_scheduler = scheduler;
            if (m_state == State::Waiting) {
                galay::kernel::Timer::ptr wait_timer;
                try {
                    wait_timer = std::make_shared<PoolWaitTimeoutTimer<WaiterType>>(duration, m_waiter);
                } catch (...) {
                    return abort_for_immediate_timeout(scheduler);
                }
                if (wait_timer == nullptr) {
                    return abort_for_immediate_timeout(scheduler);
                }
                m_wait_fallback_timer = wait_timer;
                if (!scheduler->add_timer(wait_timer)) {
                    wait_timer->cancel();
                    m_wait_fallback_timer.reset();
                    return abort_for_immediate_timeout(scheduler);
                }
                return true;
            }

            if (scheduler->type() == galay::kernel::kIOScheduler &&
                galay::kernel::detail::current_scheduler() == scheduler) {
                m_config_inline_timer.arm_on_owner(duration, waiter_state);
                bind_inline_timeout_timer(&m_config_inline_timer);
                const bool added = scheduler->add_raw_timer(&m_config_inline_timer);
                m_config_inline_timer.finish_arming();
                if (!added || m_config_inline_timer.timed_out()) {
                    cancel_bound_timeout_timer();
                    m_config_inline_timer.cancel_on_owner();
                    return abort_for_immediate_timeout(scheduler);
                }
                m_using_config_inline_timer = true;
                return true;
            }

            galay::kernel::TimeoutTimer::ptr timer;
            try {
                timer = galay::kernel::TimeoutTimer::create(duration);
            } catch (...) {
                return abort_for_immediate_timeout(scheduler);
            }
            if (timer == nullptr) {
                return abort_for_immediate_timeout(scheduler);
            }
            m_config_fallback_timer = timer;
            timer->set_waker(std::move(fallback_waker));
            bind_timeout_timer(timer.get());
            if (!scheduler->add_timer(timer)) {
                timer->timeout_now();
            }
            if (timer->arm_io_waker()) {
                return true;
            }
            cancel_bound_timeout_timer();
            timer->clear_waker();
            timer->cancel();
            m_config_fallback_timer.reset();
            return abort_for_immediate_timeout(scheduler);
        }

        template <typename PoolT, typename DerivedT>
        void BasicPoolAcquireAwaitable<PoolT, DerivedT>::check_and_apply_config_timeout() noexcept
        {
            if (m_using_config_inline_timer) {
                m_using_config_inline_timer = false;
                const bool timed_out = m_config_inline_timer.timed_out();
                m_config_inline_timer.cancel_on_owner();
                if (timed_out && owns_io_registration()) {
                    if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
                        const uint8_t mask = owned_io_slot_mask();
                        if (mask != 0) {
                            (void)galay::kernel::detail::remove_timed_out_io_registration(
                                m_config_scheduler, ctrl, mask);
                        }
                    }
                    try {
                        static_cast<DerivedT*>(this)->mark_timeout();
                    } catch (...) {
                        if (m_state == State::Creating) {
                            m_connect_awaitable.reset();
                            if (m_connection != nullptr && m_pool != nullptr) {
                                m_pool->destroy_connection_slot(m_connection);
                                m_connection.reset();
                            }
                        }
                        m_state = State::Error;
                        m_error.emplace(RedisErrorType::kTimeout);
                    }
                }
                return;
            }

            if (auto wait_timer = std::move(m_wait_fallback_timer)) {
                wait_timer->cancel();
            }

            if (auto timer = std::move(m_config_fallback_timer)) {
                const bool timed_out = timer->timeouted();
                timer->clear_waker();
                if (timed_out && owns_io_registration()) {
                    if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
                        const uint8_t mask = owned_io_slot_mask();
                        if (mask != 0) {
                            (void)galay::kernel::detail::remove_timed_out_io_registration(
                                m_config_scheduler, ctrl, mask);
                        }
                    }
                    try {
                        static_cast<DerivedT*>(this)->mark_timeout();
                    } catch (...) {
                        if (m_state == State::Creating) {
                            m_connect_awaitable.reset();
                            if (m_connection != nullptr && m_pool != nullptr) {
                                m_pool->destroy_connection_slot(m_connection);
                                m_connection.reset();
                            }
                        }
                        m_state = State::Error;
                        m_error.emplace(RedisErrorType::kTimeout);
                    }
                }
                timer->cancel();
            }
        }

        template <typename PoolT, typename DerivedT>
        typename BasicPoolAcquireAwaitable<PoolT, DerivedT>::Result
        BasicPoolAcquireAwaitable<PoolT, DerivedT>::await_resume_impl()
        {
            if (m_waiter != nullptr) {
                m_waiter->waker.clear_waker();
            }
            check_and_apply_config_timeout();
            cancel_bound_timeout_timer();

            if (m_state == State::Ready) {
                m_state = State::Invalid;
                return std::move(m_connection);
            }

            if (m_state == State::Creating) {
                if (!m_connect_awaitable.has_value() || !m_connection) {
                    m_state = State::Invalid;
                    return std::unexpected(RedisError(
                        RedisErrorType::kInternal,
                        "Missing Redis connect awaitable"));
                }

                auto connect_result = m_connect_awaitable->await_resume();
                m_connect_awaitable.reset();
                if (!connect_result) {
                    if (m_pool != nullptr) {
                        m_pool->destroy_connection_slot(m_connection);
                    }
                    m_state = State::Invalid;
                    m_connection.reset();
                    return std::unexpected(connect_result.error());
                }

                if (m_pool->m_is_shutting_down.load(std::memory_order_acquire)) {
                    m_pool->destroy_connection_slot_internal(m_connection, false);
                    m_state = State::Invalid;
                    return std::unexpected(RedisError(
                        RedisErrorType::kConnectionClosed, "Connection pool shut down while connecting"));
                }
                m_connection->set_healthy(true);
                m_connection->update_last_used();
                if (m_pool != nullptr) {
                    m_pool->record_lease_acquired(m_pool->is_on_owner_scheduler());
                    m_pool->record_acquire_stats(m_start_time);
                }
                m_state = State::Invalid;
                return std::move(m_connection);
            }

            if (m_state == State::Waiting) {
                if (m_wait_counted && m_pool != nullptr) {
                    decrement_counter(m_pool->m_waiting_requests);
                    m_wait_counted = false;
                }

                std::shared_ptr<PooledConnectionType> connection;
                std::optional<RedisError> waiter_error;
                if (m_pool != nullptr && m_waiter != nullptr) {
                    const auto waiter_state = m_waiter->state.load(std::memory_order_acquire);
                    if (waiter_state == detail::PoolWaiterState::Completed) {
                        connection = std::move(m_waiter->connection);
                    } else if (waiter_state == detail::PoolWaiterState::TimedOut) {
                        m_waiter.reset();
                        m_state = State::Invalid;
                        return std::unexpected(RedisError(
                            RedisErrorType::kTimeout,
                            "Timed out waiting for Redis pool connection"));
                    } else if (waiter_state == detail::PoolWaiterState::Failed &&
                               m_waiter->error.has_value()) {
                        waiter_error = std::move(*m_waiter->error);
                    } else if (waiter_state == detail::PoolWaiterState::Cancelled) {
                        waiter_error = RedisError(
                            RedisErrorType::kConnectionClosed,
                            "Connection pool shut down while waiting for connection");
                    } else if (detail::try_complete_waiter(
                                   m_waiter->state, detail::PoolWaiterState::Cancelled)) {
                        waiter_error = RedisError(
                            RedisErrorType::kInternal,
                            "Redis pool waiter resumed without completion");
                    } else if (m_waiter->state.load(std::memory_order_acquire) ==
                               detail::PoolWaiterState::Completed) {
                        connection = std::move(m_waiter->connection);
                    }
                }
                m_waiter.reset();
                m_state = State::Invalid;
                if (connection) {
                    if (m_pool != nullptr) {
                        m_pool->record_lease_acquired(m_pool->is_on_owner_scheduler());
                        m_pool->record_acquire_stats(m_start_time);
                    }
                    m_connection = std::move(connection);
                    return std::move(m_connection);
                }
                if (waiter_error.has_value()) {
                    return std::unexpected(std::move(*waiter_error));
                }
                return std::unexpected(RedisError(
                    RedisErrorType::kInternal,
                    "Failed to acquire connection after wakeup"));
            }

            if (m_state == State::TimedOut) {
                m_waiter.reset();
                m_state = State::Invalid;
                return std::unexpected(RedisError(
                    RedisErrorType::kTimeout,
                    "Timed out waiting for Redis pool connection"));
            }

            if (m_state == State::EnqueueFailed) {
                m_state = State::Invalid;
                return std::unexpected(RedisError(
                    RedisErrorType::kInternal,
                    "Failed to enqueue Redis pool waiter"));
            }

            if (m_state == State::Error && m_error.has_value()) {
                auto error = std::move(*m_error);
                m_error.reset();
                m_state = State::Invalid;
                return std::unexpected(std::move(error));
            }

            m_state = State::Invalid;
            return std::unexpected(RedisError(
                RedisErrorType::kInternal,
                "Invalid Redis pool acquire state"));
        }

        template <typename PoolT, typename DerivedT>
        void BasicPoolAcquireAwaitable<PoolT, DerivedT>::mark_timeout_impl()
        {
            if (m_state == State::Creating && m_connect_awaitable.has_value()) {
                m_connect_awaitable->mark_timeout();
                return;
            }
            if (m_state == State::Waiting) {
                if (m_waiter != nullptr) {
                    if (!detail::try_complete_waiter(m_waiter->state,
                                                     detail::PoolWaiterState::TimedOut)) {
                        return;
                    }
                    m_waiter->waker.clear_waker();
                }
                if (m_wait_counted && m_pool != nullptr) {
                    decrement_counter(m_pool->m_waiting_requests);
                    m_wait_counted = false;
                }
            }
            m_state = State::TimedOut;
        }

        template <typename PoolT, typename DerivedT>
        bool BasicPoolAcquireAwaitable<PoolT, DerivedT>::owns_io_registration() noexcept
        {
            if (m_state == State::Creating && m_connect_awaitable.has_value()) {
                return m_connect_awaitable->owns_io_registration();
            }
            if (m_state == State::Waiting) {
                return m_waiter == nullptr ||
                       m_waiter->state.load(std::memory_order_acquire) ==
                           detail::PoolWaiterState::Waiting;
            }
            return m_state != State::Ready && m_state != State::Error;
        }

        template <typename PoolT, typename DerivedT>
        galay::kernel::IOController*
        BasicPoolAcquireAwaitable<PoolT, DerivedT>::io_registration_controller() noexcept
        {
            if (m_state == State::Creating && m_connect_awaitable.has_value()) {
                return m_connect_awaitable->io_registration_controller();
            }
            return nullptr;
        }

        template <typename PoolT, typename DerivedT>
        uint8_t BasicPoolAcquireAwaitable<PoolT, DerivedT>::owned_io_slot_mask() noexcept
        {
            if (m_state == State::Creating && m_connect_awaitable.has_value()) {
                return m_connect_awaitable->owned_io_slot_mask();
            }
            return 0;
        }

        template <typename PoolT, typename DerivedT>
        void BasicPoolAcquireAwaitable<PoolT, DerivedT>::bind_timeout_timer(
            galay::kernel::TimeoutTimer* timer) noexcept
        {
            if (m_state == State::Creating && m_connect_awaitable.has_value()) {
                m_connect_awaitable->bind_timeout_timer(timer);
                return;
            }
            galay::kernel::TimeoutTimerBinding::bind_timeout_timer(timer);
        }

        template <typename PoolT, typename DerivedT>
        void BasicPoolAcquireAwaitable<PoolT, DerivedT>::bind_inline_timeout_timer(
            galay::kernel::InlineIoTimeoutTimer* timer) noexcept
        {
            if (m_state == State::Creating && m_connect_awaitable.has_value()) {
                m_connect_awaitable->bind_inline_timeout_timer(timer);
                return;
            }
            galay::kernel::TimeoutTimerBinding::bind_inline_timeout_timer(timer);
        }

        template <typename PoolT, typename DerivedT>
        void BasicPoolAcquireAwaitable<PoolT, DerivedT>::cancel_bound_timeout_timer() noexcept
        {
            if (m_connect_awaitable.has_value()) {
                m_connect_awaitable->cancel_bound_timeout_timer();
            }
            galay::kernel::TimeoutTimerBinding::cancel_bound_timeout_timer();
        }
    } // namespace detail

    PoolInitializeAwaitable::PoolInitializeAwaitable(RedisConnectionPool& pool)
        : BasicPoolInitializeAwaitable(pool.m_state->initialize_sync())
    {
    }

    PoolAcquireAwaitable::SuspendAction
    PoolAcquireAwaitable::prepare_suspend(galay::kernel::Waker waiter_waker)
    {
        return prepare_suspend_impl(std::move(waiter_waker));
    }

    PoolAcquireAwaitable::Result PoolAcquireAwaitable::await_resume()
    {
        return await_resume_impl();
    }

    void PoolAcquireAwaitable::mark_timeout()
    {
        mark_timeout_impl();
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    RedissPoolInitializeAwaitable::RedissPoolInitializeAwaitable(RedissConnectionPool& pool)
        : BasicPoolInitializeAwaitable(pool.m_state->initialize_sync())
    {
    }

    RedissPoolAcquireAwaitable::SuspendAction
    RedissPoolAcquireAwaitable::prepare_suspend(galay::kernel::Waker waiter_waker)
    {
        return prepare_suspend_impl(std::move(waiter_waker));
    }

    RedissPoolAcquireAwaitable::Result RedissPoolAcquireAwaitable::await_resume()
    {
        return await_resume_impl();
    }

    void RedissPoolAcquireAwaitable::mark_timeout()
    {
        mark_timeout_impl();
    }
#endif

    template class detail::BasicPoolAcquireAwaitable<RedisConnectionPool, PoolAcquireAwaitable>;
#ifdef GALAY_SSL_FEATURE_ENABLED
    template class detail::BasicPoolAcquireAwaitable<RedissConnectionPool, RedissPoolAcquireAwaitable>;
#endif

#endif // GALAY_REDIS_DETAILS_POOL_AWAITABLE_INL
