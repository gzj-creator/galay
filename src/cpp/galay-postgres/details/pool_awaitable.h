/**
 * @file pool_awaitable.h
 * @brief Postgres 连接池对公共协程等待体状态机的协议适配。
 */

#ifndef GALAY_POSTGRES_DETAILS_POOL_AWAITABLE_H
#define GALAY_POSTGRES_DETAILS_POOL_AWAITABLE_H

#include "../async/conn_pool.h"

namespace galay::postgres::detail
{

/** @brief 为公共连接池 awaitable 提供 Postgres 类型、错误和共享状态访问入口。 */
struct PostgresPoolAwaitableTraits
    : galay::utils::detail::AsyncSlotPoolAwaitableTraitsBase<
          PostgresSlotPoolPolicy,
          PostgresConnectionPool,
          PostgresPoolLease,
          PostgresConnectAwaitable<>>
{
    static PoolStatePtr pool_state(Pool& pool) noexcept
    {
        return pool.m_state;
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
