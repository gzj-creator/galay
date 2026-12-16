/**
 * @file conn_pool.h
 * @brief Redis 连接池管理
 * @author galay-redis
 * @version 1.0.0
 *
 * @details 提供 Redis/Rediss 连接池的配置、连接包装和模板化连接池实现；协程等待体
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
#include <utility>
#include <vector>

namespace galay::redis
{
    using galay::kernel::IOScheduler;

    /**
     * @brief Redis 连接池配置
     */
    struct ConnectionPoolConfig
    {
        std::string host = "127.0.0.1";        ///< Redis 服务器地址
        std::string username = "";              ///< 认证用户名
        std::string password = "";              ///< 认证密码

        size_t min_connections = 2;      ///< 最小连接数
        size_t max_connections = 10;     ///< 最大连接数
        size_t initial_connections = 2;  ///< 初始连接数
        size_t buffer_size = 65536;      ///< 单连接接收环形缓冲区大小

        std::chrono::milliseconds acquire_timeout = std::chrono::seconds(5);   ///< 获取连接超时
        std::chrono::milliseconds idle_timeout = std::chrono::minutes(5);      ///< 空闲连接超时
        std::chrono::milliseconds connect_timeout = std::chrono::seconds(3);   ///< 连接超时
        std::chrono::milliseconds send_timeout = std::chrono::milliseconds(-1); ///< 单次发送超时（<0 禁用）
        std::chrono::milliseconds recv_timeout = std::chrono::milliseconds(-1); ///< 单次接收超时（<0 禁用）
        std::chrono::milliseconds health_check_interval = std::chrono::seconds(30); ///< 健康检查间隔

        int32_t port = 6379;                    ///< Redis 服务器端口
        int32_t db_index = 0;                   ///< 数据库索引
        int version = 2;                        ///< RESP 协议版本（2 或 3）
        int max_reconnect_attempts = 3;         ///< 最大重连尝试次数

        bool tcp_no_delay = true;               ///< 是否启用 TCP_NODELAY
        bool enable_health_check = true;        ///< 是否启用健康检查
        bool enable_auto_reconnect = true;      ///< 是否启用自动重连
        bool enable_connection_validation = true; ///< 获取连接时是否验证
        bool validate_on_acquire = false;       ///< 每次获取时都验证
        bool validate_on_return = false;        ///< 归还时验证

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
        bool enable_connection_validation = true; ///< 获取连接时是否验证
        bool validate_on_acquire = false;       ///< 每次获取时都验证
        bool validate_on_return = false;        ///< 归还时验证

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

    // 等待体前向声明（定义位于 details/pool_awaitable.h）
    class PoolInitializeAwaitable;
    class PoolAcquireAwaitable;
#ifdef GALAY_SSL_FEATURE_ENABLED
    class RedissPoolInitializeAwaitable;
    class RedissPoolAcquireAwaitable;
    static_assert(sizeof(detail::RedissConnectOperation) > 0,
                  "RedissConnectOperation must be complete before pool instantiation");
#endif

    template <typename ClientT,
              typename ConfigT,
              typename InitAwaitableT,
              typename AcquireAwaitableT>
    class BasicRedisConnectionPool;

    namespace detail
    {
        template <typename ClientT, typename ConfigT>
        class RedisPoolState;

        template <typename PoolT, typename DerivedT>
        class BasicPoolInitializeAwaitable;

        template <typename PoolT, typename DerivedT>
        class BasicPoolAcquireAwaitable;
    } // namespace detail

    /**
     * @brief Redis/Rediss 连接池统计信息
     */
    struct RedisPoolStats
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

    /**
     * @brief 通用池化 Redis/Rediss 连接包装器，区分 Unconnected / Healthy / Unhealthy 槽位
     */
    template <typename ClientT>
    class BasicPooledRedisConnection
    {
    public:
        enum class SlotState : uint8_t
        {
            kUnconnected = 0,
            kHealthy = 1,
            kUnhealthy = 2,
        };

        BasicPooledRedisConnection(std::shared_ptr<ClientT> client, IOScheduler* scheduler)
            : m_client(std::move(client))
            , m_scheduler(scheduler)
            , m_last_used(std::chrono::steady_clock::now())
        {
        }

        BasicPooledRedisConnection(const BasicPooledRedisConnection&) = delete;
        BasicPooledRedisConnection& operator=(const BasicPooledRedisConnection&) = delete;
        BasicPooledRedisConnection(BasicPooledRedisConnection&&) noexcept = default;
        BasicPooledRedisConnection& operator=(BasicPooledRedisConnection&&) noexcept = default;

        ClientT* get() { return m_client.get(); }
        const ClientT* get() const { return m_client.get(); }

        ClientT* operator->() { return m_client.get(); }
        const ClientT* operator->() const { return m_client.get(); }

        ClientT& operator*() { return *m_client; }
        const ClientT& operator*() const { return *m_client; }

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
        template <typename, typename>
        friend class detail::RedisPoolState;
        template <typename, typename>
        friend class detail::BasicPoolAcquireAwaitable;

        std::shared_ptr<ClientT> take_client() noexcept
        {
            return std::move(m_client);
        }

        std::shared_ptr<ClientT> m_client;
        IOScheduler* m_scheduler;
        std::chrono::steady_clock::time_point m_last_used;
        SlotState m_slot_state = SlotState::kUnconnected;
    };

    using PooledConnection = BasicPooledRedisConnection<RedisClient<>>;
#ifdef GALAY_SSL_FEATURE_ENABLED
    using PooledRedissConnection = BasicPooledRedisConnection<RedissClient>;
#endif

    namespace detail
    {
        template <typename ConnT>
        struct BasicRedisPoolWaiter
        {
            explicit BasicRedisPoolWaiter(galay::kernel::Waker waiter_waker) noexcept
                : waker(std::move(waiter_waker))
            {
            }

            galay::kernel::detail::DeferredWaker waker;
            std::shared_ptr<ConnT> connection;
            std::optional<RedisError> error;
            std::atomic<PoolWaiterState> state{PoolWaiterState::Waiting};
        };

        using RedisPoolWaiter = BasicRedisPoolWaiter<PooledConnection>;
#ifdef GALAY_SSL_FEATURE_ENABLED
        using RedissPoolWaiter = BasicRedisPoolWaiter<PooledRedissConnection>;
#endif
    } // namespace detail

    namespace detail
    {
    template <typename ClientT, typename ConfigT>
    class RedisPoolState : public std::enable_shared_from_this<RedisPoolState<ClientT, ConfigT>>
    {
    public:
        using ClientType = ClientT;
        using ConfigType = ConfigT;
        using PooledConnectionType = BasicPooledRedisConnection<ClientT>;
        using WaiterType = detail::BasicRedisPoolWaiter<PooledConnectionType>;
        using ConnectOperationType = decltype(std::declval<ClientT&>().connect(
            std::declval<const std::string&>(),
            int32_t{0},
            std::declval<RedisConnectOptions>()));
        using PoolStats = RedisPoolStats;

        RedisPoolState(IOScheduler* scheduler, ConfigT config);
        void release(std::shared_ptr<PooledConnectionType> conn);

        void trigger_health_check();
        void trigger_idle_cleanup();
        void warmup();
        size_t cleanup_unhealthy_connections();
        size_t expand_pool(size_t count);
        size_t shrink_pool(size_t target_size);
        void shutdown();

        PoolStats get_stats() const;
        const ConfigT& get_config() const { return m_config; }
        IOScheduler* scheduler() const noexcept { return m_scheduler; }

        [[nodiscard]] bool is_on_owner_scheduler() const noexcept
        {
            return m_scheduler != nullptr &&
                   galay::kernel::detail::current_scheduler() ==
                       static_cast<const galay::kernel::Scheduler*>(m_scheduler);
        }

        RedisVoidResult initialize_sync();
        void record_acquire_stats(std::chrono::steady_clock::time_point start_time);
        void record_lease_acquired(bool on_owner) noexcept;
        void record_lease_released(bool on_owner) noexcept;
        void record_active_abandoned(bool on_owner) noexcept;

        std::shared_ptr<PooledConnectionType> try_pop_owner_lifo() noexcept;
        void push_owner_lifo(std::shared_ptr<PooledConnectionType> conn) noexcept;
        void enable_multi_scheduler_mode() noexcept;
        void schedule_owner_lifo_flush() noexcept;
        void flush_owner_lifo_on_owner() noexcept;
        static Task<void> flush_owner_lifo_task(std::shared_ptr<RedisPoolState> pool);
        struct OwnerLifoState;
        static Task<void> shutdown_owner_lifo_on_owner_task(std::shared_ptr<OwnerLifoState> lifo_state);

        std::shared_ptr<PooledConnectionType> try_acquire_available(bool allow_unconnected = false);
        std::shared_ptr<PooledConnectionType> create_connection_slot();
        void destroy_connection_slot(std::shared_ptr<PooledConnectionType>& conn);
        void destroy_connection_slot_internal(std::shared_ptr<PooledConnectionType>& conn, bool notify_waiters);
        void schedule_client_close(std::shared_ptr<ClientT> client) noexcept;
        void notify_waiter_on_capacity_freed() noexcept;
        static Task<void> fulfill_waiter_with_slot(std::shared_ptr<RedisPoolState> pool,
                                                   std::shared_ptr<PooledConnectionType> slot);
        bool fail_one_waiter(const RedisError& error);

        bool return_to_available(std::shared_ptr<PooledConnectionType> conn);
        bool enqueue_waiter(std::shared_ptr<WaiterType> waiter);
        bool complete_one_waiter(std::shared_ptr<PooledConnectionType> conn,
                                 std::shared_ptr<WaiterType>& waiter_to_wake);
        bool wake_one_waiter_from_available();
        size_t drain_available_connections(std::vector<std::shared_ptr<PooledConnectionType>>* drained = nullptr);
        size_t idle_shard_index() const noexcept;
        std::expected<std::shared_ptr<PooledConnectionType>, RedisError> get_connection_sync();

        static constexpr size_t kIdleShardCount = 16;
        static_assert((kIdleShardCount & (kIdleShardCount - 1)) == 0,
                      "Redis pool idle shard count must be a power of two");

        struct alignas(::galay::utils::kCacheLineSize) IdleShard
        {
            moodycamel::ConcurrentQueue<std::shared_ptr<PooledConnectionType>> available;
        };

        struct OwnerLifoState
        {
            std::vector<std::shared_ptr<PooledConnectionType>> lifo;
            bool closed = false;
        };

        IOScheduler* m_scheduler;
        ConfigT m_config;
        std::shared_ptr<OwnerLifoState> m_owner_lifo_state;

        alignas(::galay::utils::kCacheLineSize) std::atomic<size_t> m_owner_idle_count{0};
        std::atomic<uint64_t> m_owner_acquired{0};
        std::atomic<uint64_t> m_owner_released{0};
        std::atomic<int64_t> m_owner_active_delta{0};
        std::atomic<size_t> m_owner_peak_active{0};

        std::array<IdleShard, kIdleShardCount> m_available_shards;
        moodycamel::ConcurrentQueue<std::shared_ptr<WaiterType>> m_waiters;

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

        [[nodiscard]] bool is_multi_scheduler_mode() const noexcept
        {
            return (m_multi_scheduler_state.load(std::memory_order_acquire) & kMultiModeEnabled) != 0;
        }

        static constexpr uint8_t kMultiModeEnabled = 0x1;
        static constexpr uint8_t kMultiBarrierDone = 0x2;

        std::atomic<uint64_t> m_total_acquire_time_ms{0};
        std::atomic<double> m_max_acquire_time_ms{0.0};
        std::atomic<size_t> m_peak_active_connections{0};
        std::atomic<size_t> m_live_connections{0};
        const bool m_use_asymmetric_barrier = false;
        std::atomic<uint8_t> m_multi_scheduler_state{0};
        std::atomic<bool> m_owner_flush_scheduled{false};
        std::atomic<bool> m_is_initialized{false};
        std::atomic<bool> m_is_shutting_down{false};
    };

    } // namespace detail

    /**
     * @brief 通用 Redis/Rediss 连接池模板（TCP 与 TLS 共用同一实现）
     */
    template <typename ClientT,
              typename ConfigT,
              typename InitAwaitableT,
              typename AcquireAwaitableT>
    class BasicRedisConnectionPool
    {
    public:
        using State = detail::RedisPoolState<ClientT, ConfigT>;
        using ClientType = ClientT;
        using ConfigType = ConfigT;
        using PooledConnectionType = BasicPooledRedisConnection<ClientT>;
        using WaiterType = detail::BasicRedisPoolWaiter<PooledConnectionType>;
        using ConnectOperationType = decltype(std::declval<ClientT&>().connect(
            std::declval<const std::string&>(),
            int32_t{0},
            std::declval<RedisConnectOptions>()));
        using PoolStats = RedisPoolStats;

        explicit BasicRedisConnectionPool(IOScheduler* scheduler, ConfigT config = ConfigT::default_config())
            : m_state(std::make_shared<State>(scheduler, std::move(config))) {}

        ~BasicRedisConnectionPool() { shutdown(); }

        BasicRedisConnectionPool(const BasicRedisConnectionPool&) = delete;
        BasicRedisConnectionPool& operator=(const BasicRedisConnectionPool&) = delete;
        BasicRedisConnectionPool(BasicRedisConnectionPool&&) = delete;
        BasicRedisConnectionPool& operator=(BasicRedisConnectionPool&&) = delete;

        InitAwaitableT initialize();
        AcquireAwaitableT acquire();
        void release(std::shared_ptr<PooledConnectionType> conn) { m_state->release(std::move(conn)); }

        void trigger_health_check() { m_state->trigger_health_check(); }
        void trigger_idle_cleanup() { m_state->trigger_idle_cleanup(); }
        void warmup() { m_state->warmup(); }
        size_t cleanup_unhealthy_connections() { return m_state->cleanup_unhealthy_connections(); }
        size_t expand_pool(size_t count) { return m_state->expand_pool(count); }
        size_t shrink_pool(size_t target_size) { return m_state->shrink_pool(target_size); }
        void shutdown() { m_state->shutdown(); }

        PoolStats get_stats() const { return m_state->get_stats(); }
        const ConfigT& get_config() const { return m_state->get_config(); }
        IOScheduler* scheduler() const noexcept { return m_state->scheduler(); }

    private:
        friend InitAwaitableT;
        template <typename, typename>
        friend class detail::BasicPoolAcquireAwaitable;
        template <typename>
        friend class BasicScopedRedisConnection;

        std::shared_ptr<State> m_state;
    };

    using RedisConnectionPool = BasicRedisConnectionPool<
        RedisClient<>,
        ConnectionPoolConfig,
        PoolInitializeAwaitable,
        PoolAcquireAwaitable>;

    extern template class BasicRedisConnectionPool<
        RedisClient<>,
        ConnectionPoolConfig,
        PoolInitializeAwaitable,
        PoolAcquireAwaitable>;

#ifdef GALAY_SSL_FEATURE_ENABLED
    using RedissConnectionPool = BasicRedisConnectionPool<
        RedissClient,
        RedissConnectionPoolConfig,
        RedissPoolInitializeAwaitable,
        RedissPoolAcquireAwaitable>;

    extern template class BasicRedisConnectionPool<
        RedissClient,
        RedissConnectionPoolConfig,
        RedissPoolInitializeAwaitable,
        RedissPoolAcquireAwaitable>;
#endif

    /**
     * @brief RAII 风格的池化连接租约守卫
     */
    template <typename PoolT>
    class BasicScopedRedisConnection
    {
    public:
        using PooledConnT = typename PoolT::PooledConnectionType;
        using ClientT = typename PoolT::ClientType;

        BasicScopedRedisConnection(PoolT& pool, std::shared_ptr<PooledConnT> conn)
            : m_pool(pool.m_state)
            , m_conn(std::move(conn))
        {
        }

        BasicScopedRedisConnection(const BasicScopedRedisConnection&) = delete;
        BasicScopedRedisConnection& operator=(const BasicScopedRedisConnection&) = delete;

        BasicScopedRedisConnection(BasicScopedRedisConnection&& other) noexcept
            : m_pool(std::exchange(other.m_pool, nullptr))
            , m_conn(std::move(other.m_conn))
        {
        }

        BasicScopedRedisConnection& operator=(BasicScopedRedisConnection&& other) noexcept
        {
            if (this != &other) {
                release();
                m_pool = std::exchange(other.m_pool, nullptr);
                m_conn = std::move(other.m_conn);
            }
            return *this;
        }

        ClientT* get() { return m_conn ? m_conn->get() : nullptr; }
        const ClientT* get() const { return m_conn ? m_conn->get() : nullptr; }

        ClientT* operator->() { return get(); }
        const ClientT* operator->() const { return get(); }

        ClientT& operator*() { return *get(); }
        const ClientT& operator*() const { return *get(); }

        explicit operator bool() const { return m_conn != nullptr; }

        void release()
        {
            if (m_pool && m_conn) {
                auto pool = std::move(m_pool);
                pool->release(std::move(m_conn));
            }
        }

        ~BasicScopedRedisConnection()
        {
            release();
        }

    private:
        std::shared_ptr<typename PoolT::State> m_pool;
        std::shared_ptr<PooledConnT> m_conn;
    };

    using ScopedConnection = BasicScopedRedisConnection<RedisConnectionPool>;
#ifdef GALAY_SSL_FEATURE_ENABLED
    using ScopedRedissConnection = BasicScopedRedisConnection<RedissConnectionPool>;
#endif

} // namespace galay::redis

#include "../details/pool_awaitable.h"

#endif // GALAY_REDIS_CONNECTION_POOL_H
