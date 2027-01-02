#ifndef GALAY_LOADBALANCER_INL
#define GALAY_LOADBALANCER_INL

#include "balancer.hpp"

namespace galay::utils
{

template<typename Type>
inline RoundRobinLoadBalancer<Type>::RoundRobinLoadBalancer(RoundRobinLoadBalancer&& other) noexcept
    : m_nodes(std::move(other.m_nodes))
    , m_index(other.m_index.exchange(0, std::memory_order_relaxed))
{
}

template<typename Type>
inline RoundRobinLoadBalancer<Type>&
RoundRobinLoadBalancer<Type>::operator=(RoundRobinLoadBalancer&& other) noexcept
{
    if (this != &other) {
        m_nodes = std::move(other.m_nodes);
        m_index.store(other.m_index.exchange(0, std::memory_order_relaxed),
                      std::memory_order_relaxed);
    }
    return *this;
}

template<typename Type>
inline RoundRobinLoadBalancer<Type> RoundRobinLoadBalancer<Type>::clone() const
{
    RoundRobinLoadBalancer copy(m_nodes);
    copy.m_index.store(m_index.load(std::memory_order_relaxed), std::memory_order_relaxed);
    return copy;
}

template<typename Type>
inline std::optional<Type> RoundRobinLoadBalancer<Type>::select()
{
    if (m_nodes.empty()) {
        return std::nullopt;
    }
    const uint32_t idx = m_index.fetch_add(1, std::memory_order_relaxed);
    return m_nodes[idx % m_nodes.size()];
}

template<typename Type>
inline size_t RoundRobinLoadBalancer<Type>::size() const noexcept
{
    return m_nodes.size();
}

template<typename Type>
inline void RoundRobinLoadBalancer<Type>::append(Type node)
{
    m_nodes.emplace_back(std::move(node));
}

template<typename Type>
inline WeightRoundRobinLoadBalancer<Type>::WeightRoundRobinLoadBalancer(
    WeightRoundRobinLoadBalancer&& other) noexcept
    : m_nodes(std::move(other.m_nodes))
    , m_total_weight(std::exchange(other.m_total_weight, 0))
{
}

template<typename Type>
inline WeightRoundRobinLoadBalancer<Type>&
WeightRoundRobinLoadBalancer<Type>::operator=(WeightRoundRobinLoadBalancer&& other) noexcept
{
    if (this != &other) {
        m_nodes = std::move(other.m_nodes);
        m_total_weight = std::exchange(other.m_total_weight, 0);
    }
    return *this;
}

template<typename Type>
inline std::expected<WeightRoundRobinLoadBalancer<Type>, LoadBalancerError>
WeightRoundRobinLoadBalancer<Type>::create(const std::vector<Type>& nodes,
                                           const std::vector<uint32_t>& weights)
{
    if (nodes.size() != weights.size()) {
        return std::unexpected(LoadBalancerError::kSizeMismatch);
    }
    WeightRoundRobinLoadBalancer balancer;
    balancer.m_nodes.reserve(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) {
        balancer.m_nodes.emplace_back(nodes[i], weights[i]);
        balancer.m_total_weight += static_cast<int64_t>(weights[i]);
    }
    return balancer;
}

template<typename Type>
inline std::expected<WeightRoundRobinLoadBalancer<Type>, LoadBalancerError>
WeightRoundRobinLoadBalancer<Type>::create(std::vector<Type>&& nodes,
                                           const std::vector<uint32_t>& weights)
{
    if (nodes.size() != weights.size()) {
        return std::unexpected(LoadBalancerError::kSizeMismatch);
    }
    WeightRoundRobinLoadBalancer balancer;
    balancer.m_nodes.reserve(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) {
        balancer.m_nodes.emplace_back(std::move(nodes[i]), weights[i]);
        balancer.m_total_weight += static_cast<int64_t>(weights[i]);
    }
    return balancer;
}

template<typename Type>
inline std::optional<Type> WeightRoundRobinLoadBalancer<Type>::select()
{
    if (m_nodes.empty() || m_total_weight <= 0) {
        return std::nullopt;
    }

    Node* selected = nullptr;
    int64_t max_weight = std::numeric_limits<int64_t>::min();

    for (auto& node : m_nodes) {
        if (node.fixed_weight <= 0) {
            continue;
        }
        node.current_weight += node.fixed_weight;
        if (selected == nullptr || node.current_weight > max_weight) {
            max_weight = node.current_weight;
            selected = &node;
        }
    }

    if (!selected) {
        return std::nullopt;
    }

    selected->current_weight -= m_total_weight;
    return selected->node;
}

template<typename Type>
inline size_t WeightRoundRobinLoadBalancer<Type>::size() const noexcept
{
    return m_nodes.size();
}

template<typename Type>
inline void WeightRoundRobinLoadBalancer<Type>::append(Type node, uint32_t weight)
{
    m_nodes.emplace_back(std::move(node), weight);
    m_total_weight += static_cast<int64_t>(weight);
}

template<typename Type>
inline RandomLoadBalancer<Type>::RandomLoadBalancer(const std::vector<Type>& nodes)
    : m_nodes(nodes)
{
}

template<typename Type>
inline RandomLoadBalancer<Type>::RandomLoadBalancer(std::vector<Type>&& nodes)
    : m_nodes(std::move(nodes))
{
}

template<typename Type>
inline std::optional<Type> RandomLoadBalancer<Type>::select() const
{
    if (m_nodes.empty()) {
        return std::nullopt;
    }
    std::uniform_int_distribution<size_t> dist(0, m_nodes.size() - 1);
    return m_nodes[dist(detail::thread_local_rng())];
}

template<typename Type>
inline size_t RandomLoadBalancer<Type>::size() const noexcept
{
    return m_nodes.size();
}

template<typename Type>
inline void RandomLoadBalancer<Type>::append(Type node)
{
    m_nodes.emplace_back(std::move(node));
}

template<typename Type>
inline WeightedRandomLoadBalancer<Type>::WeightedRandomLoadBalancer(
    WeightedRandomLoadBalancer&& other) noexcept
    : m_nodes(std::move(other.m_nodes))
    , m_total_weight(std::exchange(other.m_total_weight, 0))
{
}

template<typename Type>
inline WeightedRandomLoadBalancer<Type>&
WeightedRandomLoadBalancer<Type>::operator=(WeightedRandomLoadBalancer&& other) noexcept
{
    if (this != &other) {
        m_nodes = std::move(other.m_nodes);
        m_total_weight = std::exchange(other.m_total_weight, 0);
    }
    return *this;
}

template<typename Type>
inline std::expected<WeightedRandomLoadBalancer<Type>, LoadBalancerError>
WeightedRandomLoadBalancer<Type>::create(const std::vector<Type>& nodes,
                                         const std::vector<uint32_t>& weights)
{
    if (nodes.size() != weights.size()) {
        return std::unexpected(LoadBalancerError::kSizeMismatch);
    }
    WeightedRandomLoadBalancer balancer;
    balancer.m_nodes.reserve(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) {
        balancer.m_nodes.emplace_back(Node{nodes[i], weights[i]});
        balancer.m_total_weight += static_cast<uint64_t>(weights[i]);
    }
    return balancer;
}

template<typename Type>
inline std::expected<WeightedRandomLoadBalancer<Type>, LoadBalancerError>
WeightedRandomLoadBalancer<Type>::create(std::vector<Type>&& nodes,
                                         const std::vector<uint32_t>& weights)
{
    if (nodes.size() != weights.size()) {
        return std::unexpected(LoadBalancerError::kSizeMismatch);
    }
    WeightedRandomLoadBalancer balancer;
    balancer.m_nodes.reserve(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) {
        balancer.m_nodes.emplace_back(Node{std::move(nodes[i]), weights[i]});
        balancer.m_total_weight += static_cast<uint64_t>(weights[i]);
    }
    return balancer;
}

template<typename Type>
inline std::optional<Type> WeightedRandomLoadBalancer<Type>::select() const
{
    if (m_nodes.empty() || m_total_weight == 0) {
        return std::nullopt;
    }

    const uint64_t random_weight =
        std::uniform_int_distribution<uint64_t>(0, m_total_weight - 1)(detail::thread_local_rng());
    uint64_t current_weight = 0;

    for (const auto& node : m_nodes) {
        current_weight += static_cast<uint64_t>(node.weight);
        if (random_weight < current_weight) {
            return node.node;
        }
    }

    return std::nullopt;
}

template<typename Type>
inline size_t WeightedRandomLoadBalancer<Type>::size() const noexcept
{
    return m_nodes.size();
}

template<typename Type>
inline void WeightedRandomLoadBalancer<Type>::append(Type node, uint32_t weight)
{
    m_nodes.emplace_back(Node{std::move(node), weight});
    m_total_weight += static_cast<uint64_t>(weight);
}

} // namespace galay::utils

#endif // GALAY_LOADBALANCER_INL
