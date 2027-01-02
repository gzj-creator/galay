/**
 * @file rpc_managed_client.h
 * @brief RPC托管客户端
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 提供服务发现快照、round-robin端点选择、连接池租约和一元调用封装。
 *          支持跨多 IO 调度器并发共享同一实例；内部状态采用无锁自旋保护，协程路径不阻塞线程。
 */

#ifndef GALAY_RPC_MANAGED_CLIENT_H
#define GALAY_RPC_MANAGED_CLIENT_H

#include "rpc_call.h"
#include "rpc_client.h"
#include "rpc_connection_pool.h"
#include "rpc_policy.h"
#include "../details/rpc_spin_guard.h"
#include "../protoc/rpc_error.h"
#include "../../galay-kernel/core/runtime.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace galay::rpc
{

using RpcEndpointList = std::vector<RpcEndpoint>;
using RpcManagedCallResult = RpcCallResult;

/**
 * @brief 静态服务发现快照
 *
 * @details 用于本地配置和测试的无外部依赖发现实现。调用方可按服务名设置
 *          endpoint列表，resolve返回当前快照副本。
 */
class RpcStaticDiscovery {
public:
    /// @brief 设置服务endpoint快照
    /// @param service 服务名称
    /// @param endpoints 端点集合
    /// @return 无返回值
    void set(std::string service, RpcEndpointList endpoints) {
        m_services[std::move(service)] = std::move(endpoints);
    }

    /// @brief 解析服务endpoint快照
    /// @param service 服务名称
    /// @return 成功时返回 RpcEndpointList，失败时返回 RpcError 错误
    std::expected<RpcEndpointList, RpcError> resolve(const std::string& service) const {
        auto it = m_services.find(service);
        if (it == m_services.end() || it->second.empty()) {
            return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                            "RPC service has no discovered endpoints"));
        }
        return it->second;
    }

private:
    std::unordered_map<std::string, RpcEndpointList> m_services;
};

/**
 * @brief 托管客户端配置
 */
struct RpcManagedClientConfig {
    RpcConnectionPoolConfig pool = [] {
        RpcConnectionPoolConfig cfg;
        cfg.max_in_flight_per_connection = 64;
        return cfg;
    }();                           ///< endpoint连接池配置（默认单连接多路复用64并发）
    RpcClientConfig client;        ///< 底层复用的RpcClient配置
    RpcRetryPolicy retry;          ///< 调用重试策略，默认不重试
    RpcGovernancePolicy governance;  ///< 限流和熔断策略，默认关闭
    std::chrono::milliseconds unavailable_cooldown{1000};  ///< 失败endpoint冷却恢复窗口
};

/**
 * @brief RPC托管客户端
 *
 * @details Discovery类型只需提供
 *          `std::expected<std::vector<RpcEndpoint>, RpcError> resolve(const std::string&)`。
 *          call()在Task路径中只通过AsyncWaiter和现有RpcClient I/O挂起，不使用阻塞锁。
 */
template<typename Discovery = RpcStaticDiscovery>
class RpcManagedClientImpl {
public:
    explicit RpcManagedClientImpl(Discovery& discovery, RpcManagedClientConfig config = {})
        : m_discovery(&discovery)
        , m_config(std::move(config))
        , m_pool(m_config.pool)
        , m_governance(m_config.governance)
    {
    }

    ~RpcManagedClientImpl() {
        drain_pooled_clients_detached();
    }

    RpcManagedClientImpl(const RpcManagedClientImpl&) = delete;
    RpcManagedClientImpl& operator=(const RpcManagedClientImpl&) = delete;
    RpcManagedClientImpl(RpcManagedClientImpl&&) = delete;
    RpcManagedClientImpl& operator=(RpcManagedClientImpl&&) = delete;

    /**
     * @brief 刷新并缓存服务发现快照
     * @param service 服务名
     * @return endpoint快照或发现错误
     */
    std::expected<RpcEndpointList, RpcError> refresh(const std::string& service) {
        if constexpr (requires(Discovery& d, const std::string& s) { d.resolve(s); }) {
            auto endpoints = m_discovery->resolve(service);
            if (!endpoints.has_value()) {
                return std::unexpected(endpoints.error());
            }
            return apply_refreshed_endpoints(service, std::move(endpoints.value()));
        } else if constexpr (requires(Discovery& d, const std::string& s) { d.resolve_infos(s); }) {
            auto infos = m_discovery->resolve_infos(service);
            if (!infos.has_value()) {
                return std::unexpected(infos.error());
            }
            return apply_refreshed_endpoints(service, infos_to_endpoint_list(*infos));
        } else {
            auto infos = m_discovery->discover(service);
            if (!infos.has_value()) {
                return std::unexpected(infos.error());
            }
            return apply_refreshed_endpoints(service, infos_to_endpoint_list(*infos));
        }
    }

    /**
     * @brief 异步刷新并缓存服务发现快照（协程路径优先使用，避免阻塞 IOScheduler）
     */
    Task<std::expected<RpcEndpointList, RpcError>> refresh_async(std::string service) {
        if constexpr (requires(Discovery& d, std::string s) { d.resolve_async(std::move(s)); }) {
            auto async_res = co_await m_discovery->resolve_async(service);
            if (!async_res.has_value()) {
                co_return std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, async_res.error().message()));
            }
            if (!async_res->has_value()) {
                co_return std::unexpected(async_res->error());
            }
            co_return apply_refreshed_endpoints(service, std::move(async_res->value()));
        } else if constexpr (requires(Discovery& d, std::string s) { d.resolve_infos_async(std::move(s)); }) {
            auto async_res = co_await m_discovery->resolve_infos_async(service);
            if (!async_res.has_value()) {
                co_return std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, async_res.error().message()));
            }
            if (!async_res->has_value()) {
                co_return std::unexpected(async_res->error());
            }
            co_return apply_refreshed_endpoints(service, infos_to_endpoint_list(async_res->value()));
        } else if constexpr (requires(Discovery& d, std::string s) { d.discover_async(std::move(s)); }) {
            auto async_res = co_await m_discovery->discover_async(service);
            if (!async_res.has_value()) {
                co_return std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, async_res.error().message()));
            }
            if (!async_res->has_value()) {
                co_return std::unexpected(async_res->error());
            }
            co_return apply_refreshed_endpoints(service, infos_to_endpoint_list(async_res->value()));
        } else {
            co_return refresh(service);
        }
    }

    /**
     * @brief 按round-robin选择下一个可用endpoint
     * @param service 服务名
     * @return endpoint或UNAVAILABLE
     */
    std::expected<RpcEndpoint, RpcError> select_endpoint(const std::string& service) {
        if (auto cached = try_select_cached_endpoint_with_count(service); cached.has_value()) {
            return std::move(cached->endpoint);
        }
        auto refreshed = refresh(service);
        if (!refreshed.has_value()) {
            return std::unexpected(refreshed.error());
        }
        if (refreshed->empty()) {
            return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                            "RPC service has no endpoints"));
        }
        if (auto cached = try_select_cached_endpoint_with_count(service); cached.has_value()) {
            return std::move(cached->endpoint);
        }
        return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                        "RPC service has no allowed endpoints"));
    }

    /**
     * @brief 标记endpoint暂不可用
     * @param endpoint 失败endpoint
     * @return 无返回值
     */
    void mark_endpoint_unavailable(const RpcEndpoint& endpoint) {
        const auto cooldown = m_config.unavailable_cooldown.count() > 0
            ? m_config.unavailable_cooldown
            : std::chrono::milliseconds(1000);
        const auto until = detail::saturating_add_time_point(
            std::chrono::steady_clock::now(), cooldown);
        StateSpinGuard lock(m_state_lock);
        m_unavailable_endpoints[endpoint] = until;
        m_unavailable_count.store(m_unavailable_endpoints.size(), std::memory_order_release);
    }

    /**
     * @brief 清除endpoint不可用标记
     * @param endpoint endpoint
     * @return 无返回值
     */
    void mark_endpoint_available(const RpcEndpoint& endpoint) {
        if (m_unavailable_count.load(std::memory_order_acquire) == 0) {
            return;
        }
        StateSpinGuard lock(m_state_lock);
        if (m_unavailable_endpoints.erase(endpoint) > 0) {
            m_unavailable_count.store(m_unavailable_endpoints.size(), std::memory_order_release);
        }
    }

    /**
     * @brief 托管一元RPC调用
     * @param service 服务名
     * @param method 方法名
     * @param payload payload指针，可为空
     * @param payload_len payload长度
     * @param options 调用选项
     * @return RPC响应或错误
     */
    Task<RpcManagedCallResult> call(std::string_view service,
                                    std::string_view method,
                                    const char* payload,
                                    size_t payload_len,
                                    const RpcCallOptions& options = {}) {
        detail::RpcSmallWireFrame frame;
        auto encode_res = frame.encode(
            0, RpcCallMode::UNARY, true, service, method, options.metadata(), payload, payload_len);
        if (!encode_res.has_value()) {
            return make_managed_error_call(std::move(encode_res.error()));
        }
        return execute_managed_call(std::move(frame), options);
    }

    /// @brief 字符串视图payload一元调用
    /// @param service 服务名称
    /// @param method 方法名称
    /// @param payload 消息负载
    /// @param options 操作选项
    /// @return 协程任务，完成后返回 RpcManagedCallResult 结果
    Task<RpcManagedCallResult> call(std::string_view service,
                                    std::string_view method,
                                    std::string_view payload,
                                    const RpcCallOptions& options = {}) {
        return call(service, method, payload.data(), payload.size(), options);
    }

    /// @brief 无payload一元调用
    /// @param service 服务名称
    /// @param method 方法名称
    /// @return 协程任务，完成后返回 RpcManagedCallResult 结果
    Task<RpcManagedCallResult> call(std::string_view service,
                                    std::string_view method) {
        return call(service, method, nullptr, 0, RpcCallOptions{});
    }

    /// @brief 无payload一元调用（带调用选项）
    /// @param service 服务名称
    /// @param method 方法名称
    /// @param options 操作选项
    /// @return 协程任务，完成后返回 RpcManagedCallResult 结果
    Task<RpcManagedCallResult> call(std::string_view service,
                                    std::string_view method,
                                    const RpcCallOptions& options) {
        return call(service, method, nullptr, 0, options);
    }

    /// @brief 关闭连接池并唤醒等待者；若在运行时上下文中，异步排空并关闭已缓存的复用连接
    /// @return 成功时返回空值，失败时返回 RpcError 错误
    std::expected<void, RpcError> shutdown() {
        {
            StateSpinGuard lock(m_state_lock);
            m_closed.store(true, std::memory_order_release);
            m_services_epoch.fetch_add(1, std::memory_order_release);
        }
        clear_service_cache_shards();
        auto pool_result = m_pool.shutdown();
        drain_pooled_clients_detached();
        return pool_result;
    }

    /// @brief 异步关闭连接池并等待所有缓存的 RpcClient 连接关闭完成
    /// @return 成功时返回空值，失败时返回首个关闭错误
    Task<std::expected<void, RpcError>> close_async() {
        {
            StateSpinGuard lock(m_state_lock);
            m_closed.store(true, std::memory_order_release);
            m_services_epoch.fetch_add(1, std::memory_order_release);
        }
        clear_service_cache_shards();
        std::vector<std::pair<uint64_t, std::shared_ptr<ClientEntry>>> entries;
        for (auto& shard : m_client_shards) {
            StateSpinGuard shard_lock(shard.lock);
            for (auto& kv : shard.clients) {
                entries.emplace_back(kv.first, std::move(kv.second));
            }
            shard.clients.clear();
        }
        auto pool_result = m_pool.shutdown();
        std::optional<RpcError> first_error;
        if (!pool_result.has_value()) {
            first_error = pool_result.error();
        }

        RpcError closed_err(RpcErrorCode::kConnectionClosed, "RPC managed client closed");
        for (auto& entry_pair : entries) {
            const uint64_t lease_id = entry_pair.first;
            auto& entry = entry_pair.second;
            if (!entry) {
                continue;
            }
            std::vector<std::shared_ptr<ConnectWaiter>> connect_waiters;
            std::shared_ptr<AsyncWaiter<void>> done_waiter;
            bool should_close = false;
            {
                StateSpinGuard shard_lock(client_shard(lease_id).lock);
                entry->closing = true;
                connect_waiters = std::move(entry->connect_waiters);
                entry->connect_waiters.clear();
                if (!entry->close_claimed) {
                    entry->close_claimed = true;
                    should_close = true;
                    if (entry->connecting) {
                        done_waiter = std::make_shared<AsyncWaiter<void>>();
                        entry->connect_done_waiters.push_back(done_waiter);
                    }
                }
            }
            notify_connect_waiters(connect_waiters, std::unexpected(closed_err));
            if (!should_close) {
                continue;
            }
            if (done_waiter) {
                auto wait_res = co_await done_waiter->wait();
                if (!wait_res.has_value() && !first_error.has_value()) {
                    first_error.emplace(
                        RpcError::from(wait_res.error(), RpcErrorCode::kInternalError));
                }
            }
            if (!entry->client) {
                continue;
            }
            auto close_result = co_await entry->client->close();
            if (!close_result.has_value()) {
                if (!first_error.has_value()) {
                    first_error.emplace(RpcErrorCode::kInternalError, close_result.error().message());
                }
            } else if (!close_result->has_value() && close_result->error().code() != kClosed) {
                if (!first_error.has_value()) {
                    first_error.emplace(RpcError::from(close_result->error(), RpcErrorCode::kConnectionClosed));
                }
            }
        }
        if (first_error.has_value()) {
            co_return std::unexpected(std::move(*first_error));
        }
        co_return std::expected<void, RpcError>{};
    }

    /// @brief 暴露连接池统计，供测试和诊断使用
    /// @return const RpcConnectionPool& 只读引用
    const RpcConnectionPool& pool() const { return m_pool; }

    /// @brief 当前缓存的活跃连接数量（用于测试和诊断）
    size_t pooled_client_count() const noexcept {
        size_t total = 0;
        for (const auto& shard : m_client_shards) {
            StateSpinGuard shard_lock(shard.lock);
            total += shard.clients.size();
        }
        return total;
    }

private:
    using StateSpinGuard = detail::SpinGuard;

    static constexpr size_t kClientShardCount = 64;
    static constexpr size_t kServiceCacheShardCount = 64;

    static Task<RpcManagedCallResult> make_managed_error_call(RpcError err) {
        co_return RpcManagedCallResult(std::unexpected(std::move(err)));
    }

    struct TransparentStringHash {
        using is_transparent = void;
        size_t operator()(std::string_view sv) const noexcept {
            return std::hash<std::string_view>{}(sv);
        }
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

    struct ServiceSnapshot {
        explicit ServiceSnapshot(RpcEndpointList eps)
            : endpoints(std::move(eps))
        {
        }

        const RpcEndpointList endpoints;
        std::atomic<size_t> next_index{0};
    };

    struct CachedEndpointSelection {
        RpcEndpoint endpoint;
        size_t endpoint_count = 0;
    };

    struct alignas(64) ServiceCacheShard {
        mutable std::atomic_flag lock = ATOMIC_FLAG_INIT;
        uint64_t epoch = 0;
        std::string service;
        std::shared_ptr<ServiceSnapshot> snapshot;
    };

    static size_t current_service_cache_shard() noexcept {
        static std::atomic<size_t> s_next_shard{0};
        thread_local const size_t tl_shard =
            s_next_shard.fetch_add(1, std::memory_order_relaxed) & (kServiceCacheShardCount - 1);
        return tl_shard;
    }

    using ConnectWaiter = AsyncWaiter<std::expected<void, RpcError>>;

    struct ClientEntry {
        std::shared_ptr<RpcClient> client;
        galay::kernel::Scheduler* owner_scheduler = nullptr;
        std::vector<std::shared_ptr<ConnectWaiter>> connect_waiters;
        std::vector<std::shared_ptr<AsyncWaiter<void>>> connect_done_waiters;
        bool connecting = false;
        bool closing = false;
        bool close_claimed = false;
    };

    struct alignas(64) ClientShard {
        mutable std::atomic_flag lock = ATOMIC_FLAG_INIT;
        std::unordered_map<uint64_t, std::shared_ptr<ClientEntry>> clients;
    };

    ClientShard& client_shard(uint64_t lease_id) noexcept {
        return m_client_shards[static_cast<size_t>(lease_id % kClientShardCount)];
    }

    const ClientShard& client_shard(uint64_t lease_id) const noexcept {
        return m_client_shards[static_cast<size_t>(lease_id % kClientShardCount)];
    }

    void clear_service_cache_shards() noexcept {
        for (auto& shard : m_service_cache) {
            StateSpinGuard cache_lock(shard.lock);
            shard.epoch = 0;
            shard.service.clear();
            shard.snapshot.reset();
        }
    }

    struct DetachedCloseItem {
        uint64_t lease_id = 0;
        galay::kernel::Scheduler* owner_scheduler = nullptr;
        std::shared_ptr<RpcClient> client;
    };

    Task<RpcManagedCallResult> execute_managed_call(detail::RpcSmallWireFrame frame,
                                                    RpcCallOptions options) {
        auto guarded = m_governance.try_acquire_permit();
        if (!guarded.has_value()) {
            co_return RpcManagedCallResult(std::unexpected(guarded.error()));
        }
        struct PermitGuard {
            RpcGovernanceController* governance = nullptr;
            RpcGovernanceController::Permit permit{};
            bool committed = false;

            void commit(bool success) {
                if (committed || governance == nullptr) {
                    return;
                }
                committed = true;
                if (success) {
                    governance->on_success(permit);
                } else {
                    governance->on_failure(permit);
                }
                governance->release(permit);
            }

            ~PermitGuard() {
                if (!committed && governance != nullptr) {
                    governance->on_failure(permit);
                    governance->release(permit);
                }
            }
        } permit_guard{&m_governance, *guarded, false};

        RpcManagedCallResult result = std::unexpected(
            RpcError(RpcErrorCode::kUnavailable, "RPC call not attempted"));
        if (RpcRetryController::max_attempts(m_config.retry, options) <= 1) {
            auto deadline = options.effective_deadline(RpcClock::now());
            if (deadline.has_value() && *deadline <= RpcClock::now()) {
                permit_guard.commit(false);
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kDeadlineExceeded, "RPC retry deadline exceeded")));
            }
            auto once_task_result = co_await call_once_preencoded(frame, true, options);
            if (!once_task_result.has_value()) {
                permit_guard.commit(false);
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, once_task_result.error().message())));
            }
            result = std::move(once_task_result.value());
        } else {
            RpcCallOptions retry_options = options;
            auto operation = [this, &frame, &options]() {
                return call_once_preencoded(frame, false, options);
            };
            auto retry_task_result = co_await RpcRetryController::run_async<RpcManagedCallResult>(
                m_config.retry,
                retry_options,
                operation);
            if (!retry_task_result.has_value()) {
                permit_guard.commit(false);
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, retry_task_result.error().message())));
            }
            result = std::move(retry_task_result.value());
        }

        permit_guard.commit(result.has_value());
        co_return std::move(result);
    }

    template <typename InfoRange>
    static RpcEndpointList infos_to_endpoint_list(const InfoRange& infos) {
        RpcEndpointList out;
        out.reserve(infos.size());
        for (const auto& info : infos) {
            if (info.selectable()) {
                out.push_back(RpcEndpoint{info.host, info.port});
            }
        }
        return out;
    }

    static bool is_endpoint_failure(const RpcError& error) {
        return error.code() == RpcErrorCode::kConnectionClosed ||
               error.code() == RpcErrorCode::kUnavailable ||
               error.code() == RpcErrorCode::kInternalError;
    }

    static RpcError combine_cleanup_error(const RpcError& primary, const RpcError& cleanup) {
        return RpcError(RpcErrorCode::kInternalError,
                        primary.to_string() + "; cleanup failed: " + cleanup.to_string());
    }

    Task<RpcManagedCallResult> call_once_preencoded(detail::RpcSmallWireFrame& frame,
                                                    bool allow_consume_frame,
                                                    const RpcCallOptions& options) {
        const std::string_view initial_service = frame.service_view();
        auto first_selected = try_select_cached_endpoint_with_count(initial_service);
        if (!first_selected.has_value()) {
            auto refreshed = co_await refresh_async(std::string(initial_service));
            if (!refreshed.has_value()) {
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, refreshed.error().message())));
            }
            if (!refreshed->has_value()) {
                co_return RpcManagedCallResult(std::unexpected(refreshed->error()));
            }
            if (refreshed->value().empty()) {
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kUnavailable, "RPC service has no endpoints")));
            }
            first_selected = try_select_cached_endpoint_with_count(initial_service);
            if (!first_selected.has_value()) {
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kUnavailable, "RPC service has no allowed endpoints")));
            }
        }

        const size_t attempts = std::max<size_t>(1, first_selected->endpoint_count);
        RpcEndpoint current_endpoint = std::move(first_selected->endpoint);
        RpcError last_error(RpcErrorCode::kUnavailable, "RPC service has no allowed endpoints");

        for (size_t attempt = 0; attempt < attempts; ++attempt) {
            if (attempt > 0) {
                const std::string_view service = frame.service_view();
                if (auto next_selected = try_select_cached_endpoint_with_count(service);
                    next_selected.has_value()) {
                    current_endpoint = std::move(next_selected->endpoint);
                } else {
                    auto selected_task = co_await select_endpoint_async(std::string(service));
                    if (!selected_task.has_value()) {
                        co_return RpcManagedCallResult(std::unexpected(
                            RpcError(RpcErrorCode::kInternalError, selected_task.error().message())));
                    }
                    if (!selected_task->has_value()) {
                        co_return RpcManagedCallResult(std::unexpected(selected_task->error()));
                    }
                    current_endpoint = std::move(**selected_task);
                }
            }

            bool dispatched = false;
            auto endpoint_task_result = co_await call_endpoint_preencoded(
                current_endpoint, frame, allow_consume_frame, options, dispatched);
            if (!endpoint_task_result.has_value()) {
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, endpoint_task_result.error().message())));
            }
            auto call_result = std::move(endpoint_task_result.value());
            if (dispatched || call_result.has_value() || !is_endpoint_failure(call_result.error())) {
                co_return std::move(call_result);
            }
            last_error = call_result.error();
        }

        co_return RpcManagedCallResult(std::unexpected(last_error));
    }

    Task<RpcManagedCallResult> call_endpoint_preencoded(const RpcEndpoint& endpoint,
                                                        detail::RpcSmallWireFrame& frame,
                                                        bool can_consume_frame,
                                                        const RpcCallOptions& options,
                                                        bool& dispatched) {
        auto acquired_task = co_await m_pool.acquire(endpoint);
        if (!acquired_task.has_value()) {
            co_return RpcManagedCallResult(std::unexpected(
                RpcError(RpcErrorCode::kInternalError, acquired_task.error().message())));
        }
        if (!acquired_task->has_value()) {
            co_return RpcManagedCallResult(std::unexpected(std::move(acquired_task->error())));
        }
        struct LeaseGuard {
            RpcConnectionPool* pool = nullptr;
            std::optional<RpcPooledConnection> lease;

            void reset(RpcPooledConnection next_lease) noexcept {
                lease.emplace(std::move(next_lease));
            }

            uint64_t id() const noexcept {
                return lease.has_value() ? lease->id() : 0;
            }

            std::expected<void, RpcError> release_explicit(bool mark_broken) {
                if (!lease.has_value() || pool == nullptr) {
                    return {};
                }
                auto owned = std::move(*lease);
                lease.reset();
                if (mark_broken) {
                    owned.mark_broken();
                }
                return pool->release(std::move(owned));
            }

            ~LeaseGuard() {
                if (lease.has_value() && pool != nullptr) {
                    auto owned = std::move(*lease);
                    lease.reset();
                    owned.mark_broken();
                    auto res = pool->release(std::move(owned));
                    if (!res.has_value()) {
                        RPC_LOG_WARN("[managed-client] [lease-guard-release-failed]",
                                     "msg={}",
                                     res.error().message());
                    }
                }
            }
        } lease_guard{&m_pool, std::move(acquired_task->value())};

        struct ConnectingGuard {
            RpcManagedClientImpl* self = nullptr;
            uint64_t lease_id = 0;
            std::shared_ptr<ClientEntry> entry;
            bool active = false;

            void arm(uint64_t id, std::shared_ptr<ClientEntry> target) noexcept {
                lease_id = id;
                entry = std::move(target);
                active = true;
            }

            void disarm() noexcept {
                active = false;
                entry.reset();
            }

            ~ConnectingGuard() {
                if (!active || self == nullptr || !entry) {
                    return;
                }
                std::vector<std::shared_ptr<AsyncWaiter<void>>> done_waiters;
                std::vector<std::shared_ptr<ConnectWaiter>> connect_waiters;
                {
                    auto& shard = self->client_shard(lease_id);
                    StateSpinGuard shard_lock(shard.lock);
                    if (!entry->connecting) {
                        return;
                    }
                    entry->connecting = false;
                    entry->closing = true;
                    if (auto cur = shard.clients.find(lease_id);
                        cur != shard.clients.end() && cur->second.get() == entry.get()) {
                        shard.clients.erase(cur);
                    }
                    done_waiters = std::move(entry->connect_done_waiters);
                    entry->connect_done_waiters.clear();
                    connect_waiters = std::move(entry->connect_waiters);
                    entry->connect_waiters.clear();
                }
                notify_connect_done_waiters(done_waiters);
                notify_connect_waiters(
                    connect_waiters,
                    std::unexpected(RpcError(RpcErrorCode::kCancelled,
                                             "RPC managed client connect cancelled")));
            }
        } connecting_guard{this, 0, nullptr, false};

        uint64_t lease_id = lease_guard.id();

        auto* owner_sched = galay::kernel::detail::current_scheduler();
        if (owner_sched == nullptr) {
            owner_sched = co_await detail::CurrentSchedulerAwaitable{};
        }

        std::shared_ptr<ClientEntry> entry;
        bool need_connect = false;
        const size_t max_lease_attempts =
            std::max<size_t>(2, m_config.pool.max_connections_per_endpoint + 1);
        for (size_t lease_attempt = 0; lease_attempt < max_lease_attempts && !entry; ++lease_attempt) {
            std::shared_ptr<ConnectWaiter> waiter;
            std::shared_ptr<ClientEntry> stale_entry;
            bool claim_stale_close = false;
            bool pool_closed = false;
            {
                auto& shard = client_shard(lease_id);
                StateSpinGuard shard_lock(shard.lock);
                if (m_closed.load(std::memory_order_acquire)) {
                    pool_closed = true;
                } else {
                    auto it = shard.clients.find(lease_id);
                    if (it == shard.clients.end() || !it->second) {
                        entry = std::make_shared<ClientEntry>();
                        entry->client = std::make_shared<RpcClient>(m_config.client);
                        entry->owner_scheduler = owner_sched;
                        entry->connecting = true;
                        shard.clients[lease_id] = entry;
                        connecting_guard.arm(lease_id, entry);
                        need_connect = true;
                        break;
                    }
                    if (it->second->connecting) {
                        if (it->second->closing) {
                            pool_closed = true;
                        } else {
                            entry = it->second;
                            waiter = std::make_shared<ConnectWaiter>();
                            entry->connect_waiters.push_back(waiter);
                        }
                    } else if (!it->second->closing && it->second->client && it->second->client->is_connected()) {
                        entry = it->second;
                        break;
                    } else {
                        stale_entry = std::move(it->second);
                        shard.clients.erase(it);
                        if (stale_entry->client && !stale_entry->closing && !stale_entry->close_claimed) {
                            stale_entry->closing = true;
                            stale_entry->close_claimed = true;
                            claim_stale_close = true;
                        }
                    }
                }
            }

            if (pool_closed) {
                RpcError primary_error(RpcErrorCode::kConnectionClosed, "RPC managed client closed");
                auto release_result = lease_guard.release_explicit(true);
                if (!release_result.has_value()) {
                    primary_error = combine_cleanup_error(primary_error, release_result.error());
                }
                co_return RpcManagedCallResult(std::unexpected(std::move(primary_error)));
            }

            if (waiter) {
                auto wait_res = co_await waiter->wait();
                if (!wait_res.has_value() || !wait_res->has_value()) {
                    RpcError primary_error = !wait_res.has_value()
                        ? RpcError(RpcErrorCode::kInternalError, wait_res.error().message())
                        : wait_res->error();
                    auto release_result = lease_guard.release_explicit(true);
                    if (!release_result.has_value()) {
                        primary_error = combine_cleanup_error(primary_error, release_result.error());
                    }
                    co_return RpcManagedCallResult(std::unexpected(std::move(primary_error)));
                }
                break;
            }

            if (claim_stale_close) {
                auto stale_close = co_await stale_entry->client->close();
                if (!stale_close.has_value() ||
                    (!stale_close->has_value() && stale_close->error().code() != kClosed)) {
                    RPC_LOG_WARN("[managed-client] [stale-close-failed]", "lease_id={}", lease_id);
                }
            }

            auto release_result = lease_guard.release_explicit(true);
            if (!release_result.has_value()) {
                co_return RpcManagedCallResult(std::unexpected(std::move(release_result.error())));
            }
            if (lease_attempt + 1 >= max_lease_attempts) {
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kUnavailable, "RPC managed client lease retry exhausted")));
            }
            auto reacquired = co_await m_pool.acquire(endpoint);
            if (!reacquired.has_value()) {
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, reacquired.error().message())));
            }
            if (!reacquired->has_value()) {
                co_return RpcManagedCallResult(std::unexpected(std::move(reacquired->error())));
            }
            lease_guard.reset(std::move(reacquired->value()));
            lease_id = lease_guard.id();
        }

        if (need_connect) {
            auto connect_result = co_await entry->client->connect(endpoint.host, endpoint.port);
            const bool connect_ok = connect_result.has_value() && connect_result->has_value();

            std::vector<std::shared_ptr<AsyncWaiter<void>>> done_waiters;
            std::vector<std::shared_ptr<ConnectWaiter>> connect_waiters;
            bool was_closing = false;
            bool claim_abort_close = false;
            {
                auto& shard = client_shard(lease_id);
                StateSpinGuard shard_lock(shard.lock);
                entry->connecting = false;
                connecting_guard.disarm();
                done_waiters = std::move(entry->connect_done_waiters);
                entry->connect_done_waiters.clear();
                connect_waiters = std::move(entry->connect_waiters);
                entry->connect_waiters.clear();
                was_closing = entry->closing;
                if (was_closing || !connect_ok) {
                    if (auto cur = shard.clients.find(lease_id);
                        cur != shard.clients.end() && cur->second.get() == entry.get()) {
                        shard.clients.erase(cur);
                    }
                    entry->closing = true;
                    if (entry->client && !entry->close_claimed) {
                        entry->close_claimed = true;
                        claim_abort_close = true;
                    }
                }
            }
            notify_connect_done_waiters(done_waiters);

            if (was_closing) {
                RpcError closed_error(RpcErrorCode::kConnectionClosed, "RPC managed client closed during connect");
                notify_connect_waiters(connect_waiters, std::unexpected(closed_error));
                if (claim_abort_close) {
                    auto close_result = co_await entry->client->close();
                    if (!close_result.has_value() ||
                        (!close_result->has_value() && close_result->error().code() != kClosed)) {
                        RPC_LOG_WARN("[managed-client] [connect-abort-close-failed]", "lease_id={}", lease_id);
                    }
                }
                auto release_result = lease_guard.release_explicit(true);
                if (!release_result.has_value()) {
                    closed_error = combine_cleanup_error(closed_error, release_result.error());
                }
                co_return RpcManagedCallResult(std::unexpected(std::move(closed_error)));
            }

            if (!connect_ok) {
                RpcError primary_error = !connect_result.has_value()
                    ? RpcError(RpcErrorCode::kInternalError, connect_result.error().message())
                    : RpcError::from(connect_result->error(), RpcErrorCode::kUnavailable);
                notify_connect_waiters(connect_waiters, std::unexpected(primary_error));
                mark_endpoint_unavailable(endpoint);
                auto release_result = lease_guard.release_explicit(true);
                if (!release_result.has_value()) {
                    primary_error = combine_cleanup_error(primary_error, release_result.error());
                }
                co_return RpcManagedCallResult(std::unexpected(std::move(primary_error)));
            }
            notify_connect_waiters(connect_waiters, std::expected<void, RpcError>{});
        }

        auto client = entry->client;
        // From here the peer may have executed the request. Only RpcRetryController
        // can authorize another attempt, even if the connection closes without a reply.
        dispatched = true;
        auto call_result = co_await client->call_preencoded(
            can_consume_frame ? std::move(frame) : frame.clone(),
            options);
        const bool retire_connection =
            !call_result.has_value() ||
            (!call_result->has_value() &&
            (call_result->error().code() == RpcErrorCode::kConnectionClosed ||
              call_result->error().code() == RpcErrorCode::kUnavailable)) ||
            !client->is_connected();

        if (retire_connection) {
            bool claim_close = false;
            {
                auto& shard = client_shard(lease_id);
                StateSpinGuard shard_lock(shard.lock);
                if (auto cur = shard.clients.find(lease_id);
                    cur != shard.clients.end() && cur->second.get() == entry.get()) {
                    shard.clients.erase(cur);
                }
                if (!entry->closing && !entry->close_claimed) {
                    entry->closing = true;
                    entry->close_claimed = true;
                    claim_close = true;
                }
            }

            std::optional<RpcError> close_error;
            if (claim_close) {
                auto close_result = co_await client->close();
                if (!close_result.has_value()) {
                    close_error.emplace(RpcErrorCode::kInternalError, close_result.error().message());
                } else if (!close_result->has_value() && close_result->error().code() != kClosed) {
                    close_error.emplace(RpcError::from(close_result->error(), RpcErrorCode::kConnectionClosed));
                }
            }

            auto release_result = lease_guard.release_explicit(true);
            if (call_result && *call_result && **call_result) {
                // A complete reply commits the call. Retire the connection without
                // retrying an operation the peer has already completed.
                mark_endpoint_available(endpoint);
                if (close_error) {
                    RPC_LOG_WARN("[managed-client] [close-after-reply]", "msg={}", close_error->message());
                }
                if (!release_result) {
                    RPC_LOG_WARN("[managed-client] [release-after-reply]", "msg={}", release_result.error().message());
                }
                co_return std::move(*call_result);
            }
            mark_endpoint_unavailable(endpoint);
            RpcError primary_error = !call_result.has_value()
                ? RpcError(RpcErrorCode::kInternalError, call_result.error().message())
                : (call_result->has_value()
                       ? RpcError(RpcErrorCode::kConnectionClosed, "Pooled RPC client disconnected")
                       : call_result->error());
            if (close_error.has_value()) {
                primary_error = combine_cleanup_error(primary_error, *close_error);
            }
            if (!release_result.has_value()) {
                primary_error = combine_cleanup_error(primary_error, release_result.error());
            }
            co_return RpcManagedCallResult(std::unexpected(std::move(primary_error)));
        }

        mark_endpoint_available(endpoint);

        auto release_result = lease_guard.release_explicit(false);
        if (!release_result.has_value()) {
            if (!call_result->has_value()) {
                co_return RpcManagedCallResult(std::unexpected(
                    combine_cleanup_error(call_result->error(), release_result.error())));
            }
            co_return RpcManagedCallResult(std::unexpected(
                RpcError(RpcErrorCode::kInternalError,
                         "RPC managed client release failed after successful call: " +
                             release_result.error().to_string())));
        }
        co_return std::move(call_result.value());
    }

    static void notify_connect_done_waiters(std::vector<std::shared_ptr<AsyncWaiter<void>>>& waiters) {
        for (auto& waiter : waiters) {
            if (waiter && !waiter->notify()) {
                RPC_LOG_DEBUG("[managed-client] [connect-done] [already-notified]",
                              "state={}",
                              1);
            }
        }
    }

    static void notify_connect_waiters(std::vector<std::shared_ptr<ConnectWaiter>>& waiters,
                                       const std::expected<void, RpcError>& result) {
        for (auto& waiter : waiters) {
            if (waiter && !waiter->notify(result)) {
                RPC_LOG_DEBUG("[managed-client] [connect-waiter] [already-notified]",
                              "ok={}",
                              result.has_value() ? 1 : 0);
            }
        }
    }

    std::optional<RpcEndpoint> try_select_allowed_locked(
        ServiceSnapshot& snapshot,
        std::chrono::steady_clock::time_point now) {
        const size_t count = snapshot.endpoints.size();
        for (size_t attempt = 0; attempt < count; ++attempt) {
            const size_t index =
                snapshot.next_index.fetch_add(1, std::memory_order_relaxed) % count;
            const auto& endpoint = snapshot.endpoints[index];
            if (!is_endpoint_in_cooldown_locked(endpoint, now)) {
                return endpoint;
            }
        }
        return std::nullopt;
    }

    bool is_endpoint_in_cooldown_locked(const RpcEndpoint& endpoint,
                                        std::chrono::steady_clock::time_point now) {
        if (m_unavailable_endpoints.empty()) {
            return false;
        }
        auto it = m_unavailable_endpoints.find(endpoint);
        if (it == m_unavailable_endpoints.end()) {
            return false;
        }
        if (now >= it->second) {
            m_unavailable_endpoints.erase(it);
            m_unavailable_count.store(m_unavailable_endpoints.size(), std::memory_order_release);
            return false;
        }
        return true;
    }

    std::optional<RpcEndpoint> select_from_snapshot_with_cooldown(ServiceSnapshot& snapshot) {
        StateSpinGuard lock(m_state_lock);
        const auto now = std::chrono::steady_clock::now();
        if (auto ep = try_select_allowed_locked(snapshot, now); ep.has_value()) {
            return ep;
        }
        for (const auto& endpoint : snapshot.endpoints) {
            m_unavailable_endpoints.erase(endpoint);
        }
        m_unavailable_count.store(m_unavailable_endpoints.size(), std::memory_order_release);
        return try_select_allowed_locked(snapshot, now);
    }

    std::optional<CachedEndpointSelection>
    try_select_cached_endpoint_with_count(std::string_view service) {
        const uint64_t current_epoch = m_services_epoch.load(std::memory_order_acquire);
        auto& cache_shard = m_service_cache[current_service_cache_shard()];
        if (m_unavailable_count.load(std::memory_order_acquire) == 0) {
            StateSpinGuard cache_lock(cache_shard.lock);
            if (cache_shard.epoch == current_epoch &&
                cache_shard.snapshot &&
                cache_shard.service == service) {
                const auto& eps = cache_shard.snapshot->endpoints;
                const size_t count = eps.size();
                if (count > 0) {
                    const size_t idx =
                        cache_shard.snapshot->next_index.fetch_add(1, std::memory_order_relaxed) % count;
                    return CachedEndpointSelection{eps[idx], count};
                }
            }
        }

        std::shared_ptr<ServiceSnapshot> snapshot;
        uint64_t loaded_epoch = 0;
        {
            StateSpinGuard lock(m_state_lock);
            loaded_epoch = m_services_epoch.load(std::memory_order_relaxed);
            auto it = m_services.find(service);
            if (it != m_services.end() && it->second && !it->second->endpoints.empty()) {
                snapshot = it->second;
            }
        }
        if (!snapshot) {
            return std::nullopt;
        }
        {
            StateSpinGuard cache_lock(cache_shard.lock);
            if (cache_shard.epoch != loaded_epoch || cache_shard.service != service) {
                cache_shard.epoch = loaded_epoch;
                cache_shard.service.assign(service.data(), service.size());
                cache_shard.snapshot = snapshot;
            }
        }
        const size_t count = snapshot->endpoints.size();
        if (m_unavailable_count.load(std::memory_order_acquire) == 0) {
            const size_t idx =
                snapshot->next_index.fetch_add(1, std::memory_order_relaxed) % count;
            return CachedEndpointSelection{snapshot->endpoints[idx], count};
        }
        if (auto ep = select_from_snapshot_with_cooldown(*snapshot); ep.has_value()) {
            return CachedEndpointSelection{std::move(*ep), count};
        }
        return std::nullopt;
    }

    static Task<void> close_client_detached(std::shared_ptr<RpcClient> client) {
        if (!client) {
            co_return;
        }
        auto close_result = co_await client->close();
        if (!close_result.has_value()) {
            RPC_LOG_WARN("[managed-client] [shutdown-close-schedule-failed]",
                         "msg={}", close_result.error().message());
        } else if (!close_result->has_value() && close_result->error().code() != kClosed) {
            RPC_LOG_WARN("[managed-client] [shutdown-close-io-failed]",
                         "msg={}", close_result->error().message());
        }
        co_return;
    }

    void drain_pooled_clients_detached() {
        std::vector<std::shared_ptr<ConnectWaiter>> connect_waiters;
        std::vector<DetachedCloseItem> to_close;
        for (auto& shard : m_client_shards) {
            StateSpinGuard shard_lock(shard.lock);
            if (shard.clients.empty()) {
                continue;
            }
            for (auto& [lease_id, entry] : shard.clients) {
                if (!entry) {
                    continue;
                }
                entry->closing = true;
                for (auto& w : entry->connect_waiters) {
                    connect_waiters.push_back(std::move(w));
                }
                entry->connect_waiters.clear();
                if (entry->connecting || !entry->client || entry->close_claimed) {
                    continue;
                }
                entry->close_claimed = true;
                to_close.push_back(DetachedCloseItem{lease_id, entry->owner_scheduler, entry->client});
            }
            shard.clients.clear();
        }

        if (!connect_waiters.empty()) {
            RpcError closed_err(RpcErrorCode::kConnectionClosed, "RPC managed client shut down");
            notify_connect_waiters(connect_waiters, std::unexpected(closed_err));
        }

        if (to_close.empty()) {
            return;
        }
        auto runtime = RuntimeHandle::try_current();
        for (auto& item : to_close) {
            if (item.owner_scheduler != nullptr) {
                if (!galay::kernel::schedule_task(
                        item.owner_scheduler, close_client_detached(std::move(item.client)))) {
                    RPC_LOG_WARN("[managed-client] [shutdown-schedule-owner-failed]",
                                 "lease_id={}", item.lease_id);
                }
            } else if (runtime.has_value()) {
                auto scheduled = runtime->spawn_io(close_client_detached(std::move(item.client)));
                if (!scheduled.has_value()) {
                    RPC_LOG_WARN("[managed-client] [shutdown-spawn-failed]", "lease_id={}", item.lease_id);
                }
            }
        }
    }

    std::expected<RpcEndpointList, RpcError>
    apply_refreshed_endpoints(const std::string& service, RpcEndpointList resolved) {
        for (const auto& endpoint : resolved) {
            auto ensure_result = m_pool.ensure_endpoint(endpoint);
            if (!ensure_result.has_value()) {
                return std::unexpected(ensure_result.error());
            }
        }

        auto snapshot = std::make_shared<ServiceSnapshot>(std::move(resolved));
        {
            StateSpinGuard lock(m_state_lock);
            if (m_closed.load(std::memory_order_acquire)) {
                return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed,
                                                "RPC connection pool is shut down"));
            }
            m_services[service] = snapshot;
            m_services_epoch.fetch_add(1, std::memory_order_release);
        }
        return snapshot->endpoints;
    }

    Task<std::expected<RpcEndpoint, RpcError>> select_endpoint_async(const std::string& service) {
        if (auto cached = try_select_cached_endpoint_with_count(service); cached.has_value()) {
            co_return std::move(cached->endpoint);
        }
        auto refreshed = co_await refresh_async(service);
        if (!refreshed.has_value()) {
            co_return std::unexpected(
                RpcError(RpcErrorCode::kInternalError, refreshed.error().message()));
        }
        if (!refreshed->has_value()) {
            co_return std::unexpected(refreshed->error());
        }
        if (refreshed->value().empty()) {
            co_return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                               "RPC service has no endpoints"));
        }
        if (auto cached = try_select_cached_endpoint_with_count(service); cached.has_value()) {
            co_return std::move(cached->endpoint);
        }
        co_return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                           "RPC service has no allowed endpoints"));
    }

    Discovery* m_discovery;
    RpcManagedClientConfig m_config;
    RpcConnectionPool m_pool;
    RpcGovernanceController m_governance;
    mutable std::atomic_flag m_state_lock = ATOMIC_FLAG_INIT;
    std::atomic<bool> m_closed{false};
    std::atomic<size_t> m_unavailable_count{0};
    std::atomic<uint64_t> m_services_epoch{1};
    std::unordered_map<std::string, std::shared_ptr<ServiceSnapshot>, TransparentStringHash, std::equal_to<>> m_services;
    std::unordered_map<RpcEndpoint, std::chrono::steady_clock::time_point, EndpointHash> m_unavailable_endpoints;
    std::array<ServiceCacheShard, kServiceCacheShardCount> m_service_cache{};
    std::array<ClientShard, kClientShardCount> m_client_shards{};
};

using RpcManagedClient = RpcManagedClientImpl<RpcStaticDiscovery>;

} // namespace galay::rpc

#endif // GALAY_RPC_MANAGED_CLIENT_H
