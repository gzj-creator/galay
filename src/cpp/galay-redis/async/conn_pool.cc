#include "conn_pool.h"
#include "../base/redis_log.h"
#include <algorithm>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>

namespace galay::redis
{
    namespace
    {
        template <typename T>
        void increment_counter(std::atomic<T>& counter,
                               T delta = T{1},
                               std::memory_order order = std::memory_order_acq_rel) noexcept
        requires std::is_integral_v<T>
        {
            const T previous = counter.fetch_add(delta, order);
            if (previous > std::numeric_limits<T>::max() - delta) {
                counter.store(std::numeric_limits<T>::max(), std::memory_order_release);
            }
        }

        void decrement_counter(std::atomic<size_t>& counter) noexcept
        {
            size_t current = counter.load(std::memory_order_acquire);
            while (current > 0) {
                if (counter.compare_exchange_weak(current,
                                                  current - 1,
                                                  std::memory_order_acq_rel,
                                                  std::memory_order_acquire)) {
                    return;
                }
            }
        }

        template <typename OptionalT, typename... Args>
        bool emplace_optional(OptionalT& target, Args&&... args)
        {
            auto& stored = target.emplace(std::forward<Args>(args)...);
            return std::addressof(stored) == std::addressof(*target);
        }

        void set_acquire_error(std::optional<RedisError>& target,
                               RedisErrorType type,
                               std::string message)
        {
            const bool stored = emplace_optional(target, type, std::move(message));
            if (!stored) {
                REDIS_LOG_ERROR("[client]", "Failed to store Redis pool acquire error state");
            }
        }

        uint64_t fast_thread_salt() noexcept
        {
            static std::atomic<uint64_t> s_next_id{1};
            thread_local const uint64_t t_salt = []() noexcept {
                uint64_t x = s_next_id.fetch_add(1, std::memory_order_relaxed);
                x += 0x9e3779b97f4a7c15ULL;
                x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
                x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
                return x ^ (x >> 31);
            }();
            return t_salt;
        }

        size_t mixed_thread_shard_index(const void* pool, size_t shard_count) noexcept
        {
            uint64_t h = fast_thread_salt();
            h ^= static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pool) >> 6);
            h ^= h >> 33;
            return static_cast<size_t>(h & (shard_count - 1));
        }

        template <typename ClientT>
        Task<void> close_client_on_owner_task(std::shared_ptr<ClientT> client)
        {
            if (client != nullptr) {
                auto close_res = co_await client->close();
                if (!close_res && !client->is_closed()) {
                    REDIS_LOG_DEBUG("[client]", "Pool owner socket close failed: {}",
                                    close_res.error().message());
                }
            }
            co_return;
        }
    } // namespace

    #include "../details/pool_awaitable.inl"

    RedisConnectionPool::RedisConnectionPool(IOScheduler* scheduler, ConnectionPoolConfig config)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_alive_token(std::make_shared<std::atomic<bool>>(true))
    {
        if (!m_config.validate()) {
            REDIS_LOG_ERROR("[client]", "Invalid connection pool configuration");
            m_is_shutting_down.store(true, std::memory_order_release);
        } else {
            m_owner_idle_lifo.reserve(m_config.max_connections);
        }

        REDIS_LOG_INFO("[client]", "Connection pool created: host={}:{}, min={}, max={}, initial={}",
                       m_config.host, m_config.port,
                       m_config.min_connections, m_config.max_connections,
                       m_config.initial_connections);
    }

    RedisConnectionPool::~RedisConnectionPool()
    {
        if (m_alive_token) {
            m_alive_token->store(false, std::memory_order_release);
        }
        if (m_is_initialized.load(std::memory_order_acquire) &&
            !m_is_shutting_down.load(std::memory_order_acquire)) {
            REDIS_LOG_WARN("[client]", "Connection pool destroyed without proper shutdown");
            shutdown();
        }
    }

    PoolInitializeAwaitable RedisConnectionPool::initialize()
    {
        return PoolInitializeAwaitable(*this);
    }

    PoolAcquireAwaitable RedisConnectionPool::acquire()
    {
        return PoolAcquireAwaitable(*this);
    }

    RedisVoidResult RedisConnectionPool::initialize_sync()
    {
        if (m_is_shutting_down.load(std::memory_order_acquire)) {
            return std::unexpected(RedisError(
                RedisErrorType::kInternal,
                "Connection pool is shutting down"));
        }

        if (m_is_initialized.load(std::memory_order_acquire)) {
            return {};
        }

        m_is_initialized.store(true, std::memory_order_release);
        REDIS_LOG_INFO("[client]", "Connection pool initialized lazily");
        return {};
    }

    void RedisConnectionPool::record_lease_acquired(bool on_owner) noexcept
    {
        if (on_owner) {
            const uint64_t acq = m_owner_acquired.load(std::memory_order_relaxed) + 1;
            m_owner_acquired.store(acq, std::memory_order_relaxed);
            const int64_t next_owner_active =
                m_owner_active_delta.load(std::memory_order_relaxed) + 1;
            m_owner_active_delta.store(next_owner_active, std::memory_order_relaxed);
            if (next_owner_active > 0) {
                const auto candidate = static_cast<size_t>(next_owner_active);
                const size_t prev_peak = m_owner_peak_active.load(std::memory_order_relaxed);
                if (candidate > prev_peak) {
                    m_owner_peak_active.store(candidate, std::memory_order_relaxed);
                }
            }
            return;
        }

        increment_counter(m_total_acquired, uint64_t{1}, std::memory_order_relaxed);
        const int64_t prev_shared =
            m_shared_active_delta.fetch_add(1, std::memory_order_acq_rel) + 1;
        const int64_t approx_active =
            prev_shared + m_owner_active_delta.load(std::memory_order_relaxed);
        if (approx_active > 0) {
            const auto active = static_cast<size_t>(approx_active);
            size_t current_peak = m_peak_active_connections.load(std::memory_order_relaxed);
            while (active > current_peak) {
                if (m_peak_active_connections.compare_exchange_weak(
                        current_peak, active, std::memory_order_relaxed)) {
                    break;
                }
            }
        }
    }

    void RedisConnectionPool::record_lease_released(bool on_owner) noexcept
    {
        if (on_owner) {
            m_owner_released.store(
                m_owner_released.load(std::memory_order_relaxed) + 1,
                std::memory_order_relaxed);
            m_owner_active_delta.store(
                m_owner_active_delta.load(std::memory_order_relaxed) - 1,
                std::memory_order_relaxed);
            return;
        }
        increment_counter(m_total_released, uint64_t{1}, std::memory_order_relaxed);
        m_shared_active_delta.fetch_sub(1, std::memory_order_acq_rel);
    }

    void RedisConnectionPool::record_active_abandoned(bool on_owner) noexcept
    {
        if (on_owner) {
            m_owner_active_delta.store(
                m_owner_active_delta.load(std::memory_order_relaxed) - 1,
                std::memory_order_relaxed);
            return;
        }
        m_shared_active_delta.fetch_sub(1, std::memory_order_acq_rel);
    }

    std::shared_ptr<PooledConnection> RedisConnectionPool::try_pop_owner_lifo() noexcept
    {
        while (!m_owner_idle_lifo.empty()) {
            PooledConnection* raw = m_owner_idle_lifo.back();
            m_owner_idle_lifo.pop_back();
            m_owner_idle_count.store(m_owner_idle_lifo.size(), std::memory_order_relaxed);
            if (raw == nullptr) {
                continue;
            }
            std::shared_ptr<PooledConnection> conn = std::move(raw->m_idle_self);
            if (conn && !conn->is_closed() && conn->is_healthy() && !conn->is_dirty()) {
                return conn;
            }
            if (conn) {
                destroy_connection_slot_internal(conn, false);
            }
        }
        return nullptr;
    }

    void RedisConnectionPool::push_owner_lifo(std::shared_ptr<PooledConnection> conn) noexcept
    {
        if (!conn) {
            return;
        }
        conn->update_last_used();
        PooledConnection* raw = conn.get();
        raw->m_idle_self = std::move(conn);
        m_owner_idle_lifo.push_back(raw);
        m_owner_idle_count.store(m_owner_idle_lifo.size(), std::memory_order_relaxed);
    }

    void RedisConnectionPool::enable_multi_scheduler_mode() noexcept
    {
        if (!m_multi_scheduler_mode.exchange(true, std::memory_order_acq_rel)) {
            if (m_scheduler != nullptr && m_alive_token != nullptr &&
                m_owner_idle_count.load(std::memory_order_relaxed) > 0) {
                const bool scheduled = galay::kernel::schedule_task(
                    m_scheduler,
                    flush_owner_lifo_task(m_alive_token));
                if (!scheduled) {
                    REDIS_LOG_DEBUG("[client]", "Owner scheduler unavailable for LIFO shard flush");
                }
            }
        }
    }

    Task<void> RedisConnectionPool::flush_owner_lifo_task(
        std::shared_ptr<std::atomic<bool>> alive_token)
    {
        if (alive_token != nullptr && alive_token->load(std::memory_order_acquire)) {
            flush_owner_lifo_on_owner();
        }
        co_return;
    }

    void RedisConnectionPool::flush_owner_lifo_on_owner() noexcept
    {
        if (!is_on_owner_scheduler()) {
            return;
        }
        while (!m_owner_idle_lifo.empty()) {
            PooledConnection* raw = m_owner_idle_lifo.back();
            m_owner_idle_lifo.pop_back();
            m_owner_idle_count.store(m_owner_idle_lifo.size(), std::memory_order_relaxed);
            if (raw == nullptr) {
                continue;
            }
            std::shared_ptr<PooledConnection> conn = std::move(raw->m_idle_self);
            if (!conn) {
                continue;
            }
            std::shared_ptr<detail::RedisPoolWaiter> waiter_to_wake;
            if (complete_one_waiter(conn, waiter_to_wake)) {
                waiter_to_wake->waker.wake_up();
            } else if (!return_to_available(std::move(conn))) {
                REDIS_LOG_WARN("[client]", "Failed to flush owner LIFO connection to shared shards");
            }
        }
    }

    std::expected<std::shared_ptr<PooledConnection>, RedisError>
    RedisConnectionPool::acquire_sync(std::chrono::steady_clock::time_point start_time)
    {
        if (!m_is_initialized.load(std::memory_order_acquire)) {
            return std::unexpected(RedisError(
                RedisErrorType::kInternal,
                "Connection pool not initialized"));
        }

        if (m_is_shutting_down.load(std::memory_order_acquire)) {
            return std::unexpected(RedisError(
                RedisErrorType::kInternal,
                "Connection pool is shutting down"));
        }

        struct WaitingGuard {
            std::atomic<size_t>* counter = nullptr;

            ~WaitingGuard()
            {
                if (counter != nullptr) {
                    decrement_counter(*counter);
                }
            }
        };

        increment_counter(m_waiting_requests);
        WaitingGuard waiting_guard{&m_waiting_requests};

        const bool on_owner = is_on_owner_scheduler();
        if (on_owner) {
            if (auto conn = try_pop_owner_lifo()) {
                record_lease_acquired(true);
                record_acquire_stats(start_time);
                return conn;
            }
        }
        if (auto conn = try_acquire_available()) {
            record_lease_acquired(on_owner);
            record_acquire_stats(start_time);
            return conn;
        }

        auto result = get_connection_sync();
        if (result) {
            auto conn = std::move(result.value());
            conn->update_last_used();
            record_lease_acquired(on_owner);
            record_acquire_stats(start_time);
            return conn;
        }

        REDIS_LOG_WARN("[client]", "Failed to create new connection: {}", result.error().message());
        return std::unexpected(result.error());
    }

    void RedisConnectionPool::record_acquire_stats(std::chrono::steady_clock::time_point start_time)
    {
        const auto elapsed = std::chrono::steady_clock::now() - start_time;
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
        const auto elapsed_ms_u64 = static_cast<uint64_t>(elapsed_ms < 0 ? 0 : elapsed_ms);
        if (elapsed_ms_u64 > 0) {
            increment_counter(m_total_acquire_time_ms, elapsed_ms_u64, std::memory_order_relaxed);
            double current_max = m_max_acquire_time_ms.load(std::memory_order_relaxed);
            while (static_cast<double>(elapsed_ms) > current_max) {
                if (m_max_acquire_time_ms.compare_exchange_weak(
                        current_max, static_cast<double>(elapsed_ms), std::memory_order_relaxed)) {
                    break;
                }
            }
        }
    }

    size_t RedisConnectionPool::idle_shard_index() const noexcept
    {
        return mixed_thread_shard_index(this, kIdleShardCount);
    }

    std::shared_ptr<PooledConnection> RedisConnectionPool::try_acquire_available(bool allow_unconnected)
    {
        if (!is_on_owner_scheduler() &&
            m_owner_idle_count.load(std::memory_order_relaxed) > 0 &&
            !m_multi_scheduler_mode.load(std::memory_order_relaxed)) {
            enable_multi_scheduler_mode();
        }

        const size_t start = idle_shard_index();
        for (size_t i = 0; i < kIdleShardCount; ++i) {
            auto& shard = m_available_shards[(start + i) & (kIdleShardCount - 1)];
            std::shared_ptr<PooledConnection> conn;
            while (shard.available.try_dequeue(conn)) {
                decrement_counter(m_idle_connections);
                if (conn && !conn->is_closed() && conn->is_healthy() && !conn->is_dirty()) {
                    return conn;
                }
                if (conn && conn->needs_connect() && !conn->is_closed()) {
                    if (allow_unconnected) {
                        return conn;
                    }
                    if (!return_to_available(std::move(conn))) {
                        REDIS_LOG_WARN("[client]", "Failed to requeue pre-allocated Redis slot");
                    }
                    break;
                }
                destroy_connection_slot(conn);
            }
        }
        return nullptr;
    }

    std::shared_ptr<PooledConnection> RedisConnectionPool::create_connection_slot()
    {
        size_t current = m_live_connections.load(std::memory_order_acquire);
        while (current < m_config.max_connections) {
            if (m_live_connections.compare_exchange_weak(current,
                                                         current + 1,
                                                         std::memory_order_acq_rel,
                                                         std::memory_order_acquire)) {
                AsyncRedisConfig async_cfg;
                async_cfg.send_timeout = m_config.send_timeout;
                async_cfg.recv_timeout = m_config.recv_timeout;
                async_cfg.buffer_size = m_config.buffer_size;
                async_cfg.tcp_no_delay = m_config.tcp_no_delay;
                auto client = std::make_shared<RedisClient<>>(m_scheduler, async_cfg);
                auto conn = std::make_shared<PooledConnection>(std::move(client), m_scheduler);
                increment_counter(m_total_created, uint64_t{1}, std::memory_order_relaxed);
                return conn;
            }
        }
        return nullptr;
    }

    void RedisConnectionPool::schedule_client_close(std::shared_ptr<RedisClient<>> client) noexcept
    {
        if (!client || !client->has_active_socket()) {
            return;
        }
        if (m_scheduler != nullptr) {
            const bool scheduled = galay::kernel::schedule_task(
                m_scheduler,
                close_client_on_owner_task(client));
            if (scheduled) {
                return;
            }
        }
        // Fallback when owner IOScheduler is nullptr or already stopped: shutdown fd before destructor.
        const int fd = client->socket().handle().fd;
        if (fd >= 0) {
            (void)::shutdown(fd, SHUT_RDWR);
        }
        client->set_closed(true);
    }

    void RedisConnectionPool::destroy_connection_slot_internal(
        std::shared_ptr<PooledConnection>& conn,
        bool notify_waiters)
    {
        if (!conn) {
            return;
        }
        conn->set_healthy(false);
        schedule_client_close(conn->take_client());
        conn.reset();
        decrement_counter(m_live_connections);
        increment_counter(m_total_destroyed, uint64_t{1}, std::memory_order_relaxed);
        if (notify_waiters) {
            notify_waiter_on_capacity_freed();
        }
    }

    void RedisConnectionPool::destroy_connection_slot(std::shared_ptr<PooledConnection>& conn)
    {
        destroy_connection_slot_internal(conn, true);
    }

    bool RedisConnectionPool::fail_one_waiter(const RedisError& error)
    {
        std::shared_ptr<detail::RedisPoolWaiter> waiter;
        while (m_waiters.try_dequeue(waiter)) {
            if (!waiter) {
                continue;
            }
            const bool stored = emplace_optional(waiter->error, error);
            if (!stored) {
                REDIS_LOG_WARN("[client]", "Failed to store error on Redis pool waiter");
            }
            if (!detail::try_complete_waiter(waiter->state, detail::PoolWaiterState::Failed)) {
                waiter->error.reset();
                continue;
            }
            waiter->waker.wake_up();
            return true;
        }
        return false;
    }

    Task<void> RedisConnectionPool::fulfill_waiter_with_slot(
        std::shared_ptr<PooledConnection> slot,
        std::shared_ptr<std::atomic<bool>> alive_token)
    {
        if (!slot || !slot->get()) {
            co_return;
        }
        if (!alive_token || !alive_token->load(std::memory_order_acquire)) {
            auto close_res = co_await slot->get()->close();
            if (!close_res && !slot->get()->is_closed()) {
                REDIS_LOG_DEBUG("[client]", "Aborted refill slot close failed: {}",
                                close_res.error().message());
            }
            co_return;
        }

        RedisConnectOptions options;
        options.username = m_config.username;
        options.password = m_config.password;
        options.db_index = m_config.db_index;
        options.version = m_config.version;

        RedisVoidResult connect_res;
        if (m_config.connect_timeout >= std::chrono::milliseconds(0)) {
            connect_res = co_await slot->get()
                              ->connect(m_config.host, m_config.port, std::move(options))
                              .timeout(m_config.connect_timeout);
        } else {
            connect_res = co_await slot->get()->connect(
                m_config.host, m_config.port, std::move(options));
        }

        if (!alive_token->load(std::memory_order_acquire) ||
            m_is_shutting_down.load(std::memory_order_acquire)) {
            auto close_res = co_await slot->get()->close();
            if (!close_res && !slot->get()->is_closed()) {
                REDIS_LOG_DEBUG("[client]", "Shutdown refill slot close failed: {}",
                                close_res.error().message());
            }
            co_return;
        }

        if (!connect_res) {
            destroy_connection_slot_internal(slot, false);
            const bool failed_waiter = fail_one_waiter(connect_res.error());
            if (failed_waiter && m_waiting_requests.load(std::memory_order_acquire) > 0) {
                notify_waiter_on_capacity_freed();
            }
            co_return;
        }

        slot->set_healthy(true);
        slot->update_last_used();
        std::shared_ptr<detail::RedisPoolWaiter> waiter_to_wake;
        if (complete_one_waiter(slot, waiter_to_wake)) {
            waiter_to_wake->waker.wake_up();
        } else if (is_on_owner_scheduler() &&
                   !m_multi_scheduler_mode.load(std::memory_order_relaxed)) {
            push_owner_lifo(std::move(slot));
        } else if (!return_to_available(std::move(slot))) {
            REDIS_LOG_WARN("[client]", "Failed to store connected refill slot in idle pool");
        }
        co_return;
    }

    void RedisConnectionPool::notify_waiter_on_capacity_freed() noexcept
    {
        if (m_is_shutting_down.load(std::memory_order_acquire) ||
            m_waiting_requests.load(std::memory_order_acquire) == 0) {
            return;
        }
        if (wake_one_waiter_from_available()) {
            return;
        }
        if (m_scheduler == nullptr || m_alive_token == nullptr ||
            !m_alive_token->load(std::memory_order_acquire)) {
            return;
        }
        auto slot = create_connection_slot();
        if (!slot) {
            return;
        }
        const bool scheduled = galay::kernel::schedule_task(
            m_scheduler,
            fulfill_waiter_with_slot(slot, m_alive_token));
        if (!scheduled) {
            destroy_connection_slot_internal(slot, false);
        }
    }

    bool RedisConnectionPool::return_to_available(std::shared_ptr<PooledConnection> conn)
    {
        if (!conn) {
            return false;
        }
        conn->update_last_used();
        const size_t shard_index = idle_shard_index();
        auto queued = conn;
        if (!m_available_shards[shard_index].available.enqueue(std::move(queued))) {
            destroy_connection_slot(conn);
            return false;
        }
        increment_counter(m_idle_connections);
        return true;
    }

    bool RedisConnectionPool::enqueue_waiter(std::shared_ptr<detail::RedisPoolWaiter> waiter)
    {
        if (!is_on_owner_scheduler()) {
            enable_multi_scheduler_mode();
        }
        return waiter != nullptr && m_waiters.enqueue(std::move(waiter));
    }

    bool RedisConnectionPool::complete_one_waiter(
        std::shared_ptr<PooledConnection> conn,
        std::shared_ptr<detail::RedisPoolWaiter>& waiter_to_wake)
    {
        if (!conn) {
            return false;
        }

        std::shared_ptr<detail::RedisPoolWaiter> waiter;
        while (m_waiters.try_dequeue(waiter)) {
            if (waiter == nullptr) {
                continue;
            }

            conn->update_last_used();
            waiter->connection = conn;
            if (!detail::try_complete_waiter(waiter->state,
                                             detail::PoolWaiterState::Completed)) {
                waiter->connection.reset();
                continue;
            }

            waiter_to_wake = std::move(waiter);
            return true;
        }
        return false;
    }

    bool RedisConnectionPool::wake_one_waiter_from_available()
    {
        std::shared_ptr<PooledConnection> conn;
        if (is_on_owner_scheduler()) {
            conn = try_pop_owner_lifo();
        }
        if (!conn) {
            conn = try_acquire_available(false);
        }
        if (!conn) {
            return false;
        }

        std::shared_ptr<detail::RedisPoolWaiter> waiter_to_wake;
        if (!complete_one_waiter(conn, waiter_to_wake)) {
            if (is_on_owner_scheduler() &&
                !m_multi_scheduler_mode.load(std::memory_order_relaxed)) {
                push_owner_lifo(std::move(conn));
            } else {
                const bool returned = return_to_available(std::move(conn));
                if (!returned) {
                    REDIS_LOG_WARN("[client]", "Failed to return Redis connection after waiter wake race");
                }
            }
            return false;
        }

        waiter_to_wake->waker.wake_up();
        return true;
    }

    size_t RedisConnectionPool::drain_available_connections(
        std::vector<std::shared_ptr<PooledConnection>>* drained)
    {
        size_t count = 0;
        const bool can_drain_owner_lifo =
            is_on_owner_scheduler() || m_scheduler == nullptr ||
            m_is_shutting_down.load(std::memory_order_acquire);
        if (can_drain_owner_lifo) {
            while (!m_owner_idle_lifo.empty()) {
                PooledConnection* raw = m_owner_idle_lifo.back();
                m_owner_idle_lifo.pop_back();
                if (raw == nullptr) {
                    continue;
                }
                std::shared_ptr<PooledConnection> conn = std::move(raw->m_idle_self);
                ++count;
                if (drained != nullptr && conn) {
                    drained->push_back(std::move(conn));
                }
            }
            m_owner_idle_count.store(0, std::memory_order_relaxed);
        } else if (m_owner_idle_count.load(std::memory_order_relaxed) > 0) {
            enable_multi_scheduler_mode();
        }

        for (auto& shard : m_available_shards) {
            std::shared_ptr<PooledConnection> conn;
            while (shard.available.try_dequeue(conn)) {
                decrement_counter(m_idle_connections);
                ++count;
                if (drained != nullptr && conn) {
                    drained->push_back(std::move(conn));
                }
            }
        }
        return count;
    }

    void RedisConnectionPool::release(std::shared_ptr<PooledConnection> conn)
    {
        if (!conn) {
            return;
        }

        const bool on_owner = is_on_owner_scheduler();
        if (m_is_shutting_down.load(std::memory_order_acquire)) {
            schedule_client_close(conn->take_client());
            record_active_abandoned(on_owner);
            return;
        }

        const bool dirty = conn->is_dirty();
        if (conn->is_closed() || !conn->is_healthy() || dirty) {
            if (dirty) {
                increment_counter(m_validation_failures, uint64_t{1}, std::memory_order_relaxed);
            }
            REDIS_LOG_WARN("[client]", "Unhealthy or dirty connection released, removing from pool");
            destroy_connection_slot(conn);
            record_active_abandoned(on_owner);
            return;
        }

        if (m_live_connections.load(std::memory_order_relaxed) > m_config.max_connections) {
            destroy_connection_slot(conn);
            record_active_abandoned(on_owner);
            return;
        }

        conn->get()->set_push_handler({});

        // Fast path: owner scheduler with no queued waiters and single-scheduler ownership
        if (on_owner &&
            !m_multi_scheduler_mode.load(std::memory_order_relaxed) &&
            m_waiting_requests.load(std::memory_order_acquire) == 0) {
            push_owner_lifo(std::move(conn));
            record_lease_released(true);
            return;
        }

        std::shared_ptr<detail::RedisPoolWaiter> waiter_to_wake;
        const bool completed_waiter = complete_one_waiter(conn, waiter_to_wake);
        if (!completed_waiter) {
            if (on_owner && !m_multi_scheduler_mode.load(std::memory_order_relaxed)) {
                push_owner_lifo(std::move(conn));
            } else {
                const bool returned = return_to_available(std::move(conn));
                if (!returned) {
                    REDIS_LOG_WARN("[client]", "Failed to return Redis connection to idle pool");
                }
            }
        }
        record_lease_released(on_owner);

        if (waiter_to_wake) {
            waiter_to_wake->waker.wake_up();
        }
    }

    std::expected<std::shared_ptr<PooledConnection>, RedisError>
    RedisConnectionPool::get_connection_sync()
    {
        for (int attempt = 0; attempt < m_config.max_reconnect_attempts; ++attempt) {
            if (attempt > 0) {
                increment_counter(m_reconnect_attempts);
            }

            auto conn = create_connection_slot();
            if (!conn) {
                return std::unexpected(RedisError(
                    RedisErrorType::kTimeout,
                    "Connection pool exhausted"));
            }

            if (attempt > 0) {
                increment_counter(m_reconnect_successes);
            }
            return conn;
        }

        return std::unexpected(RedisError(
            RedisErrorType::kConnection,
            "Failed to create connection"));
    }

    bool RedisConnectionPool::check_connection_health_sync(std::shared_ptr<PooledConnection> conn)
    {
        if (!conn || conn->is_closed() || conn->is_dirty()) {
            return false;
        }
        return conn->is_healthy();
    }

    void RedisConnectionPool::trigger_health_check()
    {
        if (!m_config.enable_health_check) {
            return;
        }

        const size_t removed = cleanup_unhealthy_connections();
        if (removed > 0) {
            REDIS_LOG_WARN("[client]", "Removed {} unhealthy connections, remaining: {}",
                           removed, m_live_connections.load(std::memory_order_acquire));
        }

        size_t current_size = m_live_connections.load(std::memory_order_acquire);
        while (current_size < m_config.min_connections) {
            auto result = get_connection_sync();
            if (!result) {
                REDIS_LOG_ERROR("[client]", "Failed to create replacement connection: {}",
                                result.error().message());
                break;
            }

            auto conn = std::move(result.value());
            if (!return_to_available(std::move(conn))) {
                REDIS_LOG_ERROR("[client]", "Failed to enqueue replacement connection");
                break;
            }
            current_size = m_live_connections.load(std::memory_order_acquire);
        }
    }

    void RedisConnectionPool::trigger_idle_cleanup()
    {
        std::vector<std::shared_ptr<PooledConnection>> idle_connections;
        const size_t drained_count = drain_available_connections(&idle_connections);
        if (drained_count == 0) {
            return;
        }

        size_t removed = 0;
        for (auto& conn : idle_connections) {
            if (conn && conn->get_idle_time() > m_config.idle_timeout &&
                m_live_connections.load(std::memory_order_acquire) > m_config.min_connections) {
                destroy_connection_slot(conn);
                ++removed;
            } else if (conn) {
                if (is_on_owner_scheduler() &&
                    conn->is_healthy() &&
                    !conn->is_closed() &&
                    !m_multi_scheduler_mode.load(std::memory_order_relaxed)) {
                    push_owner_lifo(std::move(conn));
                } else {
                    const bool returned = return_to_available(std::move(conn));
                    if (!returned) {
                        REDIS_LOG_WARN("[client]", "Failed to return Redis connection during idle cleanup");
                    }
                }
            }
        }

        if (removed > 0) {
            REDIS_LOG_INFO("[client]", "Cleaned up {} idle connections, remaining: {}",
                           removed, m_live_connections.load(std::memory_order_acquire));
        }
    }

    void RedisConnectionPool::warmup()
    {
        size_t current_size = m_live_connections.load(std::memory_order_acquire);
        size_t created = 0;
        while (current_size < m_config.min_connections) {
            auto result = get_connection_sync();
            if (!result) {
                REDIS_LOG_ERROR("[client]", "Failed to create warmup connection: {}", result.error().message());
                break;
            }

            auto conn = std::move(result.value());
            if (!return_to_available(std::move(conn))) {
                REDIS_LOG_ERROR("[client]", "Failed to enqueue warmup connection");
                break;
            }
            current_size = m_live_connections.load(std::memory_order_acquire);
            created++;
        }

        REDIS_LOG_INFO("[client]", "Warmup complete, created {} connections, total: {}", created, current_size);
    }

    size_t RedisConnectionPool::cleanup_unhealthy_connections()
    {
        std::vector<std::shared_ptr<PooledConnection>> idle_connections;
        const size_t drained_count = drain_available_connections(&idle_connections);
        if (drained_count == 0) {
            return 0;
        }

        size_t removed = 0;
        for (auto& conn : idle_connections) {
            if (!conn) {
                continue;
            }
            // Preserve pre-allocated Unconnected warmup slots (distinguished from Unhealthy slots).
            if (conn->is_unconnected() && !conn->is_closed()) {
                const bool returned = return_to_available(std::move(conn));
                if (!returned) {
                    REDIS_LOG_WARN("[client]", "Failed to requeue warmup slot during health cleanup");
                }
                continue;
            }
            if (conn->is_closed() || !conn->is_healthy() || conn->is_dirty()) {
                increment_counter(m_health_check_failures, uint64_t{1}, std::memory_order_relaxed);
                destroy_connection_slot(conn);
                ++removed;
            } else if (is_on_owner_scheduler() &&
                       !m_multi_scheduler_mode.load(std::memory_order_relaxed)) {
                push_owner_lifo(std::move(conn));
            } else {
                const bool returned = return_to_available(std::move(conn));
                if (!returned) {
                    REDIS_LOG_WARN("[client]", "Failed to return Redis connection during health cleanup");
                }
            }
        }

        return removed;
    }

    size_t RedisConnectionPool::expand_pool(size_t count)
    {
        if (count == 0) {
            return 0;
        }

        size_t created = 0;
        for (size_t i = 0; i < count; ++i) {
            const size_t current_size = m_live_connections.load(std::memory_order_acquire);
            if (current_size >= m_config.max_connections) {
                break;
            }

            auto result = get_connection_sync();
            if (!result) {
                break;
            }

            auto conn = std::move(result.value());
            if (!return_to_available(std::move(conn))) {
                break;
            }
            created++;
        }

        return created;
    }

    size_t RedisConnectionPool::shrink_pool(size_t target_size)
    {
        if (target_size < m_config.min_connections) {
            target_size = m_config.min_connections;
        }

        if (m_live_connections.load(std::memory_order_acquire) <= target_size) {
            return 0;
        }

        size_t removed = 0;
        while (m_live_connections.load(std::memory_order_acquire) > target_size) {
            std::shared_ptr<PooledConnection> conn;
            if (is_on_owner_scheduler()) {
                conn = try_pop_owner_lifo();
            }
            if (!conn) {
                conn = try_acquire_available(true);
            }
            if (!conn) {
                break;
            }
            destroy_connection_slot(conn);
            ++removed;
        }

        return removed;
    }

    void RedisConnectionPool::shutdown()
    {
        if (m_is_shutting_down.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        if (m_alive_token) {
            m_alive_token->store(false, std::memory_order_release);
        }

        std::vector<std::shared_ptr<PooledConnection>> idle_connections;
        std::vector<std::shared_ptr<detail::RedisPoolWaiter>> waiters_to_wake;

        const size_t drained_count = drain_available_connections(&idle_connections);
        for (auto& conn : idle_connections) {
            if (conn) {
                schedule_client_close(conn->take_client());
            }
        }

        std::shared_ptr<detail::RedisPoolWaiter> waiter;
        while (m_waiters.try_dequeue(waiter)) {
            if (waiter == nullptr) {
                continue;
            }
            if (detail::try_complete_waiter(waiter->state,
                                            detail::PoolWaiterState::Cancelled)) {
                waiters_to_wake.push_back(std::move(waiter));
            }
        }
        m_owner_active_delta.store(0, std::memory_order_relaxed);
        m_shared_active_delta.store(0, std::memory_order_release);
        m_owner_idle_count.store(0, std::memory_order_relaxed);
        m_idle_connections.store(0, std::memory_order_release);
        m_live_connections.store(0, std::memory_order_release);

        for (auto& w : waiters_to_wake) {
            w->waker.wake_up();
        }

        m_is_initialized.store(false, std::memory_order_release);
        REDIS_LOG_INFO("[client]", "Connection pool shutdown complete, closed {} connections",
                       drained_count);
    }

    RedisConnectionPool::PoolStats RedisConnectionPool::get_stats() const
    {
        PoolStats stats{};
        stats.total_connections = m_live_connections.load(std::memory_order_acquire);
        stats.available_connections =
            m_owner_idle_count.load(std::memory_order_relaxed) +
            m_idle_connections.load(std::memory_order_acquire);
        const int64_t active_sum =
            m_owner_active_delta.load(std::memory_order_relaxed) +
            m_shared_active_delta.load(std::memory_order_acquire);
        stats.active_connections = active_sum > 0 ? static_cast<size_t>(active_sum) : 0;
        stats.waiting_requests = m_waiting_requests.load(std::memory_order_acquire);
        stats.total_acquired =
            m_owner_acquired.load(std::memory_order_relaxed) +
            m_total_acquired.load(std::memory_order_acquire);
        stats.total_released =
            m_owner_released.load(std::memory_order_relaxed) +
            m_total_released.load(std::memory_order_acquire);
        stats.total_created = m_total_created.load(std::memory_order_relaxed);
        stats.total_destroyed = m_total_destroyed.load(std::memory_order_relaxed);
        stats.health_check_failures = m_health_check_failures.load(std::memory_order_relaxed);
        stats.reconnect_attempts = m_reconnect_attempts.load(std::memory_order_relaxed);
        stats.reconnect_successes = m_reconnect_successes.load(std::memory_order_relaxed);
        stats.validation_failures = m_validation_failures.load(std::memory_order_relaxed);

        stats.total_acquire_time_ms = m_total_acquire_time_ms.load(std::memory_order_relaxed);
        stats.max_acquire_time_ms = m_max_acquire_time_ms.load(std::memory_order_relaxed);
        stats.peak_active_connections = std::max(
            m_owner_peak_active.load(std::memory_order_relaxed),
            m_peak_active_connections.load(std::memory_order_relaxed));

        if (stats.total_acquired > 0) {
            stats.avg_acquire_time_ms =
                static_cast<double>(stats.total_acquire_time_ms) / stats.total_acquired;
        } else {
            stats.avg_acquire_time_ms = 0.0;
        }

        return stats;
    }

#ifdef GALAY_SSL_FEATURE_ENABLED

    RedissConnectionPool::RedissConnectionPool(IOScheduler* scheduler, RedissConnectionPoolConfig config)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_alive_token(std::make_shared<std::atomic<bool>>(true))
    {
        if (!m_config.validate()) {
            REDIS_LOG_ERROR("[client]", "Invalid TLS connection pool configuration");
            m_is_shutting_down.store(true, std::memory_order_release);
        } else {
            m_owner_idle_lifo.reserve(m_config.max_connections);
        }
    }

    RedissConnectionPool::~RedissConnectionPool()
    {
        if (m_alive_token) {
            m_alive_token->store(false, std::memory_order_release);
        }
        if (m_is_initialized.load(std::memory_order_acquire) &&
            !m_is_shutting_down.load(std::memory_order_acquire)) {
            shutdown();
        }
    }

    RedissPoolInitializeAwaitable RedissConnectionPool::initialize()
    {
        return RedissPoolInitializeAwaitable(*this);
    }

    RedissPoolAcquireAwaitable RedissConnectionPool::acquire()
    {
        return RedissPoolAcquireAwaitable(*this);
    }

    RedisVoidResult RedissConnectionPool::initialize_sync()
    {
        if (m_is_shutting_down.load(std::memory_order_acquire)) {
            return std::unexpected(RedisError(
                RedisErrorType::kInternal,
                "TLS connection pool is shutting down"));
        }

        if (m_is_initialized.load(std::memory_order_acquire)) {
            return {};
        }

        m_is_initialized.store(true, std::memory_order_release);
        return {};
    }

    void RedissConnectionPool::record_lease_acquired(bool on_owner) noexcept
    {
        if (on_owner) {
            const uint64_t acq = m_owner_acquired.load(std::memory_order_relaxed) + 1;
            m_owner_acquired.store(acq, std::memory_order_relaxed);
            const int64_t next_owner_active =
                m_owner_active_delta.load(std::memory_order_relaxed) + 1;
            m_owner_active_delta.store(next_owner_active, std::memory_order_relaxed);
            if (next_owner_active > 0) {
                const auto candidate = static_cast<size_t>(next_owner_active);
                const size_t prev_peak = m_owner_peak_active.load(std::memory_order_relaxed);
                if (candidate > prev_peak) {
                    m_owner_peak_active.store(candidate, std::memory_order_relaxed);
                }
            }
            return;
        }

        increment_counter(m_total_acquired, uint64_t{1}, std::memory_order_relaxed);
        const int64_t prev_shared =
            m_shared_active_delta.fetch_add(1, std::memory_order_acq_rel) + 1;
        const int64_t approx_active =
            prev_shared + m_owner_active_delta.load(std::memory_order_relaxed);
        if (approx_active > 0) {
            const auto active = static_cast<size_t>(approx_active);
            size_t current_peak = m_peak_active_connections.load(std::memory_order_relaxed);
            while (active > current_peak) {
                if (m_peak_active_connections.compare_exchange_weak(
                        current_peak, active, std::memory_order_relaxed)) {
                    break;
                }
            }
        }
    }

    void RedissConnectionPool::record_lease_released(bool on_owner) noexcept
    {
        if (on_owner) {
            m_owner_released.store(
                m_owner_released.load(std::memory_order_relaxed) + 1,
                std::memory_order_relaxed);
            m_owner_active_delta.store(
                m_owner_active_delta.load(std::memory_order_relaxed) - 1,
                std::memory_order_relaxed);
            return;
        }
        increment_counter(m_total_released, uint64_t{1}, std::memory_order_relaxed);
        m_shared_active_delta.fetch_sub(1, std::memory_order_acq_rel);
    }

    void RedissConnectionPool::record_active_abandoned(bool on_owner) noexcept
    {
        if (on_owner) {
            m_owner_active_delta.store(
                m_owner_active_delta.load(std::memory_order_relaxed) - 1,
                std::memory_order_relaxed);
            return;
        }
        m_shared_active_delta.fetch_sub(1, std::memory_order_acq_rel);
    }

    std::shared_ptr<PooledRedissConnection> RedissConnectionPool::try_pop_owner_lifo() noexcept
    {
        while (!m_owner_idle_lifo.empty()) {
            PooledRedissConnection* raw = m_owner_idle_lifo.back();
            m_owner_idle_lifo.pop_back();
            m_owner_idle_count.store(m_owner_idle_lifo.size(), std::memory_order_relaxed);
            if (raw == nullptr) {
                continue;
            }
            std::shared_ptr<PooledRedissConnection> conn = std::move(raw->m_idle_self);
            if (conn && !conn->is_closed() && conn->is_healthy() && !conn->is_dirty()) {
                return conn;
            }
            if (conn) {
                destroy_connection_slot_internal(conn, false);
            }
        }
        return nullptr;
    }

    void RedissConnectionPool::push_owner_lifo(std::shared_ptr<PooledRedissConnection> conn) noexcept
    {
        if (!conn) {
            return;
        }
        conn->update_last_used();
        PooledRedissConnection* raw = conn.get();
        raw->m_idle_self = std::move(conn);
        m_owner_idle_lifo.push_back(raw);
        m_owner_idle_count.store(m_owner_idle_lifo.size(), std::memory_order_relaxed);
    }

    void RedissConnectionPool::enable_multi_scheduler_mode() noexcept
    {
        if (!m_multi_scheduler_mode.exchange(true, std::memory_order_acq_rel)) {
            if (m_scheduler != nullptr && m_alive_token != nullptr &&
                m_owner_idle_count.load(std::memory_order_relaxed) > 0) {
                const bool scheduled = galay::kernel::schedule_task(
                    m_scheduler,
                    flush_owner_lifo_task(m_alive_token));
                if (!scheduled) {
                    REDIS_LOG_DEBUG("[client]", "Owner scheduler unavailable for TLS LIFO shard flush");
                }
            }
        }
    }

    Task<void> RedissConnectionPool::flush_owner_lifo_task(
        std::shared_ptr<std::atomic<bool>> alive_token)
    {
        if (alive_token != nullptr && alive_token->load(std::memory_order_acquire)) {
            flush_owner_lifo_on_owner();
        }
        co_return;
    }

    void RedissConnectionPool::flush_owner_lifo_on_owner() noexcept
    {
        if (!is_on_owner_scheduler()) {
            return;
        }
        while (!m_owner_idle_lifo.empty()) {
            PooledRedissConnection* raw = m_owner_idle_lifo.back();
            m_owner_idle_lifo.pop_back();
            m_owner_idle_count.store(m_owner_idle_lifo.size(), std::memory_order_relaxed);
            if (raw == nullptr) {
                continue;
            }
            std::shared_ptr<PooledRedissConnection> conn = std::move(raw->m_idle_self);
            if (!conn) {
                continue;
            }
            std::shared_ptr<detail::RedissPoolWaiter> waiter_to_wake;
            if (complete_one_waiter(conn, waiter_to_wake)) {
                waiter_to_wake->waker.wake_up();
            } else if (!return_to_available(std::move(conn))) {
                REDIS_LOG_WARN("[client]", "Failed to flush owner TLS LIFO connection to shared shards");
            }
        }
    }

    std::expected<std::shared_ptr<PooledRedissConnection>, RedisError>
    RedissConnectionPool::acquire_sync(std::chrono::steady_clock::time_point start_time)
    {
        if (!m_is_initialized.load(std::memory_order_acquire)) {
            return std::unexpected(RedisError(
                RedisErrorType::kInternal,
                "TLS connection pool not initialized"));
        }

        if (m_is_shutting_down.load(std::memory_order_acquire)) {
            return std::unexpected(RedisError(
                RedisErrorType::kInternal,
                "TLS connection pool is shutting down"));
        }

        struct WaitingGuard {
            std::atomic<size_t>* counter = nullptr;

            ~WaitingGuard()
            {
                if (counter != nullptr) {
                    decrement_counter(*counter);
                }
            }
        };

        increment_counter(m_waiting_requests);
        WaitingGuard waiting_guard{&m_waiting_requests};

        const bool on_owner = is_on_owner_scheduler();
        if (on_owner) {
            if (auto conn = try_pop_owner_lifo()) {
                record_lease_acquired(true);
                record_acquire_stats(start_time);
                return conn;
            }
        }
        if (auto conn = try_acquire_available()) {
            record_lease_acquired(on_owner);
            record_acquire_stats(start_time);
            return conn;
        }

        auto result = get_connection_sync();
        if (result) {
            auto conn = std::move(result.value());
            conn->update_last_used();
            record_lease_acquired(on_owner);
            record_acquire_stats(start_time);
            return conn;
        }

        return std::unexpected(result.error());
    }

    void RedissConnectionPool::record_acquire_stats(std::chrono::steady_clock::time_point start_time)
    {
        const auto elapsed = std::chrono::steady_clock::now() - start_time;
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
        const auto elapsed_ms_u64 = static_cast<uint64_t>(elapsed_ms < 0 ? 0 : elapsed_ms);
        if (elapsed_ms_u64 > 0) {
            increment_counter(m_total_acquire_time_ms, elapsed_ms_u64, std::memory_order_relaxed);
            double current_max = m_max_acquire_time_ms.load(std::memory_order_relaxed);
            while (static_cast<double>(elapsed_ms) > current_max) {
                if (m_max_acquire_time_ms.compare_exchange_weak(
                        current_max, static_cast<double>(elapsed_ms), std::memory_order_relaxed)) {
                    break;
                }
            }
        }
    }

    size_t RedissConnectionPool::idle_shard_index() const noexcept
    {
        return mixed_thread_shard_index(this, kIdleShardCount);
    }

    std::shared_ptr<PooledRedissConnection> RedissConnectionPool::try_acquire_available(bool allow_unconnected)
    {
        if (!is_on_owner_scheduler() &&
            m_owner_idle_count.load(std::memory_order_relaxed) > 0 &&
            !m_multi_scheduler_mode.load(std::memory_order_relaxed)) {
            enable_multi_scheduler_mode();
        }

        const size_t start = idle_shard_index();
        for (size_t i = 0; i < kIdleShardCount; ++i) {
            auto& shard = m_available_shards[(start + i) & (kIdleShardCount - 1)];
            std::shared_ptr<PooledRedissConnection> conn;
            while (shard.available.try_dequeue(conn)) {
                decrement_counter(m_idle_connections);
                if (conn && !conn->is_closed() && conn->is_healthy() && !conn->is_dirty()) {
                    return conn;
                }
                if (conn && conn->needs_connect() && !conn->is_closed()) {
                    if (allow_unconnected) {
                        return conn;
                    }
                    if (!return_to_available(std::move(conn))) {
                        REDIS_LOG_WARN("[client]", "Failed to requeue pre-allocated TLS Redis slot");
                    }
                    break;
                }
                destroy_connection_slot(conn);
            }
        }
        return nullptr;
    }

    std::shared_ptr<PooledRedissConnection> RedissConnectionPool::create_connection_slot()
    {
        size_t current = m_live_connections.load(std::memory_order_acquire);
        while (current < m_config.max_connections) {
            if (m_live_connections.compare_exchange_weak(current,
                                                         current + 1,
                                                         std::memory_order_acq_rel,
                                                         std::memory_order_acquire)) {
                AsyncRedisConfig async_config;
                async_config.send_timeout = m_config.send_timeout;
                async_config.recv_timeout = m_config.recv_timeout;
                async_config.buffer_size = m_config.buffer_size;
                async_config.tcp_no_delay = m_config.tcp_no_delay;
                auto client = std::make_shared<RedissClient>(
                    m_scheduler,
                    async_config,
                    m_config.tls_config);
                auto conn = std::make_shared<PooledRedissConnection>(std::move(client), m_scheduler);
                increment_counter(m_total_created, uint64_t{1}, std::memory_order_relaxed);
                return conn;
            }
        }
        return nullptr;
    }

    void RedissConnectionPool::schedule_client_close(std::shared_ptr<RedissClient> client) noexcept
    {
        if (!client || !client->has_active_socket()) {
            return;
        }
        if (m_scheduler != nullptr) {
            const bool scheduled = galay::kernel::schedule_task(
                m_scheduler,
                close_client_on_owner_task(client));
            if (scheduled) {
                return;
            }
        }
        client->set_closed(true);
    }

    void RedissConnectionPool::destroy_connection_slot_internal(
        std::shared_ptr<PooledRedissConnection>& conn,
        bool notify_waiters)
    {
        if (!conn) {
            return;
        }
        conn->set_healthy(false);
        schedule_client_close(conn->take_client());
        conn.reset();
        decrement_counter(m_live_connections);
        increment_counter(m_total_destroyed, uint64_t{1}, std::memory_order_relaxed);
        if (notify_waiters) {
            notify_waiter_on_capacity_freed();
        }
    }

    void RedissConnectionPool::destroy_connection_slot(std::shared_ptr<PooledRedissConnection>& conn)
    {
        destroy_connection_slot_internal(conn, true);
    }

    bool RedissConnectionPool::fail_one_waiter(const RedisError& error)
    {
        std::shared_ptr<detail::RedissPoolWaiter> waiter;
        while (m_waiters.try_dequeue(waiter)) {
            if (!waiter) {
                continue;
            }
            const bool stored = emplace_optional(waiter->error, error);
            if (!stored) {
                REDIS_LOG_WARN("[client]", "Failed to store error on TLS Redis pool waiter");
            }
            if (!detail::try_complete_waiter(waiter->state, detail::PoolWaiterState::Failed)) {
                waiter->error.reset();
                continue;
            }
            waiter->waker.wake_up();
            return true;
        }
        return false;
    }

    Task<void> RedissConnectionPool::fulfill_waiter_with_slot(
        std::shared_ptr<PooledRedissConnection> slot,
        std::shared_ptr<std::atomic<bool>> alive_token)
    {
        if (!slot || !slot->get()) {
            co_return;
        }
        if (!alive_token || !alive_token->load(std::memory_order_acquire)) {
            auto close_res = co_await slot->get()->close();
            if (!close_res && !slot->get()->is_closed()) {
                REDIS_LOG_DEBUG("[client]", "Aborted TLS refill slot close failed: {}",
                                close_res.error().message());
            }
            co_return;
        }

        RedisConnectOptions options;
        options.username = m_config.username;
        options.password = m_config.password;
        options.db_index = m_config.db_index;
        options.version = m_config.version;

        RedisVoidResult connect_res;
        if (m_config.connect_timeout >= std::chrono::milliseconds(0)) {
            connect_res = co_await slot->get()
                              ->connect(m_config.host, m_config.port, std::move(options))
                              .timeout(m_config.connect_timeout);
        } else {
            connect_res = co_await slot->get()->connect(
                m_config.host, m_config.port, std::move(options));
        }

        if (!alive_token->load(std::memory_order_acquire) ||
            m_is_shutting_down.load(std::memory_order_acquire)) {
            auto close_res = co_await slot->get()->close();
            if (!close_res && !slot->get()->is_closed()) {
                REDIS_LOG_DEBUG("[client]", "Shutdown TLS refill slot close failed: {}",
                                close_res.error().message());
            }
            co_return;
        }

        if (!connect_res) {
            destroy_connection_slot_internal(slot, false);
            const bool failed_waiter = fail_one_waiter(connect_res.error());
            if (failed_waiter && m_waiting_requests.load(std::memory_order_acquire) > 0) {
                notify_waiter_on_capacity_freed();
            }
            co_return;
        }

        slot->set_healthy(true);
        slot->update_last_used();
        std::shared_ptr<detail::RedissPoolWaiter> waiter_to_wake;
        if (complete_one_waiter(slot, waiter_to_wake)) {
            waiter_to_wake->waker.wake_up();
        } else if (is_on_owner_scheduler() &&
                   !m_multi_scheduler_mode.load(std::memory_order_relaxed)) {
            push_owner_lifo(std::move(slot));
        } else if (!return_to_available(std::move(slot))) {
            REDIS_LOG_WARN("[client]", "Failed to store connected TLS refill slot in idle pool");
        }
        co_return;
    }

    void RedissConnectionPool::notify_waiter_on_capacity_freed() noexcept
    {
        if (m_is_shutting_down.load(std::memory_order_acquire) ||
            m_waiting_requests.load(std::memory_order_acquire) == 0) {
            return;
        }
        if (wake_one_waiter_from_available()) {
            return;
        }
        if (m_scheduler == nullptr || m_alive_token == nullptr ||
            !m_alive_token->load(std::memory_order_acquire)) {
            return;
        }
        auto slot = create_connection_slot();
        if (!slot) {
            return;
        }
        const bool scheduled = galay::kernel::schedule_task(
            m_scheduler,
            fulfill_waiter_with_slot(slot, m_alive_token));
        if (!scheduled) {
            destroy_connection_slot_internal(slot, false);
        }
    }

    bool RedissConnectionPool::return_to_available(std::shared_ptr<PooledRedissConnection> conn)
    {
        if (!conn) {
            return false;
        }
        conn->update_last_used();
        const size_t shard_index = idle_shard_index();
        auto queued = conn;
        if (!m_available_shards[shard_index].available.enqueue(std::move(queued))) {
            destroy_connection_slot(conn);
            return false;
        }
        increment_counter(m_idle_connections);
        return true;
    }

    bool RedissConnectionPool::enqueue_waiter(std::shared_ptr<detail::RedissPoolWaiter> waiter)
    {
        if (!is_on_owner_scheduler()) {
            enable_multi_scheduler_mode();
        }
        return waiter != nullptr && m_waiters.enqueue(std::move(waiter));
    }

    bool RedissConnectionPool::complete_one_waiter(
        std::shared_ptr<PooledRedissConnection> conn,
        std::shared_ptr<detail::RedissPoolWaiter>& waiter_to_wake)
    {
        if (!conn) {
            return false;
        }

        std::shared_ptr<detail::RedissPoolWaiter> waiter;
        while (m_waiters.try_dequeue(waiter)) {
            if (waiter == nullptr) {
                continue;
            }

            conn->update_last_used();
            waiter->connection = conn;
            if (!detail::try_complete_waiter(waiter->state,
                                             detail::PoolWaiterState::Completed)) {
                waiter->connection.reset();
                continue;
            }

            waiter_to_wake = std::move(waiter);
            return true;
        }
        return false;
    }

    bool RedissConnectionPool::wake_one_waiter_from_available()
    {
        std::shared_ptr<PooledRedissConnection> conn;
        if (is_on_owner_scheduler()) {
            conn = try_pop_owner_lifo();
        }
        if (!conn) {
            conn = try_acquire_available(false);
        }
        if (!conn) {
            return false;
        }

        std::shared_ptr<detail::RedissPoolWaiter> waiter_to_wake;
        if (!complete_one_waiter(conn, waiter_to_wake)) {
            if (is_on_owner_scheduler() &&
                !m_multi_scheduler_mode.load(std::memory_order_relaxed)) {
                push_owner_lifo(std::move(conn));
            } else {
                const bool returned = return_to_available(std::move(conn));
                if (!returned) {
                    REDIS_LOG_WARN("[client]", "Failed to return TLS Redis connection after waiter wake race");
                }
            }
            return false;
        }

        waiter_to_wake->waker.wake_up();
        return true;
    }

    size_t RedissConnectionPool::drain_available_connections(
        std::vector<std::shared_ptr<PooledRedissConnection>>* drained)
    {
        size_t count = 0;
        const bool can_drain_owner_lifo =
            is_on_owner_scheduler() || m_scheduler == nullptr ||
            m_is_shutting_down.load(std::memory_order_acquire);
        if (can_drain_owner_lifo) {
            while (!m_owner_idle_lifo.empty()) {
                PooledRedissConnection* raw = m_owner_idle_lifo.back();
                m_owner_idle_lifo.pop_back();
                if (raw == nullptr) {
                    continue;
                }
                std::shared_ptr<PooledRedissConnection> conn = std::move(raw->m_idle_self);
                ++count;
                if (drained != nullptr && conn) {
                    drained->push_back(std::move(conn));
                }
            }
            m_owner_idle_count.store(0, std::memory_order_relaxed);
        } else if (m_owner_idle_count.load(std::memory_order_relaxed) > 0) {
            enable_multi_scheduler_mode();
        }

        for (auto& shard : m_available_shards) {
            std::shared_ptr<PooledRedissConnection> conn;
            while (shard.available.try_dequeue(conn)) {
                decrement_counter(m_idle_connections);
                ++count;
                if (drained != nullptr && conn) {
                    drained->push_back(std::move(conn));
                }
            }
        }
        return count;
    }

    void RedissConnectionPool::release(std::shared_ptr<PooledRedissConnection> conn)
    {
        if (!conn) {
            return;
        }

        const bool on_owner = is_on_owner_scheduler();
        if (m_is_shutting_down.load(std::memory_order_acquire)) {
            schedule_client_close(conn->take_client());
            record_active_abandoned(on_owner);
            return;
        }

        const bool dirty = conn->is_dirty();
        if (conn->is_closed() || !conn->is_healthy() || dirty) {
            if (dirty) {
                increment_counter(m_validation_failures, uint64_t{1}, std::memory_order_relaxed);
            }
            destroy_connection_slot(conn);
            record_active_abandoned(on_owner);
            return;
        }

        if (m_live_connections.load(std::memory_order_relaxed) > m_config.max_connections) {
            destroy_connection_slot(conn);
            record_active_abandoned(on_owner);
            return;
        }

        conn->get()->set_push_handler({});

        if (on_owner &&
            !m_multi_scheduler_mode.load(std::memory_order_relaxed) &&
            m_waiting_requests.load(std::memory_order_acquire) == 0) {
            push_owner_lifo(std::move(conn));
            record_lease_released(true);
            return;
        }

        std::shared_ptr<detail::RedissPoolWaiter> waiter_to_wake;
        const bool completed_waiter = complete_one_waiter(conn, waiter_to_wake);
        if (!completed_waiter) {
            if (on_owner && !m_multi_scheduler_mode.load(std::memory_order_relaxed)) {
                push_owner_lifo(std::move(conn));
            } else {
                const bool returned = return_to_available(std::move(conn));
                if (!returned) {
                    REDIS_LOG_WARN("[client]", "Failed to return TLS Redis connection to idle pool");
                }
            }
        }
        record_lease_released(on_owner);

        if (waiter_to_wake) {
            waiter_to_wake->waker.wake_up();
        }
    }

    std::expected<std::shared_ptr<PooledRedissConnection>, RedisError>
    RedissConnectionPool::get_connection_sync()
    {
        for (int attempt = 0; attempt < m_config.max_reconnect_attempts; ++attempt) {
            if (attempt > 0) {
                increment_counter(m_reconnect_attempts);
            }

            auto conn = create_connection_slot();
            if (!conn) {
                return std::unexpected(RedisError(
                    RedisErrorType::kTimeout,
                    "TLS connection pool exhausted"));
            }

            if (attempt > 0) {
                increment_counter(m_reconnect_successes);
            }
            return conn;
        }

        return std::unexpected(RedisError(
            RedisErrorType::kConnection,
            "Failed to create TLS connection"));
    }

    bool RedissConnectionPool::check_connection_health_sync(std::shared_ptr<PooledRedissConnection> conn)
    {
        if (!conn || conn->is_closed() || conn->is_dirty()) {
            return false;
        }
        return conn->is_healthy();
    }

    void RedissConnectionPool::trigger_health_check()
    {
        if (!m_config.enable_health_check) {
            return;
        }

        const size_t removed = cleanup_unhealthy_connections();
        if (removed > 0) {
            REDIS_LOG_WARN("[client]", "Removed {} unhealthy TLS connections", removed);
        }

        size_t current_size = m_live_connections.load(std::memory_order_acquire);
        while (current_size < m_config.min_connections) {
            auto result = get_connection_sync();
            if (!result) {
                break;
            }
            auto conn = std::move(result.value());
            if (!return_to_available(std::move(conn))) {
                break;
            }
            current_size = m_live_connections.load(std::memory_order_acquire);
        }
    }

    void RedissConnectionPool::trigger_idle_cleanup()
    {
        std::vector<std::shared_ptr<PooledRedissConnection>> idle_connections;
        const size_t drained_count = drain_available_connections(&idle_connections);
        if (drained_count == 0) {
            return;
        }

        for (auto& conn : idle_connections) {
            if (conn && conn->get_idle_time() > m_config.idle_timeout &&
                m_live_connections.load(std::memory_order_acquire) > m_config.min_connections) {
                destroy_connection_slot(conn);
            } else if (conn) {
                if (is_on_owner_scheduler() &&
                    conn->is_healthy() &&
                    !conn->is_closed() &&
                    !m_multi_scheduler_mode.load(std::memory_order_relaxed)) {
                    push_owner_lifo(std::move(conn));
                } else {
                    const bool returned = return_to_available(std::move(conn));
                    if (!returned) {
                        REDIS_LOG_WARN("[client]", "Failed to return TLS Redis connection during idle cleanup");
                    }
                }
            }
        }
    }

    void RedissConnectionPool::warmup()
    {
        size_t current_size = m_live_connections.load(std::memory_order_acquire);
        while (current_size < m_config.min_connections) {
            auto result = get_connection_sync();
            if (!result) {
                break;
            }
            auto conn = std::move(result.value());
            if (!return_to_available(std::move(conn))) {
                break;
            }
            current_size = m_live_connections.load(std::memory_order_acquire);
        }
    }

    size_t RedissConnectionPool::cleanup_unhealthy_connections()
    {
        std::vector<std::shared_ptr<PooledRedissConnection>> idle_connections;
        const size_t drained_count = drain_available_connections(&idle_connections);
        if (drained_count == 0) {
            return 0;
        }

        size_t removed = 0;
        for (auto& conn : idle_connections) {
            if (!conn) {
                continue;
            }
            if (conn->is_unconnected() && !conn->is_closed()) {
                const bool returned = return_to_available(std::move(conn));
                if (!returned) {
                    REDIS_LOG_WARN("[client]", "Failed to requeue TLS warmup slot during health cleanup");
                }
                continue;
            }
            if (conn->is_closed() || !conn->is_healthy() || conn->is_dirty()) {
                increment_counter(m_health_check_failures, uint64_t{1}, std::memory_order_relaxed);
                destroy_connection_slot(conn);
                ++removed;
            } else if (is_on_owner_scheduler() &&
                       !m_multi_scheduler_mode.load(std::memory_order_relaxed)) {
                push_owner_lifo(std::move(conn));
            } else {
                const bool returned = return_to_available(std::move(conn));
                if (!returned) {
                    REDIS_LOG_WARN("[client]", "Failed to return TLS Redis connection during health cleanup");
                }
            }
        }

        return removed;
    }

    size_t RedissConnectionPool::expand_pool(size_t count)
    {
        if (count == 0) {
            return 0;
        }

        size_t created = 0;
        for (size_t i = 0; i < count; ++i) {
            const size_t current_size = m_live_connections.load(std::memory_order_acquire);
            if (current_size >= m_config.max_connections) {
                break;
            }
            auto result = get_connection_sync();
            if (!result) {
                break;
            }
            auto conn = std::move(result.value());
            if (!return_to_available(std::move(conn))) {
                break;
            }
            created++;
        }

        return created;
    }

    size_t RedissConnectionPool::shrink_pool(size_t target_size)
    {
        if (target_size < m_config.min_connections) {
            target_size = m_config.min_connections;
        }

        if (m_live_connections.load(std::memory_order_acquire) <= target_size) {
            return 0;
        }

        size_t removed = 0;
        while (m_live_connections.load(std::memory_order_acquire) > target_size) {
            std::shared_ptr<PooledRedissConnection> conn;
            if (is_on_owner_scheduler()) {
                conn = try_pop_owner_lifo();
            }
            if (!conn) {
                conn = try_acquire_available(true);
            }
            if (!conn) {
                break;
            }
            destroy_connection_slot(conn);
            ++removed;
        }

        return removed;
    }

    void RedissConnectionPool::shutdown()
    {
        if (m_is_shutting_down.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        if (m_alive_token) {
            m_alive_token->store(false, std::memory_order_release);
        }

        std::vector<std::shared_ptr<PooledRedissConnection>> idle_connections;
        std::vector<std::shared_ptr<detail::RedissPoolWaiter>> waiters_to_wake;

        const size_t drained_count = drain_available_connections(&idle_connections);
        for (auto& conn : idle_connections) {
            if (conn) {
                schedule_client_close(conn->take_client());
            }
        }

        std::shared_ptr<detail::RedissPoolWaiter> waiter;
        while (m_waiters.try_dequeue(waiter)) {
            if (waiter == nullptr) {
                continue;
            }
            if (detail::try_complete_waiter(waiter->state,
                                            detail::PoolWaiterState::Cancelled)) {
                waiters_to_wake.push_back(std::move(waiter));
            }
        }
        m_owner_active_delta.store(0, std::memory_order_relaxed);
        m_shared_active_delta.store(0, std::memory_order_release);
        m_owner_idle_count.store(0, std::memory_order_relaxed);
        m_idle_connections.store(0, std::memory_order_release);
        m_live_connections.store(0, std::memory_order_release);

        for (auto& w : waiters_to_wake) {
            w->waker.wake_up();
        }

        m_is_initialized.store(false, std::memory_order_release);
        REDIS_LOG_INFO("[client]", "TLS connection pool shutdown complete, closed {} connections",
                       drained_count);
    }

    RedissConnectionPool::PoolStats RedissConnectionPool::get_stats() const
    {
        PoolStats stats{};
        stats.total_connections = m_live_connections.load(std::memory_order_acquire);
        stats.available_connections =
            m_owner_idle_count.load(std::memory_order_relaxed) +
            m_idle_connections.load(std::memory_order_acquire);
        const int64_t active_sum =
            m_owner_active_delta.load(std::memory_order_relaxed) +
            m_shared_active_delta.load(std::memory_order_acquire);
        stats.active_connections = active_sum > 0 ? static_cast<size_t>(active_sum) : 0;
        stats.waiting_requests = m_waiting_requests.load(std::memory_order_acquire);
        stats.total_acquired =
            m_owner_acquired.load(std::memory_order_relaxed) +
            m_total_acquired.load(std::memory_order_acquire);
        stats.total_released =
            m_owner_released.load(std::memory_order_relaxed) +
            m_total_released.load(std::memory_order_acquire);
        stats.total_created = m_total_created.load(std::memory_order_relaxed);
        stats.total_destroyed = m_total_destroyed.load(std::memory_order_relaxed);
        stats.health_check_failures = m_health_check_failures.load(std::memory_order_relaxed);
        stats.reconnect_attempts = m_reconnect_attempts.load(std::memory_order_relaxed);
        stats.reconnect_successes = m_reconnect_successes.load(std::memory_order_relaxed);
        stats.validation_failures = m_validation_failures.load(std::memory_order_relaxed);
        stats.total_acquire_time_ms = m_total_acquire_time_ms.load(std::memory_order_relaxed);
        stats.max_acquire_time_ms = m_max_acquire_time_ms.load(std::memory_order_relaxed);
        stats.peak_active_connections = std::max(
            m_owner_peak_active.load(std::memory_order_relaxed),
            m_peak_active_connections.load(std::memory_order_relaxed));

        if (stats.total_acquired > 0) {
            stats.avg_acquire_time_ms =
                static_cast<double>(stats.total_acquire_time_ms) / stats.total_acquired;
        } else {
            stats.avg_acquire_time_ms = 0.0;
        }

        return stats;
    }
#endif

} // namespace galay::redis
