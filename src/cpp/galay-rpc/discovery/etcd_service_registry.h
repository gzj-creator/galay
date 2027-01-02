/**
 * @file etcd_service_registry.h
 * @brief RPC etcd注册中心适配接口
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 默认提供无外部依赖的fake contract；当构建同时启用 galay-etcd 时，
 *          EtcdServiceRegistry 使用真实 etcd KV 作为服务注册中心，支持持久连接复用、
 *          Lease 自动续期、跨进程后台 Watch 同步与非阻塞协程服务发现。
 */

#ifndef GALAY_RPC_ETCD_SERVICE_REGISTRY_H
#define GALAY_RPC_ETCD_SERVICE_REGISTRY_H

#include "../kernel/rpc_endpoint_cache.h"
#include "../details/rpc_spin_guard.h"
#include "../protoc/rpc_error.h"
#include "../common/rpc_log.h"
#include "../../galay-kernel/core/runtime.h"

#ifdef GALAY_RPC_HAS_ETCD
#include "../../galay-etcd/sync/etcd_client.h"
#endif

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <concepts>
#include <cctype>
#include <condition_variable>
#include <expected>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace galay::rpc
{

struct RpcEtcdRegistryConfig {
    std::string endpoint;  ///< etcd HTTP endpoint，例如 http://127.0.0.1:2379
    std::string api_prefix = "/v3";  ///< etcd v3 REST API 前缀
    std::string prefix = "/galay/rpc";  ///< 默认注册根路径
    /**
     * @brief endpoint key模板
     * @details 支持 `{prefix}`、`{service}`、`{instance}` 占位符。discover 使用
     *          `{instance}` 之前的模板片段作为前缀查询范围。
     */
    std::string key_template = "{prefix}/{service}/{instance}";
    std::chrono::milliseconds request_timeout{3000};  ///< etcd 单次请求超时
    int64_t lease_ttl_seconds = 15;  ///< 注册 endpoint 绑定的租约秒数（<=0 表示不绑定租约）
    std::chrono::milliseconds watch_poll_interval{500};  ///< 后台跨进程 watch 同步间隔
};

class FakeEtcdServiceRegistry {
public:
    FakeEtcdServiceRegistry() = default;

    std::expected<void, RpcError> register_endpoint(const RpcEndpointInfo& endpoint) {
        auto& endpoints = m_services[endpoint.service];
        auto it = std::find_if(endpoints.begin(), endpoints.end(), [&](const RpcEndpointInfo& item) {
            return item.instance_id == endpoint.instance_id;
        });
        const bool is_new = (it == endpoints.end());
        if (is_new) {
            endpoints.push_back(endpoint);
        } else {
            *it = endpoint;
        }
        notify(endpoint.service,
               is_new ? RpcEndpointEvent::add(endpoint) : RpcEndpointEvent::update(endpoint));
        return {};
    }

    std::expected<void, RpcError> deregister_endpoint(const std::string& service,
                                                      const std::string& instance_id) {
        auto& endpoints = m_services[service];
        std::erase_if(endpoints, [&](const RpcEndpointInfo& item) {
            return item.instance_id == instance_id;
        });
        notify(service, RpcEndpointEvent::remove(service, instance_id));
        return {};
    }

    std::expected<std::vector<RpcEndpointInfo>, RpcError> discover(const std::string& service) const {
        auto it = m_services.find(service);
        if (it == m_services.end()) {
            return std::vector<RpcEndpointInfo>{};
        }
        return it->second;
    }

    galay::kernel::Task<std::expected<std::vector<RpcEndpointInfo>, RpcError>> discover_async(
        std::string service) const {
        co_return discover(service);
    }

    /**
     * @brief 订阅指定服务的 endpoint 变更事件，返回可用于 unwatch 的订阅 ID。
     */
    std::expected<uint64_t, RpcError> watch(
        const std::string& service,
        std::function<void(const RpcEndpointEvent&)> event_callback) {
        const uint64_t id = ++m_next_watcher_id;
        auto existing = m_services.find(service);
        if (existing != m_services.end() && event_callback) {
            for (const auto& ep : existing->second) {
                event_callback(RpcEndpointEvent::update(ep));
            }
        }
        m_watchers[service].push_back(Watcher{id, std::move(event_callback)});
        return id;
    }

    void unwatch(const std::string& service, uint64_t watch_id) noexcept {
        if (watch_id == 0) {
            return;
        }
        auto it = m_watchers.find(service);
        if (it == m_watchers.end()) {
            return;
        }
        std::erase_if(it->second, [watch_id](const Watcher& w) {
            return w.id == watch_id;
        });
        if (it->second.empty()) {
            m_watchers.erase(it);
        }
    }

private:
    struct Watcher {
        uint64_t id = 0;
        std::function<void(const RpcEndpointEvent&)> event_callback;
    };

    void notify(const std::string& service, const RpcEndpointEvent& event) {
        auto it = m_watchers.find(service);
        if (it == m_watchers.end()) {
            return;
        }
        std::vector<std::function<void(const RpcEndpointEvent&)>> callbacks;
        callbacks.reserve(it->second.size());
        for (auto& watcher : it->second) {
            if (watcher.event_callback) {
                callbacks.push_back(watcher.event_callback);
            }
        }
        for (auto& cb : callbacks) {
            cb(event);
        }
    }

    uint64_t m_next_watcher_id = 0;
    std::unordered_map<std::string, std::vector<RpcEndpointInfo>> m_services;
    std::unordered_map<std::string, std::vector<Watcher>> m_watchers;
};

namespace detail {

template <typename F>
inline auto submit_registry_blocking(galay::kernel::BlockingExecutor& executor, F&& func)
    -> std::expected<galay::kernel::JoinHandle<std::invoke_result_t<std::decay_t<F>&>>, RpcError>
{
    using Fn = std::decay_t<F>;
    using Result = std::invoke_result_t<Fn&>;

    auto completion = std::make_shared<galay::kernel::TaskCompletionState<Result>>();
    auto submitted = executor.submit([completion, function = Fn(std::forward<F>(func))]() mutable {
        if constexpr (std::is_void_v<Result>) {
            std::invoke(function);
            completion->set_value();
        } else {
            completion->set_value(std::invoke(function));
        }
    });
    if (!submitted.has_value()) {
        return std::unexpected(
            RpcError(RpcErrorCode::kInternalError, std::string(submitted.error().message())));
    }
    return galay::kernel::JoinHandle<Result>(std::move(completion));
}

} // namespace detail

class EtcdServiceRegistry {
public:
    explicit EtcdServiceRegistry(RpcEtcdRegistryConfig config)
        : m_config(std::move(config))
    {
    }

    ~EtcdServiceRegistry() {
        m_fallback_executor.stop();
        stop_background_worker();
#ifdef GALAY_RPC_HAS_ETCD
        std::lock_guard<std::mutex> lock(m_etcd_mutex);
        if (m_client != nullptr && m_client->connected()) {
            if (m_lease_id > 0) {
                // 析构阶段尽最大努力吊销租约，避免僵尸实例残留到 TTL 过期。
                [[maybe_unused]] auto revoked = m_client->revoke_lease(m_lease_id);
                m_lease_id = 0;
            }
            // 析构阶段关闭持久连接，忽略对端已关闭的返回状态。
            [[maybe_unused]] auto closed = m_client->close();
        }
        m_client.reset();
#endif
    }

    EtcdServiceRegistry(const EtcdServiceRegistry&) = delete;
    EtcdServiceRegistry& operator=(const EtcdServiceRegistry&) = delete;
    EtcdServiceRegistry(EtcdServiceRegistry&&) = delete;
    EtcdServiceRegistry& operator=(EtcdServiceRegistry&&) = delete;

    std::expected<void, RpcError> integration_available() const {
        if (m_config.endpoint.empty()) {
            return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                            "GALAY_ETCD_ENDPOINT is empty"));
        }
#ifdef GALAY_RPC_HAS_ETCD
        std::lock_guard<std::mutex> lock(m_etcd_mutex);
        return ensure_connected_locked();
#else
        return std::unexpected(no_etcd_support());
#endif
    }

    /**
     * @brief 注册或更新一个 endpoint 到 etcd（自动复用持久连接并绑定续期租约）。
     * @param endpoint 服务端点
     * @return 成功或 etcd/RPC 参数错误。
     */
    std::expected<void, RpcError> register_endpoint(const RpcEndpointInfo& endpoint) {
        auto validated = validate_endpoint(endpoint);
        if (!validated.has_value()) {
            return std::unexpected(validated.error());
        }
        auto key = key_for(endpoint.service, endpoint.instance_id);
        if (!key.has_value()) {
            return std::unexpected(key.error());
        }
#ifdef GALAY_RPC_HAS_ETCD
        const std::string encoded = encode_endpoint(endpoint);
        bool is_new = true;
        {
            std::lock_guard<std::mutex> lock(m_etcd_mutex);
            if (m_config.endpoint.empty()) {
                return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                                "GALAY_ETCD_ENDPOINT is empty"));
            }
            auto put_res = put_with_lease_locked(*key, encoded);
            if (!put_res.has_value()) {
                return std::unexpected(put_res.error());
            }
            auto existing = m_registered_endpoints.find(*key);
            is_new = (existing == m_registered_endpoints.end());
            m_registered_endpoints[*key] = RegisteredEndpoint{*key, encoded, endpoint};
            record_local_watch_upsert_locked(endpoint, encoded);
            if (m_config.lease_ttl_seconds > 0) {
                if (auto bg_res = ensure_background_worker_locked(); !bg_res.has_value()) {
                    return std::unexpected(bg_res.error());
                }
            }
        }
        notify(endpoint.service,
               is_new ? RpcEndpointEvent::add(endpoint) : RpcEndpointEvent::update(endpoint));
        return {};
#else
        return std::unexpected(no_etcd_support());
#endif
    }

    /**
     * @brief 从 etcd 删除一个 endpoint。
     * @param service 服务名称
     * @param instance_id 服务实例标识符
     * @return 删除请求成功或 etcd/RPC 参数错误；不存在的 key 视为成功。
     */
    std::expected<void, RpcError> deregister_endpoint(const std::string& service,
                                                      const std::string& instance_id) {
        auto key = key_for(service, instance_id);
        if (!key.has_value()) {
            return std::unexpected(key.error());
        }
#ifdef GALAY_RPC_HAS_ETCD
        {
            std::lock_guard<std::mutex> lock(m_etcd_mutex);
            auto deleted = execute_with_reconnect_locked(
                "etcd delete",
                [&](galay::etcd::EtcdClient& client) { return client.del(*key); });
            if (!deleted.has_value()) {
                return std::unexpected(deleted.error());
            }
            m_registered_endpoints.erase(*key);
            record_local_watch_remove_locked(service, instance_id);
        }
        notify(service, RpcEndpointEvent::remove(service, instance_id));
        return {};
#else
        return std::unexpected(no_etcd_support());
#endif
    }

    /**
     * @brief 按服务名前缀查询 etcd endpoint（复用持久连接）。
     * @param service 服务名称
     * @return 可解析的 endpoint 列表。单个脏值会被跳过，避免影响同服务健康实例。
     */
    std::expected<std::vector<RpcEndpointInfo>, RpcError> discover(const std::string& service) const {
        auto prefix = service_prefix(service);
        if (!prefix.has_value()) {
            return std::unexpected(prefix.error());
        }
#ifdef GALAY_RPC_HAS_ETCD
        std::lock_guard<std::mutex> lock(m_etcd_mutex);
        return discover_prefix_locked(service, *prefix);
#else
        return std::unexpected(no_etcd_support());
#endif
    }

    /**
     * @brief 非阻塞协程服务发现（通过 Runtime 或惰性 BlockingExecutor 执行，绝不阻塞 IOScheduler）。
     */
    galay::kernel::Task<std::expected<std::vector<RpcEndpointInfo>, RpcError>> discover_async(
        std::string service) const {
        if (auto handle = galay::kernel::RuntimeHandle::try_current();
            handle.has_value() && handle->is_valid()) {
            auto spawned = handle->spawn_blocking([this, svc = std::move(service)]() {
                return this->discover(svc);
            });
            if (!spawned.has_value()) {
                co_return std::unexpected(
                    RpcError(RpcErrorCode::kInternalError,
                             std::string(spawned.error().message())));
            }
            auto joined = co_await std::move(*spawned);
            if (!joined.has_value()) {
                co_return std::unexpected(
                    RpcError(RpcErrorCode::kInternalError,
                             std::string(joined.error().message())));
            }
            co_return std::move(*joined);
        }
        auto spawned = detail::submit_registry_blocking(
            m_fallback_executor,
            [this, svc = std::move(service)]() { return this->discover(svc); });
        if (!spawned.has_value()) {
            co_return std::unexpected(std::move(spawned.error()));
        }
        auto joined = co_await std::move(*spawned);
        if (!joined.has_value()) {
            co_return std::unexpected(
                RpcError(RpcErrorCode::kInternalError,
                         std::string(joined.error().message())));
        }
        co_return std::move(*joined);
    }

    /**
     * @brief 订阅 endpoint 变更事件，并在启用 etcd 时启动后台跨进程增量同步。
     * @param service 服务名称
     * @param event_callback 增量变更回调
     * @return 成功时返回非零订阅 ID（配合 unwatch 取消），失败时返回 RpcError。
     */
    std::expected<uint64_t, RpcError> watch(
        const std::string& service,
        std::function<void(const RpcEndpointEvent&)> event_callback) {
        auto prefix = service_prefix(service);
        if (!prefix.has_value()) {
            return std::unexpected(prefix.error());
        }

        std::vector<RpcEndpointEvent> initial_events;
        uint64_t id = 0;
        auto initial_callback = event_callback;
        {
#ifdef GALAY_RPC_HAS_ETCD
            std::lock_guard<std::mutex> etcd_lock(m_etcd_mutex);
#endif
            std::unique_lock<std::mutex> watch_lock(m_watch_mutex);
#ifdef GALAY_RPC_HAS_ETCD
            if (!m_config.endpoint.empty()) {
                // Take the initial snapshot from the same revision as the polling
                // cursor. A second subscriber must not consume another's deltas.
                auto it = m_watched_snapshots.find(service);
                if (it == m_watched_snapshots.end()) {
                    watch_lock.unlock();
                    auto initial = sync_watched_service_locked(service, *prefix, true);
                    if (!initial) {
                        return std::unexpected(initial.error());
                    }
                    watch_lock.lock();
                    initial_events = std::move(*initial);
                    m_watched_prefixes[service] = *prefix;
                    if (auto bg_res = ensure_background_worker_locked(); !bg_res.has_value()) {
                        m_watched_prefixes.erase(service);
                        m_watched_snapshots.erase(service);
                        return std::unexpected(bg_res.error());
                    }
                } else {
                    initial_events.reserve(it->second.size());
                    for (const auto& [_, entry] : it->second) {
                        initial_events.push_back(RpcEndpointEvent::add(entry.endpoint));
                    }
                }
            }
#endif
            id = ++m_next_watcher_id;
            m_watchers[service].push_back(Watcher{id, std::move(event_callback)});
        }
        if (initial_callback) {
            for (const auto& event : initial_events) {
                initial_callback(event);
            }
        }
        return id;
    }

    /**
     * @brief 非阻塞协程 watch 注册（通过 Runtime 或惰性 BlockingExecutor 执行，绝不阻塞 IOScheduler）。
     */
    galay::kernel::Task<std::expected<uint64_t, RpcError>> watch_async(
        std::string service,
        std::function<void(const RpcEndpointEvent&)> event_callback) {
        if (auto handle = galay::kernel::RuntimeHandle::try_current();
            handle.has_value() && handle->is_valid()) {
            auto spawned = handle->spawn_blocking(
                [this, svc = std::move(service), cb = std::move(event_callback)]() mutable {
                    return this->watch(svc, std::move(cb));
                });
            if (!spawned.has_value()) {
                co_return std::unexpected(
                    RpcError(RpcErrorCode::kInternalError,
                             std::string(spawned.error().message())));
            }
            auto joined = co_await std::move(*spawned);
            if (!joined.has_value()) {
                co_return std::unexpected(
                    RpcError(RpcErrorCode::kInternalError,
                             std::string(joined.error().message())));
            }
            co_return std::move(*joined);
        }
        auto spawned = detail::submit_registry_blocking(
            m_fallback_executor,
            [this, svc = std::move(service), cb = std::move(event_callback)]() mutable {
                return this->watch(svc, std::move(cb));
            });
        if (!spawned.has_value()) {
            co_return std::unexpected(std::move(spawned.error()));
        }
        auto joined = co_await std::move(*spawned);
        if (!joined.has_value()) {
            co_return std::unexpected(
                RpcError(RpcErrorCode::kInternalError,
                         std::string(joined.error().message())));
        }
        co_return std::move(*joined);
    }

    void unwatch(const std::string& service, uint64_t watch_id) noexcept {
        if (watch_id == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(m_watch_mutex);
        auto it = m_watchers.find(service);
        if (it == m_watchers.end()) {
            return;
        }
        std::erase_if(it->second, [watch_id](const Watcher& w) {
            return w.id == watch_id;
        });
        if (it->second.empty()) {
            m_watchers.erase(it);
#ifdef GALAY_RPC_HAS_ETCD
            m_watched_prefixes.erase(service);
            m_watched_snapshots.erase(service);
#endif
        }
    }

private:
    struct Watcher {
        uint64_t id = 0;
        std::function<void(const RpcEndpointEvent&)> event_callback;
    };

#ifdef GALAY_RPC_HAS_ETCD
    struct RegisteredEndpoint {
        std::string key;
        std::string encoded;
        RpcEndpointInfo endpoint;
    };

    struct WatchedEntry {
        std::string encoded;
        RpcEndpointInfo endpoint;
    };
#endif

    static std::expected<void, RpcError> validate_endpoint(const RpcEndpointInfo& endpoint) {
        if (endpoint.host.empty() || endpoint.port == 0 || endpoint.service.empty() ||
            endpoint.instance_id.empty()) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "RPC endpoint is missing host, port, service, or instance_id"));
        }
        return {};
    }

    static bool is_hex(char ch) {
        return std::isdigit(static_cast<unsigned char>(ch)) ||
               (ch >= 'a' && ch <= 'f') ||
               (ch >= 'A' && ch <= 'F');
    }

    static int hex_value(char ch) {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return 10 + ch - 'a';
        return 10 + ch - 'A';
    }

    static char hex_digit(unsigned value) {
        return static_cast<char>(value < 10 ? '0' + value : 'A' + (value - 10));
    }

    static std::string escape_value(std::string_view value) {
        std::string escaped;
        escaped.reserve(value.size());
        for (unsigned char ch : value) {
            if (ch == '%' || ch == '\n' || ch == '\r' || ch == '=') {
                escaped.push_back('%');
                escaped.push_back(hex_digit((ch >> 4U) & 0xFU));
                escaped.push_back(hex_digit(ch & 0xFU));
            } else {
                escaped.push_back(static_cast<char>(ch));
            }
        }
        return escaped;
    }

    static std::expected<std::string, RpcError> unescape_value(std::string_view value) {
        std::string unescaped;
        unescaped.reserve(value.size());
        for (size_t i = 0; i < value.size(); ++i) {
            if (value[i] != '%') {
                unescaped.push_back(value[i]);
                continue;
            }
            if (i + 2 >= value.size() || !is_hex(value[i + 1]) || !is_hex(value[i + 2])) {
                return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                                "invalid escaped endpoint value"));
            }
            const auto decoded = static_cast<char>((hex_value(value[i + 1]) << 4) |
                                                   hex_value(value[i + 2]));
            unescaped.push_back(decoded);
            i += 2;
        }
        return unescaped;
    }

    static std::string escape_key_component(std::string_view value) {
        std::string escaped;
        escaped.reserve(value.size());
        for (unsigned char ch : value) {
            if (ch == '/' || ch == '%' || std::iscntrl(ch)) {
                escaped.push_back('%');
                escaped.push_back(hex_digit((ch >> 4U) & 0xFU));
                escaped.push_back(hex_digit(ch & 0xFU));
            } else {
                escaped.push_back(static_cast<char>(ch));
            }
        }
        return escaped;
    }

    static std::string status_name(RpcEndpointStatus status) {
        switch (status) {
            case RpcEndpointStatus::Serving:
                return "Serving";
            case RpcEndpointStatus::Draining:
                return "Draining";
            case RpcEndpointStatus::Unavailable:
                return "Unavailable";
        }
        return "Unavailable";
    }

    static std::expected<RpcEndpointStatus, RpcError> parse_status(std::string_view value) {
        if (value == "Serving") return RpcEndpointStatus::Serving;
        if (value == "Draining") return RpcEndpointStatus::Draining;
        if (value == "Unavailable") return RpcEndpointStatus::Unavailable;
        return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                        "invalid endpoint status"));
    }

    static bool parse_unsigned(std::string_view value, uint64_t& out) {
        const char* begin = value.data();
        const char* end = begin + value.size();
        auto [ptr, ec] = std::from_chars(begin, end, out);
        return ec == std::errc() && ptr == end;
    }

    static std::string encode_endpoint(const RpcEndpointInfo& endpoint) {
        std::string value;
        value += "host=" + escape_value(endpoint.host) + "\n";
        value += "port=" + std::to_string(endpoint.port) + "\n";
        value += "service=" + escape_value(endpoint.service) + "\n";
        value += "instance_id=" + escape_value(endpoint.instance_id) + "\n";
        value += "weight=" + std::to_string(endpoint.weight) + "\n";
        value += "status=" + status_name(endpoint.status) + "\n";
        value += "version=" + escape_value(endpoint.version) + "\n";
        value += "zone=" + escape_value(endpoint.zone) + "\n";
        for (const auto& [key, item] : endpoint.metadata) {
            value += "metadata." + escape_value(key) + "=" + escape_value(item) + "\n";
        }
        return value;
    }

    static std::expected<RpcEndpointInfo, RpcError> decode_endpoint(std::string_view value) {
        RpcEndpointInfo endpoint;
        size_t cursor = 0;
        while (cursor <= value.size()) {
            size_t line_end = value.find('\n', cursor);
            if (line_end == std::string_view::npos) {
                line_end = value.size();
            }
            auto line = value.substr(cursor, line_end - cursor);
            if (!line.empty() && line.back() == '\r') {
                line.remove_suffix(1);
            }
            if (!line.empty()) {
                const size_t equals = line.find('=');
                if (equals == std::string_view::npos) {
                    return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                                    "malformed endpoint value"));
                }
                const auto key = line.substr(0, equals);
                auto decoded = unescape_value(line.substr(equals + 1));
                if (!decoded.has_value()) {
                    return std::unexpected(decoded.error());
                }
                if (key == "host") {
                    endpoint.host = std::move(*decoded);
                } else if (key == "port") {
                    uint64_t parsed = 0;
                    if (!parse_unsigned(*decoded, parsed) || parsed > 65535) {
                        return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                                        "invalid endpoint port"));
                    }
                    endpoint.port = static_cast<uint16_t>(parsed);
                } else if (key == "service") {
                    endpoint.service = std::move(*decoded);
                } else if (key == "instance_id") {
                    endpoint.instance_id = std::move(*decoded);
                } else if (key == "weight") {
                    uint64_t parsed = 0;
                    if (!parse_unsigned(*decoded, parsed) ||
                        parsed > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
                        return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                                        "invalid endpoint weight"));
                    }
                    endpoint.weight = static_cast<uint32_t>(parsed);
                } else if (key == "status") {
                    auto status = parse_status(*decoded);
                    if (!status.has_value()) {
                        return std::unexpected(status.error());
                    }
                    endpoint.status = *status;
                } else if (key == "version") {
                    endpoint.version = std::move(*decoded);
                } else if (key == "zone") {
                    endpoint.zone = std::move(*decoded);
                } else if (key.starts_with("metadata.")) {
                    auto metadata_key = unescape_value(key.substr(std::string_view("metadata.").size()));
                    if (!metadata_key.has_value()) {
                        return std::unexpected(metadata_key.error());
                    }
                    endpoint.metadata.emplace(std::move(*metadata_key), std::move(*decoded));
                }
            }
            if (line_end == value.size()) {
                break;
            }
            cursor = line_end + 1;
        }
        auto validated = validate_endpoint(endpoint);
        if (!validated.has_value()) {
            return std::unexpected(validated.error());
        }
        return endpoint;
    }

    static void replace_all(std::string& value, std::string_view from, std::string_view to) {
        size_t pos = 0;
        while ((pos = value.find(from, pos)) != std::string::npos) {
            value.replace(pos, from.size(), to);
            pos += to.size();
        }
    }

    static std::string normalize_key(std::string key) {
        std::string normalized;
        normalized.reserve(key.size() + 1);
        bool last_slash = false;
        for (char ch : key) {
            if (ch == '/') {
                if (!last_slash) {
                    normalized.push_back(ch);
                }
                last_slash = true;
            } else {
                normalized.push_back(ch);
                last_slash = false;
            }
        }
        if (normalized.empty() || normalized.front() != '/') {
            normalized.insert(normalized.begin(), '/');
        }
        return normalized;
    }

    static std::expected<void, RpcError> validate_key_template(std::string_view key_template) {
        if (key_template.find("{prefix}") == std::string_view::npos ||
            key_template.find("{service}") == std::string_view::npos ||
            key_template.find("{instance}") == std::string_view::npos) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "etcd key_template must contain {prefix}, {service}, and {instance}"));
        }
        return {};
    }

    std::expected<std::string, RpcError> key_for(const std::string& service,
                                                 const std::string& instance_id) const {
        auto valid = validate_key_template(m_config.key_template);
        if (!valid.has_value()) {
            return std::unexpected(valid.error());
        }
        std::string key = m_config.key_template;
        replace_all(key, "{prefix}", m_config.prefix);
        replace_all(key, "{service}", escape_key_component(service));
        replace_all(key, "{instance}", escape_key_component(instance_id));
        return normalize_key(std::move(key));
    }

    std::expected<std::string, RpcError> service_prefix(const std::string& service) const {
        auto valid = validate_key_template(m_config.key_template);
        if (!valid.has_value()) {
            return std::unexpected(valid.error());
        }
        const size_t instance_pos = m_config.key_template.find("{instance}");
        std::string prefix_template = m_config.key_template.substr(0, instance_pos);
        replace_all(prefix_template, "{prefix}", m_config.prefix);
        replace_all(prefix_template, "{service}", escape_key_component(service));
        return normalize_key(std::move(prefix_template));
    }

#ifdef GALAY_RPC_HAS_ETCD
    galay::etcd::EtcdConfig make_etcd_config() const {
        galay::etcd::EtcdConfig config;
        config.endpoint = m_config.endpoint;
        config.api_prefix = m_config.api_prefix;
        config.request_timeout = m_config.request_timeout;
        return config;
    }

    static RpcError from_etcd_error(const char* operation, const galay::etcd::EtcdError& error) {
        return RpcError(RpcErrorCode::kUnavailable,
                        std::string(operation) + " failed: " + error.message());
    }

    void reset_client_locked() const {
        if (m_client != nullptr) {
            // 重建连接前尝试关闭旧 socket，忽略底层断连错误。
            [[maybe_unused]] auto closed = m_client->close();
            m_client.reset();
        }
    }

    std::expected<void, RpcError> ensure_connected_locked() const {
        if (m_config.endpoint.empty()) {
            return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                            "GALAY_ETCD_ENDPOINT is empty"));
        }
        if (m_client != nullptr && m_client->connected()) {
            return {};
        }
        m_client = std::make_unique<galay::etcd::EtcdClient>(make_etcd_config());
        auto connected = m_client->connect();
        if (!connected.has_value()) {
            m_client.reset();
            return std::unexpected(from_etcd_error("etcd connect", connected.error()));
        }
        if (!connected.value()) {
            m_client.reset();
            return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                            "etcd connect returned false"));
        }
        return {};
    }

    template <typename Fn>
    auto execute_with_reconnect_locked(const char* op_name, Fn&& fn) const
        -> std::expected<typename std::invoke_result_t<Fn&, galay::etcd::EtcdClient&>::value_type, RpcError> {
        const bool had_warm_client = (m_client != nullptr && m_client->connected());
        auto connected = ensure_connected_locked();
        if (!connected.has_value()) {
            return std::unexpected(connected.error());
        }
        auto first = fn(*m_client);
        if (first.has_value()) {
            return std::move(*first);
        }
        if (!had_warm_client) {
            return std::unexpected(from_etcd_error(op_name, first.error()));
        }
        reset_client_locked();
        auto reconnected = ensure_connected_locked();
        if (!reconnected.has_value()) {
            return std::unexpected(reconnected.error());
        }
        auto retried = fn(*m_client);
        if (!retried.has_value()) {
            return std::unexpected(from_etcd_error(op_name, retried.error()));
        }
        return std::move(*retried);
    }

    std::expected<int64_t, RpcError> ensure_lease_locked() {
        if (m_lease_id <= 0) {
            const int64_t ttl = std::max<int64_t>(1, m_config.lease_ttl_seconds);
            auto granted = execute_with_reconnect_locked(
                "etcd grant_lease",
                [ttl](galay::etcd::EtcdClient& client) { return client.grant_lease(ttl); });
            if (!granted) {
                return std::unexpected(granted.error());
            }
            if (*granted <= 0) {
                return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                                "etcd grant_lease returned non-positive lease id"));
            }
            m_lease_id = *granted;
            m_replay_pending = !m_registered_endpoints.empty();
        }
        if (m_replay_pending) {
            // Both registration and keepalive can replace the shared lease.
            // Keep retrying partial replays even if the new lease is healthy.
            for (const auto& [key, entry] : m_registered_endpoints) {
                auto restored = execute_with_reconnect_locked(
                    "etcd reput",
                    [&](galay::etcd::EtcdClient& client) {
                        return client.put(key, entry.encoded, m_lease_id);
                    });
                if (!restored) {
                    return std::unexpected(restored.error());
                }
                if (!*restored) {
                    return std::unexpected(RpcError(RpcErrorCode::kUnavailable, "etcd reput returned false"));
                }
            }
            m_replay_pending = false;
        }
        return m_lease_id;
    }

    std::expected<void, RpcError> put_with_lease_locked(const std::string& key,
                                                        const std::string& encoded) {
        if (m_config.lease_ttl_seconds <= 0) {
            auto stored = execute_with_reconnect_locked(
                "etcd put",
                [&](galay::etcd::EtcdClient& client) { return client.put(key, encoded); });
            if (!stored.has_value()) {
                return std::unexpected(stored.error());
            }
            return {};
        }

        auto lease_id = ensure_lease_locked();
        if (!lease_id.has_value()) {
            return std::unexpected(lease_id.error());
        }
        auto stored = execute_with_reconnect_locked(
            "etcd put",
            [&](galay::etcd::EtcdClient& client) { return client.put(key, encoded, *lease_id); });
        if (stored.has_value()) {
            return {};
        }

        // 租约可能已过期：重新申请租约并重试一次写入。
        m_lease_id = 0;
        lease_id = ensure_lease_locked();
        if (!lease_id.has_value()) {
            return std::unexpected(lease_id.error());
        }
        stored = execute_with_reconnect_locked(
            "etcd put",
            [&](galay::etcd::EtcdClient& client) { return client.put(key, encoded, *lease_id); });
        if (!stored.has_value()) {
            return std::unexpected(stored.error());
        }
        return {};
    }

    std::expected<std::vector<RpcEndpointInfo>, RpcError> discover_prefix_locked(
        const std::string& service,
        const std::string& prefix) const {
        auto values = execute_with_reconnect_locked(
            "etcd get",
            [&](galay::etcd::EtcdClient& client) { return client.get(prefix, true); });
        if (!values.has_value()) {
            return std::unexpected(values.error());
        }
        std::vector<RpcEndpointInfo> endpoints;
        endpoints.reserve(values->size());
        for (const auto& item : *values) {
            auto parsed = decode_endpoint(item.value);
            if (!parsed.has_value() || parsed->service != service) {
                continue;
            }
            endpoints.push_back(std::move(*parsed));
        }
        return endpoints;
    }

    void record_local_watch_upsert_locked(const RpcEndpointInfo& endpoint,
                                          const std::string& encoded) {
        std::lock_guard<std::mutex> lock(m_watch_mutex);
        auto svc_it = m_watched_snapshots.find(endpoint.service);
        if (svc_it == m_watched_snapshots.end()) {
            return;
        }
        svc_it->second[endpoint.instance_id] = WatchedEntry{encoded, endpoint};
    }

    void record_local_watch_remove_locked(const std::string& service,
                                          const std::string& instance_id) {
        std::lock_guard<std::mutex> lock(m_watch_mutex);
        auto svc_it = m_watched_snapshots.find(service);
        if (svc_it == m_watched_snapshots.end()) {
            return;
        }
        svc_it->second.erase(instance_id);
    }

    std::expected<std::vector<RpcEndpointEvent>, RpcError> sync_watched_service_locked(
        const std::string& service,
        const std::string& prefix,
        bool initializing = false) {
        auto values = execute_with_reconnect_locked(
            "etcd watch get",
            [&](galay::etcd::EtcdClient& client) { return client.get(prefix, true); });
        if (!values.has_value()) {
            return std::unexpected(values.error());
        }

        std::lock_guard<std::mutex> lock(m_watch_mutex);
        if (!initializing && !m_watched_prefixes.contains(service)) {
            // The last subscription was canceled while this request was in flight.
            return std::vector<RpcEndpointEvent>{};
        }
        auto& prev_map = m_watched_snapshots[service];
        std::unordered_map<std::string, WatchedEntry> next_map;
        next_map.reserve(values->size());
        std::vector<RpcEndpointEvent> events;

        for (const auto& item : *values) {
            auto parsed = decode_endpoint(item.value);
            if (!parsed.has_value() || parsed->service != service) {
                continue;
            }
            const std::string instance_id = parsed->instance_id;
            auto prev_it = prev_map.find(instance_id);
            if (prev_it == prev_map.end()) {
                events.push_back(RpcEndpointEvent::add(*parsed));
            } else if (prev_it->second.encoded != item.value) {
                events.push_back(RpcEndpointEvent::update(*parsed));
            }
            next_map.emplace(instance_id, WatchedEntry{item.value, std::move(*parsed)});
        }

        for (const auto& [instance_id, _] : prev_map) {
            if (!next_map.contains(instance_id)) {
                events.push_back(RpcEndpointEvent::remove(service, instance_id));
            }
        }

        prev_map = std::move(next_map);
        return events;
    }

    std::expected<void, RpcError> ensure_background_worker_locked() {
        if (m_bg_running) {
            m_bg_cv.notify_all();
            return {};
        }
        m_stopping = false;
        m_bg_running = true;
        try {
            m_bg_thread = std::thread([this]() { background_worker_loop(); });
        } catch (const std::exception& ex) {
            m_bg_running = false;
            return std::unexpected(RpcError(
                RpcErrorCode::kInternalError,
                std::string("failed to start etcd background worker: ") + ex.what()));
        } catch (...) {
            m_bg_running = false;
            return std::unexpected(RpcError(
                RpcErrorCode::kInternalError,
                "failed to start etcd background worker"));
        }
        return {};
    }

    void background_worker_loop() {
        const auto keepalive_interval = std::chrono::milliseconds(
            std::max<int64_t>(250, (std::max<int64_t>(1, m_config.lease_ttl_seconds) * 1000) / 3));
        const auto watch_interval = std::max(std::chrono::milliseconds(50),
                                             m_config.watch_poll_interval);
        auto next_keepalive = m_config.lease_ttl_seconds > 0
            ? std::chrono::steady_clock::now() + keepalive_interval
            : std::chrono::steady_clock::time_point::max();
        auto next_watch = std::chrono::steady_clock::now() + watch_interval;

        while (true) {
            std::vector<std::pair<std::string, RpcEndpointEvent>> pending_events;
            {
                std::unique_lock<std::mutex> lock(m_etcd_mutex);
                const auto wake_at = std::min(next_keepalive, next_watch);
                m_bg_cv.wait_until(lock, wake_at, [this]() { return m_stopping; });
                if (m_stopping) {
                    break;
                }

                const auto now = std::chrono::steady_clock::now();
                if (m_config.lease_ttl_seconds > 0 && now >= next_keepalive) {
                    next_keepalive = now + keepalive_interval;
                    if (!m_registered_endpoints.empty()) {
                        if (m_lease_id > 0) {
                            auto kept = execute_with_reconnect_locked(
                                "etcd keep_alive_once",
                                [lease = m_lease_id](galay::etcd::EtcdClient& client) {
                                    return client.keep_alive_once(lease);
                                });
                            if (!kept || *kept <= 0) {
                                m_lease_id = 0;
                            }
                        }
                        if (m_lease_id <= 0 || m_replay_pending) {
                            if (auto restored = ensure_lease_locked(); !restored) {
                                RPC_LOG_WARN("[etcd] [restore-lease]", "msg={}", restored.error().message());
                            }
                        }
                    }
                }

                if (now >= next_watch) {
                    next_watch = now + watch_interval;
                    std::vector<std::pair<std::string, std::string>> prefixes;
                    {
                        std::lock_guard<std::mutex> watch_lock(m_watch_mutex);
                        prefixes.assign(m_watched_prefixes.begin(), m_watched_prefixes.end());
                    }
                    for (const auto& [service, prefix] : prefixes) {
                        auto synced = sync_watched_service_locked(service, prefix);
                        if (!synced.has_value()) {
                            continue;
                        }
                        for (auto& ev : *synced) {
                            pending_events.emplace_back(service, std::move(ev));
                        }
                    }
                }
            }

            for (const auto& [service, ev] : pending_events) {
                notify(service, ev);
            }
        }
    }
#endif

    void stop_background_worker() {
#ifdef GALAY_RPC_HAS_ETCD
        std::thread worker;
        {
            std::lock_guard<std::mutex> lock(m_etcd_mutex);
            m_stopping = true;
            m_bg_running = false;
            worker = std::move(m_bg_thread);
        }
        m_bg_cv.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
#endif
    }

    static RpcError no_etcd_support() {
        return RpcError(RpcErrorCode::kUnavailable,
                        "galay-rpc was built without galay-etcd support");
    }

    void notify(const std::string& service, const RpcEndpointEvent& event) {
        std::vector<std::function<void(const RpcEndpointEvent&)>> event_callbacks;
        {
            std::lock_guard<std::mutex> lock(m_watch_mutex);
            auto it = m_watchers.find(service);
            if (it == m_watchers.end()) {
                return;
            }
            event_callbacks.reserve(it->second.size());
            for (auto& watcher : it->second) {
                if (watcher.event_callback) {
                    event_callbacks.push_back(watcher.event_callback);
                }
            }
        }
        for (auto& ecb : event_callbacks) {
            ecb(event);
        }
    }

    RpcEtcdRegistryConfig m_config;
    mutable galay::kernel::BlockingExecutor m_fallback_executor{0, 4, std::chrono::milliseconds(5000)};
    // The I/O mutex may be acquired before the watch mutex. Cancellation only
    // takes the watch mutex, which is released before calling etcd or callbacks.
    std::mutex m_watch_mutex;
    uint64_t m_next_watcher_id = 0;
    std::unordered_map<std::string, std::vector<Watcher>> m_watchers;
#ifdef GALAY_RPC_HAS_ETCD
    mutable std::mutex m_etcd_mutex;
    mutable std::condition_variable m_bg_cv;
    mutable std::unique_ptr<galay::etcd::EtcdClient> m_client;
    std::unordered_map<std::string, RegisteredEndpoint> m_registered_endpoints;
    std::unordered_map<std::string, std::string> m_watched_prefixes;
    std::unordered_map<std::string, std::unordered_map<std::string, WatchedEntry>> m_watched_snapshots;
    std::thread m_bg_thread;
    int64_t m_lease_id = 0;
    bool m_replay_pending = false;
    bool m_bg_running = false;
    bool m_stopping = false;
#endif
};

/**
 * @brief 支持发现与订阅/退订生命周期的 RPC 服务注册中心约束。
 */
template <typename Registry>
concept RpcWatchableRegistry = requires(
    Registry& registry,
    const Registry& const_registry,
    const std::string& service,
    uint64_t watch_id,
    std::function<void(const RpcEndpointEvent&)> callback) {
    { const_registry.discover(service) } -> std::same_as<std::expected<std::vector<RpcEndpointInfo>, RpcError>>;
    { const_registry.discover_async(service) };
    { registry.watch(service, std::move(callback)) } -> std::same_as<std::expected<uint64_t, RpcError>>;
    { registry.unwatch(service, watch_id) } noexcept;
};

/**
 * @brief 适配 RpcManagedClientImpl 的非阻塞 etcd 服务发现器
 *
 * @details 首次查询在协程路径通过 blocking 线程池拉取并注册后台 watch，后续热路径直接读取内存快照。
 */
template <RpcWatchableRegistry Registry = EtcdServiceRegistry>
class RpcRegistryDiscovery {
public:
    explicit RpcRegistryDiscovery(Registry& registry)
        : m_registry(&registry)
        , m_state(std::make_shared<DiscoveryState>())
    {
    }

    ~RpcRegistryDiscovery() {
        unsubscribe_all();
    }

    RpcRegistryDiscovery(const RpcRegistryDiscovery&) = delete;
    RpcRegistryDiscovery& operator=(const RpcRegistryDiscovery&) = delete;

    RpcRegistryDiscovery(RpcRegistryDiscovery&& other) noexcept
        : m_registry(std::exchange(other.m_registry, nullptr))
        , m_state(std::move(other.m_state))
    {
    }

    RpcRegistryDiscovery& operator=(RpcRegistryDiscovery&& other) noexcept {
        if (this != &other) {
            unsubscribe_all();
            m_registry = std::exchange(other.m_registry, nullptr);
            m_state = std::move(other.m_state);
        }
        return *this;
    }

    std::expected<std::vector<RpcEndpointInfo>, RpcError> resolve_infos(const std::string& service) {
        if (!m_state || m_registry == nullptr) {
            return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                            "RPC discovery is closed"));
        }
        {
            SpinGuard lock(m_state->cache_lock);
            const auto watched_it = m_state->watched.find(service);
            if (watched_it != m_state->watched.end() && watched_it->second != 0) {
                auto selectable = m_state->cache.selectable(service);
                if (selectable.empty()) {
                    return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                                    "RPC service has no selectable endpoints"));
                }
                return selectable;
            }
        }
        auto discovered = m_registry->discover(service);
        if (!discovered.has_value()) {
            return std::unexpected(discovered.error());
        }
        install_watch_and_seed(service, *discovered);
        std::vector<RpcEndpointInfo> selectable;
        bool has_active_watch = false;
        {
            SpinGuard lock(m_state->cache_lock);
            const auto watched_it = m_state->watched.find(service);
            if (watched_it != m_state->watched.end() && watched_it->second != 0) {
                has_active_watch = true;
                selectable = m_state->cache.selectable(service);
            }
        }
        if (!has_active_watch) {
            for (const auto& item : *discovered) {
                if (item.selectable()) {
                    selectable.push_back(item);
                }
            }
        }
        if (selectable.empty()) {
            return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                            "RPC service has no selectable endpoints"));
        }
        return selectable;
    }

    galay::kernel::Task<std::expected<std::vector<RpcEndpointInfo>, RpcError>> resolve_infos_async(
        std::string service) {
        if (!m_state || m_registry == nullptr) {
            co_return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                               "RPC discovery is closed"));
        }
        {
            SpinGuard lock(m_state->cache_lock);
            const auto watched_it = m_state->watched.find(service);
            if (watched_it != m_state->watched.end() && watched_it->second != 0) {
                auto selectable = m_state->cache.selectable(service);
                if (selectable.empty()) {
                    co_return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                                       "RPC service has no selectable endpoints"));
                }
                co_return selectable;
            }
        }
        auto state_keepalive = m_state;
        auto discovered_task = co_await m_registry->discover_async(service);
        if (!discovered_task.has_value()) {
            co_return std::unexpected(RpcError(
                RpcErrorCode::kInternalError,
                std::string(discovered_task.error().message())));
        }
        auto& discovered = *discovered_task;
        if (!discovered.has_value()) {
            co_return std::unexpected(discovered.error());
        }
        if (!state_keepalive->alive.load(std::memory_order_acquire)) {
            co_return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                               "RPC discovery is closed"));
        }
        {
            struct WatchPlaceholderGuard {
                std::shared_ptr<DiscoveryState> state;
                std::string service;
                bool active = false;

                void disarm() noexcept { active = false; }

                ~WatchPlaceholderGuard() {
                    if (!active || !state) {
                        return;
                    }
                    SpinGuard lock(state->cache_lock);
                    auto it = state->watched.find(service);
                    if (it != state->watched.end() && it->second == 0) {
                        state->watched.erase(it);
                    }
                }
            };

            bool need_watch = false;
            WatchPlaceholderGuard placeholder_guard{state_keepalive, service, false};
            {
                SpinGuard lock(state_keepalive->cache_lock);
                if (state_keepalive->watched.find(service) == state_keepalive->watched.end()) {
                    for (const auto& ep : *discovered) {
                        state_keepalive->cache.apply(RpcEndpointEvent::update(ep));
                    }
                    state_keepalive->watched.emplace(service, 0);
                    placeholder_guard.active = true;
                    need_watch = true;
                }
            }
            if (need_watch && m_registry != nullptr) {
                Registry* reg = m_registry;
                std::weak_ptr<DiscoveryState> weak_state = state_keepalive;
                auto watch_cb = [weak_state](const RpcEndpointEvent& event) {
                    auto state = weak_state.lock();
                    if (!state || !state->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    SpinGuard lock(state->cache_lock);
                    state->cache.apply(event);
                };

                std::expected<uint64_t, RpcError> watched =
                    std::unexpected(RpcError(RpcErrorCode::kInternalError, "Watch not executed"));
                if constexpr (requires(Registry& r,
                                       std::string s,
                                       std::function<void(const RpcEndpointEvent&)> cb) {
                                  { r.watch_async(std::move(s), std::move(cb)) };
                              }) {
                    auto watched_task = co_await reg->watch_async(service, std::move(watch_cb));
                    if (!watched_task.has_value()) {
                        watched = std::unexpected(
                            RpcError(RpcErrorCode::kInternalError,
                                     std::string(watched_task.error().message())));
                    } else {
                        watched = std::move(*watched_task);
                    }
                } else if (auto handle = galay::kernel::RuntimeHandle::try_current();
                           handle.has_value() && handle->is_valid()) {
                    auto spawned = handle->spawn_blocking(
                        [reg, svc = service, cb = std::move(watch_cb)]() mutable {
                            return reg->watch(svc, std::move(cb));
                        });
                    if (!spawned.has_value()) {
                        watched = std::unexpected(
                            RpcError(RpcErrorCode::kInternalError,
                                     std::string(spawned.error().message())));
                    } else {
                        auto joined = co_await std::move(*spawned);
                        if (!joined.has_value()) {
                            watched = std::unexpected(
                                RpcError(RpcErrorCode::kInternalError,
                                         std::string(joined.error().message())));
                        } else {
                            watched = std::move(*joined);
                        }
                    }
                } else {
                    auto spawned = detail::submit_registry_blocking(
                        state_keepalive->fallback_executor,
                        [reg, svc = service, cb = std::move(watch_cb)]() mutable {
                            return reg->watch(svc, std::move(cb));
                        });
                    if (!spawned.has_value()) {
                        watched = std::unexpected(std::move(spawned.error()));
                    } else {
                        auto joined = co_await std::move(*spawned);
                        if (!joined.has_value()) {
                            watched = std::unexpected(
                                RpcError(RpcErrorCode::kInternalError,
                                         std::string(joined.error().message())));
                        } else {
                            watched = std::move(*joined);
                        }
                    }
                }

                if (watched.has_value()) {
                    bool should_cleanup = false;
                    {
                        SpinGuard lock(state_keepalive->cache_lock);
                        if (!state_keepalive->alive.load(std::memory_order_acquire)) {
                            should_cleanup = true;
                        } else {
                            state_keepalive->watched[service] = *watched;
                            placeholder_guard.disarm();
                        }
                    }
                    if (should_cleanup) {
                        reg->unwatch(service, *watched);
                    }
                }
            }
        }
        if (!state_keepalive->alive.load(std::memory_order_acquire)) {
            co_return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                               "RPC discovery is closed"));
        }
        std::vector<RpcEndpointInfo> selectable;
        bool has_active_watch = false;
        {
            SpinGuard lock(state_keepalive->cache_lock);
            const auto watched_it = state_keepalive->watched.find(service);
            if (watched_it != state_keepalive->watched.end() && watched_it->second != 0) {
                has_active_watch = true;
                selectable = state_keepalive->cache.selectable(service);
            }
        }
        if (!has_active_watch) {
            for (const auto& item : *discovered) {
                if (item.selectable()) {
                    selectable.push_back(item);
                }
            }
        }
        if (selectable.empty()) {
            co_return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                               "RPC service has no selectable endpoints"));
        }
        co_return selectable;
    }

private:
    using SpinGuard = detail::SpinGuard;

    struct DiscoveryState {
        mutable std::atomic_flag cache_lock = ATOMIC_FLAG_INIT;
        std::atomic<bool> alive{true};
        RpcEndpointCache cache;
        std::unordered_map<std::string, uint64_t> watched;
        galay::kernel::BlockingExecutor fallback_executor{0, 4, std::chrono::milliseconds(5000)};
    };

    void unsubscribe_all() noexcept {
        if (!m_state) {
            return;
        }
        m_state->alive.store(false, std::memory_order_release);
        m_state->fallback_executor.stop();
        std::unordered_map<std::string, uint64_t> to_unwatch;
        {
            SpinGuard lock(m_state->cache_lock);
            to_unwatch.swap(m_state->watched);
        }
        if (m_registry != nullptr) {
            for (const auto& [svc, id] : to_unwatch) {
                if (id != 0) {
                    m_registry->unwatch(svc, id);
                }
            }
        }
    }

    void install_watch_and_seed(const std::string& service,
                                const std::vector<RpcEndpointInfo>& endpoints) {
        if (!m_state || !m_state->alive.load(std::memory_order_acquire)) {
            return;
        }
        bool need_watch = false;
        {
            SpinGuard lock(m_state->cache_lock);
            if (m_state->watched.find(service) == m_state->watched.end()) {
                for (const auto& ep : endpoints) {
                    m_state->cache.apply(RpcEndpointEvent::update(ep));
                }
                m_state->watched.emplace(service, 0);
                need_watch = true;
            }
        }
        if (need_watch && m_registry != nullptr) {
            std::weak_ptr<DiscoveryState> weak_state = m_state;
            auto watched = m_registry->watch(
                service,
                [weak_state](const RpcEndpointEvent& event) {
                    auto state = weak_state.lock();
                    if (!state || !state->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    SpinGuard lock(state->cache_lock);
                    state->cache.apply(event);
                });
            if (watched.has_value()) {
                bool should_cleanup = false;
                {
                    SpinGuard lock(m_state->cache_lock);
                    if (!m_state->alive.load(std::memory_order_acquire)) {
                        should_cleanup = true;
                    } else {
                        m_state->watched[service] = *watched;
                    }
                }
                if (should_cleanup) {
                    m_registry->unwatch(service, *watched);
                }
            } else {
                SpinGuard lock(m_state->cache_lock);
                auto it = m_state->watched.find(service);
                if (it != m_state->watched.end() && it->second == 0) {
                    m_state->watched.erase(it);
                }
            }
        }
    }

    galay::kernel::Task<void> install_watch_and_seed_async(
        const std::string& service,
        const std::vector<RpcEndpointInfo>& endpoints) {
        if (!m_state || !m_state->alive.load(std::memory_order_acquire)) {
            co_return;
        }
        struct WatchPlaceholderGuard {
            std::shared_ptr<DiscoveryState> state;
            std::string service;
            bool active = false;

            void disarm() noexcept { active = false; }

            ~WatchPlaceholderGuard() {
                if (!active || !state) {
                    return;
                }
                SpinGuard lock(state->cache_lock);
                auto it = state->watched.find(service);
                if (it != state->watched.end() && it->second == 0) {
                    state->watched.erase(it);
                }
            }
        };

        bool need_watch = false;
        WatchPlaceholderGuard placeholder_guard{m_state, service, false};
        {
            SpinGuard lock(m_state->cache_lock);
            if (m_state->watched.find(service) == m_state->watched.end()) {
                for (const auto& ep : endpoints) {
                    m_state->cache.apply(RpcEndpointEvent::update(ep));
                }
                m_state->watched.emplace(service, 0);
                placeholder_guard.active = true;
                need_watch = true;
            }
        }
        if (need_watch && m_registry != nullptr) {
            auto state_keepalive = m_state;
            Registry* reg = m_registry;
            std::weak_ptr<DiscoveryState> weak_state = m_state;
            auto watch_cb = [weak_state](const RpcEndpointEvent& event) {
                auto state = weak_state.lock();
                if (!state || !state->alive.load(std::memory_order_acquire)) {
                    return;
                }
                SpinGuard lock(state->cache_lock);
                state->cache.apply(event);
            };

            std::expected<uint64_t, RpcError> watched =
                std::unexpected(RpcError(RpcErrorCode::kInternalError, "Watch not executed"));
            if constexpr (requires(Registry& r,
                                   std::string s,
                                   std::function<void(const RpcEndpointEvent&)> cb) {
                              { r.watch_async(std::move(s), std::move(cb)) };
                          }) {
                auto watched_task = co_await reg->watch_async(service, std::move(watch_cb));
                if (!watched_task.has_value()) {
                    watched = std::unexpected(
                        RpcError(RpcErrorCode::kInternalError,
                                 std::string(watched_task.error().message())));
                } else {
                    watched = std::move(*watched_task);
                }
            } else if (auto handle = galay::kernel::RuntimeHandle::try_current();
                       handle.has_value() && handle->is_valid()) {
                auto spawned = handle->spawn_blocking(
                    [reg, svc = service, cb = std::move(watch_cb)]() mutable {
                        return reg->watch(svc, std::move(cb));
                    });
                if (!spawned.has_value()) {
                    watched = std::unexpected(
                        RpcError(RpcErrorCode::kInternalError,
                                 std::string(spawned.error().message())));
                } else {
                    auto joined = co_await std::move(*spawned);
                    if (!joined.has_value()) {
                        watched = std::unexpected(
                            RpcError(RpcErrorCode::kInternalError,
                                     std::string(joined.error().message())));
                    } else {
                        watched = std::move(*joined);
                    }
                }
            } else {
                auto spawned = detail::submit_registry_blocking(
                    state_keepalive->fallback_executor,
                    [reg, svc = service, cb = std::move(watch_cb)]() mutable {
                        return reg->watch(svc, std::move(cb));
                    });
                if (!spawned.has_value()) {
                    watched = std::unexpected(std::move(spawned.error()));
                } else {
                    auto joined = co_await std::move(*spawned);
                    if (!joined.has_value()) {
                        watched = std::unexpected(
                            RpcError(RpcErrorCode::kInternalError,
                                     std::string(joined.error().message())));
                    } else {
                        watched = std::move(*joined);
                    }
                }
            }

            if (watched.has_value()) {
                bool should_cleanup = false;
                {
                    SpinGuard lock(state_keepalive->cache_lock);
                    if (!state_keepalive->alive.load(std::memory_order_acquire)) {
                        should_cleanup = true;
                    } else {
                        state_keepalive->watched[service] = *watched;
                        placeholder_guard.disarm();
                    }
                }
                if (should_cleanup) {
                    reg->unwatch(service, *watched);
                }
            }
        }
        co_return;
    }

    Registry* m_registry = nullptr;
    std::shared_ptr<DiscoveryState> m_state;
};

} // namespace galay::rpc

#endif // GALAY_RPC_ETCD_SERVICE_REGISTRY_H
