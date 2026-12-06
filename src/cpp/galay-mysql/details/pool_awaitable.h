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

/** @brief 为公共连接池 awaitable 提供 MySQL 类型、错误和访问入口。 */
struct MysqlPoolAwaitableTraits
{
    using Pool = MysqlConnectionPool;
    using Client = AsyncMysqlClient<>;
    using Waiter = MysqlPoolWaiter;
    using ConnectAwaitable = MysqlConnectAwaitable<>;
    using Lease = MysqlPoolLease;
    using Error = MysqlError;
    using TaskRef = galay::kernel::TaskRef;

    static galay::kernel::Task<void> reconnect_trampoline(std::shared_ptr<Waiter> waiter)
    {
        if (waiter != nullptr && waiter->run_reconnect != nullptr) {
            waiter->run_reconnect(*waiter);
        }
        co_return;
    }

    template <typename SchedulerPtr>
    static bool dispatch_reconnect_trampoline(void* raw_scheduler,
                                              std::shared_ptr<Waiter> waiter)
    {
        auto* scheduler = static_cast<SchedulerPtr>(raw_scheduler);
        if (scheduler == nullptr || waiter == nullptr) {
            return false;
        }
        if constexpr (requires {
            { galay::kernel::schedule_task(scheduler, reconnect_trampoline(std::move(waiter))) }
                -> std::convertible_to<bool>;
        }) {
            return galay::kernel::schedule_task(scheduler, reconnect_trampoline(std::move(waiter)));
        } else if constexpr (requires {
            { galay::kernel::schedule_task(*scheduler, reconnect_trampoline(std::move(waiter))) }
                -> std::convertible_to<bool>;
        }) {
            return galay::kernel::schedule_task(*scheduler, reconnect_trampoline(std::move(waiter)));
        } else {
            auto* io_scheduler = static_cast<galay::kernel::IOScheduler*>(scheduler);
            return galay::kernel::schedule_task(
                io_scheduler, reconnect_trampoline(std::move(waiter)));
        }
    }

    /**
     * @brief 创建绑定当前协程唤醒器的 MySQL 等待节点。
     * @tparam Promise 协程 promise 类型。
     * @param pool 目标连接池引用。
     * @param handle 当前协程句柄。
     * @param awaitable 当前获取等待体指针。
     * @param runner 所属调度器上执行的重连启动函数。
     * @return 连接池等待节点。
     */
    template <typename Promise>
    static std::shared_ptr<Waiter> make_waiter(
        Pool& pool,
        std::coroutine_handle<Promise> handle,
        void* awaitable = nullptr,
        typename Waiter::ReconnectRunner runner = nullptr)
    {
        auto* belong_sched = handle.promise().task_ref_view().belong_scheduler();
        if (belong_sched != nullptr) {
            using BelongSchedulerPtr = decltype(belong_sched);
            return std::make_shared<Waiter>(
                galay::kernel::Waker(handle),
                awaitable,
                static_cast<void*>(belong_sched),
                runner,
                &dispatch_reconnect_trampoline<BelongSchedulerPtr>,
                pool.m_alive_token);
        }
        return std::make_shared<Waiter>(
            galay::kernel::Waker(handle),
            awaitable,
            static_cast<void*>(pool.m_scheduler),
            runner,
            &dispatch_reconnect_trampoline<galay::kernel::IOScheduler*>,
            pool.m_alive_token);
    }

    static Client* try_acquire(Pool& pool) { return pool.try_acquire(); }
    static Client* create_client(Pool& pool) { return pool.create_client(); }

    static bool enqueue_waiter(Pool& pool,
                               const std::shared_ptr<Waiter>& waiter)
    {
        return pool.enqueue_waiter(waiter);
    }

    static bool has_idle_connection(Pool& pool) noexcept
    {
        return pool.has_available_slot();
    }

    static bool wake_one_waiter(Pool& pool) { return pool.wake_one_waiter(); }

    static const MysqlConfig& connect_config(Pool& pool) noexcept
    {
        return pool.m_mysql_config;
    }

    static Client* take_waiter_client(Waiter& waiter) noexcept
    {
        return waiter.client.exchange(nullptr, std::memory_order_acq_rel);
    }

    static bool waiter_needs_reconnect(Waiter& waiter) noexcept
    {
        return waiter.needs_reconnect.load(std::memory_order_acquire);
    }

    static void* waiter_awaitable(Waiter& waiter) noexcept
    {
        return waiter.awaitable.load(std::memory_order_acquire);
    }

    static void set_waiter_awaitable(Waiter& waiter, void* awaitable) noexcept
    {
        waiter.awaitable.store(awaitable, std::memory_order_release);
    }

    static void clear_waiter_awaitable(Waiter& waiter) noexcept
    {
        waiter.awaitable.store(nullptr, std::memory_order_release);
    }

    static std::atomic<galay::utils::detail::PoolWaiterPhase>&
    waiter_phase(Waiter& waiter) noexcept
    {
        return waiter.phase;
    }

    static void wake_waiter(Waiter& waiter) noexcept
    {
        waiter.waker.wake_up();
    }

    static void release_client(Pool& pool, Client* client)
    {
        pool.release(client);
    }

    static void recycle_waiter_orphan(Waiter& waiter, Client* client)
    {
        if (client == nullptr || waiter.pool_token == nullptr) {
            return;
        }
        if (auto* pool = waiter.pool_token->load(std::memory_order_acquire); pool != nullptr) {
            on_connect_failure(*pool, client);
        }
    }

    /** @brief MySQL 建连失败时把客户端槽位放回可重建队列，并尝试唤醒后续等待者避免池永久卡死。 */
    static void on_connect_failure(Pool& pool, Client* client)
    {
        pool.recycle_disconnected(client);
        if (pool.wake_one_waiter()) {
            MYSQL_LOG_TRACE("[pool]", "Reassigned MySQL slot after connect failure");
        }
    }

    /**
     * @brief 把公共错误分类转换为 MySQL 错误。
     * @param code 公共等待体错误分类。
     * @return 带 MySQL 内部错误码的协议错误。
     */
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
        }
        return MysqlError(MysqlErrorType::kInternal, "Invalid acquire state");
    }

    static Lease make_lease(Pool& pool, Client* client) noexcept
    {
        return Lease(&pool, client);
    }
};

} // namespace galay::mysql::detail

namespace galay::mysql
{

/** @brief MySQL 连接池的连接获取等待体。 */
class MysqlConnectionPool::AcquireAwaitable
    : public galay::utils::detail::ConnectionPoolAcquireAwaitable<
          detail::MysqlPoolAwaitableTraits>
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
{
public:
    using Base = galay::utils::detail::ConnectionPoolLeaseAwaitable<
        detail::MysqlPoolAwaitableTraits>;
    using Base::Base;
};

} // namespace galay::mysql

#endif // GALAY_MYSQL_DETAILS_POOL_AWAITABLE_H
