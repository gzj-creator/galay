/**
 * @file pool_awaitable.h
 * @brief Postgres 连接池对公共协程等待体状态机的协议适配。
 */

#ifndef GALAY_POSTGRES_DETAILS_POOL_AWAITABLE_H
#define GALAY_POSTGRES_DETAILS_POOL_AWAITABLE_H

#include "../async/conn_pool.h"
#include "../base/postgres_log.h"

namespace galay::postgres::detail
{

/** @brief 为公共连接池 awaitable 提供 Postgres 类型、错误和共享状态访问入口。 */
struct PostgresPoolAwaitableTraits
{
    using Pool = PostgresConnectionPool;
    using PoolState = PostgresPoolSharedState;
    using PoolStatePtr = std::shared_ptr<PostgresPoolSharedState>;
    using Client = AsyncPostgresClient<>;
    using Waiter = PostgresPoolWaiter;
    using ConnectAwaitable = PostgresConnectAwaitable<>;
    using Lease = PostgresPoolLease;
    using Error = PostgresError;
    using TaskRef = galay::kernel::TaskRef;

    static PoolStatePtr pool_state(Pool& pool) noexcept
    {
        return pool.m_state;
    }

    static size_t max_connections(const PoolState& state) noexcept
    {
        return state.max_connections();
    }

    static bool is_pool_closed(const PoolState& state) noexcept
    {
        return state.is_closed();
    }

    static bool is_on_owner_scheduler(const PoolState& state) noexcept
    {
        return state.is_on_owner_scheduler();
    }

    static void prepare_slot_for_connect_on_owner(PoolState& state, Client* slot)
    {
        state.prepare_slot_for_connect_on_owner(slot);
    }

    static Client* try_acquire(PoolState& state)
    {
        return state.try_acquire();
    }

    static Client* create_client(PoolState& state)
    {
        return state.create_client();
    }

    static const PostgresConfig& connect_config(const PoolState& state) noexcept
    {
        return state.postgres_config();
    }

    template <typename Promise>
    static std::shared_ptr<Waiter> make_waiter(
        const PoolStatePtr& state,
        std::coroutine_handle<Promise> handle)
    {
        galay::kernel::IOScheduler* fallback_io = nullptr;
        auto* belong_sched = handle.promise().task_ref_view().belong_scheduler();
        if (belong_sched != nullptr && belong_sched->type() == galay::kernel::kIOScheduler) {
            fallback_io = static_cast<galay::kernel::IOScheduler*>(belong_sched);
        }
        return std::make_shared<Waiter>(state, galay::kernel::Waker(handle), fallback_io);
    }

    static bool enqueue_waiter(PoolState& state, const std::shared_ptr<Waiter>& waiter)
    {
        return state.enqueue_waiter(waiter);
    }

    static bool has_idle_connection(const PoolState& state) noexcept
    {
        return state.has_available_slot();
    }

    static bool wake_one_waiter(PoolState& state)
    {
        return state.wake_one_waiter();
    }

    static bool schedule_waiter_reconnect(const PoolStatePtr& state,
                                          const std::shared_ptr<Waiter>& waiter,
                                          Client* slot)
    {
        if (state == nullptr || waiter == nullptr || slot == nullptr) {
            return false;
        }
        waiter->client.store(slot, std::memory_order_release);
        waiter->needs_reconnect.store(true, std::memory_order_release);
        waiter->phase.store(
            galay::utils::detail::PoolWaiterPhase::kReconnecting,
            std::memory_order_release);
        if (state->dispatch_waiter_reconnect(waiter)) {
            return true;
        }
        waiter->client.store(nullptr, std::memory_order_release);
        waiter->needs_reconnect.store(false, std::memory_order_release);
        waiter->phase.store(
            galay::utils::detail::PoolWaiterPhase::kCancelled,
            std::memory_order_release);
        return false;
    }

    static bool arm_waiter(Waiter& waiter,
                           galay::utils::detail::PoolWaiterPhase target_phase) noexcept
    {
        using Phase = galay::utils::detail::PoolWaiterPhase;
        if (target_phase == Phase::kWaiting) {
            Phase expected = Phase::kSuspending;
            if (!waiter.phase.compare_exchange_strong(
                    expected,
                    Phase::kWaiting,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                waiter.waker.clear_waker();
                return false;
            }
        }
        return waiter.waker.arm();
    }

    static Client* take_waiter_client(Waiter& waiter) noexcept
    {
        return waiter.client.exchange(nullptr, std::memory_order_acq_rel);
    }

    static std::optional<Error> take_waiter_error(Waiter& waiter) noexcept
    {
        auto err = std::move(waiter.connect_error);
        waiter.connect_error.reset();
        return err;
    }

    static bool waiter_needs_reconnect(Waiter& waiter) noexcept
    {
        return waiter.needs_reconnect.load(std::memory_order_acquire);
    }

    static std::atomic<galay::utils::detail::PoolWaiterPhase>&
    waiter_phase(Waiter& waiter) noexcept
    {
        return waiter.phase;
    }

    static void clear_waiter_waker(Waiter& waiter) noexcept
    {
        waiter.waker.clear_waker();
    }

    static void release_client(const PoolStatePtr& state, Client* client)
    {
        if (state != nullptr) {
            state->release(client);
        }
    }

    static void on_connect_failure(const PoolStatePtr& state, Client* client)
    {
        if (state == nullptr || client == nullptr) {
            return;
        }
        state->recycle_disconnected(client);
        if (state->wake_one_waiter()) {
            POSTGRES_LOG_TRACE("[pool]", "Reassigned PostgreSQL slot after connect failure");
        }
    }

    static Error make_error(
        galay::utils::detail::ConnectionPoolAwaitableErrorCode code)
    {
        using ErrorCode =
            galay::utils::detail::ConnectionPoolAwaitableErrorCode;
        switch (code) {
        case ErrorCode::kMissingConnectAwaitable:
            return PostgresError(
                PostgresErrorType::kInternal,
                "Missing connect awaitable while creating a pool connection");
        case ErrorCode::kConnectWithoutValue:
            return PostgresError(
                PostgresErrorType::kInternal,
                "Connect awaitable resumed without a final value");
        case ErrorCode::kWaitingWithoutClient:
            return PostgresError(
                PostgresErrorType::kInternal,
                "Pool waiter resumed without a connection");
        case ErrorCode::kEnqueueFailed:
            return PostgresError(
                PostgresErrorType::kInternal,
                "Failed to enqueue PostgreSQL pool waiter");
        case ErrorCode::kInvalidState:
            return PostgresError(PostgresErrorType::kInternal,
                                 "Invalid PostgreSQL pool acquire state");
        case ErrorCode::kInvalidParam:
            return PostgresError(
                PostgresErrorType::kInvalidParam,
                "PostgreSQL connection pool max_connections must be greater than 0");
        case ErrorCode::kTimeout:
            return PostgresError(
                PostgresErrorType::kTimeout,
                "Timed out acquiring PostgreSQL connection from pool");
        }
        return PostgresError(PostgresErrorType::kInternal,
                             "Invalid PostgreSQL pool acquire state");
    }

    static Lease make_lease(PoolStatePtr state, Client* client) noexcept
    {
        return Lease(std::move(state), client);
    }
};

} // namespace galay::postgres::detail

namespace galay::postgres
{

/** @brief Postgres 连接池的连接获取等待体。 */
class PostgresConnectionPool::AcquireAwaitable
    : public galay::utils::detail::ConnectionPoolAcquireAwaitable<
          detail::PostgresPoolAwaitableTraits>
    , public galay::kernel::TimeoutSupport<PostgresConnectionPool::AcquireAwaitable>
{
public:
    using Base = galay::utils::detail::ConnectionPoolAcquireAwaitable<
        detail::PostgresPoolAwaitableTraits>;
    using Base::Base;
};

/** @brief Postgres 连接池的 RAII 租约获取等待体。 */
class PostgresConnectionPool::LeaseAwaitable
    : public galay::utils::detail::ConnectionPoolLeaseAwaitable<
          detail::PostgresPoolAwaitableTraits>
    , public galay::kernel::TimeoutSupport<PostgresConnectionPool::LeaseAwaitable>
{
public:
    using Base = galay::utils::detail::ConnectionPoolLeaseAwaitable<
        detail::PostgresPoolAwaitableTraits>;
    using Base::Base;
};

} // namespace galay::postgres

#endif // GALAY_POSTGRES_DETAILS_POOL_AWAITABLE_H
