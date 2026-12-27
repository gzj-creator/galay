/**
 * @file conn_pool.h
 * @brief 异步MySQL连接池
 * @author galay-mysql
 * @version 1.0.0
 *
 * @details 提供异步MySQL连接池管理，支持连接获取、归还、自动创建和排队唤醒；
 *          acquire/lease 等待体分离在 details/pool_awaitable.h，公共状态机位于
 *          galay-utils/common/connection_pool_awaitable.hpp。
 */

#ifndef GALAY_MYSQL_CONNECTION_POOL_H
#define GALAY_MYSQL_CONNECTION_POOL_H

#include "../base/mysql_config.h"
#include "client.h"
#include "../../galay-kernel/core/io_scheduler.hpp"
#include "../../galay-kernel/core/task.h"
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

namespace galay::mysql
{

class MysqlConnectionPool;

/**
 * @brief MySQL连接池配置
 */
struct MysqlConnectionPoolConfig
{
    MysqlConfig mysql_config = MysqlConfig::default_config();
    AsyncMysqlConfig async_config = AsyncMysqlConfig::no_timeout();
    size_t min_connections = 2;
    size_t max_connections = 10;
};

namespace detail
{

struct MysqlPoolAwaitableTraits;

struct MysqlSlotPoolPolicy
{
    using Client = AsyncMysqlClient;
    using ConnectConfig = MysqlConfig;
    using AsyncConfig = AsyncMysqlConfig;
    using PoolConfig = MysqlConnectionPoolConfig;
    using Error = MysqlError;
    using IOScheduler = galay::kernel::IOScheduler;
    using Waker = galay::kernel::Waker;
    using DeferredWaker = galay::kernel::detail::DeferredWaker;
    using TimeoutTimerPtr = galay::kernel::TimeoutTimer::ptr;
    using IOControllerPtr = galay::kernel::IOController*;
    using TaskVoid = galay::kernel::Task<void>;
    using TaskRef = galay::kernel::TaskRef;

    static constexpr bool kPreallocateMinConnections = false;

    static ConnectConfig move_connect_config(PoolConfig& cfg) noexcept
    {
        return std::move(cfg.mysql_config);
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
               !client.in_transaction() &&
               !client.has_more_results() &&
               client.is_autocommit() &&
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
        return MysqlError(MysqlErrorType::kInternal, "Missing MySQL pool slot");
    }
    static Error make_pool_closed_error(bool during_connect)
    {
        return MysqlError(
            MysqlErrorType::kConnectionClosed,
            during_connect
                ? "MySQL connection pool closed during connect"
                : "MySQL connection pool is closed");
    }
    static Error make_connect_without_value_error()
    {
        return MysqlError(MysqlErrorType::kInternal, "Connect awaitable resumed without value");
    }
    static Error make_schedule_reconnect_error()
    {
        return MysqlError(MysqlErrorType::kInternal, "Failed to schedule MySQL pool reconnect");
    }
};

using MysqlPoolWaiter = galay::utils::detail::AsyncSlotPoolWaiter<MysqlSlotPoolPolicy>;
using MysqlPoolSharedState = galay::utils::detail::AsyncSlotPoolSharedState<MysqlSlotPoolPolicy>;

} // namespace detail

/**
 * @brief MySQL连接池租约
 */
class MysqlPoolLease
{
public:
    MysqlPoolLease() noexcept;
    MysqlPoolLease(MysqlPoolLease&& other) noexcept;
    MysqlPoolLease& operator=(MysqlPoolLease&& other) noexcept;
    MysqlPoolLease(const MysqlPoolLease&) = delete;
    MysqlPoolLease& operator=(const MysqlPoolLease&) = delete;
    ~MysqlPoolLease();

    AsyncMysqlClient* get() const noexcept;
    AsyncMysqlClient& operator*() const noexcept;
    AsyncMysqlClient* operator->() const noexcept;
    explicit operator bool() const noexcept;
    void release() noexcept;
    AsyncMysqlClient* dismiss() noexcept;

private:
    friend class MysqlConnectionPool;
    friend struct detail::MysqlPoolAwaitableTraits;

    MysqlPoolLease(std::shared_ptr<detail::MysqlPoolSharedState> pool_state,
                   AsyncMysqlClient* client) noexcept;

    std::shared_ptr<detail::MysqlPoolSharedState> m_pool_state;
    AsyncMysqlClient* m_client = nullptr;
};

/**
 * @brief 异步MySQL连接池
 */
class MysqlConnectionPool
{
public:
    MysqlConnectionPool(galay::kernel::IOScheduler* scheduler,
                        MysqlConnectionPoolConfig config = {});

    ~MysqlConnectionPool();

    MysqlConnectionPool(const MysqlConnectionPool&) = delete;
    MysqlConnectionPool& operator=(const MysqlConnectionPool&) = delete;

    class AcquireAwaitable;
    class LeaseAwaitable;

    AcquireAwaitable acquire();
    LeaseAwaitable acquire_lease();
    void release(AsyncMysqlClient* client);

    size_t size() const { return m_state ? m_state->size() : 0; }
    size_t idle_count() const;

private:
    friend struct detail::MysqlPoolAwaitableTraits;

    std::shared_ptr<detail::MysqlPoolSharedState> m_state;
};

} // namespace galay::mysql

#include "../details/pool_awaitable.h"

#endif // GALAY_MYSQL_CONNECTION_POOL_H
