/**
 * @file etcd_service_registry.h
 * @brief RPC etcd注册中心适配接口
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 默认提供无外部依赖的fake contract；当构建同时启用 galay-etcd 时，
 *          EtcdServiceRegistry 使用真实 etcd KV 作为服务注册中心。
 */

#ifndef GALAY_RPC_ETCD_SERVICE_REGISTRY_H
#define GALAY_RPC_ETCD_SERVICE_REGISTRY_H

#include "../kernel/rpc_endpoint_cache.h"
#include "../protoc/rpc_error.h"

#ifdef GALAY_RPC_HAS_ETCD
#include "../../galay-etcd/sync/etcd_client.h"
#endif

#include <charconv>
#include <chrono>
#include <cctype>
#include <expected>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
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
};

class FakeEtcdServiceRegistry {
public:
    explicit FakeEtcdServiceRegistry(std::string prefix)
        : m_prefix(std::move(prefix))
    {
    }

    std::expected<void, RpcError> register_endpoint(const RpcEndpointInfo& endpoint) {
        auto& endpoints = m_services[endpoint.service];
        auto it = std::find_if(endpoints.begin(), endpoints.end(), [&](const RpcEndpointInfo& item) {
            return item.instance_id == endpoint.instance_id;
        });
        if (it == endpoints.end()) {
            endpoints.push_back(endpoint);
        } else {
            *it = endpoint;
        }
        notify(endpoint.service, RpcEndpointEvent::update(endpoint));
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

    /// @note cache 必须活到 registry 停止通知；注册、通知和缓存读取在同一 owner 执行。
    /// @param service 服务名称
    /// @param cache 缓存对象
    /// @param callback 回调函数
    /// @return 成功时返回空值，失败时返回 RpcError 错误
    std::expected<void, RpcError> watch(const std::string& service,
                                        RpcEndpointCache& cache,
                                        std::function<void()> callback = {}) {
        m_watchers[service].push_back(Watcher{&cache, std::move(callback)});
        return {};
    }

private:
    struct Watcher {
        RpcEndpointCache* cache = nullptr;
        std::function<void()> callback;
    };

    void notify(const std::string& service, const RpcEndpointEvent& event) {
        auto it = m_watchers.find(service);
        if (it == m_watchers.end()) {
            return;
        }
        for (auto& watcher : it->second) {
            if (watcher.cache != nullptr) {
                watcher.cache->apply(event);
            }
            if (watcher.callback) {
                watcher.callback();
            }
        }
    }

    std::string m_prefix;
    std::unordered_map<std::string, std::vector<RpcEndpointInfo>> m_services;
    std::unordered_map<std::string, std::vector<Watcher>> m_watchers;
};

class EtcdServiceRegistry {
public:
    explicit EtcdServiceRegistry(RpcEtcdRegistryConfig config)
        : m_config(std::move(config))
    {
    }

    std::expected<void, RpcError> integration_available() const {
        if (m_config.endpoint.empty()) {
            return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                            "GALAY_ETCD_ENDPOINT is empty"));
        }
#ifdef GALAY_RPC_HAS_ETCD
        auto client = make_client();
        auto connected = client.connect();
        if (!connected.has_value()) {
            return std::unexpected(from_etcd_error("etcd connect", connected.error()));
        }
        if (!connected.value()) {
            return std::unexpected(RpcError(RpcErrorCode::kUnavailable,
                                            "etcd connect returned false"));
        }
        return {};
#else
        return std::unexpected(no_etcd_support());
#endif
    }

    /**
     * @brief 注册或更新一个 endpoint 到 etcd。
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
        auto client = make_client();
        auto connected = client.connect();
        if (!connected.has_value()) {
            return std::unexpected(from_etcd_error("etcd connect", connected.error()));
        }
        auto stored = client.put(*key, encode_endpoint(endpoint));
        if (!stored.has_value()) {
            return std::unexpected(from_etcd_error("etcd put", stored.error()));
        }
        notify(endpoint.service, RpcEndpointEvent::update(endpoint));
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
        auto client = make_client();
        auto connected = client.connect();
        if (!connected.has_value()) {
            return std::unexpected(from_etcd_error("etcd connect", connected.error()));
        }
        auto deleted = client.del(*key);
        if (!deleted.has_value()) {
            return std::unexpected(from_etcd_error("etcd delete", deleted.error()));
        }
        notify(service, RpcEndpointEvent::remove(service, instance_id));
        return {};
#else
        return std::unexpected(no_etcd_support());
#endif
    }

    /**
     * @brief 按服务名前缀查询 etcd endpoint。
     * @param service 服务名称
     * @return 可解析的 endpoint 列表。单个脏值会被跳过，避免影响同服务健康实例。
     */
    std::expected<std::vector<RpcEndpointInfo>, RpcError> discover(const std::string& service) const {
        auto prefix = service_prefix(service);
        if (!prefix.has_value()) {
            return std::unexpected(prefix.error());
        }
#ifdef GALAY_RPC_HAS_ETCD
        auto client = make_client();
        auto connected = client.connect();
        if (!connected.has_value()) {
            return std::unexpected(from_etcd_error("etcd connect", connected.error()));
        }
        auto values = client.get(*prefix, true);
        if (!values.has_value()) {
            return std::unexpected(from_etcd_error("etcd get", values.error()));
        }
        std::vector<RpcEndpointInfo> endpoints;
        for (const auto& item : *values) {
            auto parsed = decode_endpoint(item.value);
            if (!parsed.has_value() || parsed->service != service) {
                continue;
            }
            endpoints.push_back(std::move(*parsed));
        }
        return endpoints;
#else
        return std::unexpected(no_etcd_support());
#endif
    }

    /**
     * @brief 注册本进程内的 endpoint 变更回调。
     * @param service 服务名称
     * @param cache 缓存对象
     * @param callback 回调函数
     * @return 成功时返回空值，失败时返回 RpcError 错误
     * @note 当前不启动跨进程 etcd watch 流；register/deregister 会通知本对象回调。
     *       cache 必须活到 registry 停止通知，所有访问在同一 owner 上串行执行。
     */
    std::expected<void, RpcError> watch(const std::string& service,
                                        RpcEndpointCache& cache,
                                        std::function<void()> callback = {}) {
        m_watchers[service].push_back(Watcher{&cache, std::move(callback)});
        return {};
    }

private:
    struct Watcher {
        RpcEndpointCache* cache = nullptr;
        std::function<void()> callback;
    };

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
    galay::etcd::EtcdClient make_client() const {
        galay::etcd::EtcdConfig config;
        config.endpoint = m_config.endpoint;
        config.api_prefix = m_config.api_prefix;
        config.request_timeout = m_config.request_timeout;
        return galay::etcd::EtcdClientBuilder().config(std::move(config)).build();
    }

    static RpcError from_etcd_error(const char* operation, const galay::etcd::EtcdError& error) {
        return RpcError(RpcErrorCode::kUnavailable,
                        std::string(operation) + " failed: " + error.message());
    }
#endif

    static RpcError no_etcd_support() {
        return RpcError(RpcErrorCode::kUnavailable,
                        "galay-rpc was built without galay-etcd support");
    }

    void notify(const std::string& service, const RpcEndpointEvent& event) {
        auto it = m_watchers.find(service);
        if (it == m_watchers.end()) {
            return;
        }
        for (auto& watcher : it->second) {
            if (watcher.cache != nullptr) {
                watcher.cache->apply(event);
            }
            if (watcher.callback) {
                watcher.callback();
            }
        }
    }

    RpcEtcdRegistryConfig m_config;
    std::unordered_map<std::string, std::vector<Watcher>> m_watchers;
};

} // namespace galay::rpc

#endif // GALAY_RPC_ETCD_SERVICE_REGISTRY_H
