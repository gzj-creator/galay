/**
 * @file topology_client.h
 * @brief Redis 主从和集群拓扑客户端
 * @author galay-redis
 * @version 1.1.0
 *
 * @details 提供 Redis 主从复制（Master-Slave）和集群（Cluster）模式的高级客户端，
 *          支持读写分离、副本故障回退与 READONLY 握手、Sentinel 自动发现、
 *          集群槽位路由、单飞（Singleflight）拓扑刷新及每节点异步互斥锁保护。
 *          同时提供 TLS 版本（Rediss）的实现。
 */

#ifndef GALAY_REDIS_TOPOLOGY_CLIENT_H
#define GALAY_REDIS_TOPOLOGY_CLIENT_H

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "../../galay-kernel/async/async_mutex.h"
#include "../base/redis_config.h"
#include "client.h"

namespace galay::redis
{
    using RedisCommandResult = std::expected<std::vector<RedisValue>, RedisError>; ///< 命令执行结果类型

    namespace detail
    {
        /**
         * @brief 拓扑刷新单飞（Singleflight）协调状态
         * @details 合并同一时刻并发触发的 refresh_slots / refresh_from_sentinel 请求，
         *          避免故障或 MOVED 风暴下对 Sentinel/Cluster 节点产生惊群查询；
         *          同时保持未调度的 Task 惰性求值语义。
         */
        struct TopologySingleflight
        {
            galay::kernel::AsyncMutex mutex;
            std::atomic<uint64_t> completed_epoch{0};
            std::atomic<size_t> active_callers{0};
            RedisCommandResult last_result = std::unexpected(
                RedisError(RedisErrorType::kConnection, "Topology refresh not executed"));
        };
    } // namespace detail

    /**
     * @brief Redis 拓扑读路由策略
     */
    enum class RedisReadPolicy
    {
        MasterOnly,       ///< 读请求只使用主节点
        PreferReplica,    ///< 优先使用副本，副本不可用时回退主节点
        ReplicaOnly,      ///< 读请求只使用副本
        RoundRobinReplica ///< 在副本之间轮询，全部不可用时回退主节点
    };

    /**
     * @brief Redis 拓扑访问模式
     */
    enum class RedisAccessMode
    {
        ReadWrite, ///< 可读写
        ReadOnly   ///< 只读
    };

    /**
     * @brief Redis 拓扑自动重试配置
     * @details max_attempts 表示一次拓扑命令最多尝试次数，0 会在构建客户端时按 1 处理。
     */
    struct RedisTopologyRetryConfig
    {
        size_t max_attempts = 2; ///< 最大尝试次数
    };

    /**
     * @brief Redis 拓扑刷新配置
     * @details refresh_interval 表示集群槽位等拓扑信息的自动刷新间隔，非正值会保留客户端默认值。
     */
    struct RedisTopologyRefreshConfig
    {
        std::chrono::milliseconds refresh_interval{5000}; ///< 自动刷新间隔
    };

    /**
     * @brief Redis 拓扑客户端统计信息
     */
    struct RedisTopologyStats
    {
        size_t master_count = 0;            ///< 已配置主节点数量
        size_t replica_count = 0;           ///< 已配置副本数量
        size_t sentinel_count = 0;          ///< 已配置 Sentinel 数量
        size_t cluster_node_count = 0;      ///< 已配置集群节点数量
        size_t connected_node_count = 0;    ///< 已标记为已连接的节点数量
        RedisTopologyRetryConfig retry_config;       ///< 重试配置
        RedisTopologyRefreshConfig refresh_config;   ///< 刷新配置
        RedisReadPolicy read_policy = RedisReadPolicy::PreferReplica; ///< 读路由策略
        RedisAccessMode access_mode = RedisAccessMode::ReadWrite;     ///< 访问模式
        bool master_connected = false;      ///< 主节点是否已标记为已连接
        bool slot_cache_ready = false;      ///< 集群槽位缓存是否已就绪
    };

    /**
     * @brief Redis 节点地址
     * @details 包含 Redis 节点的连接信息和认证参数
     */
    struct RedisNodeAddress
    {
        std::string host = "127.0.0.1";    ///< 节点主机地址
        std::string username;               ///< 认证用户名
        std::string password;               ///< 认证密码
        int32_t port = 6379;                ///< 节点端口
        int32_t db_index = 0;               ///< 数据库索引
        int version = 2;                    ///< RESP 协议版本
    };

    class RedisMasterSlaveClient;

    /**
     * @brief Redis 主从客户端构建器
     * @details 使用建造者模式逐步配置并构建 RedisMasterSlaveClient 实例
     */
    class RedisMasterSlaveClientBuilder
    {
    public:
        RedisMasterSlaveClientBuilder& scheduler(IOScheduler* scheduler) ///< 设置 IO 调度器
        {
            m_scheduler = scheduler;
            return *this;
        }

        RedisMasterSlaveClientBuilder& config(AsyncRedisConfig config) ///< 设置异步配置
        {
            m_config = std::move(config);
            return *this;
        }

        RedisMasterSlaveClientBuilder& send_timeout(std::chrono::milliseconds timeout) ///< 设置发送超时
        {
            m_config.send_timeout = timeout;
            return *this;
        }

        RedisMasterSlaveClientBuilder& recv_timeout(std::chrono::milliseconds timeout) ///< 设置接收超时
        {
            m_config.recv_timeout = timeout;
            return *this;
        }

        RedisMasterSlaveClientBuilder& buffer_size(size_t size) ///< 设置缓冲区大小
        {
            m_config.buffer_size = size;
            return *this;
        }

        RedisMasterSlaveClientBuilder& retry_config(RedisTopologyRetryConfig config) ///< 设置拓扑重试配置
        {
            m_retry_config = config;
            return *this;
        }

        RedisMasterSlaveClientBuilder& refresh_config(RedisTopologyRefreshConfig config) ///< 设置拓扑刷新配置
        {
            m_refresh_config = config;
            return *this;
        }

        RedisMasterSlaveClientBuilder& read_policy(RedisReadPolicy policy) ///< 设置读路由策略
        {
            m_read_policy = policy;
            return *this;
        }

        /**
         * @brief 构建主从客户端
         * @return RedisMasterSlaveClient 实例
         */
        RedisMasterSlaveClient build() const;

        /**
         * @brief 获取当前配置
         * @return 异步 Redis 配置
         */
        AsyncRedisConfig build_config() const
        {
            return m_config;
        }

    private:
        IOScheduler* m_scheduler = nullptr;                             ///< IO 调度器
        AsyncRedisConfig m_config = AsyncRedisConfig::no_timeout();     ///< 异步配置
        RedisTopologyRetryConfig m_retry_config;                        ///< 拓扑重试配置
        RedisTopologyRefreshConfig m_refresh_config;                    ///< 拓扑刷新配置
        RedisReadPolicy m_read_policy = RedisReadPolicy::PreferReplica; ///< 读路由策略
    };

    /**
     * @brief Redis 主从客户端
     * @details 支持主从读写分离、副本故障自动回退、自动故障转移（通过 Sentinel）和读写负载均衡
     */
    class RedisMasterSlaveClient
    {
    public:
        explicit RedisMasterSlaveClient(IOScheduler* scheduler,
                                        AsyncRedisConfig config = AsyncRedisConfig::no_timeout());

        explicit RedisMasterSlaveClient(IOScheduler* scheduler,
                                        AsyncRedisConfig config,
                                        RedisTopologyRetryConfig retry_config,
                                        RedisTopologyRefreshConfig refresh_config,
                                        RedisReadPolicy read_policy);

        RedisMasterSlaveClient(const RedisMasterSlaveClient&) = delete;
        RedisMasterSlaveClient& operator=(const RedisMasterSlaveClient&) = delete;
        RedisMasterSlaveClient(RedisMasterSlaveClient&&) noexcept = default;
        RedisMasterSlaveClient& operator=(RedisMasterSlaveClient&&) noexcept = default;

        RedisConnectOperation connect_master(const RedisNodeAddress& master);
        RedisConnectOperation add_replica(const RedisNodeAddress& replica);

        Task<RedisCommandResult> execute(const std::string& cmd,
                                         const std::vector<std::string>& args,
                                         bool prefer_read = false,
                                         bool auto_retry = true);

        RedisExchangeOperation batch(std::span<const RedisCommandView> commands,
                                     bool prefer_read = false);

        RedisConnectOperation add_sentinel(const RedisNodeAddress& sentinel);
        void set_sentinel_master_name(std::string master_name);
        void set_auto_retry_attempts(size_t attempts) noexcept;
        Task<RedisCommandResult> refresh_from_sentinel();

        RedisClient<>& master();
        std::optional<std::reference_wrapper<RedisClient<>>> replica(size_t index);
        size_t replica_count() const noexcept;
        RedisTopologyStats get_stats() const noexcept;

    private:
        struct NodeHandle
        {
            RedisNodeAddress address;
            std::shared_ptr<RedisClient<>> client;
            galay::kernel::AsyncMutex io_mutex;
            bool connected = false;
            bool readonly_enabled = false;
        };

        Task<RedisCommandResult> run_auto_task(bool prefer_read,
                                               std::string cmd,
                                               std::vector<std::string> args,
                                               size_t max_attempts);
        Task<RedisCommandResult> refresh_sentinel_task();

        bool is_retryable_connection_error(const RedisError& error) const noexcept;
        std::shared_ptr<NodeHandle> ensure_master_node();
        RedisClient<>* choose_read_client();
        RedisClient<>* ensure_master();
        RedisClient<>* choose_available_sentinel();
        bool parse_master_address_reply(const std::vector<RedisValue>& values, RedisNodeAddress* out_addr) const;
        bool parse_replica_list_reply(const std::vector<RedisValue>& values, std::vector<RedisNodeAddress>* replicas) const;

        IOScheduler* m_scheduler;
        AsyncRedisConfig m_config;
        std::shared_ptr<NodeHandle> m_master_node;
        RedisNodeAddress m_master_address;
        std::vector<std::shared_ptr<NodeHandle>> m_replicas;
        std::vector<std::shared_ptr<NodeHandle>> m_sentinels;
        std::unique_ptr<detail::TopologySingleflight> m_sentinel_singleflight =
            std::make_unique<detail::TopologySingleflight>();
        std::string m_sentinel_master_name = "mymaster";
        size_t m_read_cursor = 0;
        size_t m_auto_retry_attempts = 2;
        RedisTopologyRetryConfig m_retry_config;
        RedisTopologyRefreshConfig m_refresh_config;
        RedisReadPolicy m_read_policy = RedisReadPolicy::PreferReplica;
    };

    /**
     * @brief Redis 集群节点地址
     * @details 扩展 RedisNodeAddress，增加槽位范围信息
     */
    struct RedisClusterNodeAddress : RedisNodeAddress
    {
        uint16_t slot_start = 0;      ///< 槽位起始值
        uint16_t slot_end = 16383;    ///< 槽位结束值
    };

    class RedisClusterClient;

    /**
     * @brief Redis 集群客户端构建器
     * @details 使用建造者模式逐步配置并构建 RedisClusterClient 实例
     */
    class RedisClusterClientBuilder
    {
    public:
        RedisClusterClientBuilder& scheduler(IOScheduler* scheduler) ///< 设置 IO 调度器
        {
            m_scheduler = scheduler;
            return *this;
        }

        RedisClusterClientBuilder& config(AsyncRedisConfig config) ///< 设置异步配置
        {
            m_config = std::move(config);
            return *this;
        }

        RedisClusterClientBuilder& send_timeout(std::chrono::milliseconds timeout) ///< 设置发送超时
        {
            m_config.send_timeout = timeout;
            return *this;
        }

        RedisClusterClientBuilder& recv_timeout(std::chrono::milliseconds timeout) ///< 设置接收超时
        {
            m_config.recv_timeout = timeout;
            return *this;
        }

        RedisClusterClientBuilder& buffer_size(size_t size) ///< 设置缓冲区大小
        {
            m_config.buffer_size = size;
            return *this;
        }

        RedisClusterClientBuilder& retry_config(RedisTopologyRetryConfig config) ///< 设置拓扑重试配置
        {
            m_retry_config = config;
            return *this;
        }

        RedisClusterClientBuilder& refresh_config(RedisTopologyRefreshConfig config) ///< 设置拓扑刷新配置
        {
            m_refresh_config = config;
            return *this;
        }

        RedisClusterClientBuilder& read_policy(RedisReadPolicy policy) ///< 设置读路由策略
        {
            m_read_policy = policy;
            return *this;
        }

        RedisClusterClient build() const;

        AsyncRedisConfig build_config() const
        {
            return m_config;
        }

    private:
        IOScheduler* m_scheduler = nullptr;                             ///< IO 调度器
        AsyncRedisConfig m_config = AsyncRedisConfig::no_timeout();     ///< 异步配置
        RedisTopologyRetryConfig m_retry_config;                        ///< 拓扑重试配置
        RedisTopologyRefreshConfig m_refresh_config;                    ///< 拓扑刷新配置
        RedisReadPolicy m_read_policy = RedisReadPolicy::PreferReplica; ///< 读路由策略
    };

    /**
     * @brief Redis 集群客户端
     * @details 支持 Redis Cluster 模式的命令路由、MOVED/ASK 重定向、副本 READONLY 读路由与主节点回退、
     *          单飞槽位自动刷新和基于 CRC16 的键路由
     */
    class RedisClusterClient
    {
    public:
        explicit RedisClusterClient(IOScheduler* scheduler,
                                    AsyncRedisConfig config = AsyncRedisConfig::no_timeout());

        explicit RedisClusterClient(IOScheduler* scheduler,
                                    AsyncRedisConfig config,
                                    RedisTopologyRetryConfig retry_config,
                                    RedisTopologyRefreshConfig refresh_config,
                                    RedisReadPolicy read_policy);

        RedisClusterClient(const RedisClusterClient&) = delete;
        RedisClusterClient& operator=(const RedisClusterClient&) = delete;
        RedisClusterClient(RedisClusterClient&&) noexcept = default;
        RedisClusterClient& operator=(RedisClusterClient&&) noexcept = default;

        RedisConnectOperation add_node(const RedisClusterNodeAddress& node);
        void set_slot_range(size_t node_index, uint16_t slot_start, uint16_t slot_end);
        void set_auto_refresh_interval(std::chrono::milliseconds interval);
        void set_auto_retry_attempts(size_t attempts) noexcept;

        Task<RedisCommandResult> execute(const std::string& cmd,
                                         const std::vector<std::string>& args,
                                         std::string routing_key = std::string(),
                                         bool auto_retry = true);

        RedisExchangeOperation batch(std::span<const RedisCommandView> commands,
                                     std::string routing_key = std::string());

        Task<RedisCommandResult> refresh_slots();
        uint16_t key_slot(const std::string& key) const;
        size_t node_count() const noexcept;
        std::optional<std::reference_wrapper<RedisClient<>>> node(size_t index);
        RedisTopologyStats get_stats() const noexcept;

    private:
        struct ClusterNode
        {
            RedisClusterNodeAddress address;
            std::shared_ptr<RedisClient<>> client;
            galay::kernel::AsyncMutex io_mutex;
            std::vector<size_t> replica_indices;
            size_t node_index = 0;
            bool connected = false;
            bool is_replica = false;
            bool readonly_enabled = false;
        };

        struct RedirectInfo
        {
            enum class Type
            {
                None,
                Moved,
                Ask,
            };
            std::string host;
            Type type = Type::None;
            int32_t port = 0;
            uint16_t slot = 0;
        };

        Task<RedisCommandResult> refresh_slots_task();
        Task<RedisCommandResult> run_auto_task(std::string routing_key,
                                               std::string cmd,
                                               std::vector<std::string> args,
                                               bool force_key_routing,
                                               bool allow_auto_refresh,
                                               size_t max_attempts);

        static uint16_t crc16(const uint8_t* data, size_t len);
        static std::string extract_hash_tag(const std::string& key);
        static std::optional<RedirectInfo> parse_redirect(const RedisValue& value);

        RedisClient<>* choose_node_by_slot(uint16_t slot) noexcept;
        RedisClient<>* choose_node_by_key(const std::string& key) noexcept;
        std::shared_ptr<ClusterNode> choose_node_handle_by_slot(uint16_t slot) noexcept;
        std::shared_ptr<ClusterNode> choose_node_handle_by_key(const std::string& key) noexcept;
        std::shared_ptr<ClusterNode> find_or_create_node(const std::string& host, int32_t port);
        bool apply_cluster_slots(const std::vector<RedisValue>& values, std::string* error_message);
        bool should_auto_refresh() const noexcept;

        IOScheduler* m_scheduler;
        AsyncRedisConfig m_config;
        std::vector<std::shared_ptr<ClusterNode>> m_nodes;
        std::unique_ptr<RedisClient<>> m_fallback_client;
        std::array<int, 16384> m_slot_owner{};
        std::unique_ptr<detail::TopologySingleflight> m_slots_singleflight =
            std::make_unique<detail::TopologySingleflight>();
        std::chrono::milliseconds m_auto_refresh_interval{5000};
        std::chrono::steady_clock::time_point m_last_refresh_time{};
        size_t m_read_cursor = 0;
        RedisTopologyRetryConfig m_retry_config;
        RedisTopologyRefreshConfig m_refresh_config;
        RedisReadPolicy m_read_policy = RedisReadPolicy::PreferReplica;
        bool m_slot_cache_ready = false;
    };

#ifdef GALAY_SSL_FEATURE_ENABLED
    class RedissMasterSlaveClient;

    /**
     * @brief Rediss（TLS）主从客户端构建器
     */
    class RedissMasterSlaveClientBuilder
    {
    public:
        RedissMasterSlaveClientBuilder& scheduler(IOScheduler* scheduler)
        {
            m_scheduler = scheduler;
            return *this;
        }

        RedissMasterSlaveClientBuilder& config(AsyncRedisConfig config)
        {
            m_config = std::move(config);
            return *this;
        }

        RedissMasterSlaveClientBuilder& tls_config(RedissClientConfig config)
        {
            m_tls_config = std::move(config);
            return *this;
        }

        RedissMasterSlaveClientBuilder& send_timeout(std::chrono::milliseconds timeout)
        {
            m_config.send_timeout = timeout;
            return *this;
        }

        RedissMasterSlaveClientBuilder& recv_timeout(std::chrono::milliseconds timeout)
        {
            m_config.recv_timeout = timeout;
            return *this;
        }

        RedissMasterSlaveClientBuilder& buffer_size(size_t size)
        {
            m_config.buffer_size = size;
            return *this;
        }

        RedissMasterSlaveClientBuilder& retry_config(RedisTopologyRetryConfig config)
        {
            m_retry_config = config;
            return *this;
        }

        RedissMasterSlaveClientBuilder& refresh_config(RedisTopologyRefreshConfig config)
        {
            m_refresh_config = config;
            return *this;
        }

        RedissMasterSlaveClientBuilder& read_policy(RedisReadPolicy policy)
        {
            m_read_policy = policy;
            return *this;
        }

        RedissMasterSlaveClient build() const;
        AsyncRedisConfig build_config() const { return m_config; }
        RedissClientConfig build_tls_config() const { return m_tls_config; }

    private:
        IOScheduler* m_scheduler = nullptr;
        AsyncRedisConfig m_config = AsyncRedisConfig::no_timeout();
        RedissClientConfig m_tls_config;
        RedisTopologyRetryConfig m_retry_config;
        RedisTopologyRefreshConfig m_refresh_config;
        RedisReadPolicy m_read_policy = RedisReadPolicy::PreferReplica;
    };

    /**
     * @brief Rediss（TLS）主从客户端
     */
    class RedissMasterSlaveClient
    {
    public:
        explicit RedissMasterSlaveClient(IOScheduler* scheduler,
                                         AsyncRedisConfig config = AsyncRedisConfig::no_timeout(),
                                         RedissClientConfig tls_config = {});

        explicit RedissMasterSlaveClient(IOScheduler* scheduler,
                                         AsyncRedisConfig config,
                                         RedissClientConfig tls_config,
                                         RedisTopologyRetryConfig retry_config,
                                         RedisTopologyRefreshConfig refresh_config,
                                         RedisReadPolicy read_policy);

        RedissMasterSlaveClient(const RedissMasterSlaveClient&) = delete;
        RedissMasterSlaveClient& operator=(const RedissMasterSlaveClient&) = delete;
        RedissMasterSlaveClient(RedissMasterSlaveClient&&) noexcept = default;
        RedissMasterSlaveClient& operator=(RedissMasterSlaveClient&&) noexcept = default;

        detail::RedissConnectOperation connect_master(const RedisNodeAddress& master);
        detail::RedissConnectOperation add_replica(const RedisNodeAddress& replica);

        Task<RedisCommandResult> execute(const std::string& cmd,
                                         const std::vector<std::string>& args,
                                         bool prefer_read = false,
                                         bool auto_retry = true);

        detail::RedissExchangeOperation batch(std::span<const RedisCommandView> commands,
                                              bool prefer_read = false);
        detail::RedissConnectOperation add_sentinel(const RedisNodeAddress& sentinel);
        void set_sentinel_master_name(std::string master_name);
        void set_auto_retry_attempts(size_t attempts) noexcept;
        Task<RedisCommandResult> refresh_from_sentinel();

        RedissClient& master();
        std::optional<std::reference_wrapper<RedissClient>> replica(size_t index);
        size_t replica_count() const noexcept;
        RedisTopologyStats get_stats() const noexcept;

    private:
        struct NodeHandle
        {
            RedisNodeAddress address;
            std::shared_ptr<RedissClient> client;
            galay::kernel::AsyncMutex io_mutex;
            bool connected = false;
            bool readonly_enabled = false;
        };

        Task<RedisCommandResult> run_auto_task(bool prefer_read,
                                               std::string cmd,
                                               std::vector<std::string> args,
                                               size_t max_attempts);
        Task<RedisCommandResult> refresh_sentinel_task();

        bool is_retryable_connection_error(const RedisError& error) const noexcept;
        std::shared_ptr<NodeHandle> ensure_master_node();
        RedissClient* choose_read_client();
        RedissClient* ensure_master();
        bool parse_master_address_reply(const std::vector<RedisValue>& values, RedisNodeAddress* out_addr) const;
        bool parse_replica_list_reply(const std::vector<RedisValue>& values, std::vector<RedisNodeAddress>* replicas) const;

        IOScheduler* m_scheduler;
        AsyncRedisConfig m_config;
        RedissClientConfig m_tls_config;
        std::shared_ptr<NodeHandle> m_master_node;
        RedisNodeAddress m_master_address;
        std::vector<std::shared_ptr<NodeHandle>> m_replicas;
        std::vector<std::shared_ptr<NodeHandle>> m_sentinels;
        std::unique_ptr<detail::TopologySingleflight> m_sentinel_singleflight =
            std::make_unique<detail::TopologySingleflight>();
        std::string m_sentinel_master_name = "mymaster";
        size_t m_read_cursor = 0;
        size_t m_auto_retry_attempts = 2;
        RedisTopologyRetryConfig m_retry_config;
        RedisTopologyRefreshConfig m_refresh_config;
        RedisReadPolicy m_read_policy = RedisReadPolicy::PreferReplica;
    };

    class RedissClusterClient;

    /**
     * @brief Rediss（TLS）集群客户端构建器
     */
    class RedissClusterClientBuilder
    {
    public:
        RedissClusterClientBuilder& scheduler(IOScheduler* scheduler)
        {
            m_scheduler = scheduler;
            return *this;
        }

        RedissClusterClientBuilder& config(AsyncRedisConfig config)
        {
            m_config = std::move(config);
            return *this;
        }

        RedissClusterClientBuilder& tls_config(RedissClientConfig config)
        {
            m_tls_config = std::move(config);
            return *this;
        }

        RedissClusterClientBuilder& send_timeout(std::chrono::milliseconds timeout)
        {
            m_config.send_timeout = timeout;
            return *this;
        }

        RedissClusterClientBuilder& recv_timeout(std::chrono::milliseconds timeout)
        {
            m_config.recv_timeout = timeout;
            return *this;
        }

        RedissClusterClientBuilder& buffer_size(size_t size)
        {
            m_config.buffer_size = size;
            return *this;
        }

        RedissClusterClientBuilder& retry_config(RedisTopologyRetryConfig config)
        {
            m_retry_config = config;
            return *this;
        }

        RedissClusterClientBuilder& refresh_config(RedisTopologyRefreshConfig config)
        {
            m_refresh_config = config;
            return *this;
        }

        RedissClusterClientBuilder& read_policy(RedisReadPolicy policy)
        {
            m_read_policy = policy;
            return *this;
        }

        RedissClusterClient build() const;
        AsyncRedisConfig build_config() const { return m_config; }
        RedissClientConfig build_tls_config() const { return m_tls_config; }

    private:
        IOScheduler* m_scheduler = nullptr;
        AsyncRedisConfig m_config = AsyncRedisConfig::no_timeout();
        RedissClientConfig m_tls_config;
        RedisTopologyRetryConfig m_retry_config;
        RedisTopologyRefreshConfig m_refresh_config;
        RedisReadPolicy m_read_policy = RedisReadPolicy::PreferReplica;
    };

    /**
     * @brief Rediss（TLS）集群客户端
     */
    class RedissClusterClient
    {
    public:
        explicit RedissClusterClient(IOScheduler* scheduler,
                                     AsyncRedisConfig config = AsyncRedisConfig::no_timeout(),
                                     RedissClientConfig tls_config = {});

        explicit RedissClusterClient(IOScheduler* scheduler,
                                     AsyncRedisConfig config,
                                     RedissClientConfig tls_config,
                                     RedisTopologyRetryConfig retry_config,
                                     RedisTopologyRefreshConfig refresh_config,
                                     RedisReadPolicy read_policy);

        RedissClusterClient(const RedissClusterClient&) = delete;
        RedissClusterClient& operator=(const RedissClusterClient&) = delete;
        RedissClusterClient(RedissClusterClient&&) noexcept = default;
        RedissClusterClient& operator=(RedissClusterClient&&) noexcept = default;

        detail::RedissConnectOperation add_node(const RedisClusterNodeAddress& node);
        void set_slot_range(size_t node_index, uint16_t slot_start, uint16_t slot_end);
        void set_auto_refresh_interval(std::chrono::milliseconds interval);
        void set_auto_retry_attempts(size_t attempts) noexcept;

        Task<RedisCommandResult> execute(const std::string& cmd,
                                         const std::vector<std::string>& args,
                                         std::string routing_key = std::string(),
                                         bool auto_retry = true);

        detail::RedissExchangeOperation batch(std::span<const RedisCommandView> commands,
                                              std::string routing_key = std::string());
        Task<RedisCommandResult> refresh_slots();

        uint16_t key_slot(const std::string& key) const;
        size_t node_count() const noexcept;
        std::optional<std::reference_wrapper<RedissClient>> node(size_t index);
        RedisTopologyStats get_stats() const noexcept;

    private:
        struct ClusterNode
        {
            RedisClusterNodeAddress address;
            std::shared_ptr<RedissClient> client;
            galay::kernel::AsyncMutex io_mutex;
            std::vector<size_t> replica_indices;
            size_t node_index = 0;
            bool connected = false;
            bool is_replica = false;
            bool readonly_enabled = false;
        };

        struct RedirectInfo
        {
            enum class Type
            {
                None,
                Moved,
                Ask,
            };
            std::string host;
            Type type = Type::None;
            int32_t port = 0;
            uint16_t slot = 0;
        };

        Task<RedisCommandResult> refresh_slots_task();
        Task<RedisCommandResult> run_auto_task(std::string routing_key,
                                               std::string cmd,
                                               std::vector<std::string> args,
                                               bool force_key_routing,
                                               bool allow_auto_refresh,
                                               size_t max_attempts);

        static uint16_t crc16(const uint8_t* data, size_t len);
        static std::string extract_hash_tag(const std::string& key);
        static std::optional<RedirectInfo> parse_redirect(const RedisValue& value);

        RedissClient* choose_node_by_slot(uint16_t slot) noexcept;
        RedissClient* choose_node_by_key(const std::string& key) noexcept;
        std::shared_ptr<ClusterNode> choose_node_handle_by_slot(uint16_t slot) noexcept;
        std::shared_ptr<ClusterNode> choose_node_handle_by_key(const std::string& key) noexcept;
        std::shared_ptr<ClusterNode> find_or_create_node(const std::string& host, int32_t port);
        bool apply_cluster_slots(const std::vector<RedisValue>& values, std::string* error_message);
        bool should_auto_refresh() const noexcept;

        IOScheduler* m_scheduler;
        AsyncRedisConfig m_config;
        RedissClientConfig m_tls_config;
        std::vector<std::shared_ptr<ClusterNode>> m_nodes;
        std::unique_ptr<RedissClient> m_fallback_client;
        std::array<int, 16384> m_slot_owner{};
        std::unique_ptr<detail::TopologySingleflight> m_slots_singleflight =
            std::make_unique<detail::TopologySingleflight>();
        std::chrono::milliseconds m_auto_refresh_interval{5000};
        std::chrono::steady_clock::time_point m_last_refresh_time{};
        size_t m_read_cursor = 0;
        RedisTopologyRetryConfig m_retry_config;
        RedisTopologyRefreshConfig m_refresh_config;
        RedisReadPolicy m_read_policy = RedisReadPolicy::PreferReplica;
        bool m_slot_cache_ready = false;
    };

#endif

    inline RedisMasterSlaveClient::RedisMasterSlaveClient(
        IOScheduler* scheduler,
        AsyncRedisConfig config,
        RedisTopologyRetryConfig retry_config,
        RedisTopologyRefreshConfig refresh_config,
        RedisReadPolicy read_policy)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_auto_retry_attempts(retry_config.max_attempts == 0 ? 1 : retry_config.max_attempts)
        , m_retry_config(retry_config)
        , m_refresh_config(refresh_config)
        , m_read_policy(read_policy)
    {
        m_retry_config.max_attempts = m_auto_retry_attempts;
    }

    inline RedisTopologyStats RedisMasterSlaveClient::get_stats() const noexcept
    {
        RedisTopologyStats stats;
        stats.master_count = (m_master_node && m_master_node->client) ? 1 : 0;
        stats.replica_count = m_replicas.size();
        stats.sentinel_count = m_sentinels.size();
        stats.master_connected = m_master_node &&
                                 (m_master_node->connected ||
                                  (m_master_node->client && m_master_node->client->is_connected()));
        stats.connected_node_count = stats.master_connected ? 1 : 0;
        for (const auto& replica : m_replicas) {
            if (replica && (replica->connected || (replica->client && replica->client->is_connected()))) {
                ++stats.connected_node_count;
            }
        }
        for (const auto& sentinel : m_sentinels) {
            if (sentinel && (sentinel->connected || (sentinel->client && sentinel->client->is_connected()))) {
                ++stats.connected_node_count;
            }
        }
        stats.read_policy = m_read_policy;
        stats.retry_config = m_retry_config;
        stats.retry_config.max_attempts = m_auto_retry_attempts;
        stats.refresh_config = m_refresh_config;
        return stats;
    }

    inline RedisClusterClient::RedisClusterClient(
        IOScheduler* scheduler,
        AsyncRedisConfig config,
        RedisTopologyRetryConfig retry_config,
        RedisTopologyRefreshConfig refresh_config,
        RedisReadPolicy read_policy)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_auto_refresh_interval(refresh_config.refresh_interval.count() > 0
                                      ? refresh_config.refresh_interval
                                      : std::chrono::milliseconds{5000})
        , m_retry_config(retry_config)
        , m_refresh_config(refresh_config)
        , m_read_policy(read_policy)
    {
        if (m_retry_config.max_attempts == 0) {
            m_retry_config.max_attempts = 1;
        }
        m_refresh_config.refresh_interval = m_auto_refresh_interval;
        m_slot_owner.fill(-1);
    }

    inline RedisTopologyStats RedisClusterClient::get_stats() const noexcept
    {
        RedisTopologyStats stats;
        stats.cluster_node_count = m_nodes.size();
        for (const auto& node : m_nodes) {
            if (!node) {
                continue;
            }
            if (node->is_replica) {
                ++stats.replica_count;
            } else {
                ++stats.master_count;
            }
            if (node->connected || (node->client && node->client->is_connected())) {
                ++stats.connected_node_count;
            }
        }
        stats.slot_cache_ready = m_slot_cache_ready;
        stats.read_policy = m_read_policy;
        stats.retry_config = m_retry_config;
        stats.refresh_config = m_refresh_config;
        stats.refresh_config.refresh_interval = m_auto_refresh_interval;
        return stats;
    }

    inline galay::redis::RedisMasterSlaveClient galay::redis::RedisMasterSlaveClientBuilder::build() const
    {
        return RedisMasterSlaveClient(m_scheduler, m_config, m_retry_config, m_refresh_config, m_read_policy);
    }

    inline galay::redis::RedisClusterClient galay::redis::RedisClusterClientBuilder::build() const
    {
        return RedisClusterClient(m_scheduler, m_config, m_retry_config, m_refresh_config, m_read_policy);
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    inline RedissMasterSlaveClient::RedissMasterSlaveClient(
        IOScheduler* scheduler,
        AsyncRedisConfig config,
        RedissClientConfig tls_config,
        RedisTopologyRetryConfig retry_config,
        RedisTopologyRefreshConfig refresh_config,
        RedisReadPolicy read_policy)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_tls_config(std::move(tls_config))
        , m_auto_retry_attempts(retry_config.max_attempts == 0 ? 1 : retry_config.max_attempts)
        , m_retry_config(retry_config)
        , m_refresh_config(refresh_config)
        , m_read_policy(read_policy)
    {
        m_retry_config.max_attempts = m_auto_retry_attempts;
    }

    inline RedisTopologyStats RedissMasterSlaveClient::get_stats() const noexcept
    {
        RedisTopologyStats stats;
        stats.master_count = (m_master_node && m_master_node->client) ? 1 : 0;
        stats.replica_count = m_replicas.size();
        stats.sentinel_count = m_sentinels.size();
        stats.master_connected = m_master_node &&
                                 (m_master_node->connected ||
                                  (m_master_node->client && m_master_node->client->is_connected()));
        stats.connected_node_count = stats.master_connected ? 1 : 0;
        for (const auto& replica : m_replicas) {
            if (replica && (replica->connected || (replica->client && replica->client->is_connected()))) {
                ++stats.connected_node_count;
            }
        }
        for (const auto& sentinel : m_sentinels) {
            if (sentinel && (sentinel->connected || (sentinel->client && sentinel->client->is_connected()))) {
                ++stats.connected_node_count;
            }
        }
        stats.read_policy = m_read_policy;
        stats.retry_config = m_retry_config;
        stats.retry_config.max_attempts = m_auto_retry_attempts;
        stats.refresh_config = m_refresh_config;
        return stats;
    }

    inline RedissClusterClient::RedissClusterClient(
        IOScheduler* scheduler,
        AsyncRedisConfig config,
        RedissClientConfig tls_config,
        RedisTopologyRetryConfig retry_config,
        RedisTopologyRefreshConfig refresh_config,
        RedisReadPolicy read_policy)
        : m_scheduler(scheduler)
        , m_config(std::move(config))
        , m_tls_config(std::move(tls_config))
        , m_auto_refresh_interval(refresh_config.refresh_interval.count() > 0
                                      ? refresh_config.refresh_interval
                                      : std::chrono::milliseconds{5000})
        , m_retry_config(retry_config)
        , m_refresh_config(refresh_config)
        , m_read_policy(read_policy)
    {
        if (m_retry_config.max_attempts == 0) {
            m_retry_config.max_attempts = 1;
        }
        m_refresh_config.refresh_interval = m_auto_refresh_interval;
        m_slot_owner.fill(-1);
    }

    inline RedisTopologyStats RedissClusterClient::get_stats() const noexcept
    {
        RedisTopologyStats stats;
        stats.cluster_node_count = m_nodes.size();
        for (const auto& node : m_nodes) {
            if (!node) {
                continue;
            }
            if (node->is_replica) {
                ++stats.replica_count;
            } else {
                ++stats.master_count;
            }
            if (node->connected || (node->client && node->client->is_connected())) {
                ++stats.connected_node_count;
            }
        }
        stats.slot_cache_ready = m_slot_cache_ready;
        stats.read_policy = m_read_policy;
        stats.retry_config = m_retry_config;
        stats.refresh_config = m_refresh_config;
        stats.refresh_config.refresh_interval = m_auto_refresh_interval;
        return stats;
    }

    inline galay::redis::RedissMasterSlaveClient galay::redis::RedissMasterSlaveClientBuilder::build() const
    {
        return RedissMasterSlaveClient(m_scheduler,
                                       m_config,
                                       m_tls_config,
                                       m_retry_config,
                                       m_refresh_config,
                                       m_read_policy);
    }

    inline galay::redis::RedissClusterClient galay::redis::RedissClusterClientBuilder::build() const
    {
        return RedissClusterClient(m_scheduler,
                                   m_config,
                                   m_tls_config,
                                   m_retry_config,
                                   m_refresh_config,
                                   m_read_policy);
    }
#endif
} // namespace galay::redis

#endif // GALAY_REDIS_TOPOLOGY_CLIENT_H
