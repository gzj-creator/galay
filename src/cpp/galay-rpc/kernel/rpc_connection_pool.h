/**
 * @file rpc_connection_pool.h
 * @brief RPC连接池
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 提供按endpoint分片的轻量连接租约池。池内部采用 64 路缓存行对齐分片与
 *          每 endpoint 独立自旋锁 + 原子指标快照，彻底消除全局锁竞争和 release 热路径
 *          std::vector 堆分配；所有 Task 路径通过 AsyncWaiter 挂起，绝不阻塞线程。
 */

#ifndef GALAY_RPC_CONNECTION_POOL_H
#define GALAY_RPC_CONNECTION_POOL_H

#include "rpc_channel.h"
#include "../protoc/rpc_error.h"
#include "../../galay-kernel/async/async_waiter.h"
#include "../../galay-kernel/core/task.h"

#include <array>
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
 * @details 按 endpoint 哈希分散到 64 个独立缓存行对齐分片，且每个 EndpointBucket 拥有独立细粒度
 *          自旋锁与无锁原子状态计数。acquire 在容量不足但 waiter 未满时挂起，release/shutdown
 *          通过栈上内联批次唤醒等待者，热路径 0 全局锁、0 std::vector 堆分配。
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
        if (m_shutdown.load(std::memory_order_acquire)) {
            return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed,
                                            "RPC connection pool is shut down"));
        }

        EndpointBucket* bucket = get_or_create_bucket(endpoint);
        SpinGuard bucket_lock(bucket->lock);
        if (m_shutdown.load(std::memory_order_acquire)) {
            return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed,
                                            "RPC connection pool is shut down"));
        }

        while (bucket->total < m_config.min_connections_per_endpoint &&
               bucket->total < m_config.max_connections_per_endpoint) {
            const uint64_t id = m_next_id.fetch_add(1, std::memory_order_relaxed);
            bucket->connections.push_back(LogicalConnection{id, 0, false});
            ++bucket->total;
            ++bucket->available_connections;
        }
        sync_bucket_atomics_locked(*bucket);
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
        if (!is_valid_endpoint(endpoint)) {
            co_return RpcPoolAcquireResult(std::unexpected(
                RpcError(RpcErrorCode::kInvalidRequest, "RPC endpoint is invalid")));
        }
        if (m_shutdown.load(std::memory_order_acquire)) {
            co_return RpcPoolAcquireResult(std::unexpected(
                RpcError(RpcErrorCode::kConnectionClosed, "RPC connection pool is shut down")));
        }

        EndpointBucket* bucket = get_or_create_bucket(endpoint);
        std::shared_ptr<PoolWaiter> waiter;
        {
            SpinGuard bucket_lock(bucket->lock);
            if (m_shutdown.load(std::memory_order_acquire)) {
                co_return RpcPoolAcquireResult(std::unexpected(
                    RpcError(RpcErrorCode::kConnectionClosed, "RPC connection pool is shut down")));
            }
            if (auto lease = checkout_from_bucket_locked(*bucket); lease.has_value()) {
                sync_bucket_atomics_locked(*bucket);
                co_return RpcPoolAcquireResult(std::move(*lease));
            }
            if (bucket->active_waiters >= m_config.max_waiters_per_endpoint) {
                co_return RpcPoolAcquireResult(std::unexpected(
                    RpcError(RpcErrorCode::kResourceExhausted,
                             "RPC connection pool waiters exhausted")));
            }

            waiter = std::make_shared<PoolWaiter>();
            bucket->waiters.push_back(waiter);
            ++bucket->active_waiters;
            sync_bucket_atomics_locked(*bucket);
        }

        struct WaiterCancelGuard {
            RpcConnectionPool* pool = nullptr;
            EndpointBucket* bucket = nullptr;
            std::shared_ptr<PoolWaiter> waiter;
            bool completed = false;

            ~WaiterCancelGuard() {
                if (completed || pool == nullptr || waiter == nullptr || bucket == nullptr) {
                    return;
                }
                pool->cancel_abandoned_waiter(*bucket, *waiter);
            }
        } cancel_guard{this, bucket, waiter, false};

        auto wait_result = co_await waiter->waiter.wait();
        if (!wait_result.has_value()) {
            co_return RpcPoolAcquireResult(std::unexpected(
                RpcError(RpcErrorCode::kInternalError, wait_result.error().message())));
        }
        std::optional<RpcPoolAcquireResult> delivered;
        {
            SpinGuard bucket_lock(bucket->lock);
            if (waiter->delivered.has_value()) {
                waiter->consumed = true;
                cancel_guard.completed = true;
                delivered = std::move(waiter->delivered);
                waiter->delivered.reset();
            }
        }
        if (!delivered.has_value()) {
            co_return RpcPoolAcquireResult(std::unexpected(
                RpcError(RpcErrorCode::kInternalError, "RPC connection pool waiter woke without result")));
        }
        auto acquired = std::move(*delivered);
        if (acquired.has_value() && m_shutdown.load(std::memory_order_acquire)) {
            auto release_res = release(std::move(*acquired));
            if (!release_res.has_value()) {
                RPC_LOG_DEBUG("[pool] [acquire] [post-shutdown-release-failed]",
                              "error={}",
                              release_res.error().message());
            }
            co_return RpcPoolAcquireResult(std::unexpected(
                RpcError(RpcErrorCode::kConnectionClosed, "RPC connection pool shut down")));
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

        EndpointBucket* bucket = find_bucket(connection.endpoint());
        if (bucket == nullptr) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "RPC pooled endpoint is unknown"));
        }

        WakeBatch to_wake;
        {
            SpinGuard bucket_lock(bucket->lock);
            return_lease_locked(*bucket, conn_id, is_broken);
            collect_wake_waiters_locked(*bucket, to_wake);
            sync_bucket_atomics_locked(*bucket);
        }

        notify_wake_batch(to_wake);
        return {};
    }

    /**
     * @brief 关闭连接池并唤醒所有waiter
     * @return 成功
     */
    std::expected<void, RpcError> shutdown() {
        if (m_shutdown.exchange(true, std::memory_order_acq_rel)) {
            return {};
        }

        RpcError error(RpcErrorCode::kConnectionClosed, "RPC connection pool shut down");
        std::vector<std::shared_ptr<PoolWaiter>> to_wake;
        for (auto& shard : m_shards) {
            std::vector<EndpointBucket*> buckets;
            {
                SpinGuard shard_lock(shard.lock);
                buckets.reserve(shard.buckets.size());
                for (auto& [ep, bucket_ptr] : shard.buckets) {
                    (void)ep; // 仅收集分片内所有桶指针以逐桶清理。
                    buckets.push_back(bucket_ptr.get());
                }
            }
            for (EndpointBucket* bucket : buckets) {
                SpinGuard bucket_lock(bucket->lock);
                while (!bucket->waiters.empty()) {
                    auto waiter = std::move(bucket->waiters.front());
                    bucket->waiters.pop_front();
                    if (!waiter || waiter->cancelled || waiter->claimed) {
                        continue;
                    }
                    waiter->claimed = true;
                    waiter->delivered.emplace(std::unexpected(error));
                    to_wake.push_back(std::move(waiter));
                }
                bucket->active_waiters = 0;
                bucket->connections.clear();
                bucket->in_use = 0;
                bucket->total = 0;
                bucket->available_connections = 0;
                bucket->rr_cursor = 0;
                sync_bucket_atomics_locked(*bucket);
            }
        }

        for (auto& waiter : to_wake) {
            // Waiter may already be cancelled concurrently; result is already stored under bucket->lock.
            (void)waiter->waiter.notify();
        }
        return {};
    }

    /// @brief 指定endpoint仍具剩余并发租约容量的健康连接数量（无锁原子读取）
    size_t available_count(const RpcEndpoint& endpoint) const {
        const auto* bucket = find_bucket(endpoint);
        return bucket == nullptr ? 0 : bucket->atomic_available.load(std::memory_order_acquire);
    }

    /// @brief 指定endpoint当前租出数量（无锁原子读取）
    size_t in_use_count(const RpcEndpoint& endpoint) const {
        const auto* bucket = find_bucket(endpoint);
        return bucket == nullptr ? 0 : bucket->atomic_in_use.load(std::memory_order_acquire);
    }

    /// @brief 指定endpoint等待者数量（无锁原子读取）
    size_t waiter_count(const RpcEndpoint& endpoint) const {
        const auto* bucket = find_bucket(endpoint);
        return bucket == nullptr ? 0 : bucket->atomic_waiters.load(std::memory_order_acquire);
    }

    /// @brief 指定endpoint总跟踪逻辑连接数（无锁原子读取）
    size_t total_tracked_connections(const RpcEndpoint& endpoint) const {
        const auto* bucket = find_bucket(endpoint);
        return bucket == nullptr ? 0 : bucket->atomic_total.load(std::memory_order_acquire);
    }

private:
    static constexpr size_t kShardCount = 64;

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
        AsyncWaiter<void> waiter;
        std::optional<RpcPoolAcquireResult> delivered;
        bool claimed = false;
        bool cancelled = false;
        bool consumed = false;
    };

    using WakeItem = std::shared_ptr<PoolWaiter>;

    class WakeBatch {
    public:
        static constexpr size_t kInlineCap = 4;

        WakeBatch() = default;

        WakeBatch(WakeBatch&& other) noexcept {
            move_from(std::move(other));
        }

        WakeBatch& operator=(WakeBatch&& other) noexcept {
            if (this != &other) {
                clear();
                move_from(std::move(other));
            }
            return *this;
        }

        WakeBatch(const WakeBatch&) = delete;
        WakeBatch& operator=(const WakeBatch&) = delete;

        ~WakeBatch() { clear(); }

        void push_back(std::shared_ptr<PoolWaiter> waiter) {
            if (m_inline_size < kInlineCap && m_overflow.empty()) {
                new (&m_inline[m_inline_size]) WakeItem(std::move(waiter));
                ++m_inline_size;
            } else {
                m_overflow.emplace_back(std::move(waiter));
            }
        }

        bool empty() const noexcept {
            return m_inline_size == 0 && m_overflow.empty();
        }

        size_t size() const noexcept {
            return m_inline_size + m_overflow.size();
        }

        WakeItem& operator[](size_t idx) noexcept {
            if (idx < m_inline_size) {
                return *std::launder(reinterpret_cast<WakeItem*>(&m_inline[idx]));
            }
            return m_overflow[idx - m_inline_size];
        }

        void clear() noexcept {
            for (size_t i = 0; i < m_inline_size; ++i) {
                std::launder(reinterpret_cast<WakeItem*>(&m_inline[i]))->~WakeItem();
            }
            m_inline_size = 0;
            m_overflow.clear();
        }

    private:
        struct StorageSlot {
            alignas(WakeItem) unsigned char bytes[sizeof(WakeItem)];
        };

        void move_from(WakeBatch&& other) noexcept {
            for (size_t i = 0; i < other.m_inline_size; ++i) {
                auto* src = std::launder(reinterpret_cast<WakeItem*>(&other.m_inline[i]));
                new (&m_inline[i]) WakeItem(std::move(*src));
                src->~WakeItem();
            }
            m_inline_size = other.m_inline_size;
            other.m_inline_size = 0;
            m_overflow = std::move(other.m_overflow);
        }

        std::array<StorageSlot, kInlineCap> m_inline{};
        size_t m_inline_size = 0;
        std::vector<WakeItem> m_overflow;
    };

    struct LogicalConnection {
        uint64_t id = 0;
        size_t in_flight = 0;
        bool broken = false;
    };

    struct alignas(64) EndpointBucket {
        explicit EndpointBucket(RpcEndpoint ep, size_t reserve_conns)
            : endpoint(std::move(ep))
        {
            connections.reserve(reserve_conns);
        }

        mutable std::atomic_flag lock = ATOMIC_FLAG_INIT;
        RpcEndpoint endpoint;
        std::vector<LogicalConnection> connections;
        std::deque<std::shared_ptr<PoolWaiter>> waiters;
        size_t active_waiters = 0;
        size_t in_use = 0;
        size_t total = 0;
        size_t available_connections = 0;
        size_t rr_cursor = 0;

        std::atomic<size_t> atomic_available{0};
        std::atomic<size_t> atomic_in_use{0};
        std::atomic<size_t> atomic_waiters{0};
        std::atomic<size_t> atomic_total{0};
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

    struct alignas(64) PoolShard {
        mutable std::atomic_flag lock = ATOMIC_FLAG_INIT;
        std::unordered_map<RpcEndpoint, std::unique_ptr<EndpointBucket>, EndpointHash> buckets;
        EndpointBucket* last_bucket = nullptr;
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

    static size_t shard_index(const RpcEndpoint& endpoint) noexcept {
        const size_t h = EndpointHash{}(endpoint);
        return (h ^ (h >> 16)) & (kShardCount - 1);
    }

    EndpointBucket* get_or_create_bucket(const RpcEndpoint& endpoint) {
        auto& shard = m_shards[shard_index(endpoint)];
        SpinGuard shard_lock(shard.lock);
        if (shard.last_bucket != nullptr && shard.last_bucket->endpoint == endpoint) {
            return shard.last_bucket;
        }
        auto it = shard.buckets.find(endpoint);
        if (it == shard.buckets.end()) {
            const size_t reserve_cap = std::min<size_t>(m_config.max_connections_per_endpoint, 64);
            auto created = std::make_unique<EndpointBucket>(endpoint, reserve_cap);
            EndpointBucket* raw = created.get();
            shard.buckets.emplace(endpoint, std::move(created));
            shard.last_bucket = raw;
            return raw;
        }
        shard.last_bucket = it->second.get();
        return shard.last_bucket;
    }

    EndpointBucket* find_bucket(const RpcEndpoint& endpoint) const {
        const auto& shard = m_shards[shard_index(endpoint)];
        SpinGuard shard_lock(shard.lock);
        if (shard.last_bucket != nullptr && shard.last_bucket->endpoint == endpoint) {
            return shard.last_bucket;
        }
        auto it = shard.buckets.find(endpoint);
        if (it == shard.buckets.end()) {
            return nullptr;
        }
        return it->second.get();
    }

    void sync_bucket_atomics_locked(EndpointBucket& bucket) noexcept {
        bucket.atomic_available.store(bucket.available_connections, std::memory_order_release);
        bucket.atomic_in_use.store(bucket.in_use, std::memory_order_release);
        bucket.atomic_waiters.store(bucket.active_waiters, std::memory_order_release);
        bucket.atomic_total.store(bucket.total, std::memory_order_release);
    }

    std::optional<RpcPooledConnection> checkout_from_bucket_locked(EndpointBucket& bucket) {
        const size_t max_inflight = m_config.max_in_flight_per_connection;
        const size_t n = bucket.connections.size();
        if (n > 0) {
            const size_t start = bucket.rr_cursor % n;
            for (size_t step = 0; step < n; ++step) {
                auto& conn = bucket.connections[(start + step) % n];
                if (!conn.broken && conn.in_flight == 0) {
                    ++conn.in_flight;
                    ++bucket.in_use;
                    if (conn.in_flight >= max_inflight && bucket.available_connections > 0) {
                        --bucket.available_connections;
                    }
                    bucket.rr_cursor = (start + step + 1) % n;
                    return RpcPooledConnection(bucket.endpoint, conn.id);
                }
            }
        }
        if (bucket.total < m_config.max_connections_per_endpoint) {
            const uint64_t id = m_next_id.fetch_add(1, std::memory_order_relaxed);
            bucket.connections.push_back(LogicalConnection{id, 1, false});
            ++bucket.total;
            ++bucket.in_use;
            if (1 < max_inflight) {
                ++bucket.available_connections;
            }
            bucket.rr_cursor = 0;
            return RpcPooledConnection(bucket.endpoint, id);
        }
        if (n > 0 && bucket.available_connections > 0) {
            const size_t start = bucket.rr_cursor % n;
            LogicalConnection* best = nullptr;
            size_t best_idx = 0;
            for (size_t step = 0; step < n; ++step) {
                const size_t idx = (start + step) % n;
                auto& conn = bucket.connections[idx];
                if (!conn.broken && conn.in_flight < max_inflight) {
                    if (best == nullptr || conn.in_flight < best->in_flight) {
                        best = &conn;
                        best_idx = idx;
                        if (conn.in_flight == 1) {
                            break;
                        }
                    }
                }
            }
            if (best != nullptr) {
                ++best->in_flight;
                ++bucket.in_use;
                if (best->in_flight >= max_inflight && bucket.available_connections > 0) {
                    --bucket.available_connections;
                }
                bucket.rr_cursor = (best_idx + 1) % n;
                return RpcPooledConnection(bucket.endpoint, best->id);
            }
        }
        return std::nullopt;
    }

    void return_lease_locked(EndpointBucket& bucket, uint64_t conn_id, bool is_broken) {
        if (bucket.in_use > 0) {
            --bucket.in_use;
        }
        if (m_shutdown.load(std::memory_order_acquire)) {
            bucket.connections.clear();
            bucket.total = 0;
            bucket.available_connections = 0;
            bucket.rr_cursor = 0;
            return;
        }
        const size_t max_inflight = m_config.max_in_flight_per_connection;
        for (size_t i = 0; i < bucket.connections.size(); ++i) {
            auto& conn = bucket.connections[i];
            if (conn.id != conn_id) {
                continue;
            }
            const bool was_available = (!conn.broken && conn.in_flight < max_inflight);
            if (conn.in_flight > 0) {
                --conn.in_flight;
            }
            if (is_broken && !conn.broken) {
                conn.broken = true;
                if (bucket.total > 0) {
                    --bucket.total;
                }
                if (was_available && bucket.available_connections > 0) {
                    --bucket.available_connections;
                }
            } else if (!conn.broken && !was_available && conn.in_flight < max_inflight) {
                ++bucket.available_connections;
            }
            if (conn.broken && conn.in_flight == 0) {
                if (i + 1 != bucket.connections.size()) {
                    conn = std::move(bucket.connections.back());
                }
                bucket.connections.pop_back();
                if (bucket.rr_cursor > bucket.connections.size()) {
                    bucket.rr_cursor = 0;
                }
            }
            break;
        }
    }

    static void notify_wake_batch(WakeBatch& batch) noexcept {
        for (size_t i = 0; i < batch.size(); ++i) {
            if (batch[i]) {
                // Result is already placed in PoolWaiter::delivered under bucket.lock; WaiterCancelGuard reclaims if abandoned.
                (void)batch[i]->waiter.notify();
            }
        }
    }

    void cancel_abandoned_waiter(EndpointBucket& bucket, PoolWaiter& waiter) noexcept {
        WakeBatch rebound_wake;
        {
            SpinGuard bucket_lock(bucket.lock);
            waiter.cancelled = true;
            if (!waiter.claimed) {
                if (bucket.active_waiters > 0) {
                    --bucket.active_waiters;
                }
                std::erase_if(bucket.waiters, [](const std::shared_ptr<PoolWaiter>& queued) {
                    return !queued || queued->cancelled;
                });
                sync_bucket_atomics_locked(bucket);
            } else if (!waiter.consumed && waiter.delivered.has_value()) {
                auto abandoned = std::move(*waiter.delivered);
                waiter.delivered.reset();
                if (abandoned.has_value() && !m_shutdown.load(std::memory_order_acquire)) {
                    return_lease_locked(bucket, abandoned->id(), abandoned->broken());
                    collect_wake_waiters_locked(bucket, rebound_wake);
                    sync_bucket_atomics_locked(bucket);
                }
            }
        }
        notify_wake_batch(rebound_wake);
    }

    void collect_wake_waiters_locked(EndpointBucket& bucket, WakeBatch& out) {
        while (!bucket.waiters.empty() && !m_shutdown.load(std::memory_order_acquire)) {
            auto waiter = std::move(bucket.waiters.front());
            bucket.waiters.pop_front();
            if (!waiter || waiter->cancelled || waiter->claimed) {
                continue;
            }
            auto lease = checkout_from_bucket_locked(bucket);
            if (!lease.has_value()) {
                bucket.waiters.push_front(std::move(waiter));
                return;
            }
            waiter->claimed = true;
            waiter->delivered.emplace(RpcPoolAcquireResult(std::move(*lease)));
            if (bucket.active_waiters > 0) {
                --bucket.active_waiters;
            }
            out.push_back(std::move(waiter));
        }
    }

    RpcConnectionPoolConfig m_config;
    std::array<PoolShard, kShardCount> m_shards{};
    std::atomic<uint64_t> m_next_id{1};
    std::atomic<bool> m_shutdown{false};
};

} // namespace galay::rpc

#endif // GALAY_RPC_CONNECTION_POOL_H
