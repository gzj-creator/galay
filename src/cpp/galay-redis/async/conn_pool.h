/**
 * @file conn_pool.h
 * @brief Redis 连接池管理
 * @author galay-redis
 * @version 1.0.0
 *
 * @details 提供 Redis/Rediss 连接池的配置、连接包装和连接池实现；协程等待体
 *          分离在 details/pool_awaitable.h/.inl。
 */

#ifndef GALAY_REDIS_CONNECTION_POOL_H
#define GALAY_REDIS_CONNECTION_POOL_H

#include "client.h"
#include "conn_pool_waiter_state.h"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-kernel/core/io_scheduler.hpp"
#include "../../galay-kernel/core/waker.h"
#include "../../galay-utils/common/defn.hpp"
#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>
#include <array>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace galay::redis
{
    using galay::kernel::IOScheduler;

    /**
     * @brief Redis 连接池配置
     * @details 包含连接参数、连接池大小、超时配置、健康检查和重连等配置项
     */
    struct ConnectionPoolConfig
    {
        // 连接参数
        std::string host = "127.0.0.1";        ///< Redis 服务器地址
        std::string username = "";              ///< 认证用户名
        std::string password = "";              ///< 认证密码

        // 连接池大小
        size_t min_connections = 2;      ///< 最小连接数
        size_t max_connections = 10;     ///< 最大连接数
        size_t initial_connections = 2;  ///< 初始连接数
        size_t buffer_size = 65536;      ///< 单连接接收环形缓冲区大小

        // 超时配置
        std::chrono::milliseconds acquire_timeout = std::chrono::seconds(5);  ///< 获取连接超时
        std::chrono::milliseconds idle_timeout = std::chrono::minutes(5);     ///< 空闲连接超时
        std::chrono::milliseconds connect_timeout = std::chrono::seconds(3);  ///< 连接超时
        std::chrono::milliseconds send_timeout = std::chrono::milliseconds(-1); ///< 单次发送超时（<0 禁用）
        std::chrono::milliseconds recv_timeout = std::chrono::milliseconds(-1); ///< 单次接收超时（<0 禁用）

        // 健康检查
        std::chrono::milliseconds health_check_interval = std::chrono::seconds(30); ///< 健康检查间隔

        int32_t port = 6379;                    ///< Redis 服务器端口
        int32_t db_index = 0;                   ///< 数据库索引
        int version = 2;                        ///< RESP 协议版本（2 或 3）

        // 重连配置
        int max_reconnect_attempts = 3;     ///< 最大重连尝试次数

        bool tcp_no_delay = true;                ///< 是否启用 TCP_NODELAY
        bool enable_health_check = true;         ///< 是否启用健康检查
        bool enable_auto_reconnect = true;       ///< 是否启用自动重连

        // 连接验证配置
        bool enable_connection_validation = true;  ///< 获取连接时是否验证
        bool validate_on_acquire = false;          ///< 每次获取时都验证（性能开销较大）
        bool validate_on_return = false;           ///< 归还时验证

        bool validate() const
        {
            return min_connections <= max_connections &&
                   initial_connections >= min_connections &&
                   initial_connections <= max_connections &&
                   max_connections > 0 &&
                   (version == 2 || version == 3);
        }

        static ConnectionPoolConfig default_config()
        {
            return ConnectionPoolConfig{};
        }

        static ConnectionPoolConfig create(const std::string& host, int32_t port,
                                           size_t min_conn = 2, size_t max_conn = 10)
        {
            ConnectionPoolConfig config;
            config.host = host;
            config.port = port;
            config.min_connections = min_conn;
            config.max_connections = max_conn;
            config.initial_connections = min_conn;
            return config;
        }
    };

#ifdef GALAY_SSL_FEATURE_ENABLED
    /**
     * @brief Rediss（TLS）连接池配置
     */
    struct RedissConnectionPoolConfig
    {
        std::string host = "127.0.0.1";        ///< Redis 服务器地址
        std::string username = "";              ///< 认证用户名
        std::string password = "";              ///< 认证密码
        RedissClientConfig tls_config;          ///< TLS 配置

        size_t min_connections = 2;             ///< 最小连接数
        size_t max_connections = 10;            ///< 最大连接数
        size_t initial_connections = 2;         ///< 初始连接数
        size_t buffer_size = 65536;             ///< 单连接接收环形缓冲区大小

        std::chrono::milliseconds acquire_timeout = std::chrono::seconds(5);   ///< 获取连接超时
        std::chrono::milliseconds idle_timeout = std::chrono::minutes(5);      ///< 空闲连接超时
        std::chrono::milliseconds connect_timeout = std::chrono::seconds(3);   ///< 连接超时
        std::chrono::milliseconds send_timeout = std::chrono::milliseconds(-1); ///< 单次发送超时
        std::chrono::milliseconds recv_timeout = std::chrono::milliseconds(-1); ///< 单次接收超时

        std::chrono::milliseconds health_check_interval = std::chrono::seconds(30); ///< 健康检查间隔

        int32_t port = 6380;                    ///< Redis TLS 端口
        int32_t db_index = 0;                   ///< 数据库索引
        int version = 2;                        ///< RESP 协议版本（2 或 3）
        int max_reconnect_attempts = 3;         ///< 最大重连尝试次数

        bool tcp_no_delay = true;               ///< 是否启用 TCP_NODELAY
        bool enable_health_check = true;        ///< 是否启用健康检查
        bool enable_auto_reconnect = true;      ///< 是否启用自动重连
        bool enable_connection_validation = true;  ///< 获取连接时是否验证
        bool validate_on_acquire = false;          ///< 每次获取时都验证
        bool validate_on_return = false;           ///< 归还时验证

        bool validate() const
        {
            return min_connections <= max_connections &&
                   initial_connections >= min_connections &&
                   initial_connections <= max_connections &&
                   max_connections > 0 &&
                   (version == 2 || version == 3);
        }

        static RedissConnectionPoolConfig default_config()
        {
            return RedissConnectionPoolConfig{};
        }

        static RedissConnectionPoolConfig create(const std::string& host, int32_t port,
                                                 size_t min_conn = 2, size_t max_conn = 10)
        {
            RedissConnectionPoolConfig config;
            config.host = host;
            config.port = port;
            config.min_connections = min_conn;
            config.max_connections = max_conn;
            config.initial_connections = min_conn;
            return config;
        }
    };
#endif

    // 前向声明
    class RedisConnectionPool;
    class PoolInitializeAwaitable;
    class PoolAcquireAwaitable;
#ifdef GALAY_SSL_FEATURE_ENABLED
    class RedissConnectionPool;
    class RedissPoolInitializeAwaitable;
    class RedissPoolAcquireAwaitable;
#endif

    /**
     * @brief Redis 连接包装器，区分 Unconnected 预热槽位、Healthy 健康槽位与 Unhealthy 故障槽位
     */
    class PooledConnection
    {
    public:
        enum class SlotState : uint8_t
        {
            kUnconnected = 0,
            kHealthy = 1,
            kUnhealthy = 2,
        };

        PooledConnection(std::shared_ptr<RedisClient<>> client, IOScheduler* scheduler)
            : m_client(std::move(client))
            , m_scheduler(scheduler)
            , m_last_used(std::chrono::steady_clock::now())
        {
        }

    private:
        PooledConnection(const PooledConnection&) = delete;
        PooledConnection& operator=(const PooledConnection&) = delete;
    public:
        PooledConnection(PooledConnection&&) noexcept = default;
        PooledConnection& operator=(PooledConnection&&) noexcept = default;

        RedisClient<>* get() { return m_client.get(); }
        const RedisClient<>* get() const { return m_client.get(); }

        RedisClient<>* operator->() { return m_client.get(); }
        const RedisClient<>* operator->() const { return m_client.get(); }

        RedisClient<>& operator*() { return *m_client; }
        const RedisClient<>& operator*() const { return *m_client; }

        void update_last_used() noexcept
        {
            m_last_used = std::chrono::steady_clock::now();
        }

        std::chrono::milliseconds get_idle_time() const noexcept
        {
            const auto now = std::chrono::steady_clock::now();
            return std::chrono::duration_cast<std::chrono::milliseconds>(now - m_last_used);
        }

        bool is_healthy() const noexcept { return m_slot_state == SlotState::kHealthy; }

        void set_healthy(bool healthy) noexcept
        {
            m_slot_state = healthy ? SlotState::kHealthy : SlotState::kUnhealthy;
        }

        bool needs_connect() const noexcept { return m_slot_state == SlotState::kUnconnected; }
        bool is_unconnected() const noexcept { return m_slot_state == SlotState::kUnconnected; }
        bool is_unhealthy() const noexcept { return m_slot_state == SlotState::kUnhealthy; }
        SlotState slot_state() const noexcept { return m_slot_state; }

        bool is_dirty() const noexcept
        {
            return m_client == nullptr || m_client->is_dirty();
        }

        bool is_closed() const noexcept
        {
            return m_client == nullptr || m_client->is_closed();
        }

    private:
        friend class RedisConnectionPool;
        friend class PoolAcquireAwaitable;

        std::shared_ptr<RedisClient<>> take_client() noexcept
        {
            return std::move(m_client);
        }

        std::shared_ptr<RedisClient<>> m_client;                          ///< 底层 Redis 客户端
        std::shared_ptr<PooledConnection> m_idle_self;                    ///< Owner LIFO 空闲态自持所有权（零原子引用计数）
        IOScheduler* m_scheduler;                                         ///< IO 调度器
        std::chrono::steady_clock::time_point m_last_used;                ///< 最后使用时间
        SlotState m_slot_state = SlotState::kUnconnected;                 ///< 槽位状态
    };

#ifdef GALAY_SSL_FEATURE_ENABLED
    /**
     * @brief Rediss（TLS）连接包装器
     */
    class PooledRedissConnection
    {
    public:
        enum class SlotState : uint8_t
        {
            kUnconnected = 0,
            kHealthy = 1,
            kUnhealthy = 2,
        };

        PooledRedissConnection(std::shared_ptr<RedissClient> client, IOScheduler* scheduler)
            : m_client(std::move(client))
            , m_scheduler(scheduler)
            , m_last_used(std::chrono::steady_clock::now())
        {
        }

    private:
        PooledRedissConnection(const PooledRedissConnection&) = delete;
        PooledRedissConnection& operator=(const PooledRedissConnection&) = delete;
    public:
        PooledRedissConnection(PooledRedissConnection&&) noexcept = default;
        PooledRedissConnection& operator=(PooledRedissConnection&&) noexcept = default;

        RedissClient* get() { return m_client.get(); }
        const RedissClient* get() const { return m_client.get(); }

        RedissClient* operator->() { return m_client.get(); }
        const RedissClient* operator->() const { return m_client.get(); }

        RedissClient& operator*() { return *m_client; }
        const RedissClient& operator*() const { return *m_client; }

        void update_last_used() noexcept
        {
            m_last_used = std::chrono::steady_clock::now();
        }

        std::chrono::milliseconds get_idle_time() const noexcept
        {
            const auto now = std::chrono::steady_clock::now();
            return std::chrono::duration_cast<std::chrono::milliseconds>(now - m_last_used);
        }

        bool is_healthy() const noexcept { return m_slot_state == SlotState::kHealthy; }

        void set_healthy(bool healthy) noexcept
        {
            m_slot_state = healthy ? SlotState::kHealthy : SlotState::kUnhealthy;
        }

        bool needs_connect() const noexcept { return m_slot_state == SlotState::kUnconnected; }
        bool is_unconnected() const noexcept { return m_slot_state == SlotState::kUnconnected; }
        bool is_unhealthy() const noexcept { return m_slot_state == SlotState::kUnhealthy; }
        SlotState slot_state() const noexcept { return m_slot_state; }

        bool is_dirty() const noexcept
        {
            return m_client == nullptr || m_client->is_dirty();
        }

        bool is_closed() const noexcept
        {
            return m_client == nullptr || m_client->is_closed();
        }

    private:
        friend class RedissConnectionPool;
        friend class RedissPoolAcquireAwaitable;

        std::shared_ptr<RedissClient> take_client() noexcept
        {
            return std::move(m_client);
        }

        std::shared_ptr<RedissClient> m_client;                           ///< 底层 Rediss 客户端
        std::shared_ptr<PooledRedissConnection> m_idle_self;              ///< Owner LIFO 空闲态自持所有权
        IOScheduler* m_scheduler;                                         ///< IO 调度器
        std::chrono::steady_clock::time_point m_last_used;                ///< 最后使用时间
        SlotState m_slot_state = SlotState::kUnconnected;                 ///< 槽位状态
    };
#endif

    namespace detail
    {
        struct RedisPoolWaiter
        {
            explicit RedisPoolWaiter(galay::kernel::Waker waiter_waker)
                : waker(std::move(waiter_waker))
            {
            }

            galay::kernel::Waker waker;
            std::shared_ptr<PooledConnection> connection;
            std::optional<RedisError> error;
            std::atomic<PoolWaiterState> state{PoolWaiterState::Waiting};
        };

#ifdef GALAY_SSL_FEATURE_ENABLED
        struct RedissPoolWaiter
        {
            explicit RedissPoolWaiter(galay::kernel::Waker waiter_waker)
                : waker(std::move(waiter_waker))
            {
            }

            galay::kernel::Waker waker;
            std::shared_ptr<PooledRedissConnection> connection;
            std::optional<RedisError> error;
            std::atomic<PoolWaiterState> state{PoolWaiterState::Waiting};
        };
#endif
    } // namespace detail

    /**
     * @brief Redis 连接池
     * @details 提供 owner-scheduler 零原子 LIFO 快路径、跨调度器分片 MPMC 回退、自动补充与健康检查
     */
    class RedisConnectionPool
    {
    public:
        RedisConnectionPool(IOScheduler* scheduler,
                            ConnectionPoolConfig config = ConnectionPoolConfig::default_config());

        RedisConnectionPool(const RedisConnectionPool&) = delete;
        RedisConnectionPool& operator=(const RedisConnectionPool&) = delete;
        RedisConnectionPool(RedisConnectionPool&&) = delete;
        RedisConnectionPool& operator=(RedisConnectionPool&&) = delete;

        PoolInitializeAwaitable initialize();
        PoolAcquireAwaitable acquire();
        void release(std::shared_ptr<PooledConnection> conn);

        void trigger_health_check();
        void trigger_idle_cleanup();
        void warmup();
        size_t cleanup_unhealthy_connections();
        size_t expand_pool(size_t count);
        size_t shrink_pool(size_t target_size);
        void shutdown();

        struct PoolStats
        {
            size_t total_connections;
            size_t available_connections;
            size_t active_connections;
            size_t waiting_requests;
            uint64_t total_acquired;
            uint64_t total_released;
            uint64_t total_created;
            uint64_t total_destroyed;
            uint64_t health_check_failures;
            uint64_t reconnect_attempts;
            uint64_t reconnect_successes;
            uint64_t validation_failures;

            double avg_acquire_time_ms;
            double max_acquire_time_ms;
            size_t peak_active_connections;
            uint64_t total_acquire_time_ms;
        };

        PoolStats get_stats() const;
        const ConnectionPoolConfig& get_config() const { return m_config; }
        IOScheduler* scheduler() const noexcept { return m_scheduler; }

        ~RedisConnectionPool();

    private:
        friend class PoolInitializeAwaitable;
        friend class PoolAcquireAwaitable;

        [[nodiscard]] bool is_on_owner_scheduler() const noexcept
        {
            return m_scheduler != nullptr &&
                   galay::kernel::detail::current_scheduler() ==
                       static_cast<const galay::kernel::Scheduler*>(m_scheduler);
        }

        RedisVoidResult initialize_sync();
        std::expected<std::shared_ptr<PooledConnection>, RedisError>
        acquire_sync(std::chrono::steady_clock::time_point start_time);
        void record_acquire_stats(std::chrono::steady_clock::time_point start_time);
        void record_lease_acquired(bool on_owner) noexcept;
        void record_lease_released(bool on_owner) noexcept;
        void record_active_abandoned(bool on_owner) noexcept;

        std::shared_ptr<PooledConnection> try_pop_owner_lifo() noexcept;
        void push_owner_lifo(std::shared_ptr<PooledConnection> conn) noexcept;
        void enable_multi_scheduler_mode() noexcept;
        void flush_owner_lifo_on_owner() noexcept;
        Task<void> flush_owner_lifo_task(std::shared_ptr<std::atomic<bool>> alive_token);

        std::shared_ptr<PooledConnection> try_acquire_available(bool allow_unconnected = false);
        std::shared_ptr<PooledConnection> create_connection_slot();
        void destroy_connection_slot(std::shared_ptr<PooledConnection>& conn);
        void destroy_connection_slot_internal(std::shared_ptr<PooledConnection>& conn, bool notify_waiters);
        void schedule_client_close(std::shared_ptr<RedisClient<>> client) noexcept;
        void notify_waiter_on_capacity_freed() noexcept;
        Task<void> fulfill_waiter_with_slot(std::shared_ptr<PooledConnection> slot,
                                            std::shared_ptr<std::atomic<bool>> alive_token);
        bool fail_one_waiter(const RedisError& error);

        bool return_to_available(std::shared_ptr<PooledConnection> conn);
        bool enqueue_waiter(std::shared_ptr<detail::RedisPoolWaiter> waiter);
        bool complete_one_waiter(std::shared_ptr<PooledConnection> conn,
                                 std::shared_ptr<detail::RedisPoolWaiter>& waiter_to_wake);
        bool wake_one_waiter_from_available();
        size_t drain_available_connections(std::vector<std::shared_ptr<PooledConnection>>* drained = nullptr);
        size_t idle_shard_index() const noexcept;
        std::expected<std::shared_ptr<PooledConnection>, RedisError> get_connection_sync();
        bool check_connection_health_sync(std::shared_ptr<PooledConnection> conn);

    private:
        static constexpr size_t kIdleShardCount = 16;
        static_assert((kIdleShardCount & (kIdleShardCount - 1)) == 0,
                      "Redis pool idle shard count must be a power of two");

        struct alignas(::galay::utils::kCacheLineSize) IdleShard
        {
            moodycamel::ConcurrentQueue<std::shared_ptr<PooledConnection>> available;
        };

        IOScheduler* m_scheduler;
        ConnectionPoolConfig m_config;
        std::shared_ptr<std::atomic<bool>> m_alive_token;

        // Owner-scheduler exclusive LIFO stack & relaxed stats (cache-line isolated)
        alignas(::galay::utils::kCacheLineSize) std::vector<PooledConnection*> m_owner_idle_lifo;
        std::atomic<size_t> m_owner_idle_count{0};
        std::atomic<uint64_t> m_owner_acquired{0};
        std::atomic<uint64_t> m_owner_released{0};
        std::atomic<int64_t> m_owner_active_delta{0};
        std::atomic<size_t> m_owner_peak_active{0};

        // Cross-thread / multi-scheduler MPMC shards & waiter queue
        std::array<IdleShard, kIdleShardCount> m_available_shards;
        moodycamel::ConcurrentQueue<std::shared_ptr<detail::RedisPoolWaiter>> m_waiters;

        alignas(::galay::utils::kCacheLineSize) std::atomic<uint64_t> m_total_acquired{0};
        alignas(::galay::utils::kCacheLineSize) std::atomic<uint64_t> m_total_released{0};
        alignas(::galay::utils::kCacheLineSize) std::atomic<int64_t> m_shared_active_delta{0};
        alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> m_idle_connections{0};
        alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> m_waiting_requests{0};
        std::atomic<uint64_t> m_total_created{0};
        std::atomic<uint64_t> m_total_destroyed{0};
        std::atomic<uint64_t> m_health_check_failures{0};
        std::atomic<uint64_t> m_reconnect_attempts{0};
        std::atomic<uint64_t> m_reconnect_successes{0};
        std::atomic<uint64_t> m_validation_failures{0};

        std::atomic<uint64_t> m_total_acquire_time_ms{0};
        std::atomic<double> m_max_acquire_time_ms{0.0};
        std::atomic<size_t> m_peak_active_connections{0};
        std::atomic<size_t> m_live_connections{0};
        std::atomic<bool> m_multi_scheduler_mode{false};
        std::atomic<bool> m_is_initialized{false};
        std::atomic<bool> m_is_shutting_down{false};
    };

#ifdef GALAY_SSL_FEATURE_ENABLED
    /**
     * @brief Rediss（TLS）连接池
     */
    class RedissConnectionPool
    {
    public:
        using PoolStats = RedisConnectionPool::PoolStats;

        RedissConnectionPool(IOScheduler* scheduler,
                             RedissConnectionPoolConfig config = RedissConnectionPoolConfig::default_config());

        RedissConnectionPool(const RedissConnectionPool&) = delete;
        RedissConnectionPool& operator=(const RedissConnectionPool&) = delete;
        RedissConnectionPool(RedissConnectionPool&&) = delete;
        RedissConnectionPool& operator=(RedissConnectionPool&&) = delete;

        RedissPoolInitializeAwaitable initialize();
        RedissPoolAcquireAwaitable acquire();
        void release(std::shared_ptr<PooledRedissConnection> conn);
        void trigger_health_check();
        void trigger_idle_cleanup();
        void warmup();
        size_t cleanup_unhealthy_connections();
        size_t expand_pool(size_t count);
        size_t shrink_pool(size_t target_size);
        void shutdown();
        PoolStats get_stats() const;
        const RedissConnectionPoolConfig& get_config() const { return m_config; }
        IOScheduler* scheduler() const noexcept { return m_scheduler; }

        ~RedissConnectionPool();

    private:
        friend class RedissPoolInitializeAwaitable;
        friend class RedissPoolAcquireAwaitable;

        [[nodiscard]] bool is_on_owner_scheduler() const noexcept
        {
            return m_scheduler != nullptr &&
                   galay::kernel::detail::current_scheduler() ==
                       static_cast<const galay::kernel::Scheduler*>(m_scheduler);
        }

        RedisVoidResult initialize_sync();
        std::expected<std::shared_ptr<PooledRedissConnection>, RedisError>
        acquire_sync(std::chrono::steady_clock::time_point start_time);
        void record_acquire_stats(std::chrono::steady_clock::time_point start_time);
        void record_lease_acquired(bool on_owner) noexcept;
        void record_lease_released(bool on_owner) noexcept;
        void record_active_abandoned(bool on_owner) noexcept;

        std::shared_ptr<PooledRedissConnection> try_pop_owner_lifo() noexcept;
        void push_owner_lifo(std::shared_ptr<PooledRedissConnection> conn) noexcept;
        void enable_multi_scheduler_mode() noexcept;
        void flush_owner_lifo_on_owner() noexcept;
        Task<void> flush_owner_lifo_task(std::shared_ptr<std::atomic<bool>> alive_token);

        std::shared_ptr<PooledRedissConnection> try_acquire_available(bool allow_unconnected = false);
        std::shared_ptr<PooledRedissConnection> create_connection_slot();
        void destroy_connection_slot(std::shared_ptr<PooledRedissConnection>& conn);
        void destroy_connection_slot_internal(std::shared_ptr<PooledRedissConnection>& conn, bool notify_waiters);
        void schedule_client_close(std::shared_ptr<RedissClient> client) noexcept;
        void notify_waiter_on_capacity_freed() noexcept;
        Task<void> fulfill_waiter_with_slot(std::shared_ptr<PooledRedissConnection> slot,
                                            std::shared_ptr<std::atomic<bool>> alive_token);
        bool fail_one_waiter(const RedisError& error);

        bool return_to_available(std::shared_ptr<PooledRedissConnection> conn);
        bool enqueue_waiter(std::shared_ptr<detail::RedissPoolWaiter> waiter);
        bool complete_one_waiter(std::shared_ptr<PooledRedissConnection> conn,
                                 std::shared_ptr<detail::RedissPoolWaiter>& waiter_to_wake);
        bool wake_one_waiter_from_available();
        size_t drain_available_connections(std::vector<std::shared_ptr<PooledRedissConnection>>* drained = nullptr);
        size_t idle_shard_index() const noexcept;
        std::expected<std::shared_ptr<PooledRedissConnection>, RedisError> get_connection_sync();
        bool check_connection_health_sync(std::shared_ptr<PooledRedissConnection> conn);

    private:
        static constexpr size_t kIdleShardCount = 16;
        static_assert((kIdleShardCount & (kIdleShardCount - 1)) == 0,
                      "Rediss pool idle shard count must be a power of two");

        struct alignas(::galay::utils::kCacheLineSize) IdleShard
        {
            moodycamel::ConcurrentQueue<std::shared_ptr<PooledRedissConnection>> available;
        };

        IOScheduler* m_scheduler;
        RedissConnectionPoolConfig m_config;
        std::shared_ptr<std::atomic<bool>> m_alive_token;

        alignas(::galay::utils::kCacheLineSize) std::vector<PooledRedissConnection*> m_owner_idle_lifo;
        std::atomic<size_t> m_owner_idle_count{0};
        std::atomic<uint64_t> m_owner_acquired{0};
        std::atomic<uint64_t> m_owner_released{0};
        std::atomic<int64_t> m_owner_active_delta{0};
        std::atomic<size_t> m_owner_peak_active{0};

        std::array<IdleShard, kIdleShardCount> m_available_shards;
        moodycamel::ConcurrentQueue<std::shared_ptr<detail::RedissPoolWaiter>> m_waiters;

        alignas(::galay::utils::kCacheLineSize) std::atomic<uint64_t> m_total_acquired{0};
        alignas(::galay::utils::kCacheLineSize) std::atomic<uint64_t> m_total_released{0};
        alignas(::galay::utils::kCacheLineSize) std::atomic<int64_t> m_shared_active_delta{0};
        alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> m_idle_connections{0};
        alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> m_waiting_requests{0};
        std::atomic<uint64_t> m_total_created{0};
        std::atomic<uint64_t> m_total_destroyed{0};
        std::atomic<uint64_t> m_health_check_failures{0};
        std::atomic<uint64_t> m_reconnect_attempts{0};
        std::atomic<uint64_t> m_reconnect_successes{0};
        std::atomic<uint64_t> m_validation_failures{0};

        std::atomic<uint64_t> m_total_acquire_time_ms{0};
        std::atomic<double> m_max_acquire_time_ms{0.0};
        std::atomic<size_t> m_peak_active_connections{0};
        std::atomic<size_t> m_live_connections{0};
        std::atomic<bool> m_multi_scheduler_mode{false};
        std::atomic<bool> m_is_initialized{false};
        std::atomic<bool> m_is_shutting_down{false};
    };
#endif

    /**
     * @brief RAII 风格的连接获取器
     */
    class ScopedConnection
    {
    public:
        ScopedConnection(RedisConnectionPool& pool, std::shared_ptr<PooledConnection> conn)
            : m_pool(&pool)
            , m_conn(std::move(conn))
        {
        }

        ScopedConnection(const ScopedConnection&) = delete;
        ScopedConnection& operator=(const ScopedConnection&) = delete;

        ScopedConnection(ScopedConnection&& other) noexcept
            : m_pool(other.m_pool)
            , m_conn(std::move(other.m_conn))
        {
            other.m_pool = nullptr;
        }

        ScopedConnection& operator=(ScopedConnection&& other) noexcept
        {
            if (this != &other) {
                release();
                m_pool = other.m_pool;
                m_conn = std::move(other.m_conn);
                other.m_pool = nullptr;
            }
            return *this;
        }

        RedisClient<>* get() { return m_conn ? m_conn->get() : nullptr; }
        const RedisClient<>* get() const { return m_conn ? m_conn->get() : nullptr; }

        RedisClient<>* operator->() { return get(); }
        const RedisClient<>* operator->() const { return get(); }

        RedisClient<>& operator*() { return *get(); }
        const RedisClient<>& operator*() const { return *get(); }

        explicit operator bool() const { return m_conn != nullptr; }

        void release()
        {
            if (m_pool && m_conn) {
                m_pool->release(std::move(m_conn));
                m_conn = nullptr;
            }
        }

        ~ScopedConnection()
        {
            release();
        }

    private:
        RedisConnectionPool* m_pool;
        std::shared_ptr<PooledConnection> m_conn;
    };

#ifdef GALAY_SSL_FEATURE_ENABLED
    /**
     * @brief RAII 风格的 Rediss 连接获取器
     */
    class ScopedRedissConnection
    {
    public:
        ScopedRedissConnection(RedissConnectionPool& pool, std::shared_ptr<PooledRedissConnection> conn)
            : m_pool(&pool)
            , m_conn(std::move(conn))
        {
        }

        ScopedRedissConnection(const ScopedRedissConnection&) = delete;
        ScopedRedissConnection& operator=(const ScopedRedissConnection&) = delete;

        ScopedRedissConnection(ScopedRedissConnection&& other) noexcept
            : m_pool(other.m_pool)
            , m_conn(std::move(other.m_conn))
        {
            other.m_pool = nullptr;
        }

        ScopedRedissConnection& operator=(ScopedRedissConnection&& other) noexcept
        {
            if (this != &other) {
                release();
                m_pool = other.m_pool;
                m_conn = std::move(other.m_conn);
                other.m_pool = nullptr;
            }
            return *this;
        }

        RedissClient* get() { return m_conn ? m_conn->get() : nullptr; }
        const RedissClient* get() const { return m_conn ? m_conn->get() : nullptr; }

        RedissClient* operator->() { return get(); }
        const RedissClient* operator->() const { return get(); }

        RedissClient& operator*() { return *get(); }
        const RedissClient& operator*() const { return *get(); }

        explicit operator bool() const { return m_conn != nullptr; }

        void release()
        {
            if (m_pool && m_conn) {
                m_pool->release(std::move(m_conn));
                m_conn = nullptr;
            }
        }

        ~ScopedRedissConnection()
        {
            release();
        }

    private:
        RedissConnectionPool* m_pool;
        std::shared_ptr<PooledRedissConnection> m_conn;
    };
#endif

} // namespace galay::redis

#include "../details/pool_awaitable.h"

#endif // GALAY_REDIS_CONNECTION_POOL_H
