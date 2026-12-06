/**
 * @file conn_pool.h
 * @brief 异步MySQL连接池
 * @author galay-mysql
 * @version 1.0.0
 *
 * @details 提供异步MySQL连接池管理，支持连接获取、归还、自动创建和等待；
 *          acquire/lease 等待体分离在 details/pool_awaitable.h，公共状态机位于
 *          galay-utils/common/connection_pool_awaitable.hpp。
 */

#ifndef GALAY_MYSQL_CONNECTION_POOL_H
#define GALAY_MYSQL_CONNECTION_POOL_H

#include "../base/mysql_config.h"
#include "client.h"
#include "../../galay-kernel/core/io_scheduler.hpp"
#include "../../galay-kernel/core/task.h"
#include "../../galay-kernel/core/waker.h"
#include "../../galay-utils/common/connection_pool_awaitable.hpp"
#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>
#include <memory>
#include <vector>
#include <atomic>
#include <optional>
#include <coroutine>
#include <utility>

namespace galay::mysql
{

class MysqlConnectionPool;

namespace detail
{

struct MysqlPoolAwaitableTraits;

struct MysqlPoolWaiter {
    using ReconnectRunner = void (*)(MysqlPoolWaiter& waiter);
    using ReconnectScheduler =
        bool (*)(void* raw_scheduler, std::shared_ptr<MysqlPoolWaiter> waiter);

    explicit MysqlPoolWaiter(galay::kernel::Waker waiter_waker,
                             void* waiter_awaitable = nullptr,
                             void* waiter_scheduler = nullptr,
                             ReconnectRunner runner = nullptr,
                             ReconnectScheduler scheduler_fn = nullptr,
                             std::shared_ptr<std::atomic<MysqlConnectionPool*>> alive_token = nullptr)
        : pool_token(std::move(alive_token))
        , waker(std::move(waiter_waker))
        , awaitable(waiter_awaitable)
        , scheduler(waiter_scheduler)
        , run_reconnect(runner)
        , schedule_reconnect(scheduler_fn)
    {
    }

    ~MysqlPoolWaiter();

    std::shared_ptr<std::atomic<MysqlConnectionPool*>> pool_token; ///< 关联连接池存活令牌
    galay::kernel::Waker waker;                 ///< 等待协程唤醒器
    std::atomic<void*> awaitable{nullptr};      ///< 关联的获取等待体指针
    void* scheduler = nullptr;                  ///< 等待协程所属调度器指针
    ReconnectRunner run_reconnect = nullptr;    ///< 在所属调度器上发起异步重连的回调
    ReconnectScheduler schedule_reconnect = nullptr; ///< 将重连跳板任务投递回所属调度器的回调
    std::atomic<AsyncMysqlClient<>*> client{nullptr}; ///< 唤醒前预留给该等待者的连接
    std::atomic<bool> needs_reconnect{false};   ///< 分配的连接槽位是否需要异步重建连接
    std::atomic<galay::utils::detail::PoolWaiterPhase> phase{
        galay::utils::detail::PoolWaiterPhase::kSuspending}; ///< 挂起与跨线程唤醒同步阶段
    std::atomic<bool> claimed{false};           ///< 防止同一等待节点被多个唤醒方重复认领
};

} // namespace detail

/**
 * @brief MySQL连接池配置
 * @details 定义连接池的基本参数，包括MySQL连接配置、异步配置以及连接数限制。
 */
struct MysqlConnectionPoolConfig
{
    MysqlConfig mysql_config = MysqlConfig::default_config();   ///< MySQL连接配置
    AsyncMysqlConfig async_config = AsyncMysqlConfig::no_timeout(); ///< 异步配置
    size_t min_connections = 2;  ///< 最小连接数
    size_t max_connections = 10; ///< 最大连接数
};

/**
 * @brief MySQL连接池租约
 * @details move-only RAII句柄，拥有一次从连接池借出的连接。析构时会以best-effort方式
 *          将连接归还给原连接池；如需转交裸指针所有权，可调用dismiss()并由调用方负责归还。
 * @note 析构和release()不执行异步清理，不阻塞调用线程。
 */
class MysqlPoolLease
{
public:
    MysqlPoolLease() noexcept; ///< 构造空租约
    /**
     * @brief 移动构造，源租约失效
     * @param other 源对象
     */
    MysqlPoolLease(MysqlPoolLease&& other) noexcept;
    /**
     * @brief 移动赋值，先归还当前连接
     * @param other 源对象
     * @return 当前对象引用
     */
    MysqlPoolLease& operator=(MysqlPoolLease&& other) noexcept;
    MysqlPoolLease(const MysqlPoolLease&) = delete; ///< 禁止拷贝
    /**
     * @brief 禁止拷贝赋值
     * @return 该操作已禁用，不可调用
     */
    MysqlPoolLease& operator=(const MysqlPoolLease&) = delete;
    ~MysqlPoolLease(); ///< 析构时归还仍持有的连接

    /**
     * @brief 获取底层连接指针
     * @return AsyncMysqlClient<>* 指针
     */
    AsyncMysqlClient<>* get() const noexcept;
    /**
     * @brief 解引用底层连接
     * @return AsyncMysqlClient<>& 引用
     */
    AsyncMysqlClient<>& operator*() const noexcept;
    /**
     * @brief 访问底层连接
     * @return AsyncMysqlClient<>* 指针
     */
    AsyncMysqlClient<>* operator->() const noexcept;
    /**
     * @brief 是否持有连接
     * @return 持有有效资源时返回 true，否则返回 false
     */
    explicit operator bool() const noexcept;
    /**
     * @brief 立即归还连接；可重复调用
     * @return 无返回值
     */
    void release() noexcept;
    /**
     * @brief 放弃RAII归还责任并返回底层连接
     * @return AsyncMysqlClient<>* 指针
     */
    AsyncMysqlClient<>* dismiss() noexcept;

private:
    friend class MysqlConnectionPool;
    friend struct detail::MysqlPoolAwaitableTraits;

    MysqlPoolLease(MysqlConnectionPool* pool, AsyncMysqlClient<>* client) noexcept;

    MysqlConnectionPool* m_pool = nullptr; ///< 归还目标连接池
    AsyncMysqlClient<>* m_client = nullptr;  ///< 当前持有连接
};

/**
 * @brief 异步MySQL连接池
 * @details 管理多个AsyncMysqlClient<>连接，支持异步获取和归还。
 *          当空闲连接不足时自动创建新连接，达到上限后等待其他协程归还连接。
 */
class MysqlConnectionPool
{
public:
    /**
     * @brief 构造连接池
     * @param scheduler IO调度器指针
     * @param config 连接池配置
     */
    MysqlConnectionPool(galay::kernel::IOScheduler* scheduler,
                        MysqlConnectionPoolConfig config = {});

    ~MysqlConnectionPool(); ///< 析构连接池

    MysqlConnectionPool(const MysqlConnectionPool&) = delete;             ///< 禁止拷贝构造
    /**
     * @brief 禁止拷贝赋值
     * @return 该操作已禁用，不可调用
     */
    MysqlConnectionPool& operator=(const MysqlConnectionPool&) = delete;

    class AcquireAwaitable; ///< 连接获取等待体，完整定义位于 details/pool_awaitable.h
    class LeaseAwaitable;   ///< RAII 租约获取等待体，完整定义位于 details/pool_awaitable.h

    /**
     * @brief 获取一个连接
     * @return 连接获取等待体
     */
    AcquireAwaitable acquire();

    /**
     * @brief 获取一个RAII连接租约
     * @return 连接租约获取等待体
     */
    LeaseAwaitable acquire_lease();

    /**
     * @brief 归还连接到池中
     * @param client 要归还的客户端指针
     * @return 无返回值
     */
    void release(AsyncMysqlClient<>* client);

    /**
     * @brief 获取当前池中连接数
     * @return 连接总数
     */
    size_t size() const { return m_total_connections.load(std::memory_order_relaxed); }

    /**
     * @brief 获取空闲连接数
     * @return 空闲连接数
     */
    size_t idle_count() const;

private:
    friend struct detail::MysqlPoolAwaitableTraits;
    friend struct detail::MysqlPoolWaiter;

    /**
     * @brief 尝试从空闲队列获取连接
     * @return AsyncMysqlClient<>* 指针
     */
    AsyncMysqlClient<>* try_acquire();
    /**
     * @brief 创建新的客户端连接
     * @return AsyncMysqlClient<>* 指针
     */
    AsyncMysqlClient<>* create_client();
    /**
     * @brief 回收建连失败或已断连的客户端槽位以便后续复用
     * @param client 待回收客户端指针
     * @return 无返回值
     */
    void recycle_disconnected(AsyncMysqlClient<>* client);
    /**
     * @brief 将已重置的断连槽位重新放回待重连队列
     * @param client 已重置的客户端槽位指针
     */
    void return_disconnected_slot(AsyncMysqlClient<>* client);
    /**
     * @brief 检查当前是否存在空闲连接或可分配槽位
     * @return 存在可用连接或可分配槽位时返回 true
     */
    [[nodiscard]] bool has_available_slot() const noexcept;
    /**
     * @brief 注册等待连接的协程
     * @param waiter 等待节点
     * @return 操作成功时返回 true，否则返回 false
     */
    bool enqueue_waiter(std::shared_ptr<detail::MysqlPoolWaiter> waiter);
    /**
     * @brief 唤醒一个仍然有效的等待协程
     * @return 操作成功时返回 true，否则返回 false
     */
    bool wake_one_waiter();
    /**
     * @brief 在连接槽位已回收且无立即可用空闲连接时解除一个等待者阻塞
     * @return 操作成功时返回 true，否则返回 false
     */
    bool fail_one_waiter();

    galay::kernel::IOScheduler* m_scheduler;        ///< IO调度器指针
    MysqlConfig m_mysql_config;                      ///< MySQL连接配置
    AsyncMysqlConfig m_async_config;                 ///< 异步配置
    size_t m_min_connections;                        ///< 最小连接数
    size_t m_max_connections;                        ///< 最大连接数
    std::shared_ptr<std::atomic<MysqlConnectionPool*>> m_alive_token; ///< 连接池存活共享令牌

    moodycamel::ConcurrentQueue<AsyncMysqlClient<>*> m_idle_clients; ///< 空闲客户端队列（无锁）
    moodycamel::ConcurrentQueue<AsyncMysqlClient<>*> m_disconnected_clients; ///< 已断连可重建客户端槽位队列（无锁）
    moodycamel::ConcurrentQueue<std::shared_ptr<detail::MysqlPoolWaiter>> m_waiters; ///< 等待者队列（无锁）
    std::vector<std::unique_ptr<AsyncMysqlClient<>>> m_all_clients; ///< 所有客户端槽位，构造后不扩容
    std::unique_ptr<std::atomic<AsyncMysqlClient<>*>[]> m_slot_ptrs; ///< 各槽位占用指针（无锁）
    std::atomic<size_t> m_total_connections{0};              ///< 总连接数
    std::atomic<size_t> m_idle_connections{0};               ///< 空闲连接数
    std::atomic<size_t> m_disconnected_connections{0};       ///< 已回收待重连连接数
    std::atomic<size_t> m_waiter_count{0};                   ///< 队列中等待节点计数

};

} // namespace galay::mysql

#include "../details/pool_awaitable.h"

#endif // GALAY_MYSQL_CONNECTION_POOL_H
