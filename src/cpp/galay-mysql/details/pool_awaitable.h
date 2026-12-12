/**
 * @file pool_awaitable.h
 * @brief MySQL 连接池对公共协程等待体状态机的协议适配。
 */

#ifndef GALAY_MYSQL_DETAILS_POOL_AWAITABLE_H
#define GALAY_MYSQL_DETAILS_POOL_AWAITABLE_H

#include "../async/conn_pool.h"

namespace galay::mysql::detail
{

/** @brief 为公共连接池 awaitable 提供 MySQL 类型、错误和共享状态访问入口。 */
struct MysqlPoolAwaitableTraits
    : galay::utils::detail::AsyncSlotPoolAwaitableTraitsBase<
          MysqlSlotPoolPolicy,
          MysqlConnectionPool,
          MysqlPoolLease,
          MysqlConnectAwaitable<>>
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
            return MysqlError(
                MysqlErrorType::kInternal,
                "Missing connect awaitable in creating state");
        case ErrorCode::kConnectWithoutValue:
            return MysqlError(
                MysqlErrorType::kInternal,
                "Connect awaitable resumed without value");
        case ErrorCode::kWaitingWithoutClient:
            return MysqlError(
                MysqlErrorType::kInternal,
                "Failed to acquire connection after wakeup");
        case ErrorCode::kEnqueueFailed:
            return MysqlError(
                MysqlErrorType::kInternal,
                "Failed to enqueue connection waiter");
        case ErrorCode::kInvalidState:
            return MysqlError(MysqlErrorType::kInternal, "Invalid acquire state");
        case ErrorCode::kInvalidParam:
            return MysqlError(
                MysqlErrorType::kInvalidParam,
                "MySQL connection pool max_connections must be greater than 0");
        case ErrorCode::kTimeout:
            return MysqlError(
                MysqlErrorType::kTimeout,
                "Timed out acquiring MySQL connection from pool");
        }
        return MysqlError(MysqlErrorType::kInternal, "Invalid acquire state");
    }

    static Lease make_lease(PoolStatePtr state, Client* client) noexcept
    {
        return Lease(std::move(state), client);
    }
};

} // namespace galay::mysql::detail

namespace galay::mysql
{

/** @brief MySQL 连接池的连接获取等待体。 */
class MysqlConnectionPool::AcquireAwaitable
    : public galay::utils::detail::ConnectionPoolAcquireAwaitable<
          detail::MysqlPoolAwaitableTraits>
    , public galay::kernel::TimeoutSupport<MysqlConnectionPool::AcquireAwaitable>
{
public:
    using Base = galay::utils::detail::ConnectionPoolAcquireAwaitable<
        detail::MysqlPoolAwaitableTraits>;
    using Base::Base;
};

/** @brief MySQL 连接池的 RAII 租约获取等待体。 */
class MysqlConnectionPool::LeaseAwaitable
    : public galay::utils::detail::ConnectionPoolLeaseAwaitable<
          detail::MysqlPoolAwaitableTraits>
    , public galay::kernel::TimeoutSupport<MysqlConnectionPool::LeaseAwaitable>
{
public:
    using Base = galay::utils::detail::ConnectionPoolLeaseAwaitable<
        detail::MysqlPoolAwaitableTraits>;
    using Base::Base;
};

} // namespace galay::mysql

#endif // GALAY_MYSQL_DETAILS_POOL_AWAITABLE_H
