/**
 * @file pool_awaitable.h
 * @brief MySQL 连接池对公共协程等待体状态机的协议适配。
 */

#ifndef GALAY_MYSQL_DETAILS_POOL_AWAITABLE_H
#define GALAY_MYSQL_DETAILS_POOL_AWAITABLE_H

#include "../async/conn_pool.h"
#include "../base/mysql_log.h"

namespace galay::mysql::detail
{

/** @brief 为公共连接池 awaitable 提供 MySQL 类型、错误和共享状态访问入口。 */
struct MysqlPoolAwaitableTraits
{
    using Pool = MysqlConnectionPool;
    using PoolState = MysqlPoolSharedState;
    using PoolStatePtr = std::shared_ptr<MysqlPoolSharedState>;
    using Client = AsyncMysqlClient<>;
    using Waiter = MysqlPoolWaiter;
    using ConnectAwaitable = MysqlConnectAwaitable<>;
    using Lease = MysqlPoolLease;
    using Error = MysqlError;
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

    static const MysqlConfig& connect_config(const PoolState& state) noexcept
    {
        return state.mysql_config();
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
            MYSQL_LOG_TRACE("[pool]", "Reassigned MySQL slot after connect failure");
        }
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
