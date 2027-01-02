/**
 * @file client.h
 * @brief etcd 异步客户端定义
 * @author galay-etcd
 * @version 1.0.0
 *
 * @details 基于 C++20 协程的异步 etcd 客户端实现，支持：
 *          - 连接管理(Connect/Close)与非阻塞 DNS 解析
 *          - 静态 token 与 /v3/auth/authenticate 动态鉴权与 401 自动续签
 *          - KV 操作(Put/Get/Delete)、租约操作(GrantLease/KeepAlive/RevokeLease)、Pipeline 事务
 *          - Watch 事件监听与生命周期安全排空
 *          - 多端点集群客户端健康追踪、故障转移与退避重试
 */

#ifndef GALAY_ETCD_ASYNC_ETCD_CLIENT_H
#define GALAY_ETCD_ASYNC_ETCD_CLIENT_H

#include "../base/etcd_config.h"
#include "../base/etcd_error.h"
#include "../base/network_cfg.h"
#include "../base/etcd_types.h"
#include "../base/etcd_value.h"

#include "../../galay-http/kernel/http_session.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/async/async_waiter.h"
#include "../../galay-kernel/common/host.hpp"
#include "../../galay-kernel/common/sleep.hpp"
#include "../../galay-kernel/core/io_scheduler.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <coroutine>
#include <exception>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace galay::etcd
{

class AsyncEtcdClient;

namespace details
{
class ConnectAwaitable;
class CloseAwaitable;
class PostJsonAwaitable;
class JsonOpAwaitableBase;
class PutAwaitable;
class GetAwaitable;
class DeleteAwaitable;
class GrantLeaseAwaitable;
class KeepAliveAwaitable;
class RevokeLeaseAwaitable;
class PipelineAwaitable;
struct AsyncEtcdClientPoolState;
template <typename ClientType>
struct EtcdEndpointClientSlot;
struct EtcdWatchDrainState;
struct EtcdWatchWorkerState;
struct EtcdWatchRegistry;
struct SharedEtcdAuthTokenState;
struct SharedEtcdWatchStats;
struct EtcdClientSharedConfig;
struct AsyncConnectWaitState;
struct AsyncPostAuthWaitState;

/**
 * @brief 仅移动的协程排空令牌（按值传入协程形参）
 * @details 即使协程帧在 initial_suspend() 挂起点尚未进入函数体即被销毁，
 *          析构函数也会原子递减 remaining 并唤醒排空等待者，杜绝死锁。
 */
class EtcdDrainToken
{
public:
    EtcdDrainToken() noexcept = default;
    explicit EtcdDrainToken(std::shared_ptr<EtcdWatchWorkerState> worker) noexcept;
    explicit EtcdDrainToken(std::shared_ptr<EtcdWatchDrainState> direct_drain) noexcept;

    EtcdDrainToken(const EtcdDrainToken&) = delete;
    EtcdDrainToken& operator=(const EtcdDrainToken&) = delete;

    EtcdDrainToken(EtcdDrainToken&& other) noexcept;
    EtcdDrainToken& operator=(EtcdDrainToken&& other) noexcept;

    ~EtcdDrainToken() noexcept;

    void release() noexcept;

private:
    std::shared_ptr<EtcdWatchWorkerState> m_worker;
    std::shared_ptr<EtcdWatchDrainState> m_direct_drain;
};

template <typename OpType>
struct AsyncEtcdIsTask : std::false_type
{
};

template <typename T>
struct AsyncEtcdIsTask<galay::kernel::Task<T>> : std::true_type
{
};

template <typename TaskType>
struct AsyncEtcdTaskValue
{
    using type = std::remove_cvref_t<decltype(std::declval<TaskType&>().await_resume())>;
};

template <typename T>
struct AsyncEtcdTaskValue<galay::kernel::Task<T>>
{
    using type = T;
};

template <class Fn>
using AsyncEtcdOperationResult = typename AsyncEtcdTaskValue<
    std::remove_cvref_t<std::invoke_result_t<Fn&, AsyncEtcdClient&>>>::type;

template <class Fn>
using AsyncEtcdOperationValue = typename AsyncEtcdOperationResult<Fn>::value_type;
} // namespace details

/**
 * @brief etcd 异步客户端
 */
class AsyncEtcdClient
{
public:
    using PipelineOpType = galay::etcd::PipelineOpType;
    using PipelineOp = galay::etcd::PipelineOp;
    using PipelineItemResult = galay::etcd::PipelineItemResult;
    using WatchTaskHandler = std::function<galay::kernel::Task<void>(EtcdWatchResponse)>;
    using WatchFunctionHandler = std::function<void(EtcdWatchResponse)>;
    using ConnectAwaitable = details::ConnectAwaitable;
    using CloseAwaitable = details::CloseAwaitable;
    using PostJsonAwaitable = details::PostJsonAwaitable;
    using PutAwaitable = details::PutAwaitable;
    using GetAwaitable = details::GetAwaitable;
    using DeleteAwaitable = details::DeleteAwaitable;
    using GrantLeaseAwaitable = details::GrantLeaseAwaitable;
    using KeepAliveAwaitable = details::KeepAliveAwaitable;
    using RevokeLeaseAwaitable = details::RevokeLeaseAwaitable;
    using PipelineAwaitable = details::PipelineAwaitable;
    using DrainToken = details::EtcdDrainToken;

    AsyncEtcdClient(galay::kernel::IOScheduler* scheduler,
                    EtcdConfig config = {});
    ~AsyncEtcdClient();

    AsyncEtcdClient(const AsyncEtcdClient&) = delete;
    AsyncEtcdClient& operator=(const AsyncEtcdClient&) = delete;
    AsyncEtcdClient(AsyncEtcdClient&&) = delete;
    AsyncEtcdClient& operator=(AsyncEtcdClient&&) = delete;

    ConnectAwaitable connect();
    /// 排空 Watch 回调。回调及其 co_await、when_all、when_any 分支或排空中的重复关闭返回 kInvalidParam。
    /// 独立 spawn 的任务具有独立身份，回调不得等待负责关闭本客户端的独立任务。
    CloseAwaitable close();

    PutAwaitable put(const std::string& key,
                     const std::string& value,
                     std::optional<int64_t> lease_id = std::nullopt);

    GetAwaitable get(const std::string& key,
                     bool prefix = false,
                     std::optional<int64_t> limit = std::nullopt);

    GetAwaitable get_prefix(const std::string& prefix_key,
                            std::optional<int64_t> limit = std::nullopt);

    DeleteAwaitable del(const std::string& key, bool prefix = false);

    GrantLeaseAwaitable grant_lease(int64_t ttl_seconds);
    KeepAliveAwaitable keep_alive_once(int64_t lease_id);
    RevokeLeaseAwaitable revoke_lease(int64_t lease_id);

    PipelineAwaitable pipeline(std::span<const PipelineOp> operations);
    PipelineAwaitable pipeline(std::vector<PipelineOp> operations);

    [[nodiscard]] EtcdClientStats get_stats() const;

    EtcdBoolResult watch(const std::string& key, WatchTaskHandler handler);
    EtcdBoolResult watch(const std::string& key, EtcdWatchOptions options, WatchTaskHandler handler);
    EtcdBoolResult watch(const std::string& key, WatchFunctionHandler handler);
    EtcdBoolResult watch(const std::string& key, EtcdWatchOptions options, WatchFunctionHandler handler);

    [[nodiscard]] bool connected() const;

private:
    friend class details::ConnectAwaitable;
    friend class details::CloseAwaitable;
    friend class details::PostJsonAwaitable;
    friend class details::JsonOpAwaitableBase;
    friend class details::PutAwaitable;
    friend class details::GetAwaitable;
    friend class details::DeleteAwaitable;
    friend class details::GrantLeaseAwaitable;
    friend class details::KeepAliveAwaitable;
    friend class details::RevokeLeaseAwaitable;
    friend class details::PipelineAwaitable;

    using WatchDrainState = details::EtcdWatchDrainState;
    using WatchWorkerState = details::EtcdWatchWorkerState;

    void reset_last_operation();
    void set_error(EtcdErrorType type, const std::string& message);
    void set_error(EtcdError error);

    [[nodiscard]] EtcdBoolResult current_bool_result() const;
    std::expected<std::string, EtcdError> resume_post_or_current(
        PostJsonAwaitable* post_awaitable);
    [[nodiscard]] std::string_view static_auth_token_view() const noexcept;
    [[nodiscard]] bool needs_password_auth_flow() const noexcept;
    [[nodiscard]] std::string build_serialized_post_request(std::string_view api_path,
                                                            std::string_view body) const;

    void retire_client_socket() noexcept;
    bool start_async_connect_task(std::shared_ptr<details::AsyncConnectWaitState>& out_state);
    bool start_async_post_with_auth_task(
        std::string api_path,
        std::string body,
        std::optional<std::chrono::milliseconds> timeout,
        std::shared_ptr<details::AsyncPostAuthWaitState>& out_state);

    EtcdBoolResult start_watch_worker(const std::string& key,
                                      EtcdWatchOptions options,
                                      std::function<void(EtcdWatchResponse)> dispatch);
    bool register_watch_worker(std::shared_ptr<WatchWorkerState> worker);
    void disable_watch_callbacks() noexcept;
    std::shared_ptr<std::atomic<bool>> ensure_watch_alive_gate();
    void stop_watch_workers();
    void begin_close_and_watch_drain(const std::shared_ptr<WatchDrainState>& drain);

private:
    galay::kernel::IOScheduler* m_scheduler;                              ///< IO 调度器指针
    EtcdConfig m_config;                                                   ///< 客户端配置
    EtcdNetworkConfig m_network_config;                                    ///< 网络配置
    std::string m_api_prefix;                                              ///< API 路径前缀
    std::string m_host_header;                                             ///< HTTP Host 头
    std::string m_endpoint_host;                                           ///< 端点主机名
    std::shared_ptr<details::SharedEtcdAuthTokenState> m_auth_state;       ///< 共享鉴权 token 状态
    std::shared_ptr<details::SharedEtcdWatchStats> m_watch_stats;          ///< 共享 Watch 计数状态
    std::shared_ptr<const details::EtcdClientSharedConfig> m_shared_config;///< 异步协程共享只读配置快照
    std::shared_ptr<details::EtcdWatchRegistry> m_watch_registry;          ///< 共享协程与 Watch 注册表
    std::optional<galay::kernel::Host> m_server_host;                      ///< 解析后的服务端主机地址
    std::string m_endpoint_error;                                          ///< 端点解析错误信息

    std::unique_ptr<galay::async::AsyncTcpSocket> m_socket;                ///< TCP 套接字
    std::unique_ptr<galay::http::HttpSession> m_http_session;              ///< HTTP 会话

    EtcdError m_last_error;                                                ///< 最后一次错误
    EtcdClientStats m_stats{};                                             ///< 统计快照
    galay::kernel::IPType m_ip_type = galay::kernel::IPType::IPV4;         ///< IP 协议类型
    uint16_t m_endpoint_port = 0;                                          ///< 端点端口
    bool m_endpoint_ipv6 = false;                                          ///< 端点是否为显式 IPv6
    bool m_endpoint_valid = false;                                         ///< 端点地址是否有效
    bool m_connected = false;                                              ///< 是否已连接
};

/**
 * @brief 异步 etcd 客户端构建器
 */
class AsyncEtcdClientBuilder
{
public:
    AsyncEtcdClientBuilder() = default;
    AsyncEtcdClientBuilder(AsyncEtcdClientBuilder&&) noexcept = default;
    AsyncEtcdClientBuilder& operator=(AsyncEtcdClientBuilder&&) noexcept = default;

    AsyncEtcdClientBuilder& scheduler(galay::kernel::IOScheduler* scheduler)
    {
        m_scheduler = scheduler;
        return *this;
    }

    AsyncEtcdClientBuilder& endpoint(std::string endpoint)
    {
        m_config.endpoint = std::move(endpoint);
        return *this;
    }

    AsyncEtcdClientBuilder& api_prefix(std::string prefix)
    {
        m_config.api_prefix = std::move(prefix);
        return *this;
    }

    AsyncEtcdClientBuilder& production_config(EtcdProductionConfig config)
    {
        if (!config.endpoints.empty()) {
            m_config.endpoint = config.endpoints.front();
        }
        m_config.production = std::move(config);
        return *this;
    }

    AsyncEtcdClientBuilder& request_timeout(std::chrono::milliseconds timeout)
    {
        m_config.request_timeout = timeout;
        return *this;
    }

    AsyncEtcdClientBuilder& buffer_size(size_t size)
    {
        m_config.buffer_size = size;
        return *this;
    }

    AsyncEtcdClientBuilder& keep_alive(bool enabled)
    {
        m_config.keepalive = enabled;
        return *this;
    }

    AsyncEtcdClientBuilder& tcp_no_delay(bool enabled)
    {
        m_config.tcp_no_delay = enabled;
        return *this;
    }

    AsyncEtcdClientBuilder& credentials(EtcdCredentialConfig credentials)
    {
        m_config.credentials = std::move(credentials);
        return *this;
    }

    AsyncEtcdClientBuilder& config(EtcdConfig config)
    {
        m_config = std::move(config);
        return *this;
    }

    AsyncEtcdClient build() const;

    [[nodiscard]] AsyncEtcdClientBuilder clone() const
    {
        return AsyncEtcdClientBuilder(*this);
    }

    EtcdConfig& build_config()
    {
        return m_config;
    }

    const EtcdConfig& build_config() const
    {
        return m_config;
    }

private:
    AsyncEtcdClientBuilder(const AsyncEtcdClientBuilder&) = default;
    AsyncEtcdClientBuilder& operator=(const AsyncEtcdClientBuilder&) = default;

    galay::kernel::IOScheduler* m_scheduler = nullptr;
    EtcdConfig m_config{};
};

class AsyncEtcdClusterClient;

/**
 * @brief AsyncEtcdClient 池租约
 */
class AsyncEtcdClientLease
{
public:
    AsyncEtcdClientLease() noexcept = default;
    AsyncEtcdClientLease(AsyncEtcdClientLease&& other) noexcept;
    AsyncEtcdClientLease& operator=(AsyncEtcdClientLease&& other) noexcept;
    AsyncEtcdClientLease(const AsyncEtcdClientLease&) = delete;
    AsyncEtcdClientLease& operator=(const AsyncEtcdClientLease&) = delete;
    ~AsyncEtcdClientLease();

    [[nodiscard]] AsyncEtcdClient* get() const noexcept;
    [[nodiscard]] AsyncEtcdClient& operator*() const noexcept;
    [[nodiscard]] AsyncEtcdClient* operator->() const noexcept;
    [[nodiscard]] explicit operator bool() const noexcept;
    void release() noexcept;

private:
    friend class AsyncEtcdClusterClient;

    AsyncEtcdClientLease(
        std::shared_ptr<details::AsyncEtcdClientPoolState> state,
        details::EtcdEndpointClientSlot<AsyncEtcdClient>* slot) noexcept;

    std::shared_ptr<details::AsyncEtcdClientPoolState> m_state;
    details::EtcdEndpointClientSlot<AsyncEtcdClient>* m_slot = nullptr;
    AsyncEtcdClient* m_client = nullptr;
};

using AsyncEtcdClientAcquireResult = std::expected<AsyncEtcdClientLease, EtcdError>;

/**
 * @brief 多端点 AsyncEtcdClient 集群客户端与无锁池
 */
class AsyncEtcdClusterClient
{
public:
    explicit AsyncEtcdClusterClient(galay::kernel::IOScheduler* scheduler = nullptr,
                                    EtcdConfig config = {});

private:
    AsyncEtcdClusterClient(const AsyncEtcdClusterClient&) = delete;
    AsyncEtcdClusterClient& operator=(const AsyncEtcdClusterClient&) = delete;
public:
    AsyncEtcdClusterClient(AsyncEtcdClusterClient&&) noexcept = default;
    AsyncEtcdClusterClient& operator=(AsyncEtcdClusterClient&&) noexcept = default;
    ~AsyncEtcdClusterClient() = default;

    [[nodiscard]] AsyncEtcdClientAcquireResult try_acquire();
    [[nodiscard]] galay::kernel::Task<AsyncEtcdClientAcquireResult> acquire_connected();

    template <class Fn>
    [[nodiscard]] auto with_client(Fn fn) -> galay::kernel::Task<
        std::expected<details::AsyncEtcdOperationValue<Fn>, EtcdError>>;

    [[nodiscard]] galay::kernel::Task<EtcdBoolResult> put(
        std::string key,
        std::string value,
        std::optional<int64_t> lease_id = std::nullopt);
    [[nodiscard]] galay::kernel::Task<EtcdGetResult> get(
        std::string key,
        bool prefix = false,
        std::optional<int64_t> limit = std::nullopt);
    [[nodiscard]] galay::kernel::Task<EtcdGetResult> get_prefix(
        std::string prefix_key,
        std::optional<int64_t> limit = std::nullopt);
    [[nodiscard]] galay::kernel::Task<EtcdDeleteResult> del(
        std::string key,
        bool prefix = false);
    [[nodiscard]] galay::kernel::Task<EtcdLeaseGrantResult> grant_lease(int64_t ttl_seconds);
    [[nodiscard]] galay::kernel::Task<EtcdLeaseGrantResult> keep_alive_once(int64_t lease_id);
    [[nodiscard]] galay::kernel::Task<EtcdBoolResult> revoke_lease(int64_t lease_id);
    [[nodiscard]] galay::kernel::Task<EtcdPipelineResult> pipeline(std::vector<PipelineOp> operations);

    [[nodiscard]] EtcdClientStats get_stats() const;
    [[nodiscard]] std::vector<EtcdEndpointHealthSnapshot> get_endpoint_snapshots() const;

    [[nodiscard]] size_t size() const noexcept;
    [[nodiscard]] size_t idle_count() const noexcept;
    [[nodiscard]] galay::kernel::IOScheduler* scheduler() const noexcept;

private:
    [[nodiscard]] static bool is_endpoint_unhealthy_error(const EtcdError& error) noexcept;
    [[nodiscard]] bool has_unhealthy_endpoints() const noexcept;
    [[nodiscard]] size_t max_retry_attempts() const noexcept;
    [[nodiscard]] std::chrono::milliseconds retry_backoff_for_attempt(size_t attempt) const noexcept;
    galay::kernel::Task<void> probe_due_endpoints();
    [[nodiscard]] AsyncEtcdClientAcquireResult acquire_for_attempt(
        std::optional<EtcdRetryDecision> retry,
        size_t& endpoint_index);
    void record_attempt_success(size_t endpoint_index);
    [[nodiscard]] EtcdRetryDecision record_attempt_failure(
        size_t endpoint_index,
        const EtcdError& error,
        bool endpoint_unhealthy,
        size_t attempt);

    std::shared_ptr<details::AsyncEtcdClientPoolState> m_state;
};

/**
 * @brief AsyncEtcdClusterClient 构建器
 */
class AsyncEtcdClusterClientBuilder
{
public:
    AsyncEtcdClusterClientBuilder() = default;
    AsyncEtcdClusterClientBuilder(AsyncEtcdClusterClientBuilder&&) noexcept = default;
    AsyncEtcdClusterClientBuilder& operator=(AsyncEtcdClusterClientBuilder&&) noexcept = default;

    AsyncEtcdClusterClientBuilder& scheduler(galay::kernel::IOScheduler* scheduler)
    {
        m_scheduler = scheduler;
        return *this;
    }

    AsyncEtcdClusterClientBuilder& endpoint(std::string endpoint)
    {
        m_config.endpoint = std::move(endpoint);
        return *this;
    }

    AsyncEtcdClusterClientBuilder& api_prefix(std::string prefix)
    {
        m_config.api_prefix = std::move(prefix);
        return *this;
    }

    AsyncEtcdClusterClientBuilder& production_config(EtcdProductionConfig config)
    {
        if (!config.endpoints.empty()) {
            m_config.endpoint = config.endpoints.front();
        }
        m_config.production = std::move(config);
        return *this;
    }

    AsyncEtcdClusterClientBuilder& connections_per_endpoint(size_t count)
    {
        m_config.production.connections_per_endpoint = count;
        return *this;
    }

    AsyncEtcdClusterClientBuilder& request_timeout(std::chrono::milliseconds timeout)
    {
        m_config.request_timeout = timeout;
        return *this;
    }

    AsyncEtcdClusterClientBuilder& buffer_size(size_t size)
    {
        m_config.buffer_size = size;
        return *this;
    }

    AsyncEtcdClusterClientBuilder& keep_alive(bool enabled)
    {
        m_config.keepalive = enabled;
        return *this;
    }

    AsyncEtcdClusterClientBuilder& credentials(EtcdCredentialConfig credentials)
    {
        m_config.credentials = std::move(credentials);
        return *this;
    }

    AsyncEtcdClusterClientBuilder& config(EtcdConfig config)
    {
        m_config = std::move(config);
        return *this;
    }

    AsyncEtcdClusterClient build() const;

    [[nodiscard]] AsyncEtcdClusterClientBuilder clone() const
    {
        return AsyncEtcdClusterClientBuilder(*this);
    }

    EtcdConfig& build_config()
    {
        return m_config;
    }

    const EtcdConfig& build_config() const
    {
        return m_config;
    }

private:
    AsyncEtcdClusterClientBuilder(const AsyncEtcdClusterClientBuilder&) = default;
    AsyncEtcdClusterClientBuilder& operator=(const AsyncEtcdClusterClientBuilder&) = default;

    EtcdConfig m_config{};
    galay::kernel::IOScheduler* m_scheduler = nullptr;
};

} // namespace galay::etcd

#include "../details/awaitable.h"

namespace galay::etcd {

template <class Fn>
auto AsyncEtcdClusterClient::with_client(Fn fn) -> galay::kernel::Task<
    std::expected<details::AsyncEtcdOperationValue<Fn>, EtcdError>>
{
    using ValueType = details::AsyncEtcdOperationValue<Fn>;
    using ResultType = details::AsyncEtcdOperationResult<Fn>;
    using InvokeResult = std::remove_cvref_t<std::invoke_result_t<Fn&, AsyncEtcdClient&>>;
    try {
        const size_t attempts = max_retry_attempts();
        std::optional<EtcdRetryDecision> retry;
        size_t endpoint_index = 0;
        EtcdError last_error(EtcdErrorType::kConnection, "async cluster operation failed");

        if (has_unhealthy_endpoints()) {
            (void)co_await probe_due_endpoints();
        }

        for (size_t attempt = 0; attempt < attempts; ++attempt) {
            auto lease_result = acquire_for_attempt(retry, endpoint_index);
            if (!lease_result.has_value()) {
                co_return std::unexpected(lease_result.error());
            }

            auto lease = std::move(*lease_result);
            if (!lease->connected()) {
                auto connected = co_await lease->connect();
                if (!connected.has_value()) {
                    last_error = connected.error();
                    const bool unhealthy = is_endpoint_unhealthy_error(last_error);
                    retry = record_attempt_failure(
                        endpoint_index, last_error, unhealthy, attempt);
                    lease.release();
                    if (retry == EtcdRetryDecision::FailFast) {
                        co_return std::unexpected(last_error);
                    }
                    const auto backoff = retry_backoff_for_attempt(attempt);
                    if (backoff.count() > 0) {
                        co_await galay::kernel::sleep(backoff);
                    }
                    continue;
                }
            }

            std::optional<ResultType> op_value_holder;
            if constexpr (details::AsyncEtcdIsTask<InvokeResult>::value) {
                auto operation_task_result = co_await std::invoke(fn, *lease);
                if (!operation_task_result.has_value()) {
                    co_return std::unexpected(EtcdError(
                        EtcdErrorType::kInternal,
                        std::string(operation_task_result.error().message())));
                }
                op_value_holder.emplace(std::move(operation_task_result.value()));
            } else {
                op_value_holder.emplace(co_await std::invoke(fn, *lease));
            }

            auto& op_value = *op_value_holder;
            if (op_value.has_value()) {
                record_attempt_success(endpoint_index);
                if constexpr (std::is_void_v<ValueType>) {
                    co_return std::expected<ValueType, EtcdError>{};
                } else {
                    co_return std::move(*op_value);
                }
            }

            last_error = op_value.error();
            const bool unhealthy = is_endpoint_unhealthy_error(last_error);
            if (unhealthy) {
                // 网络级故障时异步关闭损坏会话，确保后续尝试重建新连接。
                [[maybe_unused]] auto close_res = co_await lease->close();
            }
            retry = record_attempt_failure(
                endpoint_index, last_error, unhealthy, attempt);
            lease.release();
            if (retry == EtcdRetryDecision::FailFast) {
                co_return std::unexpected(last_error);
            }
            const auto backoff = retry_backoff_for_attempt(attempt);
            if (backoff.count() > 0) {
                co_await galay::kernel::sleep(backoff);
            }
        }

        co_return std::unexpected(last_error);
    } catch (const std::exception& ex) {
        EtcdError err(EtcdErrorType::kInternal);
        try {
            err = EtcdError(EtcdErrorType::kInternal, ex.what());
        } catch (...) {
            err = EtcdError(EtcdErrorType::kInternal);
        }
        co_return std::unexpected(std::move(err));
    } catch (...) {
        co_return std::unexpected(EtcdError(EtcdErrorType::kInternal));
    }
}

inline AsyncEtcdClient AsyncEtcdClientBuilder::build() const
{
    return AsyncEtcdClient(m_scheduler, m_config);
}

inline AsyncEtcdClusterClient AsyncEtcdClusterClientBuilder::build() const
{
    return AsyncEtcdClusterClient(m_scheduler, m_config);
}

} // namespace galay::etcd

#endif // GALAY_ETCD_ASYNC_ETCD_CLIENT_H
