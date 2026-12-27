/**
 * @file topology_client.h
 * @brief Redis 主从和集群拓扑客户端
 * @author galay-redis
 * @version 1.2.0
 *
 * @details 提供 Redis 主从复制（Master-Slave）和集群（Cluster）模式的高级客户端，
 *          支持真无锁侵入式拓扑快照读路径、零拷贝原子槽位表、读写分离、副本故障回退与 READONLY 握手、
 *          Sentinel 自动发现、集群槽位路由、单飞（Singleflight）拓扑刷新及每节点异步互斥锁保护。
 *          TCP（Redis）与 TLS（Rediss）共用同一套模板实现。
 */

#ifndef GALAY_REDIS_TOPOLOGY_CLIENT_H
#define GALAY_REDIS_TOPOLOGY_CLIENT_H

#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include "../../galay-kernel/async/async_mutex.h"
#include "../base/redis_config.h"
#include "client.h"

namespace galay::redis
{
    using RedisCommandResult = std::expected<std::vector<RedisValue>, RedisError>; ///< 命令执行结果类型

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
     */
    struct RedisTopologyRetryConfig
    {
        size_t max_attempts = 2; ///< 最大尝试次数
    };

    /**
     * @brief Redis 拓扑刷新配置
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

    /**
     * @brief Redis 集群节点地址
     */
    struct RedisClusterNodeAddress : RedisNodeAddress
    {
        uint16_t slot_start = 0;      ///< 槽位起始值
        uint16_t slot_end = 16383;    ///< 槽位结束值
    };

    namespace detail
    {
        template <typename ClientT>
        inline constexpr bool kIsTlsRedisClient =
#ifdef GALAY_SSL_FEATURE_ENABLED
            std::is_same_v<ClientT, RedissClient>;
#else
            false;
#endif

        template <typename ClientT>
        struct TopologyTlsExtra
        {
        };

#ifdef GALAY_SSL_FEATURE_ENABLED
        template <>
        struct TopologyTlsExtra<RedissClient>
        {
            RedissClientConfig tls_config{};
        };
#endif

        /**
         * @brief 拓扑刷新单飞（Singleflight）协调状态
         */
        struct TopologySingleflight
        {
            galay::kernel::AsyncMutex mutex;
            std::atomic<uint64_t> completed_epoch{0};
            std::atomic<size_t> active_callers{0};
            RedisCommandResult last_result = std::unexpected(
                RedisError(RedisErrorType::kConnection, "Topology refresh not executed"));
        };

        /**
         * @brief 真无锁侵入式快照单元（替代 libstdc++ 非无锁 std::atomic<std::shared_ptr<T>>）
         */
        template <typename SnapshotT>
        class LockFreeSnapshotCell
        {
        public:
            static_assert(std::atomic<const SnapshotT*>::is_always_lock_free,
                          "Snapshot pointer atomic must be hardware lock-free");
            static_assert(std::atomic<size_t>::is_always_lock_free,
                          "Snapshot pin counter atomic must be hardware lock-free");

            class Lease
            {
            public:
                Lease() noexcept = default;
                explicit Lease(const SnapshotT* ptr) noexcept
                    : m_ptr(ptr)
                {
                }

                Lease(const Lease&) = delete;
                Lease& operator=(const Lease&) = delete;

                Lease(Lease&& other) noexcept
                    : m_ptr(std::exchange(other.m_ptr, nullptr))
                {
                }

                Lease& operator=(Lease&& other) noexcept
                {
                    if (this != &other) {
                        reset();
                        m_ptr = std::exchange(other.m_ptr, nullptr);
                    }
                    return *this;
                }

                ~Lease() noexcept
                {
                    reset();
                }

                void reset() noexcept
                {
                    if (const SnapshotT* ptr = std::exchange(m_ptr, nullptr); ptr != nullptr) {
                        release_snapshot_ref(ptr);
                    }
                }

                [[nodiscard]] const SnapshotT* get() const noexcept { return m_ptr; }
                [[nodiscard]] const SnapshotT* operator->() const noexcept { return m_ptr; }
                [[nodiscard]] const SnapshotT& operator*() const noexcept { return *m_ptr; }
                [[nodiscard]] explicit operator bool() const noexcept { return m_ptr != nullptr; }
                [[nodiscard]] bool operator==(std::nullptr_t) const noexcept { return m_ptr == nullptr; }
                [[nodiscard]] bool operator!=(std::nullptr_t) const noexcept { return m_ptr != nullptr; }

            private:
                const SnapshotT* m_ptr = nullptr;
            };

            LockFreeSnapshotCell()
                : m_ptr(new SnapshotT())
            {
            }

            LockFreeSnapshotCell(const LockFreeSnapshotCell&) = delete;
            LockFreeSnapshotCell& operator=(const LockFreeSnapshotCell&) = delete;

            ~LockFreeSnapshotCell() noexcept
            {
                publish(nullptr);
                if (const SnapshotT* list = m_retired.exchange(nullptr, std::memory_order_acq_rel);
                    list != nullptr) {
                    reclaim_chain(list);
                }
            }

            [[nodiscard]] Lease load() const noexcept
            {
                m_pin_count.fetch_add(1, std::memory_order_seq_cst);
                const SnapshotT* snap = m_ptr.load(std::memory_order_seq_cst);
                if (snap != nullptr) {
                    snap->refs.fetch_add(1, std::memory_order_acq_rel);
                }
                if (m_pin_count.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
                    m_retired.load(std::memory_order_acquire) != nullptr) {
                    try_reclaim_retired();
                }
                return Lease(snap);
            }

            void publish(const SnapshotT* next) noexcept
            {
                const SnapshotT* old = m_ptr.exchange(next, std::memory_order_seq_cst);
                retire_snapshot(old);
            }

            [[nodiscard]] bool compare_and_publish(const SnapshotT* expected,
                                                   const SnapshotT* next) noexcept
            {
                const SnapshotT* observed = expected;
                if (!m_ptr.compare_exchange_strong(
                        observed,
                        next,
                        std::memory_order_seq_cst,
                        std::memory_order_seq_cst)) {
                    return false;
                }
                retire_snapshot(expected);
                return true;
            }

        private:
            static void release_snapshot_ref(const SnapshotT* ptr) noexcept
            {
                if (ptr->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    delete ptr;
                }
            }

            static void reclaim_chain(const SnapshotT* list) noexcept
            {
                while (list != nullptr) {
                    const SnapshotT* next = list->retired_next;
                    list->retired_next = nullptr;
                    release_snapshot_ref(list);
                    list = next;
                }
            }

            void push_retired_chain(const SnapshotT* head, const SnapshotT* tail) const noexcept
            {
                const SnapshotT* cur_head = m_retired.load(std::memory_order_relaxed);
                do {
                    tail->retired_next = cur_head;
                } while (!m_retired.compare_exchange_weak(
                    cur_head,
                    head,
                    std::memory_order_seq_cst,
                    std::memory_order_relaxed));
            }

            void retire_snapshot(const SnapshotT* old) const noexcept
            {
                if (old == nullptr) {
                    if (m_retired.load(std::memory_order_acquire) != nullptr &&
                        m_pin_count.load(std::memory_order_seq_cst) == 0) {
                        try_reclaim_retired();
                    }
                    return;
                }
                if (m_pin_count.load(std::memory_order_seq_cst) == 0) {
                    release_snapshot_ref(old);
                    if (m_retired.load(std::memory_order_acquire) != nullptr) {
                        try_reclaim_retired();
                    }
                    return;
                }
                push_retired_chain(old, old);
                if (m_pin_count.load(std::memory_order_seq_cst) == 0) {
                    try_reclaim_retired();
                }
            }

            void try_reclaim_retired() const noexcept
            {
                while (m_retired.load(std::memory_order_acquire) != nullptr) {
                    if (m_pin_count.load(std::memory_order_seq_cst) != 0) {
                        return;
                    }
                    const SnapshotT* list = m_retired.exchange(nullptr, std::memory_order_seq_cst);
                    if (list == nullptr) {
                        return;
                    }
                    if (m_pin_count.load(std::memory_order_seq_cst) == 0) {
                        reclaim_chain(list);
                        continue;
                    }
                    const SnapshotT* tail = list;
                    while (tail->retired_next != nullptr) {
                        tail = tail->retired_next;
                    }
                    push_retired_chain(list, tail);
                    if (m_pin_count.load(std::memory_order_seq_cst) != 0) {
                        return;
                    }
                }
            }

            std::atomic<const SnapshotT*> m_ptr{nullptr};
            mutable std::atomic<size_t> m_pin_count{0};
            mutable std::atomic<const SnapshotT*> m_retired{nullptr};
        };

        template <typename ClientT>
        struct MasterSlaveNodeHandle
        {
            RedisNodeAddress address;
            std::shared_ptr<ClientT> client;
            galay::kernel::AsyncMutex io_mutex;
            bool readonly_enabled = false;
        };

        template <typename ClientT>
        struct MasterSlaveTopologySnapshot
        {
            using NodeHandle = MasterSlaveNodeHandle<ClientT>;

            MasterSlaveTopologySnapshot() = default;

            MasterSlaveTopologySnapshot(const MasterSlaveTopologySnapshot& other)
                : master_node(other.master_node)
                , master_address(other.master_address)
                , replicas(other.replicas)
                , sentinels(other.sentinels)
                , sentinel_master_name(other.sentinel_master_name)
                , refs(1)
                , retired_next(nullptr)
            {
            }

            std::shared_ptr<NodeHandle> master_node;
            RedisNodeAddress master_address;
            std::vector<std::shared_ptr<NodeHandle>> replicas;
            std::vector<std::shared_ptr<NodeHandle>> sentinels;
            std::string sentinel_master_name = "mymaster";
            mutable std::atomic<size_t> refs{1};
            mutable const MasterSlaveTopologySnapshot* retired_next = nullptr;
        };

        template <typename ClientT>
        struct MasterSlaveTopologyState
        {
            using NodeHandle = MasterSlaveNodeHandle<ClientT>;
            using Snapshot = MasterSlaveTopologySnapshot<ClientT>;
            using SnapshotLease = typename LockFreeSnapshotCell<Snapshot>::Lease;

            LockFreeSnapshotCell<Snapshot> snapshot;
            std::atomic<size_t> read_cursor{0};
            std::atomic<size_t> auto_retry_attempts{2};

            [[nodiscard]] SnapshotLease load_snapshot() const noexcept
            {
                return snapshot.load();
            }
        };

        template <typename ClientT>
        struct ClusterTopologyNode
        {
            RedisClusterNodeAddress address;
            std::shared_ptr<ClientT> client;
            galay::kernel::AsyncMutex io_mutex;
            size_t node_index = 0;
            std::atomic<bool> is_replica{false};
            bool readonly_enabled = false;
        };

        template <typename ClientT>
        struct ClusterNodeRoute
        {
            std::shared_ptr<ClusterTopologyNode<ClientT>> node;
            uint16_t slot_start = 0;
            uint16_t slot_end = 16383;
            std::vector<size_t> replica_indices;
        };

        template <typename ClientT>
        struct ClusterTopologySnapshot
        {
            ClusterTopologySnapshot() = default;

            ClusterTopologySnapshot(const ClusterTopologySnapshot& other)
                : routes(other.routes)
                , slot_publish_epoch(other.slot_publish_epoch)
                , refs(1)
                , retired_next(nullptr)
            {
            }

            std::vector<ClusterNodeRoute<ClientT>> routes;
            uint64_t slot_publish_epoch = 0;
            mutable std::atomic<size_t> refs{1};
            mutable const ClusterTopologySnapshot* retired_next = nullptr;
        };

        template <typename ClientT>
        struct ClusterTopologyState
        {
            using ClusterNode = ClusterTopologyNode<ClientT>;
            using Route = ClusterNodeRoute<ClientT>;
            using Snapshot = ClusterTopologySnapshot<ClientT>;
            using SnapshotLease = typename LockFreeSnapshotCell<Snapshot>::Lease;

            static_assert(std::atomic<uint64_t>::is_always_lock_free,
                          "Cluster slot owner table must be hardware lock-free");

            [[nodiscard]] static constexpr uint64_t pack_slot_owner(uint64_t epoch, int16_t owner) noexcept
            {
                return (epoch << 16) | static_cast<uint64_t>(static_cast<uint16_t>(owner));
            }

            [[nodiscard]] static constexpr int16_t unpack_slot_owner(uint64_t packed) noexcept
            {
                return static_cast<int16_t>(static_cast<uint16_t>(packed & 0xFFFFu));
            }

            [[nodiscard]] static constexpr uint64_t unpack_slot_epoch(uint64_t packed) noexcept
            {
                return packed >> 16;
            }

            ClusterTopologyState() noexcept
            {
                for (auto& slot : slot_owner) {
                    slot.store(pack_slot_owner(0, -1), std::memory_order_relaxed);
                }
            }

            LockFreeSnapshotCell<Snapshot> snapshot;
            std::array<std::atomic<uint64_t>, 16384> slot_owner{};
            std::atomic<uint64_t> slot_publish_epoch{0};
            std::atomic<size_t> read_cursor{0};
            std::atomic<size_t> max_retry_attempts{2};
            std::atomic<int64_t> auto_refresh_interval_ms{5000};
            std::atomic<int64_t> last_refresh_ns{0};
            std::atomic<bool> slot_cache_ready{false};

            [[nodiscard]] SnapshotLease load_snapshot() const noexcept
            {
                return snapshot.load();
            }
        };

        struct ClusterRedirectInfo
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

        /**
         * @brief 通用拓扑客户端构建器基类（CRTP，复用 TCP/TLS 构建选项）
         */
        template <typename DerivedT>
        class BasicTopologyClientBuilderBase
        {
        public:
            DerivedT& scheduler(IOScheduler* scheduler)
            {
                m_scheduler = scheduler;
                return static_cast<DerivedT&>(*this);
            }

            DerivedT& config(AsyncRedisConfig config)
            {
                m_config = std::move(config);
                return static_cast<DerivedT&>(*this);
            }

            DerivedT& send_timeout(std::chrono::milliseconds timeout)
            {
                m_config.send_timeout = timeout;
                return static_cast<DerivedT&>(*this);
            }

            DerivedT& recv_timeout(std::chrono::milliseconds timeout)
            {
                m_config.recv_timeout = timeout;
                return static_cast<DerivedT&>(*this);
            }

            DerivedT& buffer_size(size_t size)
            {
                m_config.buffer_size = size;
                return static_cast<DerivedT&>(*this);
            }

            DerivedT& retry_config(RedisTopologyRetryConfig config)
            {
                m_retry_config = config;
                return static_cast<DerivedT&>(*this);
            }

            DerivedT& refresh_config(RedisTopologyRefreshConfig config)
            {
                m_refresh_config = config;
                return static_cast<DerivedT&>(*this);
            }

            DerivedT& read_policy(RedisReadPolicy policy)
            {
                m_read_policy = policy;
                return static_cast<DerivedT&>(*this);
            }

            AsyncRedisConfig build_config() const { return m_config; }

        protected:
            IOScheduler* m_scheduler = nullptr;
            AsyncRedisConfig m_config = AsyncRedisConfig::no_timeout();
            RedisTopologyRetryConfig m_retry_config;
            RedisTopologyRefreshConfig m_refresh_config;
            RedisReadPolicy m_read_policy = RedisReadPolicy::PreferReplica;
        };
    } // namespace detail

    /**
     * @brief 通用 Redis/Rediss 主从拓扑客户端
     */
    template <typename ClientT>
    class BasicRedisMasterSlaveClient
    {
    public:
        using ConnectOperationType = decltype(std::declval<ClientT&>().connect(
            std::declval<const std::string&>(), int32_t{0}, std::declval<RedisConnectOptions>()));

        explicit BasicRedisMasterSlaveClient(
            IOScheduler* scheduler,
            AsyncRedisConfig config = AsyncRedisConfig::no_timeout())
            requires (!detail::kIsTlsRedisClient<ClientT>);

        explicit BasicRedisMasterSlaveClient(
            IOScheduler* scheduler,
            AsyncRedisConfig config,
            RedisTopologyRetryConfig retry_config,
            RedisTopologyRefreshConfig refresh_config,
            RedisReadPolicy read_policy)
            requires (!detail::kIsTlsRedisClient<ClientT>);

#ifdef GALAY_SSL_FEATURE_ENABLED
        explicit BasicRedisMasterSlaveClient(
            IOScheduler* scheduler,
            AsyncRedisConfig config = AsyncRedisConfig::no_timeout(),
            RedissClientConfig tls_config = {})
            requires (detail::kIsTlsRedisClient<ClientT>);

        explicit BasicRedisMasterSlaveClient(
            IOScheduler* scheduler,
            AsyncRedisConfig config,
            RedissClientConfig tls_config,
            RedisTopologyRetryConfig retry_config,
            RedisTopologyRefreshConfig refresh_config,
            RedisReadPolicy read_policy)
            requires (detail::kIsTlsRedisClient<ClientT>);
#endif

        BasicRedisMasterSlaveClient(const BasicRedisMasterSlaveClient&) = delete;
        BasicRedisMasterSlaveClient& operator=(const BasicRedisMasterSlaveClient&) = delete;
        BasicRedisMasterSlaveClient(BasicRedisMasterSlaveClient&&) noexcept = default;
        BasicRedisMasterSlaveClient& operator=(BasicRedisMasterSlaveClient&&) noexcept = default;

        ConnectOperationType connect_master(const RedisNodeAddress& master);
        ConnectOperationType add_replica(const RedisNodeAddress& replica);

        Task<RedisCommandResult> execute(std::string_view cmd,
                                         const std::vector<std::string>& args,
                                         bool prefer_read = false,
                                         bool auto_retry = true);
        Task<RedisCommandResult> execute(std::string_view cmd,
                                         std::span<const std::string_view> args,
                                         bool prefer_read = false,
                                         bool auto_retry = true);
        Task<RedisCommandResult> execute(std::string_view cmd,
                                         std::initializer_list<std::string_view> args,
                                         bool prefer_read = false,
                                         bool auto_retry = true);

        Task<RedisCommandResult> batch(
            std::span<const RedisCommandView> commands,
            bool prefer_read = false,
            std::optional<std::chrono::milliseconds> timeout = std::nullopt);

        ConnectOperationType add_sentinel(const RedisNodeAddress& sentinel);
        void set_sentinel_master_name(std::string master_name);
        void set_auto_retry_attempts(size_t attempts) noexcept;
        Task<RedisCommandResult> refresh_from_sentinel();

        ClientT& master();
        std::optional<std::reference_wrapper<ClientT>> replica(size_t index);
        size_t replica_count() const noexcept;
        RedisTopologyStats get_stats() const noexcept;

    private:
        using NodeHandle = detail::MasterSlaveNodeHandle<ClientT>;
        using State = detail::MasterSlaveTopologyState<ClientT>;

        std::shared_ptr<ClientT> make_node_client() const;
        Task<RedisCommandResult> run_auto_task(bool prefer_read,
                                               RedisEncodedCommand encoded_cmd,
                                               size_t max_attempts);
        Task<RedisCommandResult> refresh_sentinel_task();

        std::shared_ptr<NodeHandle> ensure_master_node();
        std::shared_ptr<NodeHandle> choose_read_node();
        ClientT* ensure_master();

        IOScheduler* m_scheduler = nullptr;
        AsyncRedisConfig m_config;
        [[no_unique_address]] detail::TopologyTlsExtra<ClientT> m_tls_extra{};
        std::unique_ptr<State> m_state = std::make_unique<State>();
        std::unique_ptr<detail::TopologySingleflight> m_sentinel_singleflight =
            std::make_unique<detail::TopologySingleflight>();
        RedisTopologyRefreshConfig m_refresh_config;
        RedisReadPolicy m_read_policy = RedisReadPolicy::PreferReplica;
    };

    /**
     * @brief 通用 Redis/Rediss 集群拓扑客户端
     */
    template <typename ClientT>
    class BasicRedisClusterClient
    {
    public:
        using ConnectOperationType = decltype(std::declval<ClientT&>().connect(
            std::declval<const std::string&>(), int32_t{0}, std::declval<RedisConnectOptions>()));

        explicit BasicRedisClusterClient(
            IOScheduler* scheduler,
            AsyncRedisConfig config = AsyncRedisConfig::no_timeout())
            requires (!detail::kIsTlsRedisClient<ClientT>);

        explicit BasicRedisClusterClient(
            IOScheduler* scheduler,
            AsyncRedisConfig config,
            RedisTopologyRetryConfig retry_config,
            RedisTopologyRefreshConfig refresh_config,
            RedisReadPolicy read_policy)
            requires (!detail::kIsTlsRedisClient<ClientT>);

#ifdef GALAY_SSL_FEATURE_ENABLED
        explicit BasicRedisClusterClient(
            IOScheduler* scheduler,
            AsyncRedisConfig config = AsyncRedisConfig::no_timeout(),
            RedissClientConfig tls_config = {})
            requires (detail::kIsTlsRedisClient<ClientT>);

        explicit BasicRedisClusterClient(
            IOScheduler* scheduler,
            AsyncRedisConfig config,
            RedissClientConfig tls_config,
            RedisTopologyRetryConfig retry_config,
            RedisTopologyRefreshConfig refresh_config,
            RedisReadPolicy read_policy)
            requires (detail::kIsTlsRedisClient<ClientT>);
#endif

        BasicRedisClusterClient(const BasicRedisClusterClient&) = delete;
        BasicRedisClusterClient& operator=(const BasicRedisClusterClient&) = delete;
        BasicRedisClusterClient(BasicRedisClusterClient&&) noexcept = default;
        BasicRedisClusterClient& operator=(BasicRedisClusterClient&&) noexcept = default;

        ConnectOperationType add_node(const RedisClusterNodeAddress& node);
        void set_slot_range(size_t node_index, uint16_t slot_start, uint16_t slot_end);
        void set_auto_refresh_interval(std::chrono::milliseconds interval);
        void set_auto_retry_attempts(size_t attempts) noexcept;

        Task<RedisCommandResult> execute(std::string_view cmd,
                                         const std::vector<std::string>& args,
                                         std::string_view routing_key = {},
                                         bool auto_retry = true);
        Task<RedisCommandResult> execute(std::string_view cmd,
                                         std::span<const std::string_view> args,
                                         std::string_view routing_key = {},
                                         bool auto_retry = true);
        Task<RedisCommandResult> execute(std::string_view cmd,
                                         std::initializer_list<std::string_view> args,
                                         std::string_view routing_key = {},
                                         bool auto_retry = true);

        Task<RedisCommandResult> batch(
            std::span<const RedisCommandView> commands,
            std::string routing_key = {},
            std::optional<std::chrono::milliseconds> timeout = std::nullopt);

        Task<RedisCommandResult> refresh_slots();
        uint16_t key_slot(const std::string& key) const;
        size_t node_count() const noexcept;
        std::optional<std::reference_wrapper<ClientT>> node(size_t index);
        RedisTopologyStats get_stats() const noexcept;

    private:
        using ClusterNode = detail::ClusterTopologyNode<ClientT>;
        using State = detail::ClusterTopologyState<ClientT>;
        using RedirectInfo = detail::ClusterRedirectInfo;

        std::shared_ptr<ClientT> make_node_client() const;
        Task<RedisCommandResult> refresh_slots_task();
        Task<RedisCommandResult> run_auto_task(RedisEncodedCommand encoded_cmd,
                                               bool readonly_cmd,
                                               uint16_t target_slot,
                                               bool allow_auto_refresh,
                                               size_t max_attempts);

        std::shared_ptr<ClusterNode> choose_node_handle_by_slot(uint16_t slot) noexcept;
        bool apply_cluster_slots(const std::vector<RedisValue>& values, std::string* error_message);
        bool should_auto_refresh() const noexcept;

        IOScheduler* m_scheduler = nullptr;
        AsyncRedisConfig m_config;
        [[no_unique_address]] detail::TopologyTlsExtra<ClientT> m_tls_extra{};
        std::unique_ptr<State> m_state = std::make_unique<State>();
        std::unique_ptr<detail::TopologySingleflight> m_slots_singleflight =
            std::make_unique<detail::TopologySingleflight>();
        RedisReadPolicy m_read_policy = RedisReadPolicy::PreferReplica;
    };

    using RedisMasterSlaveClient = BasicRedisMasterSlaveClient<RedisClient>;
    using RedisClusterClient = BasicRedisClusterClient<RedisClient>;

    extern template class BasicRedisMasterSlaveClient<RedisClient>;
    extern template class BasicRedisClusterClient<RedisClient>;

    class RedisMasterSlaveClientBuilder
        : public detail::BasicTopologyClientBuilderBase<RedisMasterSlaveClientBuilder>
    {
    public:
        RedisMasterSlaveClient build() const
        {
            return RedisMasterSlaveClient(
                m_scheduler, m_config, m_retry_config, m_refresh_config, m_read_policy);
        }
    };

    class RedisClusterClientBuilder
        : public detail::BasicTopologyClientBuilderBase<RedisClusterClientBuilder>
    {
    public:
        RedisClusterClient build() const
        {
            return RedisClusterClient(
                m_scheduler, m_config, m_retry_config, m_refresh_config, m_read_policy);
        }
    };

#ifdef GALAY_SSL_FEATURE_ENABLED
    using RedissMasterSlaveClient = BasicRedisMasterSlaveClient<RedissClient>;
    using RedissClusterClient = BasicRedisClusterClient<RedissClient>;

    extern template class BasicRedisMasterSlaveClient<RedissClient>;
    extern template class BasicRedisClusterClient<RedissClient>;

    class RedissMasterSlaveClientBuilder
        : public detail::BasicTopologyClientBuilderBase<RedissMasterSlaveClientBuilder>
    {
    public:
        RedissMasterSlaveClientBuilder& tls_config(RedissClientConfig config)
        {
            m_tls_config = std::move(config);
            return *this;
        }

        RedissClientConfig build_tls_config() const { return m_tls_config; }

        RedissMasterSlaveClient build() const
        {
            return RedissMasterSlaveClient(
                m_scheduler, m_config, m_tls_config, m_retry_config, m_refresh_config, m_read_policy);
        }

    private:
        RedissClientConfig m_tls_config;
    };

    class RedissClusterClientBuilder
        : public detail::BasicTopologyClientBuilderBase<RedissClusterClientBuilder>
    {
    public:
        RedissClusterClientBuilder& tls_config(RedissClientConfig config)
        {
            m_tls_config = std::move(config);
            return *this;
        }

        RedissClientConfig build_tls_config() const { return m_tls_config; }

        RedissClusterClient build() const
        {
            return RedissClusterClient(
                m_scheduler, m_config, m_tls_config, m_retry_config, m_refresh_config, m_read_policy);
        }

    private:
        RedissClientConfig m_tls_config;
    };
#endif

} // namespace galay::redis

#endif // GALAY_REDIS_TOPOLOGY_CLIENT_H
