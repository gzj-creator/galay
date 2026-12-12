/**
 * @file rpc_discovery.h
 * @brief 服务发现模块
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 提供服务发现的抽象接口，使用C++20 concept约束。
 * 支持本地服务发现和未来的etcd等注册中心。
 */

#ifndef GALAY_RPC_DISCOVERY_H
#define GALAY_RPC_DISCOVERY_H

#include "rpc_endpoint.h"
#include "rpc_service.h"
#include "../../galay-kernel/async/async_mutex.h"
#include "../../galay-kernel/common/balancer.hpp"
#include <string>
#include <vector>
#include <memory>
#include <unordered_map>
#include <expected>
#include <concepts>
#include <functional>
#include <optional>
#include <type_traits>

namespace galay::rpc
{

/**
 * @brief 服务端点信息
 */
struct ServiceEndpoint {
    std::string host;           ///< 主机地址
    uint16_t port;              ///< 端口
    std::string service_name;   ///< 服务名
    std::string instance_id;    ///< 实例ID
    uint32_t weight = 100;      ///< 权重（用于负载均衡）

    /// @brief 获取地址字符串（host:port）
    /// @return 处理后的 std::string 结果
    std::string address() const {
        return host + ":" + std::to_string(port);
    }
};

/**
 * @brief 将旧服务发现endpoint转换为Phase 7完整endpoint模型
 * @param endpoint 服务端点
 * @return 转换后的 RPC 端点信息
 */
inline RpcEndpointInfo to_rpc_endpoint_info(const ServiceEndpoint& endpoint) {
    RpcEndpointInfo info;
    info.host = endpoint.host;
    info.port = endpoint.port;
    info.service = endpoint.service_name;
    info.instance_id = endpoint.instance_id;
    info.weight = endpoint.weight;
    info.status = endpoint.weight == 0 ? RpcEndpointStatus::Unavailable
                                       : RpcEndpointStatus::Serving;
    return info;
}

/**
 * @brief 将Phase 7完整endpoint模型转换为旧服务发现endpoint
 *
 * @param endpoint 服务端点
 * @return 转换后的服务发现端点信息
 * @note version/zone/metadata/status没有旧字段承载，会在转换时丢弃。
 */
inline ServiceEndpoint to_service_endpoint(const RpcEndpointInfo& endpoint) {
    ServiceEndpoint service_endpoint;
    service_endpoint.host = endpoint.host;
    service_endpoint.port = endpoint.port;
    service_endpoint.service_name = endpoint.service;
    service_endpoint.instance_id = endpoint.instance_id;
    service_endpoint.weight = endpoint.weight;
    return service_endpoint;
}

/**
 * @brief 服务发现错误
 */
struct DiscoveryError {
    enum Code {
        kOk = 0,            ///< 成功
        kNotFound,          ///< 未找到
        kConnectionError,   ///< 连接错误
        kLockTimeout,       ///< 锁超时
        kInternalError      ///< 内部错误
    };

    Code code = kOk;        ///< 错误码
    std::string message;    ///< 错误消息

    DiscoveryError() = default;
    /**
     * @brief 构造错误
     * @param c 错误码
     * @param msg 错误消息
     */
    DiscoveryError(Code c, std::string msg = "") : code(c), message(std::move(msg)) {}

    /// @brief 判断是否成功
    /// @return 满足所检查条件时返回 true，否则返回 false
    bool is_ok() const { return code == kOk; }
    /// @brief 判断是否存在错误
    /// @return 存在错误时返回 true，否则返回 false
    explicit operator bool() const { return !is_ok(); }
};

/**
 * @brief 服务变更事件类型
 */
enum class ServiceEventType {
    ADDED,      ///< 服务添加
    REMOVED,    ///< 服务移除
    UPDATED     ///< 服务更新
};

/**
 * @brief 服务变更事件
 */
struct ServiceEvent {
    ServiceEventType type;    ///< 事件类型
    ServiceEndpoint endpoint; ///< 服务端点
};

/**
 * @brief 服务变更回调
 */
using ServiceWatchCallback = std::function<void(const ServiceEvent&)>;

/**
 * @brief 服务注册中心 Concept
 *
 * @details 定义服务注册中心必须实现的接口。
 * 支持本地注册、etcd、consul等多种实现。
 */
template<typename T>
concept ServiceRegistry = requires(T registry,
                                   const std::string& service_name,
                                   const ServiceEndpoint& endpoint,
                                   ServiceWatchCallback callback) {
    // 注册服务
    { registry.register_service(endpoint) } -> std::same_as<std::expected<void, DiscoveryError>>;

    // 注销服务
    { registry.deregister_service(endpoint) } -> std::same_as<std::expected<void, DiscoveryError>>;

    // 发现服务（获取所有实例）
    { registry.discover_service(service_name) } -> std::same_as<std::expected<std::vector<ServiceEndpoint>, DiscoveryError>>;

    // 监听服务变更
    { registry.watch_service(service_name, callback) } -> std::same_as<std::expected<void, DiscoveryError>>;

    // 取消监听
    { registry.unwatch_service(service_name) } -> std::same_as<void>;
};

/**
 * @brief 本地服务注册中心（非线程安全）
 *
 * @details 简单的内存服务注册，用于单线程环境。
 * 如需多线程/协程环境，请使用 AsyncLocalServiceRegistry。
 *
 * @note 非线程安全，仅适用于单线程环境
 */
class LocalServiceRegistry {
public:
    LocalServiceRegistry() = default;
    ~LocalServiceRegistry() = default;

    /**
     * @brief 注册服务
     * @param endpoint 服务端点
     * @return 成功时返回空值，失败时返回 DiscoveryError 错误
     */
    std::expected<void, DiscoveryError> register_service(const ServiceEndpoint& endpoint) {
        auto& endpoints = m_services[endpoint.service_name];
        auto ep_it = std::find_if(endpoints.begin(), endpoints.end(),
            [&](const ServiceEndpoint& existing) {
                if (!endpoint.instance_id.empty()) {
                    return existing.instance_id == endpoint.instance_id;
                }
                return existing.host == endpoint.host && existing.port == endpoint.port;
            });

        ServiceEventType ev_type = ServiceEventType::ADDED;
        if (ep_it != endpoints.end()) {
            *ep_it = endpoint;
            ev_type = ServiceEventType::UPDATED;
        } else {
            endpoints.push_back(endpoint);
        }

        // 触发回调（先拷贝列表，防止回调内修改 watchers 导致迭代器失效）
        if (auto it = m_watchers.find(endpoint.service_name); it != m_watchers.end()) {
            const auto callbacks = it->second;
            ServiceEvent event{ev_type, endpoint};
            for (const auto& callback : callbacks) {
                if (callback) {
                    callback(event);
                }
            }
        }

        return {};
    }

    /**
     * @brief 注销服务
     * @param endpoint 服务端点
     * @return 成功时返回空值，失败时返回 DiscoveryError 错误
     */
    std::expected<void, DiscoveryError> deregister_service(const ServiceEndpoint& endpoint) {
        auto it = m_services.find(endpoint.service_name);
        if (it == m_services.end()) {
            return std::unexpected(DiscoveryError(DiscoveryError::kNotFound, "Service not found"));
        }

        auto& endpoints = it->second;
        auto ep_it = std::find_if(endpoints.begin(), endpoints.end(),
            [&](const ServiceEndpoint& ep) {
                if (!endpoint.instance_id.empty()) {
                    return ep.instance_id == endpoint.instance_id;
                }
                return ep.instance_id.empty() && ep.host == endpoint.host && ep.port == endpoint.port;
            });

        if (ep_it == endpoints.end()) {
            return std::unexpected(DiscoveryError(DiscoveryError::kNotFound, "Instance not found"));
        }

        ServiceEndpoint removed = *ep_it;
        endpoints.erase(ep_it);

        // 触发回调（先拷贝列表，防止回调内修改 watchers 导致迭代器失效）
        if (auto wit = m_watchers.find(endpoint.service_name); wit != m_watchers.end()) {
            const auto callbacks = wit->second;
            ServiceEvent event{ServiceEventType::REMOVED, removed};
            for (const auto& callback : callbacks) {
                if (callback) {
                    callback(event);
                }
            }
        }

        return {};
    }

    /**
     * @brief 发现服务
     * @param service_name 服务名称
     * @return 成功时返回 std::vector<ServiceEndpoint>，失败时返回 DiscoveryError 错误
     */
    std::expected<std::vector<ServiceEndpoint>, DiscoveryError> discover_service(const std::string& service_name) {
        auto it = m_services.find(service_name);
        if (it == m_services.end()) {
            return std::vector<ServiceEndpoint>{};
        }

        return it->second;
    }

    /**
     * @brief 监听服务变更
     * @param service_name 服务名称
     * @param callback 回调函数
     * @return 成功时返回空值，失败时返回 DiscoveryError 错误
     */
    std::expected<void, DiscoveryError> watch_service(const std::string& service_name, ServiceWatchCallback callback) {
        m_watchers[service_name].push_back(std::move(callback));
        return {};
    }

    /**
     * @brief 取消监听
     * @param service_name 服务名称
     * @return 无返回值
     */
    void unwatch_service(const std::string& service_name) {
        m_watchers.erase(service_name);
    }

private:
    std::unordered_map<std::string, std::vector<ServiceEndpoint>> m_services;    ///< 服务名到端点列表的映射
    std::unordered_map<std::string, std::vector<ServiceWatchCallback>> m_watchers;  ///< 服务名到监听回调的映射
};

// 验证LocalServiceRegistry满足ServiceRegistry concept
static_assert(ServiceRegistry<LocalServiceRegistry>, "LocalServiceRegistry must satisfy ServiceRegistry concept");

/**
 * @brief 异步服务注册中心 Concept
 *
 * @details 定义异步服务注册中心必须实现的接口，用于协程环境。
 * 每个操作通过 Task<std::expected<..., DiscoveryError>> 显式返回独立结果，避免并发协程间共享可变状态。
 */
template<typename T>
concept AsyncServiceRegistry = requires(T registry,
                                        const std::string& service_name,
                                        const ServiceEndpoint& endpoint,
                                        ServiceWatchCallback callback) {
    // 异步注册服务
    { registry.register_service_async(endpoint) } -> std::same_as<Task<std::expected<void, DiscoveryError>>>;

    // 异步注销服务
    { registry.deregister_service_async(endpoint) } -> std::same_as<Task<std::expected<void, DiscoveryError>>>;

    // 异步发现服务
    { registry.discover_service_async(service_name) } -> std::same_as<Task<std::expected<std::vector<ServiceEndpoint>, DiscoveryError>>>;

    // 异步监听服务变更
    { registry.watch_service_async(service_name, callback) } -> std::same_as<Task<std::expected<void, DiscoveryError>>>;

    // 异步取消监听
    { registry.unwatch_service_async(service_name) } -> std::same_as<Task<std::expected<void, DiscoveryError>>>;
};

/**
 * @brief 异步本地服务注册中心
 *
 * @details 使用AsyncMutex实现的协程友好服务注册中心。
 * 适用于协程环境，不会阻塞线程。
 */
class AsyncLocalServiceRegistry {
public:
    AsyncLocalServiceRegistry() = default;
    ~AsyncLocalServiceRegistry() = default;

    /**
     * @brief 异步注册服务
     * @param endpoint 服务端点
     * @return 成功时返回空值，失败时返回 DiscoveryError
     */
    Task<std::expected<void, DiscoveryError>> register_service_async(const ServiceEndpoint& endpoint) {
        auto lock_result = co_await m_mutex.lock();
        if (!lock_result) {
            co_return std::unexpected(DiscoveryError(DiscoveryError::kLockTimeout, "Lock timeout"));
        }

        std::vector<ServiceWatchCallback> callbacks;
        ServiceEventType ev_type = ServiceEventType::ADDED;
        {
            AsyncUnlockGuard guard{&m_mutex};
            auto& endpoints = m_services[endpoint.service_name];
            auto ep_it = std::find_if(endpoints.begin(), endpoints.end(),
                [&](const ServiceEndpoint& existing) {
                    if (!endpoint.instance_id.empty()) {
                        return existing.instance_id == endpoint.instance_id;
                    }
                    return existing.host == endpoint.host && existing.port == endpoint.port;
                });

            if (ep_it != endpoints.end()) {
                *ep_it = endpoint;
                ev_type = ServiceEventType::UPDATED;
            } else {
                endpoints.push_back(endpoint);
            }

            if (auto it = m_watchers.find(endpoint.service_name); it != m_watchers.end()) {
                callbacks = it->second;
            }
        }

        if (!callbacks.empty()) {
            ServiceEvent event{ev_type, endpoint};
            for (const auto& callback : callbacks) {
                if (callback) {
                    callback(event);
                }
            }
        }

        co_return std::expected<void, DiscoveryError>{};
    }

    /**
     * @brief 异步注销服务
     * @param endpoint 服务端点
     * @return 成功时返回空值，失败时返回 DiscoveryError
     */
    Task<std::expected<void, DiscoveryError>> deregister_service_async(const ServiceEndpoint& endpoint) {
        auto lock_result = co_await m_mutex.lock();
        if (!lock_result) {
            co_return std::unexpected(DiscoveryError(DiscoveryError::kLockTimeout, "Lock timeout"));
        }

        std::vector<ServiceWatchCallback> callbacks;
        ServiceEndpoint removed;
        {
            AsyncUnlockGuard guard{&m_mutex};
            auto it = m_services.find(endpoint.service_name);
            if (it == m_services.end()) {
                co_return std::unexpected(DiscoveryError(DiscoveryError::kNotFound, "Service not found"));
            }

            auto& endpoints = it->second;
            auto ep_it = std::find_if(endpoints.begin(), endpoints.end(),
                [&](const ServiceEndpoint& ep) {
                    if (!endpoint.instance_id.empty()) {
                        return ep.instance_id == endpoint.instance_id;
                    }
                    return ep.instance_id.empty() && ep.host == endpoint.host && ep.port == endpoint.port;
                });

            if (ep_it == endpoints.end()) {
                co_return std::unexpected(DiscoveryError(DiscoveryError::kNotFound, "Instance not found"));
            }

            removed = *ep_it;
            endpoints.erase(ep_it);

            if (auto wit = m_watchers.find(endpoint.service_name); wit != m_watchers.end()) {
                callbacks = wit->second;
            }
        }

        if (!callbacks.empty()) {
            ServiceEvent event{ServiceEventType::REMOVED, removed};
            for (const auto& callback : callbacks) {
                if (callback) {
                    callback(event);
                }
            }
        }

        co_return std::expected<void, DiscoveryError>{};
    }

    /**
     * @brief 异步发现服务
     * @param service_name 服务名称
     * @return 成功时返回端点列表，失败时返回 DiscoveryError
     */
    Task<std::expected<std::vector<ServiceEndpoint>, DiscoveryError>> discover_service_async(const std::string& service_name) {
        auto lock_result = co_await m_mutex.lock();
        if (!lock_result) {
            co_return std::unexpected(DiscoveryError(DiscoveryError::kLockTimeout, "Lock timeout"));
        }

        AsyncUnlockGuard guard{&m_mutex};
        auto it = m_services.find(service_name);
        if (it == m_services.end()) {
            co_return std::vector<ServiceEndpoint>{};
        }
        co_return it->second;
    }

    /**
     * @brief 异步监听服务变更
     * @param service_name 服务名称
     * @param callback 回调函数
     * @return 成功时返回空值，失败时返回 DiscoveryError
     */
    Task<std::expected<void, DiscoveryError>> watch_service_async(const std::string& service_name, ServiceWatchCallback callback) {
        auto lock_result = co_await m_mutex.lock();
        if (!lock_result) {
            co_return std::unexpected(DiscoveryError(DiscoveryError::kLockTimeout, "Lock timeout"));
        }

        AsyncUnlockGuard guard{&m_mutex};
        m_watchers[service_name].push_back(std::move(callback));
        co_return std::expected<void, DiscoveryError>{};
    }

    /**
     * @brief 异步取消监听
     * @param service_name 服务名称
     * @return 成功时返回空值，失败时返回 DiscoveryError
     */
    Task<std::expected<void, DiscoveryError>> unwatch_service_async(const std::string& service_name) {
        auto lock_result = co_await m_mutex.lock();
        if (!lock_result) {
            co_return std::unexpected(DiscoveryError(DiscoveryError::kLockTimeout, "Lock timeout"));
        }

        AsyncUnlockGuard guard{&m_mutex};
        m_watchers.erase(service_name);
        co_return std::expected<void, DiscoveryError>{};
    }

private:
    struct AsyncUnlockGuard {
        kernel::AsyncMutex* mutex = nullptr;
        ~AsyncUnlockGuard() {
            if (mutex != nullptr) {
                mutex->unlock();
            }
        }
    };

    kernel::AsyncMutex m_mutex;       ///< 异步互斥锁
    std::unordered_map<std::string, std::vector<ServiceEndpoint>> m_services;    ///< 服务名到端点列表的映射
    std::unordered_map<std::string, std::vector<ServiceWatchCallback>> m_watchers;  ///< 服务名到监听回调的映射
};

// 验证AsyncLocalServiceRegistry满足AsyncServiceRegistry concept
static_assert(AsyncServiceRegistry<AsyncLocalServiceRegistry>, "AsyncLocalServiceRegistry must satisfy AsyncServiceRegistry concept");

// 使用 galay-kernel 的负载均衡策略
using RoundRobinSelector = details::RoundRobinLoadBalancer<ServiceEndpoint>;           ///< 轮询选择器
using RandomSelector = details::RandomLoadBalancer<ServiceEndpoint>;                   ///< 随机选择器
using WeightedRoundRobinSelector = details::WeightRoundRobinLoadBalancer<ServiceEndpoint>;  ///< 加权轮询选择器
using WeightedRandomSelector = details::WeightedRandomLoadBalancer<ServiceEndpoint>;   ///< 加权随机选择器

/**
 * @brief 服务发现客户端
 *
 * @tparam Registry 服务注册中心类型，必须满足ServiceRegistry concept
 * @tparam Selector 服务选择器类型（使用 galay-kernel 的负载均衡器）
 */
template<ServiceRegistry Registry, typename Selector = RoundRobinSelector>
class ServiceDiscoveryClient {
public:
    /**
     * @brief 构造服务发现客户端
     * @param registry 注册中心引用
     */
    explicit ServiceDiscoveryClient(Registry& registry)
        : m_registry(registry) {}

    /**
     * @brief 获取服务实例
     * @param service_name 服务名称
     * @return 成功时返回 ServiceEndpoint，失败时返回 DiscoveryError 错误
     */
    std::expected<ServiceEndpoint, DiscoveryError> get_service_endpoint(const std::string& service_name) {
        auto result = m_registry.discover_service(service_name);
        if (!result) {
            return std::unexpected(result.error());
        }

        auto& endpoints = result.value();
        if (endpoints.empty()) {
            return std::unexpected(DiscoveryError(DiscoveryError::kNotFound, "No available instance"));
        }

        auto& state = m_selectors[service_name];
        if (!state.selector.has_value() || !same_endpoints(state.endpoints, endpoints)) {
            emplace_selector(state.selector, endpoints);
            state.endpoints = endpoints;
        }

        auto selected = state.selector->select();

        if (!selected) {
            return std::unexpected(DiscoveryError(DiscoveryError::kNotFound, "No available instance"));
        }

        return *selected;
    }

    /**
     * @brief 监听服务变更
     * @param service_name 服务名称
     * @param callback 回调函数
     * @return 成功时返回空值，失败时返回 DiscoveryError 错误
     */
    std::expected<void, DiscoveryError> watch(const std::string& service_name, ServiceWatchCallback callback) {
        return m_registry.watch_service(service_name, std::move(callback));
    }

    /**
     * @brief 取消监听
     * @param service_name 服务名称
     * @return 无返回值
     */
    void unwatch(const std::string& service_name) {
        m_registry.unwatch_service(service_name);
    }

private:
    struct SelectorState {
        std::optional<Selector> selector;
        std::vector<ServiceEndpoint> endpoints;
    };

    static bool same_endpoint(const ServiceEndpoint& lhs, const ServiceEndpoint& rhs) {
        return lhs.host == rhs.host &&
               lhs.port == rhs.port &&
               lhs.service_name == rhs.service_name &&
               lhs.instance_id == rhs.instance_id &&
               lhs.weight == rhs.weight;
    }

    static bool same_endpoints(const std::vector<ServiceEndpoint>& lhs,
                              const std::vector<ServiceEndpoint>& rhs) {
        if (lhs.size() != rhs.size()) {
            return false;
        }
        for (size_t i = 0; i < lhs.size(); ++i) {
            if (!same_endpoint(lhs[i], rhs[i])) {
                return false;
            }
        }
        return true;
    }

    static std::vector<uint32_t> endpoint_weights(const std::vector<ServiceEndpoint>& endpoints) {
        std::vector<uint32_t> weights;
        weights.reserve(endpoints.size());
        for (const auto& endpoint : endpoints) {
            weights.push_back(endpoint.weight);
        }
        return weights;
    }

    static void emplace_selector(std::optional<Selector>& selector,
                                 const std::vector<ServiceEndpoint>& endpoints) {
        if constexpr (std::is_constructible_v<Selector, const std::vector<ServiceEndpoint>&>) {
            selector.emplace(endpoints);
        } else if constexpr (std::is_constructible_v<Selector,
                                                     const std::vector<ServiceEndpoint>&,
                                                     const std::vector<uint32_t>&>) {
            auto weights = endpoint_weights(endpoints);
            selector.emplace(endpoints, weights);
        } else {
            static_assert(std::is_constructible_v<Selector, const std::vector<ServiceEndpoint>&> ||
                              std::is_constructible_v<Selector,
                                                      const std::vector<ServiceEndpoint>&,
                                                      const std::vector<uint32_t>&>,
                          "ServiceDiscoveryClient selector must be constructible from endpoints or endpoints+weights");
        }
    }

    Registry& m_registry;   ///< 注册中心引用
    std::unordered_map<std::string, SelectorState> m_selectors;  ///< 按服务维度隔离的选择器缓存
};

} // namespace galay::rpc

#endif // GALAY_RPC_DISCOVERY_H
