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
class MysqlPoolSharedState;

struct MysqlPoolWaiter
{
    MysqlPoolWaiter(std::shared_ptr<MysqlPoolSharedState> state,
                    galay::kernel::Waker waiter_waker,
                    galay::kernel::IOScheduler* fallback_sched = nullptr) noexcept
        : pool_state(std::move(state))
        , waker(std::move(waiter_waker))
        , fallback_io_scheduler(fallback_sched)
    {
    }

    ~MysqlPoolWaiter();

    MysqlPoolWaiter(const MysqlPoolWaiter&) = delete;
    MysqlPoolWaiter& operator=(const MysqlPoolWaiter&) = delete;

    std::shared_ptr<MysqlPoolSharedState> pool_state;
    galay::kernel::detail::DeferredWaker waker;
    galay::kernel::IOScheduler* fallback_io_scheduler = nullptr;
    std::atomic<AsyncMysqlClient<>*> client{nullptr};
    std::optional<MysqlError> connect_error;
    std::atomic<bool> needs_reconnect{false};
    std::atomic<galay::utils::detail::PoolWaiterPhase> phase{
        galay::utils::detail::PoolWaiterPhase::kSuspending};
    std::atomic<bool> claimed{false};
};

class MysqlPoolSharedState : public std::enable_shared_from_this<MysqlPoolSharedState>
{
public:
    MysqlPoolSharedState(galay::kernel::IOScheduler* scheduler,
                         MysqlConnectionPoolConfig config);
    ~MysqlPoolSharedState();

    MysqlPoolSharedState(const MysqlPoolSharedState&) = delete;
    MysqlPoolSharedState& operator=(const MysqlPoolSharedState&) = delete;

    void shutdown() noexcept;

    [[nodiscard]] size_t max_connections() const noexcept { return m_max_connections; }
    [[nodiscard]] size_t size() const noexcept
    {
        return m_total_connections.load(std::memory_order_relaxed);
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
    [[nodiscard]] const MysqlConfig& mysql_config() const noexcept { return m_mysql_config; }
    [[nodiscard]] galay::kernel::IOScheduler* scheduler() const noexcept { return m_scheduler; }

    void prepare_slot_for_connect_on_owner(AsyncMysqlClient<>* client);
    AsyncMysqlClient<>* try_acquire();
    AsyncMysqlClient<>* create_client();
    void recycle_disconnected(AsyncMysqlClient<>* client);
    void return_disconnected_slot(AsyncMysqlClient<>* client);
    [[nodiscard]] bool has_available_slot() const noexcept;
    bool enqueue_waiter(std::shared_ptr<MysqlPoolWaiter> waiter);
    bool wake_one_waiter();
    bool fail_one_waiter();
    void release(AsyncMysqlClient<>* client);
    bool dispatch_waiter_reconnect(std::shared_ptr<MysqlPoolWaiter> waiter);

private:
    size_t find_slot_index(const AsyncMysqlClient<>* client) const noexcept;

    galay::kernel::IOScheduler* m_scheduler = nullptr;
    MysqlConfig m_mysql_config;
    AsyncMysqlConfig m_async_config;
    size_t m_min_connections = 0;
    size_t m_max_connections = 0;
    std::atomic<bool> m_closed{false};

    moodycamel::ConcurrentQueue<AsyncMysqlClient<>*> m_idle_clients;
    moodycamel::ConcurrentQueue<AsyncMysqlClient<>*> m_disconnected_clients;
    moodycamel::ConcurrentQueue<std::shared_ptr<MysqlPoolWaiter>> m_waiters;
    std::vector<std::unique_ptr<AsyncMysqlClient<>>> m_all_clients;
    std::unique_ptr<std::atomic<AsyncMysqlClient<>*>[]> m_slot_ptrs;
    std::unique_ptr<std::atomic<bool>[]> m_slot_dirty;
    std::atomic<size_t> m_total_connections{0};
    std::atomic<size_t> m_idle_connections{0};
    std::atomic<size_t> m_disconnected_connections{0};
    std::atomic<size_t> m_waiter_count{0};
};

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

    AsyncMysqlClient<>* get() const noexcept;
    AsyncMysqlClient<>& operator*() const noexcept;
    AsyncMysqlClient<>* operator->() const noexcept;
    explicit operator bool() const noexcept;
    void release() noexcept;
    AsyncMysqlClient<>* dismiss() noexcept;

private:
    friend class MysqlConnectionPool;
    friend struct detail::MysqlPoolAwaitableTraits;

    MysqlPoolLease(std::shared_ptr<detail::MysqlPoolSharedState> pool_state,
                   AsyncMysqlClient<>* client) noexcept;

    std::shared_ptr<detail::MysqlPoolSharedState> m_pool_state;
    AsyncMysqlClient<>* m_client = nullptr;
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
    void release(AsyncMysqlClient<>* client);

    size_t size() const { return m_state ? m_state->size() : 0; }
    size_t idle_count() const;

private:
    friend struct detail::MysqlPoolAwaitableTraits;

    std::shared_ptr<detail::MysqlPoolSharedState> m_state;
};

} // namespace galay::mysql

#include "../details/pool_awaitable.h"

#endif // GALAY_MYSQL_CONNECTION_POOL_H
