/**
 * @file rpc_managed_client.h
 * @brief RPC托管客户端
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 提供服务发现快照、round-robin端点选择、连接池租约和一元调用封装。
 *          当前版本不实现Phase 6 retry/governance/backpressure；端点失败仅影响下一次
 *          选择，错误通过RpcError显式返回。
 */

#ifndef GALAY_RPC_MANAGED_CLIENT_H
#define GALAY_RPC_MANAGED_CLIENT_H

#include "rpc_call.h"
#include "rpc_client.h"
#include "rpc_connection_pool.h"
#include "rpc_policy.h"
#include "../protoc/rpc_error.h"
#include "../../galay-kernel/core/runtime.h"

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
 *          call()在Task路径中只通过连接池waiter和现有RpcClient I/O挂起，不使用阻塞锁。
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
        auto endpoints = m_discovery->resolve(service);
        if (!endpoints.has_value()) {
            return std::unexpected(endpoints.error());
        }
        auto& snapshot = m_services[service];
        snapshot.endpoints = endpoints.value();
        snapshot.next_index = 0;
        for (const auto& endpoint : snapshot.endpoints) {
            auto ensure_result = m_pool.ensure_endpoint(endpoint);
            if (!ensure_result.has_value()) {
                return std::unexpected(ensure_result.error());
            }
        }
        return snapshot.endpoints;
    }

    /**
     * @brief 按round-robin选择下一个可用endpoint
     * @param service 服务名
     * @return endpoint或UNAVAILABLE
     */
    std::expected<RpcEndpoint, RpcError> select_endpoint(const std::string& service) {
        auto snapshot_result = ensure_snapshot(service);
        if (!snapshot_result.has_value()) {
            return std::unexpected(snapshot_result.error());
        }
        auto& snapshot = *snapshot_result.value();
        if (snapshot.endpoints.empty()) {
            return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                            "RPC service has no endpoints"));
        }

        const auto now = std::chrono::steady_clock::now();
        const size_t count = snapshot.endpoints.size();
        for (size_t attempt = 0; attempt < count; ++attempt) {
            const size_t index = snapshot.next_index % count;
            snapshot.next_index = (snapshot.next_index + 1) % count;
            const auto& endpoint = snapshot.endpoints[index];
            if (!is_endpoint_in_cooldown(endpoint.key(), now)) {
                return endpoint;
            }
        }

        for (const auto& endpoint : snapshot.endpoints) {
            m_unavailable_endpoints.erase(endpoint.key());
        }
        for (size_t attempt = 0; attempt < count; ++attempt) {
            const size_t index = snapshot.next_index % count;
            snapshot.next_index = (snapshot.next_index + 1) % count;
            const auto& endpoint = snapshot.endpoints[index];
            if (!is_endpoint_in_cooldown(endpoint.key(), now)) {
                return endpoint;
            }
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
        m_unavailable_endpoints[endpoint.key()] = std::chrono::steady_clock::now() + cooldown;
    }

    /**
     * @brief 清除endpoint不可用标记
     * @param endpoint endpoint
     * @return 无返回值
     */
    void mark_endpoint_available(const RpcEndpoint& endpoint) {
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
     *
     * @note 本阶段不重试同一次调用；如果选中endpoint连接/调用失败，会标记该endpoint，
     *       下一次select/call选择下一个允许的endpoint。
     */
    Task<RpcManagedCallResult> call(const std::string& service,
                                    const std::string& method,
                                    const char* payload,
                                    size_t payload_len,
                                    const RpcCallOptions& options = {}) {
        return call_owned(std::string(service),
                         std::string(method),
                         copy_payload(payload, payload_len),
                         options);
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
        return call(service, method, payload.data(), payload.size(), options);
    }

    /// @brief 无payload一元调用
    /// @param service 服务名称
    /// @param method 方法名称
    /// @param options 操作选项
    /// @return 协程任务，完成后返回 RpcManagedCallResult 结果
    Task<RpcManagedCallResult> call(const std::string& service,
                                    const std::string& method,
                                    const RpcCallOptions& options) {
        return call(service, method, nullptr, 0, options);
    }

    /// @brief 关闭连接池并唤醒等待者；若在运行时上下文中，异步排空并关闭已缓存的复用连接
    /// @return 成功时返回空值，失败时返回 RpcError 错误
    std::expected<void, RpcError> shutdown() {
        auto pool_result = m_pool.shutdown();
        drain_pooled_clients_detached();
        return pool_result;
    }

    /// @brief 异步关闭连接池并等待所有缓存的 RpcClient 连接关闭完成
    /// @return 成功时返回空值，失败时返回首个关闭错误
    Task<std::expected<void, RpcError>> close_async() {
        auto pool_result = m_pool.shutdown();
        auto entries = std::move(m_clients);
        m_clients.clear();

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
            entry->closing = true;
            notify_connect_waiters(*entry, std::unexpected(closed_err));
            if (entry->close_claimed) {
                continue;
            }
            entry->close_claimed = true;
            if (entry->connecting) {
                auto done_waiter = std::make_shared<AsyncWaiter<void>>();
                entry->connect_done_waiters.push_back(done_waiter);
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
    size_t pooled_client_count() const noexcept { return m_clients.size(); }

private:
    struct ServiceSnapshot {
        RpcEndpointList endpoints;
        size_t next_index = 0;
    };

    static std::vector<char> copy_payload(const char* payload, size_t payload_len) {
        if (payload == nullptr || payload_len == 0) {
            return {};
        }
        return std::vector<char>(payload, payload + payload_len);
    }

    Task<RpcManagedCallResult> call_owned(std::string service,
                                         std::string method,
                                         std::vector<char> payload,
                                         RpcCallOptions options) {
        auto guarded = m_governance.try_acquire();
        if (!guarded.has_value()) {
            co_return RpcManagedCallResult(std::unexpected(guarded.error()));
        }

        RpcCallOptions retry_options = options;
        auto operation = [this,
                          service = std::move(service),
                          method = std::move(method),
                          payload = std::move(payload),
                          options = std::move(options)]() mutable {
            const char* payload_data = payload.empty() ? nullptr : payload.data();
            return call_once(service, method, payload_data, payload.size(), options);
        };
        auto retry_task_result = co_await RpcRetryController::run_async<RpcManagedCallResult>(
            m_config.retry,
            retry_options,
            operation);
        if (!retry_task_result.has_value()) {
            m_governance.on_failure();
            m_governance.release();
            co_return RpcManagedCallResult(std::unexpected(
                RpcError(RpcErrorCode::kInternalError, retry_task_result.error().message())));
        }
        auto result = std::move(retry_task_result.value());

        if (result.has_value()) {
            m_governance.on_success();
        } else {
            m_governance.on_failure();
        }
        m_governance.release();
        co_return std::move(result);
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

    Task<RpcManagedCallResult> call_once(const std::string& service,
                                        const std::string& method,
                                        const char* payload,
                                        size_t payload_len,
                                        const RpcCallOptions& options) {
        auto snapshot_result = ensure_snapshot(service);
        if (!snapshot_result.has_value()) {
            co_return RpcManagedCallResult(std::unexpected(snapshot_result.error()));
        }
        const size_t attempts = std::max<size_t>(1, snapshot_result.value()->endpoints.size());
        RpcError last_error(RpcErrorCode::kUnavailable, "RPC service has no allowed endpoints");

        for (size_t attempt = 0; attempt < attempts; ++attempt) {
            auto selected = select_endpoint(service);
            if (!selected.has_value()) {
                co_return RpcManagedCallResult(std::unexpected(selected.error()));
            }

            auto endpoint_task_result = co_await call_endpoint(*selected, service, method, payload, payload_len, options);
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

    Task<RpcManagedCallResult> call_endpoint(const RpcEndpoint& endpoint,
                                            const std::string& service,
                                            const std::string& method,
                                            const char* payload,
                                            size_t payload_len,
                                            const RpcCallOptions& options) {
        auto acquire_result = co_await m_pool.acquire(endpoint);
        if (!acquire_result.has_value()) {
            co_return RpcManagedCallResult(std::unexpected(
                RpcError(RpcErrorCode::kInternalError, acquire_result.error().message())));
        }
        if (!acquire_result->has_value()) {
            co_return RpcManagedCallResult(std::unexpected(acquire_result->error()));
        }
        auto lease = std::move(acquire_result->value());
        uint64_t lease_id = lease.id();

        std::shared_ptr<ClientEntry> entry;
        for (size_t lease_attempt = 0; lease_attempt < 2 && !entry; ++lease_attempt) {
            auto it = m_clients.find(lease_id);
            if (it == m_clients.end() || !it->second) {
                break;
            }
            if (it->second->connecting) {
                entry = it->second;
                auto waiter = std::make_shared<ConnectWaiter>();
                entry->connect_waiters.push_back(waiter);
                auto wait_res = co_await waiter->wait();
                if (!wait_res.has_value()) {
                    lease.mark_broken();
                    RpcError primary_error(RpcErrorCode::kInternalError, wait_res.error().message());
                    auto release_result = m_pool.release(std::move(lease));
                    if (!release_result.has_value()) {
                        co_return RpcManagedCallResult(std::unexpected(
                            combine_cleanup_error(primary_error, release_result.error())));
                    }
                    co_return RpcManagedCallResult(std::unexpected(std::move(primary_error)));
                }
                if (!wait_res->has_value()) {
                    lease.mark_broken();
                    RpcError primary_error = wait_res->error();
                    auto release_result = m_pool.release(std::move(lease));
                    if (!release_result.has_value()) {
                        co_return RpcManagedCallResult(std::unexpected(
                            combine_cleanup_error(primary_error, release_result.error())));
                    }
                    co_return RpcManagedCallResult(std::unexpected(std::move(primary_error)));
                }
                break;
            }
            if (!it->second->closing && it->second->client && it->second->client->is_connected()) {
                entry = it->second;
                break;
            }

            auto stale_entry = std::move(it->second);
            m_clients.erase(it);
            if (stale_entry->client && !stale_entry->closing && !stale_entry->close_claimed) {
                stale_entry->closing = true;
                stale_entry->close_claimed = true;
                auto stale_close = co_await stale_entry->client->close();
                if (!stale_close.has_value() ||
                    (!stale_close->has_value() && stale_close->error().code() != kClosed)) {
                    RPC_LOG_WARN("[managed-client] [stale-close-failed]", "lease_id={}", lease_id);
                }
            }

            // 标记旧逻辑连接损坏并归还，重新申请全新 lease_id，防止在途共租协程退场时误淘汰新连接。
            lease.mark_broken();
            auto stale_release_result = m_pool.release(std::move(lease));
            if (!stale_release_result.has_value()) {
                co_return RpcManagedCallResult(std::unexpected(stale_release_result.error()));
            }
            auto reacquire_result = co_await m_pool.acquire(endpoint);
            if (!reacquire_result.has_value()) {
                co_return RpcManagedCallResult(std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, reacquire_result.error().message())));
            }
            if (!reacquire_result->has_value()) {
                co_return RpcManagedCallResult(std::unexpected(reacquire_result->error()));
            }
            lease = std::move(reacquire_result->value());
            lease_id = lease.id();
        }

        if (!entry) {
            auto* owner_sched = co_await detail::CurrentSchedulerAwaitable{};
            if (owner_sched == nullptr) {
                owner_sched = galay::kernel::detail::current_scheduler();
            }
            entry = std::make_shared<ClientEntry>();
            entry->client = std::make_shared<RpcClient>(m_config.client);
            entry->owner_scheduler = owner_sched;
            entry->connecting = true;
            m_clients[lease_id] = entry;

            auto connect_result = co_await entry->client->connect(endpoint.host, endpoint.port);
            entry->connecting = false;
            notify_connect_done_waiters(*entry);

            if (entry->closing) {
                if (auto cur = m_clients.find(lease_id); cur != m_clients.end() && cur->second == entry) {
                    m_clients.erase(cur);
                }
                RpcError closed_error(RpcErrorCode::kConnectionClosed, "RPC managed client closed during connect");
                notify_connect_waiters(*entry, std::unexpected(closed_error));
                if (entry->client && !entry->close_claimed) {
                    entry->close_claimed = true;
                    auto close_result = co_await entry->client->close();
                    if (!close_result.has_value() ||
                        (!close_result->has_value() && close_result->error().code() != kClosed)) {
                        RPC_LOG_WARN("[managed-client] [connect-abort-close-failed]", "lease_id={}", lease_id);
                    }
                }
                lease.mark_broken();
                auto release_result = m_pool.release(std::move(lease));
                if (!release_result.has_value()) {
                    co_return RpcManagedCallResult(std::unexpected(
                        combine_cleanup_error(closed_error, release_result.error())));
                }
                co_return RpcManagedCallResult(std::unexpected(std::move(closed_error)));
            }

            if (!connect_result.has_value() || !connect_result->has_value()) {
                if (auto cur = m_clients.find(lease_id); cur != m_clients.end() && cur->second == entry) {
                    m_clients.erase(cur);
                }
                RpcError primary_error = !connect_result.has_value()
                    ? RpcError(RpcErrorCode::kInternalError, connect_result.error().message())
                    : RpcError::from(connect_result->error(), RpcErrorCode::kUnavailable);
                notify_connect_waiters(*entry, std::unexpected(primary_error));
                lease.mark_broken();
                mark_endpoint_unavailable(endpoint);
                auto release_result = m_pool.release(std::move(lease));
                if (!release_result.has_value()) {
                    co_return RpcManagedCallResult(std::unexpected(
                        combine_cleanup_error(primary_error, release_result.error())));
                }
                co_return RpcManagedCallResult(std::unexpected(std::move(primary_error)));
            }
            notify_connect_waiters(*entry, std::expected<void, RpcError>{});
        }

        auto client = entry->client;
        auto call_result = co_await client->call(service, method, payload, payload_len, options);
        const bool broken_call =
            !call_result.has_value() ||
            (!call_result->has_value() &&
             (call_result->error().code() == RpcErrorCode::kConnectionClosed ||
              call_result->error().code() == RpcErrorCode::kUnavailable)) ||
            !client->is_connected();

        if (broken_call) {
            if (auto cur = m_clients.find(lease_id); cur != m_clients.end() && cur->second == entry) {
                m_clients.erase(cur);
            }
            std::optional<RpcError> close_error;
            if (!entry->closing && !entry->close_claimed) {
                entry->closing = true;
                entry->close_claimed = true;
                auto close_result = co_await client->close();
                if (!close_result.has_value()) {
                    close_error.emplace(RpcErrorCode::kInternalError, close_result.error().message());
                } else if (!close_result->has_value() && close_result->error().code() != kClosed) {
                    close_error.emplace(RpcError::from(close_result->error(), RpcErrorCode::kConnectionClosed));
                }
            }

            lease.mark_broken();
            mark_endpoint_unavailable(endpoint);

            RpcError primary_error = !call_result.has_value()
                ? RpcError(RpcErrorCode::kInternalError, "Failed to schedule managed RPC call")
                : (call_result->has_value()
                       ? RpcError(RpcErrorCode::kConnectionClosed, "Pooled RPC client disconnected")
                       : call_result->error());
            if (close_error.has_value()) {
                primary_error = combine_cleanup_error(primary_error, *close_error);
            }
            auto release_result = m_pool.release(std::move(lease));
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

    static void notify_connect_done_waiters(ClientEntry& entry) {
        auto waiters = std::move(entry.connect_done_waiters);
        entry.connect_done_waiters.clear();
        for (auto& waiter : waiters) {
            if (waiter && !waiter->notify()) {
                RPC_LOG_DEBUG("[managed-client] [connect-done] [already-notified]",
                              "state={}",
                              1);
            }
        }
    }

    static void notify_connect_waiters(ClientEntry& entry,
                                       const std::expected<void, RpcError>& result) {
        auto waiters = std::move(entry.connect_waiters);
        entry.connect_waiters.clear();
        for (auto& waiter : waiters) {
            if (waiter && !waiter->notify(result)) {
                RPC_LOG_DEBUG("[managed-client] [connect-waiter] [already-notified]",
                              "ok={}",
                              result.has_value() ? 1 : 0);
            }
        }
    }

    bool is_endpoint_in_cooldown(const std::string& key,
                                 std::chrono::steady_clock::time_point now) {
        auto it = m_unavailable_endpoints.find(key);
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
        if (m_clients.empty()) {
            return;
        }
        auto entries = std::move(m_clients);
        m_clients.clear();
        RpcError closed_err(RpcErrorCode::kConnectionClosed, "RPC managed client shut down");
        auto runtime = RuntimeHandle::try_current();
        for (auto& [lease_id, entry] : entries) {
            if (!entry) {
                continue;
            }
            entry->closing = true;
            notify_connect_waiters(*entry, std::unexpected(closed_err));
            if (entry->connecting || !entry->client || entry->close_claimed) {
                // 若连接尚在建立中，connect 返回后会观察到 entry->closing 并自行完成关闭。
                continue;
            }
            entry->close_claimed = true;
            if (entry->owner_scheduler != nullptr) {
                if (!galay::kernel::schedule_task(
                        entry->owner_scheduler, close_client_detached(std::move(entry->client)))) {
                    RPC_LOG_WARN("[managed-client] [shutdown-schedule-owner-failed]",
                                 "lease_id={}", lease_id);
                }
            } else if (runtime.has_value()) {
                auto scheduled = runtime->spawn_io(close_client_detached(std::move(entry->client)));
                if (!scheduled.has_value()) {
                    RPC_LOG_WARN("[managed-client] [shutdown-spawn-failed]", "lease_id={}", lease_id);
                }
            }
        }
    }

    std::expected<ServiceSnapshot*, RpcError> ensure_snapshot(const std::string& service) {
        auto it = m_services.find(service);
        if (it == m_services.end() || it->second.endpoints.empty()) {
            auto refreshed = refresh(service);
            if (!refreshed.has_value()) {
                return std::unexpected(refreshed.error());
            }
            it = m_services.find(service);
        }
        return &it->second;
    }

    Discovery* m_discovery;
    RpcManagedClientConfig m_config;
    RpcConnectionPool m_pool;
    RpcGovernanceController m_governance;
    std::unordered_map<std::string, ServiceSnapshot> m_services;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> m_unavailable_endpoints;
    std::unordered_map<uint64_t, std::shared_ptr<ClientEntry>> m_clients;
};

using RpcManagedClient = RpcManagedClientImpl<RpcStaticDiscovery>;

} // namespace galay::rpc

#endif // GALAY_RPC_MANAGED_CLIENT_H
