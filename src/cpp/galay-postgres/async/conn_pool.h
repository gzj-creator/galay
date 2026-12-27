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

struct PostgresSlotPoolPolicy
{
    using Client = AsyncPostgresClient;
    using ConnectConfig = PostgresConfig;
    using AsyncConfig = AsyncPostgresConfig;
    using PoolConfig = PostgresConnectionPoolConfig;
    using Error = PostgresError;
    using IOScheduler = galay::kernel::IOScheduler;
    using Waker = galay::kernel::Waker;
    using DeferredWaker = galay::kernel::detail::DeferredWaker;
    using TimeoutTimerPtr = galay::kernel::TimeoutTimer::ptr;
    using IOControllerPtr = galay::kernel::IOController*;
    using TaskVoid = galay::kernel::Task<void>;
    using TaskRef = galay::kernel::TaskRef;

    static constexpr bool kPreallocateMinConnections = true;

    static ConnectConfig move_connect_config(PoolConfig& cfg) noexcept
    {
        return std::move(cfg.postgres_config);
    }
    static AsyncConfig move_async_config(PoolConfig& cfg) noexcept
    {
        return std::move(cfg.async_config);
    }
    static size_t min_connections(const PoolConfig& cfg) noexcept { return cfg.min_connections; }
    static size_t max_connections(const PoolConfig& cfg) noexcept { return cfg.max_connections; }

    static bool is_current_io_scheduler() noexcept
    {
        auto* cur = galay::kernel::detail::current_scheduler();
        return cur != nullptr && cur->type() == galay::kernel::kIOScheduler;
    }
    static IOScheduler* current_io_scheduler_or(IOScheduler* fallback) noexcept
    {
        auto* cur = galay::kernel::detail::current_scheduler();
        return (cur != nullptr && cur->type() == galay::kernel::kIOScheduler)
            ? static_cast<IOScheduler*>(cur)
            : fallback;
    }
    static bool is_current_scheduler(const IOScheduler* target) noexcept
    {
        return galay::kernel::detail::current_scheduler() ==
               static_cast<const galay::kernel::Scheduler*>(target);
    }
    static IOScheduler* as_io_scheduler(galay::kernel::Scheduler* sched) noexcept
    {
        return (sched != nullptr && sched->type() == galay::kernel::kIOScheduler)
            ? static_cast<IOScheduler*>(sched)
            : nullptr;
    }
    static bool schedule_task(IOScheduler* target, TaskVoid task)
    {
        return galay::kernel::schedule_task(target, std::move(task));
    }

    static bool is_reusable_idle(Client& client) noexcept
    {
        return !client.is_closed() &&
               client.transaction_status() == 'I' &&
               client.ring_buffer().readable() == 0 &&
               !client.has_pending_large_frame() &&
               !client.has_in_flight_io();
    }

    static bool has_open_handle(Client& client) noexcept
    {
        return client.socket().handle() != GHandle::invalid();
    }

    static bool has_waiter_timeout_timer(const TimeoutTimerPtr& timer) noexcept
    {
        return timer != nullptr;
    }

    static void clear_waiter_timeout_waker(const TimeoutTimerPtr& timer) noexcept
    {
        if (timer != nullptr) {
            timer->completion_waker().clear_waker();
        }
    }

    static bool is_waiter_timed_out(const TimeoutTimerPtr& timer) noexcept
    {
        return timer != nullptr && timer->timeouted();
    }

    static bool try_complete_waiter_timer(const TimeoutTimerPtr& timer) noexcept
    {
        return timer == nullptr || timer->try_complete_operation();
    }

    template <typename WaiterT>
    static void wake_waiter(WaiterT& waiter) noexcept
    {
        if (waiter.timeout_timer != nullptr) {
            (void)waiter.timeout_timer->completion_waker().request_wake();
            return;
        }
        (void)waiter.waker.request_wake();
    }

    static std::optional<std::chrono::milliseconds>
    waiter_timeout_budget(const TimeoutTimerPtr& timer) noexcept
    {
        if (timer == nullptr) {
            return std::nullopt;
        }
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::nanoseconds(timer->get_delay()));
    }

    static Error make_missing_slot_error()
    {
        return PostgresError(PostgresErrorType::kInternal, "Missing PostgreSQL pool slot");
    }
    static Error make_pool_closed_error(bool during_connect)
    {
        return PostgresError(
            PostgresErrorType::kConnectionClosed,
            during_connect
                ? "PostgreSQL connection pool closed during connect"
                : "PostgreSQL connection pool is closed");
    }
    static Error make_connect_without_value_error()
    {
        return PostgresError(
            PostgresErrorType::kInternal, "Connect awaitable resumed without a final value");
    }
    static Error make_schedule_reconnect_error()
    {
        return PostgresError(
            PostgresErrorType::kInternal, "Failed to schedule PostgreSQL pool reconnect");
    }
};

using PostgresPoolWaiter = galay::utils::detail::AsyncSlotPoolWaiter<PostgresSlotPoolPolicy>;
using PostgresPoolSharedState =
    galay::utils::detail::AsyncSlotPoolSharedState<PostgresSlotPoolPolicy>;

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

    [[nodiscard]] AsyncPostgresClient* get() const noexcept { return m_client; }
    AsyncPostgresClient& operator*() const noexcept { return *m_client; }
    AsyncPostgresClient* operator->() const noexcept { return m_client; }
    explicit operator bool() const noexcept { return m_client != nullptr; }
    void release() noexcept;
    AsyncPostgresClient* dismiss() noexcept;

private:
    friend class PostgresConnectionPool;
    friend struct detail::PostgresPoolAwaitableTraits;
    PostgresPoolLease(std::shared_ptr<detail::PostgresPoolSharedState> pool_state,
                      AsyncPostgresClient* client) noexcept;

    std::shared_ptr<detail::PostgresPoolSharedState> m_pool_state;
    AsyncPostgresClient* m_client = nullptr;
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
    void release(AsyncPostgresClient* client);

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
