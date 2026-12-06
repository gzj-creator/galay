/**
 * @file rpc_connection_pool.h
 * @brief RPC连接池
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 提供按endpoint划分的轻量连接租约池。当前池负责协程安全的容量、
 *          waiter、broken替换和shutdown语义；真实socket生命周期由租约使用方
 *          在租约窗口内创建和关闭。所有Task路径通过AsyncWaiter挂起，不使用
 *          阻塞锁或条件变量。
 */

#ifndef GALAY_RPC_CONNECTION_POOL_H
#define GALAY_RPC_CONNECTION_POOL_H

#include "rpc_channel.h"
#include "../protoc/rpc_error.h"
#include "../../galay-kernel/async/async_waiter.h"
#include "../../galay-kernel/core/task.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace galay::rpc
{

/**
 * @brief RPC服务端点
 *
 * @details 作为连接池key使用，host和port共同唯一标识一个远端。
 */
struct RpcEndpoint {
    std::string host;  ///< endpoint主机地址
    uint16_t port = 0; ///< endpoint端口

    /// @brief 返回 host:port 格式的稳定key
    /// @return 处理后的 std::string 结果
    std::string key() const { return host + ":" + std::to_string(port); }

    friend bool operator==(const RpcEndpoint& lhs, const RpcEndpoint& rhs) {
        return lhs.host == rhs.host && lhs.port == rhs.port;
    }
};

/**
 * @brief 连接池配置
 */
struct RpcConnectionPoolConfig {
    size_t min_connections_per_endpoint = 0;  ///< ensureEndpoint时预热的最小逻辑连接数
    size_t max_connections_per_endpoint = 1;  ///< 单endpoint最大逻辑连接数，0会规范化为1
    size_t max_in_flight_per_connection = 1;  ///< 单逻辑连接允许的最大并发租约数，0会规范化为1
    size_t max_waiters_per_endpoint = 64;     ///< 单endpoint最大等待协程数
    std::chrono::milliseconds idle_ttl{0};    ///< 预留：空闲连接最大保留时间，0表示不主动淘汰
    std::chrono::milliseconds max_lifetime{0};///< 预留：连接最大生命周期，0表示不按寿命淘汰
};

/**
 * @brief 连接池租约
 *
 * @details 租约是可移动对象，携带endpoint、连接id和broken标记。调用方完成使用后
 *          必须显式release；shutdown后释放会关闭该逻辑连接而不是回收到池中。
 */
class RpcPooledConnection {
public:
    RpcPooledConnection() = default;

    RpcPooledConnection(RpcEndpoint endpoint, uint64_t id)
        : m_endpoint(std::move(endpoint))
        , m_id(id)
        , m_valid(true)
    {
    }

    RpcPooledConnection(const RpcPooledConnection&) = delete;
    RpcPooledConnection& operator=(const RpcPooledConnection&) = delete;

    RpcPooledConnection(RpcPooledConnection&& other) noexcept
        : m_endpoint(std::move(other.m_endpoint))
        , m_id(other.m_id)
        , m_broken(other.m_broken)
        , m_valid(other.m_valid)
    {
        other.m_valid = false;
        other.m_broken = true;
    }

    RpcPooledConnection& operator=(RpcPooledConnection&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        m_endpoint = std::move(other.m_endpoint);
        m_id = other.m_id;
        m_broken = other.m_broken;
        m_valid = other.m_valid;
        other.m_valid = false;
        other.m_broken = true;
        return *this;
    }

    /// @brief 连接id，用于测试和诊断复用/替换行为
    /// @return 用于诊断连接复用的连接标识符
    uint64_t id() const { return m_id; }
    /// @brief 租约所属endpoint
    /// @return const RpcEndpoint& 只读引用
    const RpcEndpoint& endpoint() const { return m_endpoint; }
    /// @brief 租约是否仍可归还
    /// @return 对象有效时返回 true，否则返回 false
    bool valid() const { return m_valid; }
    /// @brief 标记该连接不可复用
    /// @return 无返回值
    void mark_broken() { m_broken = true; }
    /// @brief 查询是否已标记broken
    /// @return 租约已标记为损坏时返回 true，否则返回 false
    bool broken() const { return m_broken; }

private:
    friend class RpcConnectionPool;

    RpcEndpoint m_endpoint;
    uint64_t m_id = 0;
    bool m_broken = false;
    bool m_valid = false;
};

using RpcPoolAcquireResult = std::expected<RpcPooledConnection, RpcError>;

/**
 * @brief RPC连接池
 *
 * @details 该类型假定在同一runtime调度上下文内访问内部状态；跨线程唤醒由
 *          AsyncWaiter负责。acquire在容量不足但waiter未满时挂起，release/shutdown
 *          负责唤醒等待者。Task路径不使用阻塞锁。
 */
class RpcConnectionPool {
public:
    explicit RpcConnectionPool(RpcConnectionPoolConfig config = {})
        : m_config(normalize(config))
    {
    }

    RpcConnectionPool(const RpcConnectionPool&) = delete;
    RpcConnectionPool& operator=(const RpcConnectionPool&) = delete;
    RpcConnectionPool(RpcConnectionPool&&) = delete;
    RpcConnectionPool& operator=(RpcConnectionPool&&) = delete;

    /**
     * @brief 初始化endpoint并按min连接数预热逻辑连接
     * @param endpoint 目标endpoint
     * @return 成功或参数/shutdown错误
     */
    std::expected<void, RpcError> ensure_endpoint(const RpcEndpoint& endpoint) {
        if (!is_valid_endpoint(endpoint)) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "RPC endpoint is invalid"));
        }
        SpinGuard lock(m_lock);
        if (m_shutdown) {
            return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed,
                                            "RPC connection pool is shut down"));
        }

        auto& bucket = bucket_for(endpoint);
        while (bucket.total < m_config.min_connections_per_endpoint &&
               bucket.total < m_config.max_connections_per_endpoint) {
            bucket.connections.push_back(LogicalConnection{m_next_id++, 0, false});
            ++bucket.total;
        }
        return {};
    }

    /**
     * @brief 获取endpoint连接租约
     * @param endpoint 目标endpoint
     * @return 连接租约；压力超限返回RESOURCE_EXHAUSTED，shutdown返回CONNECTION_CLOSED
     *
     * @note 容量不足但waiter未满时挂起当前协程，等待release或shutdown唤醒。
     */
    Task<RpcPoolAcquireResult> acquire(const RpcEndpoint& endpoint) {
        std::shared_ptr<PoolWaiter> waiter;
        {
            SpinGuard lock(m_lock);
            auto ready = try_acquire(endpoint);
            if (ready.has_value() || ready.error().code() != RpcErrorCode::kResourceExhausted) {
                co_return std::move(ready);
            }

            auto& bucket = bucket_for(endpoint);
            if (bucket.waiters.size() >= m_config.max_waiters_per_endpoint) {
                co_return RpcPoolAcquireResult(std::unexpected(
                    RpcError(RpcErrorCode::kResourceExhausted, "RPC connection pool waiters exhausted")));
            }

            waiter = std::make_shared<PoolWaiter>();
            bucket.waiters.push_back(waiter);
        }
        auto wait_result = co_await waiter->waiter.wait();
        if (!wait_result.has_value()) {
            co_return RpcPoolAcquireResult(std::unexpected(
                RpcError(RpcErrorCode::kInternalError, wait_result.error().message())));
        }
        auto acquired = std::move(wait_result.value());
        if (acquired.has_value()) {
            bool is_shutdown = false;
            {
                SpinGuard lock(m_lock);
                is_shutdown = m_shutdown;
            }
            if (is_shutdown) {
                auto release_res = release(std::move(*acquired));
                if (!release_res.has_value()) {
                    RPC_LOG_DEBUG("[pool] [acquire] [post-shutdown-release-failed]",
                                  "error={}",
                                  release_res.error().message());
                }
                co_return RpcPoolAcquireResult(std::unexpected(
                    RpcError(RpcErrorCode::kConnectionClosed, "RPC connection pool shut down")));
            }
        }
        co_return std::move(acquired);
    }

    /**
     * @brief 归还连接租约
     * @param connection acquire返回的租约
     * @return 成功或无效租约错误
     *
     * @details broken连接不会继续复用；如果仍有waiter且未shutdown，会创建替代连接或复用可用槽位唤醒
     *          等待者。支持单逻辑连接并发租约复用。
     */
    std::expected<void, RpcError> release(RpcPooledConnection connection) {
        if (!connection.valid()) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "RPC pooled connection is invalid"));
        }
        const uint64_t conn_id = connection.id();
        const bool is_broken = connection.broken();
        connection.m_valid = false;

        std::vector<std::pair<std::shared_ptr<PoolWaiter>, RpcPooledConnection>> to_wake;
        {
            SpinGuard lock(m_lock);
            auto* bucket = find_bucket_mutable(connection.endpoint());
            if (bucket == nullptr) {
                return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                                "RPC pooled endpoint is unknown"));
            }

            return_lease_locked(*bucket, conn_id, is_broken);
            collect_wake_waiters_locked(*bucket, to_wake);
        }

        while (!to_wake.empty()) {
            auto batch = std::move(to_wake);
            to_wake.clear();
            for (auto& [waiter, lease] : batch) {
                const RpcEndpoint ep = lease.endpoint();
                const uint64_t lease_id = lease.id();
                if (!waiter->waiter.notify(RpcPoolAcquireResult(std::move(lease)))) {
                    RPC_LOG_DEBUG("[pool] [wake] [waiter-already-done]",
                                  "host={} port={}",
                                  ep.host,
                                  ep.port);
                    SpinGuard lock(m_lock);
                    if (auto* bucket = find_bucket_mutable(ep); bucket != nullptr) {
                        return_lease_locked(*bucket, lease_id, false);
                        collect_wake_waiters_locked(*bucket, to_wake);
                    }
                }
            }
        }
        return {};
    }

    /**
     * @brief 关闭连接池并唤醒所有waiter
     * @return 成功
     */
    std::expected<void, RpcError> shutdown() {
        std::vector<std::pair<std::shared_ptr<PoolWaiter>, RpcEndpoint>> to_wake;
        {
            SpinGuard lock(m_lock);
            if (m_shutdown) {
                return {};
            }
            m_shutdown = true;
            for (auto& bucket_pair : m_buckets) {
                auto& bucket = bucket_pair.second;
                for (auto& waiter : bucket.waiters) {
                    to_wake.emplace_back(std::move(waiter), bucket.endpoint);
                }
                bucket.waiters.clear();
                bucket.connections.clear();
                bucket.in_use = 0;
                bucket.total = 0;
            }
        }

        RpcError error(RpcErrorCode::kConnectionClosed, "RPC connection pool shut down");
        for (auto& [waiter, ep] : to_wake) {
            if (!waiter->waiter.notify(RpcPoolAcquireResult(std::unexpected(error)))) {
                RPC_LOG_DEBUG("[pool] [shutdown] [waiter-already-done]",
                              "host={} port={}",
                              ep.host,
                              ep.port);
            }
        }
        return {};
    }

    /// @brief 指定endpoint仍具剩余并发租约容量的健康连接数量
    /// @param endpoint 服务端点
    /// @return 对应的大小或数量
    size_t available_count(const RpcEndpoint& endpoint) const {
        SpinGuard lock(m_lock);
        const auto* bucket = find_bucket(endpoint);
        if (bucket == nullptr) {
            return 0;
        }
        size_t count = 0;
        for (const auto& conn : bucket->connections) {
            if (!conn.broken && conn.in_flight < m_config.max_in_flight_per_connection) {
                ++count;
            }
        }
        return count;
    }

    /// @brief 指定endpoint当前租出数量
    /// @param endpoint 服务端点
    /// @return 对应的大小或数量
    size_t in_use_count(const RpcEndpoint& endpoint) const {
        SpinGuard lock(m_lock);
        const auto* bucket = find_bucket(endpoint);
        return bucket == nullptr ? 0 : bucket->in_use;
    }

    /// @brief 指定endpoint等待者数量
    /// @param endpoint 服务端点
    /// @return 对应的大小或数量
    size_t waiter_count(const RpcEndpoint& endpoint) const {
        SpinGuard lock(m_lock);
        const auto* bucket = find_bucket(endpoint);
        return bucket == nullptr ? 0 : bucket->waiters.size();
    }

    /// @brief 指定endpoint总跟踪逻辑连接数
    /// @param endpoint 服务端点
    /// @return 指定端点跟踪的连接数量；端点不存在时为 0
    size_t total_tracked_connections(const RpcEndpoint& endpoint) const {
        SpinGuard lock(m_lock);
        const auto* bucket = find_bucket(endpoint);
        return bucket == nullptr ? 0 : bucket->total;
    }

private:
    static void spin_pause() noexcept {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
#endif
    }

    struct SpinGuard {
        std::atomic_flag& flag;
        explicit SpinGuard(std::atomic_flag& f) noexcept : flag(f) {
            while (flag.test_and_set(std::memory_order_acquire)) {
                spin_pause();
            }
        }
        ~SpinGuard() { flag.clear(std::memory_order_release); }
        SpinGuard(const SpinGuard&) = delete;
        SpinGuard& operator=(const SpinGuard&) = delete;
    };
    struct PoolWaiter {
        AsyncWaiter<RpcPoolAcquireResult> waiter;
    };

    struct LogicalConnection {
        uint64_t id = 0;
        size_t in_flight = 0;
        bool broken = false;
    };

    struct EndpointBucket {
        RpcEndpoint endpoint;
        std::deque<LogicalConnection> connections;
        std::deque<std::shared_ptr<PoolWaiter>> waiters;
        size_t in_use = 0;
        size_t total = 0;
    };

    struct EndpointHash {
        size_t operator()(const RpcEndpoint& endpoint) const noexcept {
            const size_t host_hash = std::hash<std::string>{}(endpoint.host);
            const size_t port_hash = std::hash<uint16_t>{}(endpoint.port);
            const size_t mixed_port =
                port_hash + 0x9e3779b97f4a7c15ULL + (host_hash << 6) + (host_hash >> 2);
            return host_hash ^ mixed_port;
        }
    };

    static RpcConnectionPoolConfig normalize(RpcConnectionPoolConfig config) {
        if (config.max_connections_per_endpoint == 0) {
            config.max_connections_per_endpoint = 1;
        }
        if (config.max_in_flight_per_connection == 0) {
            config.max_in_flight_per_connection = 1;
        }
        if (config.min_connections_per_endpoint > config.max_connections_per_endpoint) {
            config.min_connections_per_endpoint = config.max_connections_per_endpoint;
        }
        return config;
    }

    static bool is_valid_endpoint(const RpcEndpoint& endpoint) {
        return !endpoint.host.empty() && endpoint.port != 0;
    }

    EndpointBucket& bucket_for(const RpcEndpoint& endpoint) {
        if (m_last_bucket != nullptr && m_last_bucket->endpoint == endpoint) {
            return *m_last_bucket;
        }

        auto [it, inserted] = m_buckets.try_emplace(endpoint);
        if (inserted) {
            it->second.endpoint = endpoint;
        }
        m_last_bucket = &it->second;
        return it->second;
    }

    const EndpointBucket* find_bucket(const RpcEndpoint& endpoint) const {
        if (m_last_bucket != nullptr && m_last_bucket->endpoint == endpoint) {
            return m_last_bucket;
        }

        auto it = m_buckets.find(endpoint);
        if (it == m_buckets.end()) {
            return nullptr;
        }
        return &it->second;
    }

    EndpointBucket* find_bucket_mutable(const RpcEndpoint& endpoint) {
        if (m_last_bucket != nullptr && m_last_bucket->endpoint == endpoint) {
            return m_last_bucket;
        }

        auto it = m_buckets.find(endpoint);
        if (it == m_buckets.end()) {
            return nullptr;
        }
        m_last_bucket = &it->second;
        return &it->second;
    }

    std::optional<RpcPooledConnection> checkout_from_bucket(EndpointBucket& bucket) {
        for (auto& conn : bucket.connections) {
            if (!conn.broken && conn.in_flight == 0) {
                ++conn.in_flight;
                ++bucket.in_use;
                return RpcPooledConnection(bucket.endpoint, conn.id);
            }
        }
        if (bucket.total < m_config.max_connections_per_endpoint) {
            const uint64_t id = m_next_id++;
            bucket.connections.push_back(LogicalConnection{id, 1, false});
            ++bucket.total;
            ++bucket.in_use;
            return RpcPooledConnection(bucket.endpoint, id);
        }
        LogicalConnection* best = nullptr;
        for (auto& conn : bucket.connections) {
            if (!conn.broken && conn.in_flight < m_config.max_in_flight_per_connection) {
                if (best == nullptr || conn.in_flight < best->in_flight) {
                    best = &conn;
                }
            }
        }
        if (best != nullptr) {
            ++best->in_flight;
            ++bucket.in_use;
            return RpcPooledConnection(bucket.endpoint, best->id);
        }
        return std::nullopt;
    }

    RpcPoolAcquireResult try_acquire(const RpcEndpoint& endpoint) {
        if (!is_valid_endpoint(endpoint)) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "RPC endpoint is invalid"));
        }
        if (m_shutdown) {
            return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed,
                                            "RPC connection pool is shut down"));
        }

        auto& bucket = bucket_for(endpoint);
        if (auto lease = checkout_from_bucket(bucket); lease.has_value()) {
            return std::move(*lease);
        }
        return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                        "RPC connection pool is exhausted"));
    }

    void return_lease_locked(EndpointBucket& bucket, uint64_t conn_id, bool is_broken) {
        if (bucket.in_use > 0) {
            --bucket.in_use;
        }
        if (m_shutdown) {
            bucket.connections.clear();
            bucket.total = 0;
            return;
        }
        for (auto it = bucket.connections.begin(); it != bucket.connections.end(); ++it) {
            if (it->id != conn_id) {
                continue;
            }
            if (it->in_flight > 0) {
                --it->in_flight;
            }
            if (is_broken && !it->broken) {
                it->broken = true;
                if (bucket.total > 0) {
                    --bucket.total;
                }
            }
            if (it->broken && it->in_flight == 0) {
                bucket.connections.erase(it);
            }
            break;
        }
    }

    void collect_wake_waiters_locked(
        EndpointBucket& bucket,
        std::vector<std::pair<std::shared_ptr<PoolWaiter>, RpcPooledConnection>>& out) {
        while (!bucket.waiters.empty() && !m_shutdown) {
            auto lease = checkout_from_bucket(bucket);
            if (!lease.has_value()) {
                return;
            }
            auto waiter = std::move(bucket.waiters.front());
            bucket.waiters.pop_front();
            out.emplace_back(std::move(waiter), std::move(*lease));
        }
    }

    RpcConnectionPoolConfig m_config;
    mutable std::atomic_flag m_lock = ATOMIC_FLAG_INIT;
    std::unordered_map<RpcEndpoint, EndpointBucket, EndpointHash> m_buckets;
    EndpointBucket* m_last_bucket = nullptr;
    uint64_t m_next_id = 1;
    bool m_shutdown = false;
};

} // namespace galay::rpc

#endif // GALAY_RPC_CONNECTION_POOL_H
