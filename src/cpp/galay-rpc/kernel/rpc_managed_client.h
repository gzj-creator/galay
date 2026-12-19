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
#include "../protoc/rpc_error.h"
#include "../../galay-kernel/core/runtime.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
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
        bool need_refresh = false;
        {
            StateSpinGuard lock(m_state_lock);
            auto it = m_services.find(service);
            need_refresh = (it == m_services.end() || it->second.endpoints.empty());
        }
        if (need_refresh) {
            auto refreshed = refresh(service);
            if (!refreshed.has_value()) {
                return std::unexpected(refreshed.error());
            }
        }

        StateSpinGuard lock(m_state_lock);
        auto it = m_services.find(service);
        if (it == m_services.end() || it->second.endpoints.empty()) {
            return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                            "RPC service has no endpoints"));
        }

        auto& snapshot = it->second;
        const auto now = std::chrono::steady_clock::now();
        if (auto ep = try_select_allowed_locked(snapshot, now); ep.has_value()) {
            return *ep;
        }
        for (const auto& endpoint : snapshot.endpoints) {
            m_unavailable_endpoints.erase(endpoint.key());
        }
        if (auto ep = try_select_allowed_locked(snapshot, now); ep.has_value()) {
            return *ep;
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
        m_unavailable_endpoints[endpoint.key()] = until;
    }

    /**
     * @brief 清除endpoint不可用标记
     * @param endpoint endpoint
     * @return 无返回值
     */
    void mark_endpoint_available(const RpcEndpoint& endpoint) {
        StateSpinGuard lock(m_state_lock);
        if (m_unavailable_endpoints.empty()) {
            return;
        }
        m_unavailable_endpoints.erase(endpoint.key());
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
    Task<RpcManagedCallResult> call(const std::string& service,
                                    const std::string& method,
                                    const char* payload,
                                    size_t payload_len,
                                    const RpcCallOptions& options = {}) {
        return call_owned(service, method, copy_payload(payload, payload_len), options);
    }

    /// @brief 字符串payload一元调用
    /// @param service 服务名称
    /// @param method 方法名称
    /// @param payload 消息负载
    /// @param options 操作选项
    /// @return 协程任务，完成后返回 RpcManagedCallResult 结果
    Task<RpcManagedCallResult> call(const std::string& service,
                                    const std::string& method,
                                    const std::string& payload,
                                    const RpcCallOptions& options = {}) {
        return call_owned(service, method, copy_payload(payload.data(), payload.size()), options);
    }

    /// @brief 无payload一元调用
    /// @param service 服务名称
    /// @param method 方法名称
    /// @param options 操作选项
    /// @return 协程任务，完成后返回 RpcManagedCallResult 结果
    Task<RpcManagedCallResult> call(const std::string& service,
                                    const std::string& method,
                                    const RpcCallOptions& options) {
        return call_owned(service, method, std::vector<char>{}, options);
    }

    /// @brief 关闭连接池并唤醒等待者；若在运行时上下文中，异步排空并关闭已缓存的复用连接
    /// @return 成功时返回空值，失败时返回 RpcError 错误
    std::expected<void, RpcError> shutdown() {
        {
            StateSpinGuard lock(m_state_lock);
            m_closed = true;
        }
        auto pool_result = m_pool.shutdown();
        drain_pooled_clients_detached();
        return pool_result;
    }

    /// @brief 异步关闭连接池并等待所有缓存的 RpcClient 连接关闭完成
    /// @return 成功时返回空值，失败时返回首个关闭错误
    Task<std::expected<void, RpcError>> close_async() {
        std::unordered_map<uint64_t, std::shared_ptr<ClientEntry>> entries;
        {
            StateSpinGuard lock(m_state_lock);
            m_closed = true;
            entries = std::move(m_clients);
            m_clients.clear();
        }
        auto pool_result = m_pool.shutdown();
        std::optional<RpcError> first_error;
        if (!pool_result.has_value()) {
            first_error = pool_result.error();
        }

        RpcError closed_err(RpcErrorCode::kConnectionClosed, "RPC managed client closed");
        for (auto& entry_pair : entries) {
            auto& entry = entry_pair.second;
            if (!entry) {
                continue;
            }
            std::vector<std::shared_ptr<ConnectWaiter>> connect_waiters;
            std::shared_ptr<AsyncWaiter<void>> done_waiter;
            bool should_close = false;
            {
                StateSpinGuard lock(m_state_lock);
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
        StateSpinGuard lock(m_state_lock);
        return m_clients.size();
    }

private:
    static void spin_pause() noexcept {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
#endif
    }

    struct StateSpinGuard {
        std::atomic_flag& flag;
        explicit StateSpinGuard(std::atomic_flag& f) noexcept : flag(f) {
            while (flag.test_and_set(std::memory_order_acquire)) {
                spin_pause();
            }
        }
        ~StateSpinGuard() { flag.clear(std::memory_order_release); }
        StateSpinGuard(const StateSpinGuard&) = delete;
        StateSpinGuard& operator=(const StateSpinGuard&) = delete;
    };

    static std::vector<char> copy_payload(const char* payload, size_t payload_len) {
        if (payload == nullptr || payload_len == 0) {
            return {};
        }
        return std::vector<char>(payload, payload + payload_len);
    }

    struct ServiceSnapshot {
        RpcEndpointList endpoints;
        size_t next_index = 0;
    };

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

    struct DetachedCloseItem {
        uint64_t lease_id = 0;
        galay::kernel::Scheduler* owner_scheduler = nullptr;
        std::shared_ptr<RpcClient> client;
    };

    Task<RpcManagedCallResult> call_owned(std::string service,
                                         std::string method,
                                         std::vector<char> payload,
                                         RpcCallOptions options) {
        auto guarded = m_governance.try_acquire_permit();
        if (!guarded.has_value()) {
            co_return RpcManagedCallResult(std::unexpected(guarded.error()));
        }
        auto permit = *guarded;

        RpcManagedCallResult result = std::unexpected(
            RpcError(RpcErrorCode::kUnavailable, "RPC call not attempted"));
        if (RpcRetryController::max_attempts(m_config.retry, options) <= 1) {
            auto deadline = options.effective_deadline(RpcClock::now());
            if (deadline.has_value() && *deadline <= RpcClock::now()) {
                m_governance.on_failure(permit);
                m_governance.release(permit);
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kDeadlineExceeded, "RPC retry deadline exceeded")));
            }
            auto once_task_result = co_await call_once_owned(
                std::move(service),
                std::move(method),
                std::move(payload),
                std::move(options));
            if (!once_task_result.has_value()) {
                m_governance.on_failure(permit);
                m_governance.release(permit);
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, once_task_result.error().message())));
            }
            result = std::move(once_task_result.value());
        } else {
            RpcCallOptions retry_options = options;
            auto operation = [this,
                              service = std::move(service),
                              method = std::move(method),
                              payload = std::move(payload),
                              options = std::move(options)]() mutable {
                return call_once(service, method, payload, options);
            };
            auto retry_task_result = co_await RpcRetryController::run_async<RpcManagedCallResult>(
                m_config.retry,
                retry_options,
                operation);
            if (!retry_task_result.has_value()) {
                m_governance.on_failure(permit);
                m_governance.release(permit);
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, retry_task_result.error().message())));
            }
            result = std::move(retry_task_result.value());
        }

        if (result.has_value()) {
            m_governance.on_success(permit);
        } else {
            m_governance.on_failure(permit);
        }
        m_governance.release(permit);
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

    Task<RpcManagedCallResult> call_once_owned(std::string service,
                                               std::string method,
                                               std::vector<char> payload,
                                               RpcCallOptions options) {
        auto count_task = co_await ensure_endpoint_count_async(service);
        if (!count_task.has_value()) {
            co_return RpcManagedCallResult(std::unexpected(
                RpcError(RpcErrorCode::kInternalError, count_task.error().message())));
        }
        if (!count_task->has_value()) {
            co_return RpcManagedCallResult(std::unexpected(count_task->error()));
        }
        const size_t attempts = std::max<size_t>(1, count_task->value());
        RpcError last_error(RpcErrorCode::kUnavailable, "RPC service has no allowed endpoints");

        for (size_t attempt = 0; attempt < attempts; ++attempt) {
            auto selected_task = co_await select_endpoint_async(service);
            if (!selected_task.has_value()) {
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, selected_task.error().message())));
            }
            if (!selected_task->has_value()) {
                co_return RpcManagedCallResult(std::unexpected(selected_task->error()));
            }

            auto endpoint_task_result = (attempt + 1 == attempts)
                ? co_await call_endpoint_owned(**selected_task,
                                               std::move(service),
                                               std::move(method),
                                               std::move(payload),
                                               std::move(options))
                : co_await call_endpoint_owned(**selected_task, service, method, payload, options);
            if (!endpoint_task_result.has_value()) {
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, endpoint_task_result.error().message())));
            }
            auto call_result = std::move(endpoint_task_result.value());
            if (call_result.has_value() || !is_endpoint_failure(call_result.error())) {
                co_return std::move(call_result);
            }
            last_error = call_result.error();
        }

        co_return RpcManagedCallResult(std::unexpected(last_error));
    }

    Task<RpcManagedCallResult> call_once(const std::string& service,
                                         const std::string& method,
                                         const std::vector<char>& payload,
                                         const RpcCallOptions& options) {
        auto count_task = co_await ensure_endpoint_count_async(service);
        if (!count_task.has_value()) {
            co_return RpcManagedCallResult(std::unexpected(
                RpcError(RpcErrorCode::kInternalError, count_task.error().message())));
        }
        if (!count_task->has_value()) {
            co_return RpcManagedCallResult(std::unexpected(count_task->error()));
        }
        const size_t attempts = std::max<size_t>(1, count_task->value());
        RpcError last_error(RpcErrorCode::kUnavailable, "RPC service has no allowed endpoints");

        for (size_t attempt = 0; attempt < attempts; ++attempt) {
            auto selected_task = co_await select_endpoint_async(service);
            if (!selected_task.has_value()) {
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, selected_task.error().message())));
            }
            if (!selected_task->has_value()) {
                co_return RpcManagedCallResult(std::unexpected(selected_task->error()));
            }

            auto endpoint_task_result =
                co_await call_endpoint_owned(**selected_task, service, method, payload, options);
            if (!endpoint_task_result.has_value()) {
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, endpoint_task_result.error().message())));
            }
            auto call_result = std::move(endpoint_task_result.value());
            if (call_result.has_value() || !is_endpoint_failure(call_result.error())) {
                co_return std::move(call_result);
            }
            last_error = call_result.error();
        }

        co_return RpcManagedCallResult(std::unexpected(last_error));
    }

    Task<RpcManagedCallResult> call_endpoint_owned(const RpcEndpoint& endpoint,
                                                   std::string service,
                                                   std::string method,
                                                   std::vector<char> payload,
                                                   RpcCallOptions options) {
        auto acquired_task = co_await m_pool.acquire(endpoint);
        if (!acquired_task.has_value()) {
            co_return RpcManagedCallResult(std::unexpected(
                RpcError(RpcErrorCode::kInternalError, acquired_task.error().message())));
        }
        if (!acquired_task->has_value()) {
            co_return RpcManagedCallResult(std::unexpected(std::move(acquired_task->error())));
        }
        auto lease = std::move(acquired_task->value());
        uint64_t lease_id = lease.id();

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
                StateSpinGuard lock(m_state_lock);
                if (m_closed) {
                    pool_closed = true;
                } else {
                    auto it = m_clients.find(lease_id);
                    if (it == m_clients.end() || !it->second) {
                        entry = std::make_shared<ClientEntry>();
                        entry->client = std::make_shared<RpcClient>(m_config.client);
                        entry->owner_scheduler = owner_sched;
                        entry->connecting = true;
                        m_clients[lease_id] = entry;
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
                        m_clients.erase(it);
                        if (stale_entry->client && !stale_entry->closing && !stale_entry->close_claimed) {
                            stale_entry->closing = true;
                            stale_entry->close_claimed = true;
                            claim_stale_close = true;
                        }
                    }
                }
            }

            if (pool_closed) {
                lease.mark_broken();
                RpcError primary_error(RpcErrorCode::kConnectionClosed, "RPC managed client closed");
                auto release_result = m_pool.release(std::move(lease));
                if (!release_result.has_value()) {
                    primary_error = combine_cleanup_error(primary_error, release_result.error());
                }
                co_return RpcManagedCallResult(std::unexpected(std::move(primary_error)));
            }

            if (waiter) {
                auto wait_res = co_await waiter->wait();
                if (!wait_res.has_value() || !wait_res->has_value()) {
                    lease.mark_broken();
                    RpcError primary_error = !wait_res.has_value()
                        ? RpcError(RpcErrorCode::kInternalError, wait_res.error().message())
                        : wait_res->error();
                    auto release_result = m_pool.release(std::move(lease));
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

            lease.mark_broken();
            auto release_result = m_pool.release(std::move(lease));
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
            lease = std::move(reacquired->value());
            lease_id = lease.id();
        }

        if (need_connect) {
            auto connect_result = co_await entry->client->connect(endpoint.host, endpoint.port);
            const bool connect_ok = connect_result.has_value() && connect_result->has_value();

            std::vector<std::shared_ptr<AsyncWaiter<void>>> done_waiters;
            std::vector<std::shared_ptr<ConnectWaiter>> connect_waiters;
            bool was_closing = false;
            bool claim_abort_close = false;
            {
                StateSpinGuard lock(m_state_lock);
                entry->connecting = false;
                done_waiters = std::move(entry->connect_done_waiters);
                entry->connect_done_waiters.clear();
                connect_waiters = std::move(entry->connect_waiters);
                entry->connect_waiters.clear();
                was_closing = entry->closing;
                if (was_closing || !connect_ok) {
                    if (auto cur = m_clients.find(lease_id); cur != m_clients.end() && cur->second.get() == entry.get()) {
                        m_clients.erase(cur);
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
                lease.mark_broken();
                auto release_result = m_pool.release(std::move(lease));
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
                lease.mark_broken();
                mark_endpoint_unavailable(endpoint);
                auto release_result = m_pool.release(std::move(lease));
                if (!release_result.has_value()) {
                    primary_error = combine_cleanup_error(primary_error, release_result.error());
                }
                co_return RpcManagedCallResult(std::unexpected(std::move(primary_error)));
            }
            notify_connect_waiters(connect_waiters, std::expected<void, RpcError>{});
        }

        auto client = entry->client;
        auto call_result = co_await client->call_owned(
            std::move(service),
            std::move(method),
            std::move(payload),
            std::move(options));
        const bool retire_connection =
            !call_result.has_value() ||
            (!call_result->has_value() &&
            (call_result->error().code() == RpcErrorCode::kConnectionClosed ||
              call_result->error().code() == RpcErrorCode::kUnavailable)) ||
            !client->is_connected();

        if (retire_connection) {
            bool claim_close = false;
            {
                StateSpinGuard lock(m_state_lock);
                if (auto cur = m_clients.find(lease_id); cur != m_clients.end() && cur->second.get() == entry.get()) {
                    m_clients.erase(cur);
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

            lease.mark_broken();
            auto release_result = m_pool.release(std::move(lease));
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

        auto release_result = m_pool.release(std::move(lease));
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
            const size_t index = snapshot.next_index % count;
            snapshot.next_index = (snapshot.next_index + 1) % count;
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
        auto it = m_unavailable_endpoints.find(endpoint.key());
        if (it == m_unavailable_endpoints.end()) {
            return false;
        }
        if (now >= it->second) {
            m_unavailable_endpoints.erase(it);
            return false;
        }
        return true;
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
        {
            StateSpinGuard lock(m_state_lock);
            if (m_clients.empty()) {
                return;
            }
            for (auto& [lease_id, entry] : m_clients) {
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
            m_clients.clear();
        }

        RpcError closed_err(RpcErrorCode::kConnectionClosed, "RPC managed client shut down");
        notify_connect_waiters(connect_waiters, std::unexpected(closed_err));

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

        StateSpinGuard lock(m_state_lock);
        if (m_closed) {
            return std::unexpected(RpcError(RpcErrorCode::kConnectionClosed,
                                            "RPC connection pool is shut down"));
        }
        auto& snapshot = m_services[service];
        snapshot.endpoints = std::move(resolved);
        snapshot.next_index = 0;
        return snapshot.endpoints;
    }

    std::optional<RpcEndpoint> select_cached_endpoint_locked(ServiceSnapshot& snapshot) {
        const auto now = std::chrono::steady_clock::now();
        if (auto ep = try_select_allowed_locked(snapshot, now); ep.has_value()) {
            return *ep;
        }
        for (const auto& endpoint : snapshot.endpoints) {
            m_unavailable_endpoints.erase(endpoint.key());
        }
        return try_select_allowed_locked(snapshot, now);
    }

    Task<std::expected<RpcEndpoint, RpcError>> select_endpoint_async(const std::string& service) {
        {
            StateSpinGuard lock(m_state_lock);
            auto it = m_services.find(service);
            if (it != m_services.end() && !it->second.endpoints.empty()) {
                if (auto ep = select_cached_endpoint_locked(it->second); ep.has_value()) {
                    co_return *ep;
                }
            }
        }
        auto refreshed = co_await refresh_async(service);
        if (!refreshed.has_value()) {
            co_return std::unexpected(
                RpcError(RpcErrorCode::kInternalError, refreshed.error().message()));
        }
        if (!refreshed->has_value()) {
            co_return std::unexpected(refreshed->error());
        }
        StateSpinGuard lock(m_state_lock);
        auto it = m_services.find(service);
        if (it == m_services.end() || it->second.endpoints.empty()) {
            co_return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                               "RPC service has no endpoints"));
        }
        if (auto ep = select_cached_endpoint_locked(it->second); ep.has_value()) {
            co_return *ep;
        }
        co_return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                           "RPC service has no allowed endpoints"));
    }

    Task<std::expected<size_t, RpcError>> ensure_endpoint_count_async(const std::string& service) {
        {
            StateSpinGuard lock(m_state_lock);
            auto it = m_services.find(service);
            if (it != m_services.end() && !it->second.endpoints.empty()) {
                co_return it->second.endpoints.size();
            }
        }
        auto refreshed = co_await refresh_async(service);
        if (!refreshed.has_value()) {
            co_return std::unexpected(
                RpcError(RpcErrorCode::kInternalError, refreshed.error().message()));
        }
        if (!refreshed->has_value()) {
            co_return std::unexpected(refreshed->error());
        }
        co_return refreshed->value().size();
    }

    std::expected<size_t, RpcError> ensure_endpoint_count(const std::string& service) {
        {
            StateSpinGuard lock(m_state_lock);
            auto it = m_services.find(service);
            if (it != m_services.end() && !it->second.endpoints.empty()) {
                return it->second.endpoints.size();
            }
        }
        auto refreshed = refresh(service);
        if (!refreshed.has_value()) {
            return std::unexpected(refreshed.error());
        }
        return refreshed->size();
    }

    Discovery* m_discovery;
    RpcManagedClientConfig m_config;
    RpcConnectionPool m_pool;
    RpcGovernanceController m_governance;
    mutable std::atomic_flag m_state_lock = ATOMIC_FLAG_INIT;
    bool m_closed = false;
    std::unordered_map<std::string, ServiceSnapshot> m_services;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> m_unavailable_endpoints;
    std::unordered_map<uint64_t, std::shared_ptr<ClientEntry>> m_clients;
};

using RpcManagedClient = RpcManagedClientImpl<RpcStaticDiscovery>;

} // namespace galay::rpc

#endif // GALAY_RPC_MANAGED_CLIENT_H
