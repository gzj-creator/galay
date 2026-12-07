#ifndef GALAY_POSTGRES_ASYNC_CONN_POOL_H
#define GALAY_POSTGRES_ASYNC_CONN_POOL_H

#include "client.h"
#include "../../galay-kernel/core/timeout.hpp"
#include "../../galay-kernel/core/waker.h"
#include "../../galay-utils/common/connection_pool_awaitable.hpp"

#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>

#include <atomic>
#include <coroutine>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace galay::postgres
{

class PostgresConnectionPool;

struct PostgresConnectionPoolConfig
{
    PostgresConfig postgres_config = PostgresConfig::default_config();
    AsyncPostgresConfig async_config = AsyncPostgresConfig::no_timeout();
    size_t min_connections = 2;
    size_t max_connections = 10;
};

namespace detail
{

struct PostgresPoolAwaitableTraits;
class PostgresPoolSharedState;

struct PostgresPoolWaiter
{
    PostgresPoolWaiter(std::shared_ptr<PostgresPoolSharedState> state,
                       galay::kernel::Waker waiter_waker,
                       galay::kernel::IOScheduler* fallback_sched = nullptr) noexcept
        : pool_state(std::move(state))
        , waker(std::move(waiter_waker))
        , fallback_io_scheduler(fallback_sched)
    {
    }

    ~PostgresPoolWaiter();

    PostgresPoolWaiter(const PostgresPoolWaiter&) = delete;
    PostgresPoolWaiter& operator=(const PostgresPoolWaiter&) = delete;

    std::shared_ptr<PostgresPoolSharedState> pool_state;
    galay::kernel::detail::DeferredWaker waker;
    galay::kernel::IOScheduler* fallback_io_scheduler = nullptr;
    std::atomic<AsyncPostgresClient<>*> client{nullptr};
    std::optional<PostgresError> connect_error;
    std::atomic<bool> needs_reconnect{false};
    std::atomic<galay::utils::detail::PoolWaiterPhase> phase{
        galay::utils::detail::PoolWaiterPhase::kSuspending};
    std::atomic<bool> claimed{false};
};

class PostgresPoolSharedState : public std::enable_shared_from_this<PostgresPoolSharedState>
{
public:
    PostgresPoolSharedState(galay::kernel::IOScheduler* scheduler,
                            PostgresConnectionPoolConfig config);
    ~PostgresPoolSharedState();

    PostgresPoolSharedState(const PostgresPoolSharedState&) = delete;
    PostgresPoolSharedState& operator=(const PostgresPoolSharedState&) = delete;

    void shutdown() noexcept;

    [[nodiscard]] size_t max_connections() const noexcept { return m_max_connections; }
    [[nodiscard]] size_t size() const noexcept
    {
        return m_total_connections.load(std::memory_order_acquire);
    }
    [[nodiscard]] size_t idle_count() const noexcept
    {
        return m_idle_connections.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool is_closed() const noexcept
    {
        return m_closed.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool is_on_owner_scheduler() const noexcept;
    [[nodiscard]] const PostgresConfig& postgres_config() const noexcept
    {
        return m_postgres_config;
    }
    [[nodiscard]] galay::kernel::IOScheduler* scheduler() const noexcept { return m_scheduler; }

    void prepare_slot_for_connect_on_owner(AsyncPostgresClient<>* client);
    AsyncPostgresClient<>* try_acquire();
    AsyncPostgresClient<>* create_client();
    void recycle_disconnected(AsyncPostgresClient<>* client);
    void return_disconnected_slot(AsyncPostgresClient<>* client);
    [[nodiscard]] bool has_available_slot() const noexcept;
    bool enqueue_waiter(std::shared_ptr<PostgresPoolWaiter> waiter);
    bool wake_one_waiter();
    bool fail_one_waiter();
    void release(AsyncPostgresClient<>* client);
    bool dispatch_waiter_reconnect(std::shared_ptr<PostgresPoolWaiter> waiter);

private:
    size_t find_slot_index(const AsyncPostgresClient<>* client) const noexcept;

    galay::kernel::IOScheduler* m_scheduler = nullptr;
    PostgresConfig m_postgres_config;
    AsyncPostgresConfig m_async_config;
    size_t m_min_connections = 0;
    size_t m_max_connections = 0;
    std::atomic<bool> m_closed{false};

    moodycamel::ConcurrentQueue<AsyncPostgresClient<>*> m_idle_clients;
    moodycamel::ConcurrentQueue<AsyncPostgresClient<>*> m_disconnected_clients;
    moodycamel::ConcurrentQueue<std::shared_ptr<PostgresPoolWaiter>> m_waiters;
    std::vector<std::unique_ptr<AsyncPostgresClient<>>> m_all_clients;
    std::unique_ptr<std::atomic<AsyncPostgresClient<>*>[]> m_slot_ptrs;
    std::unique_ptr<std::atomic<bool>[]> m_slot_dirty;
    std::atomic<size_t> m_total_connections{0};
    std::atomic<size_t> m_idle_connections{0};
    std::atomic<size_t> m_disconnected_connections{0};
    std::atomic<size_t> m_waiter_count{0};
};

} // namespace detail

/**
 * @brief Move-only RAII lease for one exclusively borrowed pool connection.
 * @note Safe even if the lease outlives PostgresConnectionPool; destruction does not perform I/O.
 */
class PostgresPoolLease
{
public:
    PostgresPoolLease() noexcept = default;
    PostgresPoolLease(PostgresPoolLease&& other) noexcept;
    PostgresPoolLease& operator=(PostgresPoolLease&& other) noexcept;
    PostgresPoolLease(const PostgresPoolLease&) = delete;
    PostgresPoolLease& operator=(const PostgresPoolLease&) = delete;
    ~PostgresPoolLease();

    [[nodiscard]] AsyncPostgresClient<>* get() const noexcept { return m_client; }
    AsyncPostgresClient<>& operator*() const noexcept { return *m_client; }
    AsyncPostgresClient<>* operator->() const noexcept { return m_client; }
    explicit operator bool() const noexcept { return m_client != nullptr; }
    void release() noexcept;
    AsyncPostgresClient<>* dismiss() noexcept;

private:
    friend class PostgresConnectionPool;
    friend struct detail::PostgresPoolAwaitableTraits;
    PostgresPoolLease(std::shared_ptr<detail::PostgresPoolSharedState> pool_state,
                      AsyncPostgresClient<>* client) noexcept;

    std::shared_ptr<detail::PostgresPoolSharedState> m_pool_state;
    AsyncPostgresClient<>* m_client = nullptr;
};

class PostgresConnectionPool
{
public:
    PostgresConnectionPool(galay::kernel::IOScheduler* scheduler,
                           PostgresConnectionPoolConfig config = {});
    ~PostgresConnectionPool();

    PostgresConnectionPool(const PostgresConnectionPool&) = delete;
    PostgresConnectionPool& operator=(const PostgresConnectionPool&) = delete;

    class AcquireAwaitable;
    class LeaseAwaitable;

    AcquireAwaitable acquire();
    LeaseAwaitable lease();
    void release(AsyncPostgresClient<>* client);

    [[nodiscard]] size_t size() const noexcept
    {
        return m_state != nullptr ? m_state->size() : 0;
    }
    [[nodiscard]] size_t idle_count() const noexcept
    {
        return m_state != nullptr ? m_state->idle_count() : 0;
    }

private:
    friend struct detail::PostgresPoolAwaitableTraits;

    std::shared_ptr<detail::PostgresPoolSharedState> m_state;
};

} // namespace galay::postgres

#include "../details/pool_awaitable.h"

#endif // GALAY_POSTGRES_ASYNC_CONN_POOL_H
