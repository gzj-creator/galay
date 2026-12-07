#ifndef GALAY_REDIS_DETAILS_POOL_AWAITABLE_INL
#define GALAY_REDIS_DETAILS_POOL_AWAITABLE_INL

/**
 * @file pool_awaitable.inl
 * @brief Redis/Rediss 连接池等待体实现
 * @details 仅由 async/conn_pool.cc 在内部计数与错误辅助函数定义后包含。
 */

    // ======================== PoolInitializeAwaitable 实现 ========================

    PoolInitializeAwaitable::PoolInitializeAwaitable(RedisConnectionPool& pool)
        : m_result(pool.initialize_sync())
    {
    }

    // ======================== PoolAcquireAwaitable 实现 ========================

    PoolAcquireAwaitable::PoolAcquireAwaitable(RedisConnectionPool& pool)
        : m_pool(&pool)
    {
    }

    bool PoolAcquireAwaitable::await_ready() noexcept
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

    PoolAcquireAwaitable::SuspendAction
    PoolAcquireAwaitable::prepare_suspend(galay::kernel::Waker waiter_waker)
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
            m_waiter = std::make_shared<detail::RedisPoolWaiter>(std::move(waiter_waker));
            if (m_waiter == nullptr) {
                m_state = State::EnqueueFailed;
                return SuspendAction::Error;
            }
            if (!m_pool->enqueue_waiter(m_waiter)) {
                m_state = State::EnqueueFailed;
                m_waiter.reset();
                return SuspendAction::Error;
            }
            increment_counter(m_pool->m_waiting_requests);
            m_wait_counted = true;
            m_state = State::Waiting;
            if (m_pool->m_idle_connections.load(std::memory_order_acquire) > 0 ||
                m_pool->m_owner_idle_count.load(std::memory_order_relaxed) > 0) {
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
            m_state = State::Error;
            set_acquire_error(m_error, RedisErrorType::kInternal, "Invalid connection acquire state");
            return SuspendAction::Error;
        }

        RedisConnectOptions options;
        options.username = m_pool->m_config.username;
        options.password = m_pool->m_config.password;
        options.db_index = m_pool->m_config.db_index;
        options.version = m_pool->m_config.version;
        const bool connect_stored = emplace_optional(
            m_connect_awaitable,
            m_connection->get()->connect(m_pool->m_config.host, m_pool->m_config.port, std::move(options)));
        if (!connect_stored) {
            m_state = State::Error;
            set_acquire_error(m_error,
                              RedisErrorType::kInternal,
                              "Failed to store Redis connect awaitable");
            return SuspendAction::Error;
        }
        return SuspendAction::Connect;
    }

    bool PoolAcquireAwaitable::arm_config_timeout(galay::kernel::Scheduler* scheduler,
                                                  galay::kernel::TaskState* waiter_state,
                                                  galay::kernel::Waker fallback_waker)
    {
        if (m_pool == nullptr) {
            return true;
        }
        const std::chrono::milliseconds duration = (m_state == State::Creating)
            ? m_pool->m_config.connect_timeout
            : m_pool->m_config.acquire_timeout;
        if (duration < std::chrono::milliseconds(0)) {
            return true;
        }
        if (scheduler == nullptr) {
            mark_timeout();
            return false;
        }

        m_config_scheduler = scheduler;
        if (scheduler->type() == galay::kernel::kIOScheduler &&
            galay::kernel::detail::current_scheduler() == scheduler) {
            if (duration == std::chrono::milliseconds(0)) {
                if (owns_io_registration()) {
                    if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
                        const uint8_t mask = owned_io_slot_mask();
                        if (mask != 0) {
                            (void)galay::kernel::detail::remove_timed_out_io_registration(
                                scheduler, ctrl, mask);
                        }
                    }
                    mark_timeout();
                }
                return false;
            }

            m_config_inline_timer.arm_on_owner(duration, waiter_state);
            bind_inline_timeout_timer(&m_config_inline_timer);
            const bool added = scheduler->add_raw_timer(&m_config_inline_timer);
            m_config_inline_timer.finish_arming();
            if (!added || m_config_inline_timer.timed_out()) {
                cancel_bound_timeout_timer();
                m_config_inline_timer.cancel_on_owner();
                if (owns_io_registration()) {
                    if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
                        const uint8_t mask = owned_io_slot_mask();
                        if (mask != 0) {
                            (void)galay::kernel::detail::remove_timed_out_io_registration(
                                scheduler, ctrl, mask);
                        }
                    }
                    mark_timeout();
                }
                return false;
            }
            m_using_config_inline_timer = true;
            return true;
        }

        m_config_fallback_timer = galay::kernel::TimeoutTimer::create(duration);
        m_config_fallback_timer->set_waker(std::move(fallback_waker));
        bind_timeout_timer(m_config_fallback_timer.get());
        if (!scheduler->add_timer(m_config_fallback_timer)) {
            m_config_fallback_timer->timeout_now();
        }
        return m_config_fallback_timer->arm_waker();
    }

    void PoolAcquireAwaitable::check_and_apply_config_timeout() noexcept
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
                mark_timeout();
            }
            return;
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
                mark_timeout();
            }
            timer->cancel();
        }
    }

    PoolAcquireAwaitable::Result PoolAcquireAwaitable::await_resume()
    {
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

            std::shared_ptr<PooledConnection> connection;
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

    void PoolAcquireAwaitable::mark_timeout()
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
            }
            if (m_wait_counted && m_pool != nullptr) {
                decrement_counter(m_pool->m_waiting_requests);
                m_wait_counted = false;
            }
        }
        m_state = State::TimedOut;
    }

    bool PoolAcquireAwaitable::owns_io_registration() noexcept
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

    galay::kernel::IOController* PoolAcquireAwaitable::io_registration_controller() noexcept
    {
        if (m_state == State::Creating && m_connect_awaitable.has_value()) {
            return m_connect_awaitable->io_registration_controller();
        }
        return nullptr;
    }

    uint8_t PoolAcquireAwaitable::owned_io_slot_mask() noexcept
    {
        if (m_state == State::Creating && m_connect_awaitable.has_value()) {
            return m_connect_awaitable->owned_io_slot_mask();
        }
        return 0;
    }

    void PoolAcquireAwaitable::bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept
    {
        if (m_state == State::Creating && m_connect_awaitable.has_value()) {
            m_connect_awaitable->bind_timeout_timer(timer);
            return;
        }
        galay::kernel::TimeoutTimerBinding::bind_timeout_timer(timer);
    }

    void PoolAcquireAwaitable::bind_inline_timeout_timer(
        galay::kernel::InlineIoTimeoutTimer* timer) noexcept
    {
        if (m_state == State::Creating && m_connect_awaitable.has_value()) {
            m_connect_awaitable->bind_inline_timeout_timer(timer);
            return;
        }
        galay::kernel::TimeoutTimerBinding::bind_inline_timeout_timer(timer);
    }

    void PoolAcquireAwaitable::cancel_bound_timeout_timer() noexcept
    {
        if (m_connect_awaitable.has_value()) {
            m_connect_awaitable->cancel_bound_timeout_timer();
        }
        galay::kernel::TimeoutTimerBinding::cancel_bound_timeout_timer();
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    RedissPoolInitializeAwaitable::RedissPoolInitializeAwaitable(RedissConnectionPool& pool)
        : m_result(pool.initialize_sync())
    {
    }

    RedissPoolAcquireAwaitable::RedissPoolAcquireAwaitable(RedissConnectionPool& pool)
        : m_pool(&pool)
    {
    }

    bool RedissPoolAcquireAwaitable::await_ready() noexcept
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

    RedissPoolAcquireAwaitable::SuspendAction
    RedissPoolAcquireAwaitable::prepare_suspend(galay::kernel::Waker waiter_waker)
    {
        m_start_time = std::chrono::steady_clock::now();
        if (m_pool == nullptr) {
            m_state = State::Error;
            set_acquire_error(m_error, RedisErrorType::kInternal, "TLS connection pool is missing");
            return SuspendAction::Error;
        }
        if (!m_pool->m_is_initialized.load(std::memory_order_acquire)) {
            m_state = State::Error;
            set_acquire_error(m_error, RedisErrorType::kInternal, "TLS connection pool not initialized");
            return SuspendAction::Error;
        }
        if (m_pool->m_is_shutting_down.load(std::memory_order_acquire)) {
            m_state = State::Error;
            set_acquire_error(m_error, RedisErrorType::kInternal, "TLS connection pool is shutting down");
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
            m_waiter = std::make_shared<detail::RedissPoolWaiter>(std::move(waiter_waker));
            if (m_waiter == nullptr) {
                m_state = State::EnqueueFailed;
                return SuspendAction::Error;
            }
            if (!m_pool->enqueue_waiter(m_waiter)) {
                m_state = State::EnqueueFailed;
                m_waiter.reset();
                return SuspendAction::Error;
            }
            increment_counter(m_pool->m_waiting_requests);
            m_wait_counted = true;
            m_state = State::Waiting;
            if (m_pool->m_idle_connections.load(std::memory_order_acquire) > 0 ||
                m_pool->m_owner_idle_count.load(std::memory_order_relaxed) > 0) {
                const bool woke_waiter = m_pool->wake_one_waiter_from_available();
                if (!woke_waiter && m_pool->m_idle_connections.load(std::memory_order_acquire) > 0) {
                    REDIS_LOG_DEBUG("[client]", "TLS Redis pool waiter queued while idle wake raced");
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
            m_state = State::Error;
            set_acquire_error(m_error, RedisErrorType::kInternal, "Invalid TLS connection acquire state");
            return SuspendAction::Error;
        }

        RedisConnectOptions options;
        options.username = m_pool->m_config.username;
        options.password = m_pool->m_config.password;
        options.db_index = m_pool->m_config.db_index;
        options.version = m_pool->m_config.version;
        const bool connect_stored = emplace_optional(
            m_connect_awaitable,
            m_connection->get()->connect(m_pool->m_config.host, m_pool->m_config.port, std::move(options)));
        if (!connect_stored) {
            m_state = State::Error;
            set_acquire_error(m_error,
                              RedisErrorType::kInternal,
                              "Failed to store TLS Redis connect awaitable");
            return SuspendAction::Error;
        }
        return SuspendAction::Connect;
    }

    bool RedissPoolAcquireAwaitable::arm_config_timeout(galay::kernel::Scheduler* scheduler,
                                                        galay::kernel::TaskState* waiter_state,
                                                        galay::kernel::Waker fallback_waker)
    {
        if (m_pool == nullptr) {
            return true;
        }
        const std::chrono::milliseconds duration = (m_state == State::Creating)
            ? m_pool->m_config.connect_timeout
            : m_pool->m_config.acquire_timeout;
        if (duration < std::chrono::milliseconds(0)) {
            return true;
        }
        if (scheduler == nullptr) {
            mark_timeout();
            return false;
        }

        m_config_scheduler = scheduler;
        if (scheduler->type() == galay::kernel::kIOScheduler &&
            galay::kernel::detail::current_scheduler() == scheduler) {
            if (duration == std::chrono::milliseconds(0)) {
                if (owns_io_registration()) {
                    if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
                        const uint8_t mask = owned_io_slot_mask();
                        if (mask != 0) {
                            (void)galay::kernel::detail::remove_timed_out_io_registration(
                                scheduler, ctrl, mask);
                        }
                    }
                    mark_timeout();
                }
                return false;
            }

            m_config_inline_timer.arm_on_owner(duration, waiter_state);
            bind_inline_timeout_timer(&m_config_inline_timer);
            const bool added = scheduler->add_raw_timer(&m_config_inline_timer);
            m_config_inline_timer.finish_arming();
            if (!added || m_config_inline_timer.timed_out()) {
                cancel_bound_timeout_timer();
                m_config_inline_timer.cancel_on_owner();
                if (owns_io_registration()) {
                    if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
                        const uint8_t mask = owned_io_slot_mask();
                        if (mask != 0) {
                            (void)galay::kernel::detail::remove_timed_out_io_registration(
                                scheduler, ctrl, mask);
                        }
                    }
                    mark_timeout();
                }
                return false;
            }
            m_using_config_inline_timer = true;
            return true;
        }

        m_config_fallback_timer = galay::kernel::TimeoutTimer::create(duration);
        m_config_fallback_timer->set_waker(std::move(fallback_waker));
        bind_timeout_timer(m_config_fallback_timer.get());
        if (!scheduler->add_timer(m_config_fallback_timer)) {
            m_config_fallback_timer->timeout_now();
        }
        return m_config_fallback_timer->arm_waker();
    }

    void RedissPoolAcquireAwaitable::check_and_apply_config_timeout() noexcept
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
                mark_timeout();
            }
            return;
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
                mark_timeout();
            }
            timer->cancel();
        }
    }

    RedissPoolAcquireAwaitable::Result RedissPoolAcquireAwaitable::await_resume()
    {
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
                    "Missing TLS connect awaitable"));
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

            std::shared_ptr<PooledRedissConnection> connection;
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
                        "Timed out waiting for TLS Redis pool connection"));
                } else if (waiter_state == detail::PoolWaiterState::Failed &&
                           m_waiter->error.has_value()) {
                    waiter_error = std::move(*m_waiter->error);
                } else if (waiter_state == detail::PoolWaiterState::Cancelled) {
                    waiter_error = RedisError(
                        RedisErrorType::kConnectionClosed,
                        "TLS connection pool shut down while waiting for connection");
                } else if (detail::try_complete_waiter(
                               m_waiter->state, detail::PoolWaiterState::Cancelled)) {
                    waiter_error = RedisError(
                        RedisErrorType::kInternal,
                        "TLS Redis pool waiter resumed without completion");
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
                "Failed to acquire TLS connection after wakeup"));
        }

        if (m_state == State::TimedOut) {
            m_state = State::Invalid;
            return std::unexpected(RedisError(
                RedisErrorType::kTimeout,
                "Timed out waiting for TLS Redis pool connection"));
        }

        if (m_state == State::EnqueueFailed) {
            m_state = State::Invalid;
            return std::unexpected(RedisError(
                RedisErrorType::kInternal,
                "Failed to enqueue TLS Redis pool waiter"));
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
            "Invalid TLS Redis pool acquire state"));
    }

    void RedissPoolAcquireAwaitable::mark_timeout()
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
            }
            if (m_wait_counted && m_pool != nullptr) {
                decrement_counter(m_pool->m_waiting_requests);
                m_wait_counted = false;
            }
        }
        m_state = State::TimedOut;
    }

    bool RedissPoolAcquireAwaitable::owns_io_registration() noexcept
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

    galay::kernel::IOController* RedissPoolAcquireAwaitable::io_registration_controller() noexcept
    {
        if (m_state == State::Creating && m_connect_awaitable.has_value()) {
            return m_connect_awaitable->io_registration_controller();
        }
        return nullptr;
    }

    uint8_t RedissPoolAcquireAwaitable::owned_io_slot_mask() noexcept
    {
        if (m_state == State::Creating && m_connect_awaitable.has_value()) {
            return m_connect_awaitable->owned_io_slot_mask();
        }
        return 0;
    }

    void RedissPoolAcquireAwaitable::bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept
    {
        if (m_state == State::Creating && m_connect_awaitable.has_value()) {
            m_connect_awaitable->bind_timeout_timer(timer);
            return;
        }
        galay::kernel::TimeoutTimerBinding::bind_timeout_timer(timer);
    }

    void RedissPoolAcquireAwaitable::bind_inline_timeout_timer(
        galay::kernel::InlineIoTimeoutTimer* timer) noexcept
    {
        if (m_state == State::Creating && m_connect_awaitable.has_value()) {
            m_connect_awaitable->bind_inline_timeout_timer(timer);
            return;
        }
        galay::kernel::TimeoutTimerBinding::bind_inline_timeout_timer(timer);
    }

    void RedissPoolAcquireAwaitable::cancel_bound_timeout_timer() noexcept
    {
        if (m_connect_awaitable.has_value()) {
            m_connect_awaitable->cancel_bound_timeout_timer();
        }
        galay::kernel::TimeoutTimerBinding::cancel_bound_timeout_timer();
    }
#endif

#endif // GALAY_REDIS_DETAILS_POOL_AWAITABLE_INL
