/**
 * @file balancer.hpp
 * @brief 负载均衡器集合
 * @author galay-utils
 * @version 2.0.0
 *
 * @details 提供四种零异常负载均衡策略：轮询、加权轮询、随机、加权随机。
 *          轮询和随机版本（使用线程局部 PRNG）在只读节点拓扑下 select() 线程安全；
 *          加权轮询为非线程安全。
 */

#ifndef GALAY_LOADBALANCER_HPP
#define GALAY_LOADBALANCER_HPP

#include "../common/defn.hpp"
#include "random.hpp"
#include <atomic>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <utility>
#include <vector>

namespace galay::utils
{

/// 负载均衡器构造错误码
enum class LoadBalancerError {
    kSizeMismatch, ///< nodes 与 weights 长度不一致
};

/**
 * @brief 获取 LoadBalancerError 的静态描述字符串
 */
[[nodiscard]] inline constexpr const char* load_balancer_error_string(LoadBalancerError error) noexcept
{
    switch (error) {
    case LoadBalancerError::kSizeMismatch:
        return "nodes and weights size mismatch";
    }
    return "unknown load balancer error";
}

/**
 * @brief 轮询负载均衡器（select 线程安全）
 * @tparam Type 节点类型
 */
template<typename Type>
class RoundRobinLoadBalancer
{
public:
    using value_type = Type;
    using uptr = std::unique_ptr<RoundRobinLoadBalancer>;
    using ptr = std::shared_ptr<RoundRobinLoadBalancer>;

    RoundRobinLoadBalancer() : m_index(0) {}

    explicit RoundRobinLoadBalancer(const std::vector<Type>& nodes)
        : m_nodes(nodes), m_index(0) {}

    explicit RoundRobinLoadBalancer(std::vector<Type>&& nodes)
        : m_nodes(std::move(nodes)), m_index(0) {}

    RoundRobinLoadBalancer(RoundRobinLoadBalancer&& other) noexcept;
    RoundRobinLoadBalancer& operator=(RoundRobinLoadBalancer&& other) noexcept;

    [[nodiscard]] RoundRobinLoadBalancer clone() const;

    std::optional<Type> select();
    size_t size() const noexcept;
    void append(Type node);

private:
    RoundRobinLoadBalancer(const RoundRobinLoadBalancer&) = delete;
    RoundRobinLoadBalancer& operator=(const RoundRobinLoadBalancer&) = delete;

    std::vector<Type> m_nodes;
    std::atomic_uint32_t m_index;
};

/**
 * @brief 平滑加权轮询负载均衡器（SWRR，非线程安全）
 * @tparam Type 节点类型
 */
template<typename Type>
class WeightRoundRobinLoadBalancer
{
    struct alignas(kCacheLineSize) Node {
        Type node;
        int64_t current_weight = 0;
        int64_t fixed_weight = 0;

        Node(Type n, uint32_t weight)
            : node(std::move(n))
            , current_weight(0)
            , fixed_weight(static_cast<int64_t>(weight)) {}
    };

public:
    using value_type = Type;
    using uptr = std::unique_ptr<WeightRoundRobinLoadBalancer>;
    using ptr = std::shared_ptr<WeightRoundRobinLoadBalancer>;

    WeightRoundRobinLoadBalancer() = default;
    WeightRoundRobinLoadBalancer(WeightRoundRobinLoadBalancer&&) noexcept = default;
    WeightRoundRobinLoadBalancer& operator=(WeightRoundRobinLoadBalancer&&) noexcept = default;

    [[nodiscard]] static std::expected<WeightRoundRobinLoadBalancer, LoadBalancerError>
    create(const std::vector<Type>& nodes, const std::vector<uint32_t>& weights);

    [[nodiscard]] static std::expected<WeightRoundRobinLoadBalancer, LoadBalancerError>
    create(std::vector<Type>&& nodes, const std::vector<uint32_t>& weights);

    [[nodiscard]] WeightRoundRobinLoadBalancer clone() const {
        return WeightRoundRobinLoadBalancer(*this);
    }

    std::optional<Type> select();
    size_t size() const noexcept;
    void append(Type node, uint32_t weight);

private:
    WeightRoundRobinLoadBalancer(const WeightRoundRobinLoadBalancer&) = default;
    WeightRoundRobinLoadBalancer& operator=(const WeightRoundRobinLoadBalancer&) = default;

    std::vector<Node> m_nodes;
    int64_t m_total_weight = 0;
};

/**
 * @brief 随机负载均衡器（只读拓扑下并发 select 线程安全）
 * @tparam Type 节点类型
 */
template<typename Type>
class RandomLoadBalancer
{
public:
    using value_type = Type;
    using uptr = std::unique_ptr<RandomLoadBalancer>;
    using ptr = std::shared_ptr<RandomLoadBalancer>;

    RandomLoadBalancer() = default;
    explicit RandomLoadBalancer(const std::vector<Type>& nodes);
    explicit RandomLoadBalancer(std::vector<Type>&& nodes);

    RandomLoadBalancer(RandomLoadBalancer&&) noexcept = default;
    RandomLoadBalancer& operator=(RandomLoadBalancer&&) noexcept = default;

    [[nodiscard]] RandomLoadBalancer clone() const {
        return RandomLoadBalancer(*this);
    }

    std::optional<Type> select() const;
    size_t size() const noexcept;
    void append(Type node);

private:
    RandomLoadBalancer(const RandomLoadBalancer&) = default;
    RandomLoadBalancer& operator=(const RandomLoadBalancer&) = default;

    std::vector<Type> m_nodes;
};

/**
 * @brief 加权随机负载均衡器（只读拓扑下并发 select 线程安全）
 * @tparam Type 节点类型
 */
template<typename Type>
class WeightedRandomLoadBalancer
{
    struct Node {
        Type node;
        uint32_t weight = 0;
    };

public:
    using value_type = Type;
    using uptr = std::unique_ptr<WeightedRandomLoadBalancer>;
    using ptr = std::shared_ptr<WeightedRandomLoadBalancer>;

    WeightedRandomLoadBalancer() = default;
    WeightedRandomLoadBalancer(WeightedRandomLoadBalancer&&) noexcept = default;
    WeightedRandomLoadBalancer& operator=(WeightedRandomLoadBalancer&&) noexcept = default;

    [[nodiscard]] static std::expected<WeightedRandomLoadBalancer, LoadBalancerError>
    create(const std::vector<Type>& nodes, const std::vector<uint32_t>& weights);

    [[nodiscard]] static std::expected<WeightedRandomLoadBalancer, LoadBalancerError>
    create(std::vector<Type>&& nodes, const std::vector<uint32_t>& weights);

    [[nodiscard]] WeightedRandomLoadBalancer clone() const {
        return WeightedRandomLoadBalancer(*this);
    }

    std::optional<Type> select() const;
    size_t size() const noexcept;
    void append(Type node, uint32_t weight);

private:
    WeightedRandomLoadBalancer(const WeightedRandomLoadBalancer&) = default;
    WeightedRandomLoadBalancer& operator=(const WeightedRandomLoadBalancer&) = default;

    std::vector<Node> m_nodes;
    uint64_t m_total_weight = 0;
};

} // namespace galay::utils

#include "balancer.inl"

#endif // GALAY_LOADBALANCER_HPP
