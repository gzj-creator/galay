#include "conn_pool.h"
#include "../base/redis_log.h"
#include "../../galay-kernel/concurrency/detail/asymmetric_memory_barrier.h"
#include <algorithm>
#include <cstdint>
#include <limits>
#include <string_view>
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

        void decrement_counter_by(std::atomic<size_t>& counter, size_t delta) noexcept
        {
            if (delta == 0) {
                return;
            }
            size_t current = counter.load(std::memory_order_acquire);
            while (current > 0) {
                const size_t next = current > delta ? (current - delta) : size_t{0};
                if (counter.compare_exchange_weak(current,
                                                  next,
                                                  std::memory_order_acq_rel,
                                                  std::memory_order_acquire)) {
                    return;
                }
            }
        }

        void set_acquire_error(std::optional<RedisError>& target,
                               RedisErrorType type,
                               std::string_view message) noexcept
        {
            try {
                target.emplace(type, std::string(message));
            } catch (...) {
                target.emplace(type);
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

        template <typename WaiterT>
        void wake_pool_waiter(WaiterT& waiter) noexcept
        {
            const bool woke = waiter.waker.request_wake();
            // False only means waiter already disarmed/cleared its DeferredWaker on resume/cancel.
            (void)woke;
        }
    } // namespace

    #include "../details/pool_awaitable.inl"

    template <typename ClientT, typename ConfigT, typename InitAwaitableT, typename AcquireAwaitableT>
    InitAwaitableT
    BasicRedisConnectionPool<ClientT, ConfigT, InitAwaitableT, AcquireAwaitableT>::initialize()
    {
        return InitAwaitableT(*this);
    }

    template <typename ClientT, typename ConfigT, typename InitAwaitableT, typename AcquireAwaitableT>
    AcquireAwaitableT
    BasicRedisConnectionPool<ClientT, ConfigT, InitAwaitableT, AcquireAwaitableT>::acquire()
    {
        return AcquireAwaitableT(*this);
    }

    template <typename ClientT, typename ConfigT>
    detail::RedisPoolState<ClientT, ConfigT>::RedisPoolState(
        IOScheduler* scheduler,
        ConfigT config)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_owner_lifo_state(std::make_shared<OwnerLifoState>())
        , m_use_asymmetric_barrier(
              galay::kernel::detail::asymmetric_memory_barrier_support().has_value())
    {
        if (!m_config.validate()) {
            REDIS_LOG_ERROR("[client]", "Invalid connection pool configuration");
            m_is_shutting_down.store(true, std::memory_order_release);
        } else {
            m_owner_lifo_state->lifo.reserve(m_config.max_connections);
        }

        REDIS_LOG_INFO("[client]", "Connection pool created: host={}:{}, min={}, max={}, initial={}",
                       m_config.host, m_config.port,
                       m_config.min_connections, m_config.max_connections,
                       m_config.initial_connections);
    }

    template <typename ClientT, typename ConfigT>
    RedisVoidResult
    detail::RedisPoolState<ClientT, ConfigT>::initialize_sync()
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

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::record_lease_acquired(
        bool on_owner) noexcept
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

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::record_lease_released(
        bool on_owner) noexcept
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

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::record_active_abandoned(
        bool on_owner) noexcept
    {
        if (on_owner) {
            m_owner_active_delta.store(
                m_owner_active_delta.load(std::memory_order_relaxed) - 1,
                std::memory_order_relaxed);
            return;
        }
        m_shared_active_delta.fetch_sub(1, std::memory_order_acq_rel);
    }

    template <typename ClientT, typename ConfigT>
    auto detail::RedisPoolState<ClientT, ConfigT>::try_pop_owner_lifo() noexcept
        -> std::shared_ptr<PooledConnectionType>
    {
        try {
            if (!m_owner_lifo_state) {
                return nullptr;
            }
            auto& lifo = m_owner_lifo_state->lifo;
            while (!lifo.empty()) {
                auto conn = std::move(lifo.back());
                lifo.pop_back();
                m_owner_idle_count.store(lifo.size(), std::memory_order_relaxed);
                if (conn && !conn->is_closed() && conn->is_healthy() && !conn->is_dirty()) {
                    return conn;
                }
                if (conn) {
                    destroy_connection_slot_internal(conn, false);
                }
            }
        } catch (...) {
        }
        return nullptr;
    }

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::push_owner_lifo(
        std::shared_ptr<PooledConnectionType> conn) noexcept
    {
        if (!conn || !m_owner_lifo_state) {
            return;
        }
        if (m_owner_lifo_state->closed || m_is_shutting_down.load(std::memory_order_acquire)) {
            destroy_connection_slot_internal(conn, false);
            return;
        }
        conn->update_last_used();
        try {
            m_owner_lifo_state->lifo.push_back(conn);
            conn.reset();
        } catch (...) {
            destroy_connection_slot_internal(conn, false);
            return;
        }
        m_owner_idle_count.store(m_owner_lifo_state->lifo.size(), std::memory_order_release);
        if (m_use_asymmetric_barrier) [[likely]] {
            galay::kernel::detail::asymmetric_light_barrier();
        } else {
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }
        if ((m_multi_scheduler_state.load(std::memory_order_relaxed) & kMultiModeEnabled) != 0 ||
            m_waiting_requests.load(std::memory_order_relaxed) > 0) {
            flush_owner_lifo_on_owner();
        }
    }

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::schedule_owner_lifo_flush() noexcept
    {
        if (m_scheduler == nullptr ||
            m_is_shutting_down.load(std::memory_order_acquire) ||
            m_owner_idle_count.load(std::memory_order_acquire) == 0) {
            return;
        }
        if (!m_owner_flush_scheduled.exchange(true, std::memory_order_acq_rel)) {
            try {
                const bool scheduled = galay::kernel::schedule_task(
                    m_scheduler,
                    flush_owner_lifo_task(this->shared_from_this()));
                if (!scheduled) {
                    m_owner_flush_scheduled.store(false, std::memory_order_release);
                    REDIS_LOG_DEBUG("[client]", "Owner scheduler unavailable for LIFO shard flush");
                }
            } catch (...) {
                m_owner_flush_scheduled.store(false, std::memory_order_release);
            }
        }
    }

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::enable_multi_scheduler_mode() noexcept
    {
        const uint8_t state = m_multi_scheduler_state.load(std::memory_order_acquire);
        if ((state & kMultiBarrierDone) == 0) {
            if ((state & kMultiModeEnabled) == 0) {
                m_multi_scheduler_state.fetch_or(kMultiModeEnabled, std::memory_order_acq_rel);
            }
            if (!m_use_asymmetric_barrier ||
                !galay::kernel::detail::asymmetric_heavy_barrier().has_value()) {
                std::atomic_thread_fence(std::memory_order_seq_cst);
            }
            m_multi_scheduler_state.fetch_or(kMultiBarrierDone, std::memory_order_release);
        }
        if (m_owner_idle_count.load(std::memory_order_acquire) > 0) {
            schedule_owner_lifo_flush();
        }
    }

    template <typename ClientT, typename ConfigT>
    Task<void> detail::RedisPoolState<ClientT, ConfigT>::flush_owner_lifo_task(
        std::shared_ptr<RedisPoolState> pool)
    {
        if (!pool->m_is_shutting_down.load(std::memory_order_acquire)) {
            pool->flush_owner_lifo_on_owner();
        }
        co_return;
    }

    template <typename ClientT, typename ConfigT>
    struct detail::RedisPoolState<ClientT, ConfigT>::OwnerLifoShutdownGuard
    {
        std::shared_ptr<RedisPoolState> pool;
        bool completed = false;

        explicit OwnerLifoShutdownGuard(std::shared_ptr<RedisPoolState> pool_in) noexcept
            : pool(std::move(pool_in))
        {
        }

        OwnerLifoShutdownGuard(const OwnerLifoShutdownGuard&) = delete;
        OwnerLifoShutdownGuard& operator=(const OwnerLifoShutdownGuard&) = delete;

        OwnerLifoShutdownGuard(OwnerLifoShutdownGuard&& other) noexcept
            : pool(std::move(other.pool))
            , completed(std::exchange(other.completed, true))
        {
        }

        OwnerLifoShutdownGuard& operator=(OwnerLifoShutdownGuard&&) = delete;

        ~OwnerLifoShutdownGuard() noexcept
        {
            if (!completed && pool != nullptr) {
                pool->drain_owner_lifo_fallback_stopped();
            }
        }
    };

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::drain_owner_lifo_fallback_stopped() noexcept
    {
        if (!m_owner_lifo_state) {
            return;
        }
        m_owner_lifo_state->closed = true;
        std::vector<std::shared_ptr<PooledConnectionType>> local_lifo =
            std::move(m_owner_lifo_state->lifo);
        m_owner_lifo_state->lifo.clear();
        m_owner_idle_count.store(0, std::memory_order_release);
        if (local_lifo.empty()) {
            return;
        }
        decrement_counter_by(m_live_connections, local_lifo.size());
        increment_counter(
            m_total_destroyed,
            static_cast<uint64_t>(local_lifo.size()),
            std::memory_order_relaxed);
        for (auto& conn : local_lifo) {
            if (!conn) {
                continue;
            }
            if (auto client = conn->take_client(); client != nullptr) {
                client->shutdown_socket();
            }
        }
    }

    template <typename ClientT, typename ConfigT>
    Task<void> detail::RedisPoolState<ClientT, ConfigT>::shutdown_owner_lifo_on_owner_task(
        OwnerLifoShutdownGuard guard)
    {
        guard.completed = true;
        auto pool = std::move(guard.pool);
        if (!pool || !pool->m_owner_lifo_state) {
            co_return;
        }
        auto& lifo_state = *pool->m_owner_lifo_state;
        lifo_state.closed = true;
        std::vector<std::shared_ptr<PooledConnectionType>> local_lifo =
            std::move(lifo_state.lifo);
        lifo_state.lifo.clear();
        pool->m_owner_idle_count.store(0, std::memory_order_release);
        if (!local_lifo.empty()) {
            decrement_counter_by(pool->m_live_connections, local_lifo.size());
            increment_counter(
                pool->m_total_destroyed,
                static_cast<uint64_t>(local_lifo.size()),
                std::memory_order_relaxed);
        }
        for (auto& conn : local_lifo) {
            if (!conn) {
                continue;
            }
            auto client = conn->take_client();
            if (!client) {
                continue;
            }
            if (client->has_active_socket()) {
                auto close_res = co_await client->close();
                if (!close_res && !client->is_closed()) {
                    REDIS_LOG_DEBUG("[client]", "Pool owner LIFO shutdown close failed: {}",
                                    close_res.error().message());
                }
            } else {
                client->set_closed(true);
            }
        }
        co_return;
    }

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::flush_owner_lifo_on_owner() noexcept
    {
        if (!is_on_owner_scheduler() || !m_owner_lifo_state) {
            return;
        }
        try {
            auto& lifo = m_owner_lifo_state->lifo;
            for (;;) {
                m_owner_flush_scheduled.store(false, std::memory_order_release);
                while (!lifo.empty()) {
                    auto conn = std::move(lifo.back());
                    lifo.pop_back();
                    m_owner_idle_count.store(lifo.size(), std::memory_order_relaxed);
                    if (!conn) {
                        continue;
                    }
                    if (conn->is_closed() || !conn->is_healthy() || conn->is_dirty()) {
                        destroy_connection_slot(conn);
                        continue;
                    }
                    std::shared_ptr<WaiterType> waiter_to_wake;
                    if (complete_one_waiter(conn, waiter_to_wake)) {
                        wake_pool_waiter(*waiter_to_wake);
                    } else {
                        const bool returned = return_to_available(std::move(conn));
                        if (!returned) {
                            try {
                                REDIS_LOG_WARN("[client]", "Failed to flush owner LIFO connection to shared shards");
                            } catch (...) {
                            }
                        }
                    }
                }
                if (lifo.empty()) {
                    break;
                }
            }
        } catch (...) {
            m_owner_flush_scheduled.store(false, std::memory_order_release);
        }
    }

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::record_acquire_stats(
        std::chrono::steady_clock::time_point start_time)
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

    template <typename ClientT, typename ConfigT>
    size_t detail::RedisPoolState<ClientT, ConfigT>::idle_shard_index() const noexcept
    {
        return mixed_thread_shard_index(this, kIdleShardCount);
    }

    template <typename ClientT, typename ConfigT>
    auto detail::RedisPoolState<ClientT, ConfigT>::try_acquire_available(
        bool allow_unconnected) -> std::shared_ptr<PooledConnectionType>
    {
        if (!is_on_owner_scheduler() &&
            m_owner_idle_count.load(std::memory_order_acquire) > 0) {
            enable_multi_scheduler_mode();
        }

        const size_t start = idle_shard_index();
        for (size_t i = 0; i < kIdleShardCount; ++i) {
            auto& shard = m_available_shards[(start + i) & (kIdleShardCount - 1)];
            std::shared_ptr<PooledConnectionType> conn;
            while (shard.available.try_dequeue(conn)) {
                decrement_counter(m_idle_connections);
                if (conn && !conn->is_closed() && conn->is_healthy() && !conn->is_dirty()) {
                    return conn;
                }
                if (conn && conn->needs_connect() && !conn->is_closed()) {
                    if (allow_unconnected) {
                        return conn;
                    }
                    const bool returned = return_to_available(std::move(conn));
                    if (!returned) {
                        REDIS_LOG_WARN("[client]", "Failed to requeue pre-allocated Redis slot");
                    }
                    break;
                }
                destroy_connection_slot(conn);
            }
        }
        return nullptr;
    }

    template <typename ClientT, typename ConfigT>
    auto detail::RedisPoolState<ClientT, ConfigT>::create_connection_slot()
        -> std::shared_ptr<PooledConnectionType>
    {
        size_t current = m_live_connections.load(std::memory_order_acquire);
        while (!m_is_shutting_down.load(std::memory_order_acquire) &&
               current < m_config.max_connections) {
            if (m_live_connections.compare_exchange_weak(current,
                                                         current + 1,
                                                         std::memory_order_acq_rel,
                                                         std::memory_order_acquire)) {
                try {
                    AsyncRedisConfig async_cfg;
                    async_cfg.send_timeout = m_config.send_timeout;
                    async_cfg.recv_timeout = m_config.recv_timeout;
                    async_cfg.buffer_size = m_config.buffer_size;
                    async_cfg.tcp_no_delay = m_config.tcp_no_delay;
                    std::shared_ptr<ClientT> client;
                    if constexpr (requires { m_config.tls_config; }) {
                        client = std::make_shared<ClientT>(m_scheduler, async_cfg, m_config.tls_config);
                    } else {
                        client = std::make_shared<ClientT>(m_scheduler, async_cfg);
                    }
                    auto conn = std::make_shared<PooledConnectionType>(std::move(client), m_scheduler);
                    increment_counter(m_total_created, uint64_t{1}, std::memory_order_relaxed);
                    return conn;
                } catch (...) {
                    decrement_counter(m_live_connections);
                    return nullptr;
                }
            }
        }
        return nullptr;
    }

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::schedule_client_close(
        std::shared_ptr<ClientT> client) noexcept
    {
        if (!client) {
            return;
        }
        if (!client->has_active_socket()) {
            client->shutdown_socket();
            return;
        }
        if (m_scheduler != nullptr) {
            try {
                const bool scheduled = galay::kernel::schedule_task(
                    m_scheduler,
                    close_client_on_owner_task(client));
                if (scheduled) {
                    return;
                }
            } catch (...) {
            }
        }
        client->shutdown_socket();
    }

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::destroy_connection_slot_internal(
        std::shared_ptr<PooledConnectionType>& conn,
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

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::destroy_connection_slot(
        std::shared_ptr<PooledConnectionType>& conn)
    {
        destroy_connection_slot_internal(conn, true);
    }

    template <typename ClientT, typename ConfigT>
    bool detail::RedisPoolState<ClientT, ConfigT>::fail_one_waiter(
        const RedisError& error)
    {
        std::shared_ptr<WaiterType> waiter;
        while (m_waiters.try_dequeue(waiter)) {
            if (!waiter) {
                continue;
            }
            try {
                waiter->error.emplace(error);
            } catch (...) {
                waiter->error.emplace(error.type());
            }
            if (!detail::try_complete_waiter(waiter->state, detail::PoolWaiterState::Failed)) {
                waiter->error.reset();
                continue;
            }
            wake_pool_waiter(*waiter);
            return true;
        }
        return false;
    }

    template <typename ClientT, typename ConfigT>
    Task<void> detail::RedisPoolState<ClientT, ConfigT>::fulfill_waiter_with_slot(
        std::shared_ptr<RedisPoolState> pool,
        std::shared_ptr<PooledConnectionType> slot)
    {
        if (!slot || !slot->get()) {
            co_return;
        }
        if (pool->m_is_shutting_down.load(std::memory_order_acquire)) {
            auto close_res = co_await slot->get()->close();
            if (!close_res && !slot->get()->is_closed()) {
                REDIS_LOG_DEBUG("[client]", "Aborted refill slot close failed: {}",
                                close_res.error().message());
            }
            decrement_counter(pool->m_live_connections);
            increment_counter(pool->m_total_destroyed, uint64_t{1}, std::memory_order_relaxed);
            co_return;
        }

        RedisConnectOptions options;
        options.username = pool->m_config.username;
        options.password = pool->m_config.password;
        options.db_index = pool->m_config.db_index;
        options.version = pool->m_config.version;

        RedisVoidResult connect_res;
        if (pool->m_config.connect_timeout >= std::chrono::milliseconds(0)) {
            connect_res = co_await slot->get()
                              ->connect(pool->m_config.host, pool->m_config.port, std::move(options))
                              .timeout(pool->m_config.connect_timeout);
        } else {
            connect_res = co_await slot->get()->connect(
                pool->m_config.host, pool->m_config.port, std::move(options));
        }

        if (pool->m_is_shutting_down.load(std::memory_order_acquire)) {
            auto close_res = co_await slot->get()->close();
            if (!close_res && !slot->get()->is_closed()) {
                REDIS_LOG_DEBUG("[client]", "Shutdown refill slot close failed: {}",
                                close_res.error().message());
            }
            decrement_counter(pool->m_live_connections);
            increment_counter(pool->m_total_destroyed, uint64_t{1}, std::memory_order_relaxed);
            co_return;
        }

        if (!connect_res) {
            pool->destroy_connection_slot_internal(slot, false);
            const bool failed_waiter = pool->fail_one_waiter(connect_res.error());
            if (failed_waiter && pool->m_waiting_requests.load(std::memory_order_acquire) > 0) {
                pool->notify_waiter_on_capacity_freed();
            }
            co_return;
        }

        slot->set_healthy(true);
        slot->update_last_used();
        std::shared_ptr<WaiterType> waiter_to_wake;
        if (pool->complete_one_waiter(slot, waiter_to_wake)) {
            wake_pool_waiter(*waiter_to_wake);
        } else if (pool->is_on_owner_scheduler() && !pool->is_multi_scheduler_mode()) {
            pool->push_owner_lifo(std::move(slot));
        } else {
            const bool returned = pool->return_to_available(std::move(slot));
            if (!returned) {
                REDIS_LOG_WARN("[client]", "Failed to store connected refill slot in idle pool");
            }
        }
        co_return;
    }

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::notify_waiter_on_capacity_freed() noexcept
    {
        try {
            if (m_is_shutting_down.load(std::memory_order_acquire) ||
                m_waiting_requests.load(std::memory_order_acquire) == 0) {
                return;
            }
            if (wake_one_waiter_from_available()) {
                return;
            }
            if (m_scheduler == nullptr) {
                return;
            }
            auto slot = create_connection_slot();
            if (!slot) {
                return;
            }
            bool scheduled = false;
            try {
                scheduled = galay::kernel::schedule_task(
                    m_scheduler,
                    fulfill_waiter_with_slot(this->shared_from_this(), slot));
            } catch (...) {
                scheduled = false;
            }
            if (!scheduled) {
                destroy_connection_slot_internal(slot, false);
            }
        } catch (...) {
        }
    }

    template <typename ClientT, typename ConfigT>
    bool detail::RedisPoolState<ClientT, ConfigT>::return_to_available(
        std::shared_ptr<PooledConnectionType> conn)
    {
        if (!conn) {
            return false;
        }
        if (m_is_shutting_down.load(std::memory_order_acquire)) {
            destroy_connection_slot_internal(conn, false);
            return true;
        }
        conn->update_last_used();
        const size_t shard_index = idle_shard_index();
        bool enqueued = false;
        try {
            auto queued = conn;
            enqueued = m_available_shards[shard_index].available.enqueue(std::move(queued));
        } catch (...) {
            enqueued = false;
        }
        if (!enqueued) {
            destroy_connection_slot(conn);
            return false;
        }
        increment_counter(m_idle_connections);
        if (m_is_shutting_down.load(std::memory_order_acquire)) {
            for (auto& shard : m_available_shards) {
                std::shared_ptr<PooledConnectionType> late_conn;
                while (shard.available.try_dequeue(late_conn)) {
                    decrement_counter(m_idle_connections);
                    destroy_connection_slot_internal(late_conn, false);
                }
            }
        }
        return true;
    }

    template <typename ClientT, typename ConfigT>
    bool detail::RedisPoolState<ClientT, ConfigT>::enqueue_waiter(
        std::shared_ptr<WaiterType> waiter)
    {
        if (!is_on_owner_scheduler()) {
            enable_multi_scheduler_mode();
        }
        if (!waiter) {
            return false;
        }
        try {
            if (!m_waiters.enqueue(waiter)) {
                return false;
            }
        } catch (...) {
            return false;
        }
        if (m_is_shutting_down.load(std::memory_order_acquire) &&
            detail::try_complete_waiter(waiter->state, detail::PoolWaiterState::Cancelled)) {
            wake_pool_waiter(*waiter);
        }
        return true;
    }

    template <typename ClientT, typename ConfigT>
    bool detail::RedisPoolState<ClientT, ConfigT>::complete_one_waiter(
        std::shared_ptr<PooledConnectionType> conn,
        std::shared_ptr<WaiterType>& waiter_to_wake)
    {
        if (!conn) {
            return false;
        }

        std::shared_ptr<WaiterType> waiter;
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

    template <typename ClientT, typename ConfigT>
    bool detail::RedisPoolState<ClientT, ConfigT>::wake_one_waiter_from_available()
    {
        std::shared_ptr<PooledConnectionType> conn;
        if (is_on_owner_scheduler()) {
            conn = try_pop_owner_lifo();
        }
        if (!conn) {
            conn = try_acquire_available(false);
        }
        if (!conn) {
            return false;
        }

        std::shared_ptr<WaiterType> waiter_to_wake;
        if (!complete_one_waiter(conn, waiter_to_wake)) {
            if (is_on_owner_scheduler() && !is_multi_scheduler_mode()) {
                push_owner_lifo(std::move(conn));
            } else {
                const bool returned = return_to_available(std::move(conn));
                if (!returned) {
                    REDIS_LOG_WARN("[client]", "Failed to return Redis connection after waiter wake race");
                }
            }
            return false;
        }

        wake_pool_waiter(*waiter_to_wake);
        return true;
    }

    template <typename ClientT, typename ConfigT>
    size_t detail::RedisPoolState<ClientT, ConfigT>::drain_available_connections(
        std::vector<std::shared_ptr<PooledConnectionType>>* drained)
    {
        size_t count = 0;
        const bool can_drain_owner_lifo =
            is_on_owner_scheduler() || m_scheduler == nullptr;
        if (can_drain_owner_lifo) {
            if (m_owner_lifo_state) {
                auto& lifo = m_owner_lifo_state->lifo;
                while (!lifo.empty()) {
                    auto conn = std::move(lifo.back());
                    lifo.pop_back();
                    ++count;
                    if (drained != nullptr && conn) {
                        try {
                            drained->push_back(std::move(conn));
                        } catch (...) {
                            if (conn) {
                                destroy_connection_slot_internal(conn, false);
                            }
                        }
                    }
                }
            }
            m_owner_idle_count.store(0, std::memory_order_relaxed);
        } else if (!m_is_shutting_down.load(std::memory_order_acquire) &&
                   m_owner_idle_count.load(std::memory_order_acquire) > 0) {
            enable_multi_scheduler_mode();
        }

        for (auto& shard : m_available_shards) {
            std::shared_ptr<PooledConnectionType> conn;
            while (shard.available.try_dequeue(conn)) {
                decrement_counter(m_idle_connections);
                ++count;
                if (drained != nullptr && conn) {
                    try {
                        drained->push_back(std::move(conn));
                    } catch (...) {
                        if (conn) {
                            destroy_connection_slot_internal(conn, false);
                        }
                    }
                }
            }
        }
        return count;
    }

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::release(
        std::shared_ptr<PooledConnectionType> conn)
    {
        if (!conn) {
            return;
        }

        const bool on_owner = is_on_owner_scheduler();
        try {
            if (m_is_shutting_down.load(std::memory_order_acquire)) {
                destroy_connection_slot_internal(conn, false);
                record_active_abandoned(on_owner);
                return;
            }

            const bool dirty = conn->is_dirty();
            if (conn->is_closed() || !conn->is_healthy() || dirty) {
                if (dirty) {
                    increment_counter(m_validation_failures, uint64_t{1}, std::memory_order_relaxed);
                }
                try {
                    REDIS_LOG_WARN("[client]", "Unhealthy or dirty connection released, removing from pool");
                } catch (...) {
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
                !is_multi_scheduler_mode() &&
                m_waiting_requests.load(std::memory_order_acquire) == 0) {
                push_owner_lifo(std::move(conn));
                record_lease_released(true);
                return;
            }

            std::shared_ptr<WaiterType> waiter_to_wake;
            const bool completed_waiter = complete_one_waiter(conn, waiter_to_wake);
            if (!completed_waiter) {
                if (on_owner && !is_multi_scheduler_mode()) {
                    push_owner_lifo(std::move(conn));
                } else {
                    const bool returned = return_to_available(std::move(conn));
                    if (!returned) {
                        try {
                            REDIS_LOG_WARN("[client]", "Failed to return Redis connection to idle pool");
                        } catch (...) {
                        }
                    }
                }
            }
            record_lease_released(on_owner);

            if (waiter_to_wake) {
                wake_pool_waiter(*waiter_to_wake);
            }
        } catch (...) {
            if (conn) {
                destroy_connection_slot_internal(conn, false);
            }
            record_active_abandoned(on_owner);
        }
    }

    template <typename ClientT, typename ConfigT>
    auto detail::RedisPoolState<ClientT, ConfigT>::get_connection_sync()
        -> std::expected<std::shared_ptr<PooledConnectionType>, RedisError>
    {
        auto conn = create_connection_slot();
        if (!conn) {
            return std::unexpected(RedisError(RedisErrorType::kTimeout, "Connection pool exhausted"));
        }
        return conn;
    }

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::trigger_health_check()
    {
        try {
            if (!m_config.enable_health_check || m_is_shutting_down.load(std::memory_order_acquire)) {
                return;
            }

            const size_t removed = cleanup_unhealthy_connections();
            if (removed > 0) {
                REDIS_LOG_WARN("[client]", "Removed {} unhealthy connections, remaining: {}",
                               removed, m_live_connections.load(std::memory_order_acquire));
            }

            size_t current_size = m_live_connections.load(std::memory_order_acquire);
            while (!m_is_shutting_down.load(std::memory_order_acquire) &&
                   current_size < m_config.min_connections) {
                auto result = get_connection_sync();
                if (!result) {
                    REDIS_LOG_ERROR("[client]", "Failed to create replacement connection: {}",
                                    result.error().message());
                    break;
                }

                auto conn = std::move(result.value());
                const bool returned = return_to_available(std::move(conn));
                if (!returned) {
                    REDIS_LOG_ERROR("[client]", "Failed to enqueue replacement connection");
                    break;
                }
                current_size = m_live_connections.load(std::memory_order_acquire);
            }
        } catch (...) {
        }
    }

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::trigger_idle_cleanup()
    {
        std::vector<std::shared_ptr<PooledConnectionType>> idle_connections;
        try {
            const size_t drained_count = drain_available_connections(&idle_connections);
            if (drained_count == 0) {
                return;
            }

            size_t removed = 0;
            for (auto& conn : idle_connections) {
                if (conn && conn->get_idle_time() > m_config.idle_timeout &&
                    m_live_connections.load(std::memory_order_acquire) > m_config.min_connections) {
                    destroy_connection_slot(conn);
                    conn.reset();
                    ++removed;
                } else if (conn) {
                    if (is_on_owner_scheduler() &&
                        conn->is_healthy() &&
                        !conn->is_closed() &&
                        !is_multi_scheduler_mode()) {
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
        } catch (...) {
            for (auto& conn : idle_connections) {
                if (conn) {
                    destroy_connection_slot_internal(conn, false);
                    conn.reset();
                }
            }
        }
    }

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::warmup()
    {
        try {
            if (m_is_shutting_down.load(std::memory_order_acquire)) {
                return;
            }

            const size_t target_connections = std::min(
                m_config.max_connections,
                std::max(m_config.min_connections, m_config.initial_connections));
            size_t current_size = m_live_connections.load(std::memory_order_acquire);
            size_t created = 0;
            while (!m_is_shutting_down.load(std::memory_order_acquire) &&
                   current_size < target_connections) {
                auto result = get_connection_sync();
                if (!result) {
                    REDIS_LOG_ERROR("[client]", "Failed to create warmup connection: {}", result.error().message());
                    break;
                }

                auto conn = std::move(result.value());
                const bool returned = return_to_available(std::move(conn));
                if (!returned) {
                    REDIS_LOG_ERROR("[client]", "Failed to enqueue warmup connection");
                    break;
                }
                current_size = m_live_connections.load(std::memory_order_acquire);
                ++created;
            }

            REDIS_LOG_INFO("[client]", "Warmup complete, created {} connections, total: {}", created, current_size);
        } catch (...) {
        }
    }

    template <typename ClientT, typename ConfigT>
    size_t detail::RedisPoolState<ClientT, ConfigT>::cleanup_unhealthy_connections()
    {
        std::vector<std::shared_ptr<PooledConnectionType>> idle_connections;
        size_t removed = 0;
        try {
            const size_t drained_count = drain_available_connections(&idle_connections);
            if (drained_count == 0) {
                return 0;
            }

            for (auto& conn : idle_connections) {
                if (!conn) {
                    continue;
                }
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
                    conn.reset();
                    ++removed;
                } else if (is_on_owner_scheduler() && !is_multi_scheduler_mode()) {
                    push_owner_lifo(std::move(conn));
                } else {
                    const bool returned = return_to_available(std::move(conn));
                    if (!returned) {
                        REDIS_LOG_WARN("[client]", "Failed to return Redis connection during health cleanup");
                    }
                }
            }
        } catch (...) {
            for (auto& conn : idle_connections) {
                if (conn) {
                    destroy_connection_slot_internal(conn, false);
                    conn.reset();
                    ++removed;
                }
            }
        }

        return removed;
    }

    template <typename ClientT, typename ConfigT>
    size_t detail::RedisPoolState<ClientT, ConfigT>::expand_pool(size_t count)
    {
        size_t created = 0;
        try {
            if (count == 0 || m_is_shutting_down.load(std::memory_order_acquire)) {
                return 0;
            }

            for (size_t i = 0; i < count; ++i) {
                if (m_is_shutting_down.load(std::memory_order_acquire)) {
                    break;
                }
                const size_t current_size = m_live_connections.load(std::memory_order_acquire);
                if (current_size >= m_config.max_connections) {
                    break;
                }

                auto result = get_connection_sync();
                if (!result) {
                    break;
                }

                auto conn = std::move(result.value());
                const bool returned = return_to_available(std::move(conn));
                if (!returned || m_is_shutting_down.load(std::memory_order_acquire)) {
                    break;
                }
                ++created;
            }
        } catch (...) {
        }

        return created;
    }

    template <typename ClientT, typename ConfigT>
    size_t detail::RedisPoolState<ClientT, ConfigT>::shrink_pool(size_t target_size)
    {
        size_t removed = 0;
        try {
            if (target_size < m_config.min_connections) {
                target_size = m_config.min_connections;
            }

            if (m_live_connections.load(std::memory_order_acquire) <= target_size) {
                return 0;
            }

            while (m_live_connections.load(std::memory_order_acquire) > target_size) {
                std::shared_ptr<PooledConnectionType> conn;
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
        } catch (...) {
        }

        return removed;
    }

    template <typename ClientT, typename ConfigT>
    void detail::RedisPoolState<ClientT, ConfigT>::shutdown()
    {
        if (m_is_shutting_down.exchange(true, std::memory_order_acq_rel)) {
            return;
        }

        size_t drained_count = 0;
        const bool can_drain_owner_lifo =
            is_on_owner_scheduler() || m_scheduler == nullptr;
        if (can_drain_owner_lifo && m_owner_lifo_state) {
            m_owner_lifo_state->closed = true;
            auto& lifo = m_owner_lifo_state->lifo;
            while (!lifo.empty()) {
                auto conn = std::move(lifo.back());
                lifo.pop_back();
                ++drained_count;
                if (conn) {
                    schedule_client_close(conn->take_client());
                }
            }
            m_owner_idle_count.store(0, std::memory_order_release);
        }

        for (auto& shard : m_available_shards) {
            std::shared_ptr<PooledConnectionType> conn;
            while (shard.available.try_dequeue(conn)) {
                decrement_counter(m_idle_connections);
                ++drained_count;
                if (conn) {
                    schedule_client_close(conn->take_client());
                }
            }
        }

        if (drained_count > 0) {
            decrement_counter_by(m_live_connections, drained_count);
            increment_counter(
                m_total_destroyed,
                static_cast<uint64_t>(drained_count),
                std::memory_order_relaxed);
        }

        if (m_owner_lifo_state && !can_drain_owner_lifo) {
            try {
                const bool scheduled = galay::kernel::schedule_task(
                    m_scheduler,
                    shutdown_owner_lifo_on_owner_task(
                        OwnerLifoShutdownGuard(this->shared_from_this())));
                if (!scheduled) {
                    REDIS_LOG_DEBUG("[client]", "Owner scheduler stopped during pool shutdown; closed LIFO sockets inline");
                }
            } catch (...) {
                drain_owner_lifo_fallback_stopped();
            }
        }

        std::shared_ptr<WaiterType> waiter;
        while (m_waiters.try_dequeue(waiter)) {
            if (waiter == nullptr) {
                continue;
            }
            if (detail::try_complete_waiter(waiter->state,
                                            detail::PoolWaiterState::Cancelled)) {
                wake_pool_waiter(*waiter);
            }
        }

        m_is_initialized.store(false, std::memory_order_release);
        try {
            REDIS_LOG_INFO("[client]", "Connection pool shutdown complete, closed {} connections",
                           drained_count);
        } catch (...) {
        }
    }

    template <typename ClientT, typename ConfigT>
    auto detail::RedisPoolState<ClientT, ConfigT>::get_stats() const
        -> PoolStats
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

    template class detail::RedisPoolState<RedisClient, ConnectionPoolConfig>;
    template class BasicRedisConnectionPool<
        RedisClient,
        ConnectionPoolConfig,
        PoolInitializeAwaitable,
        PoolAcquireAwaitable>;

#ifdef GALAY_SSL_FEATURE_ENABLED
    template class detail::RedisPoolState<RedissClient, RedissConnectionPoolConfig>;
    template class BasicRedisConnectionPool<
        RedissClient,
        RedissConnectionPoolConfig,
        RedissPoolInitializeAwaitable,
        RedissPoolAcquireAwaitable>;
#endif

} // namespace galay::redis
