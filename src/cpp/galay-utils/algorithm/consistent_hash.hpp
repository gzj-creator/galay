/**
 * @file consistent_hash.hpp
 * @brief 一致性哈希实现
 * @author galay-utils
 * @version 2.0.0
 *
 * @details 提供带虚拟节点的一致性哈希环，采用平坦有序 std::vector 快照与
 *          原生无锁原子指针发布（配合 Hazard Slot 延迟回收），消除 libstdc++
 *          atomic<shared_ptr> 全局自旋锁争用与红黑树跳转。
 */

#ifndef GALAY_UTILS_CONSISTENT_HASH_HPP
#define GALAY_UTILS_CONSISTENT_HASH_HPP

#include "../common/defn.hpp"
#include "murmur_hash3.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace galay::utils {

/**
 * @brief MurmurHash3 哈希包装（基于 memcpy 与 size_t 块计数的安全实现）
 */
class MurmurHash3 {
public:
    static uint32_t hash32(const void* key, size_t len, uint32_t seed = 0) {
        return MurmurHash3Util::hash32(key, len, seed);
    }

    static uint32_t hash32(const std::string& key, uint32_t seed = 0) {
        return MurmurHash3Util::hash32(key, seed);
    }
};

/**
 * @brief 节点状态结构体
 */
struct NodeStatus {
    std::atomic<uint64_t> requestCount{0}; ///< 请求计数
    std::atomic<uint64_t> failureCount{0}; ///< 失败计数
    std::atomic<bool> healthy{true};       ///< 是否健康

    void record_request() {
        const uint64_t previous = requestCount.fetch_add(1, std::memory_order_relaxed);
        if (previous == std::numeric_limits<uint64_t>::max()) {
            requestCount.store(previous, std::memory_order_relaxed);
        }
    }

    void record_failure() {
        const uint64_t previous = failureCount.fetch_add(1, std::memory_order_relaxed);
        if (previous == std::numeric_limits<uint64_t>::max()) {
            failureCount.store(previous, std::memory_order_relaxed);
        }
        healthy.store(false, std::memory_order_release);
    }

    void mark_healthy() { healthy.store(true, std::memory_order_release); }

    void reset() {
        requestCount.store(0, std::memory_order_relaxed);
        failureCount.store(0, std::memory_order_relaxed);
        healthy.store(true, std::memory_order_release);
    }
};

/**
 * @brief 节点配置结构体
 */
struct NodeConfig {
    std::string id;         ///< 节点标识
    std::string endpoint;   ///< 节点端点地址
    uint32_t weight = 1;    ///< 节点无符号权重

    bool operator==(const NodeConfig& other) const {
        return id == other.id;
    }
};

/**
 * @brief 物理节点结构体
 */
struct PhysicalNode {
    NodeConfig config; ///< 节点配置
    NodeStatus status; ///< 节点状态

    explicit PhysicalNode(NodeConfig cfg) : config(std::move(cfg)) {}
};

/**
 * @brief 一致性哈希环
 */
class ConsistentHash {
    struct RingEntry {
        uint32_t hash = 0;
        std::shared_ptr<PhysicalNode> node;

        bool operator<(const RingEntry& other) const noexcept {
            if (hash != other.hash) {
                return hash < other.hash;
            }
            return node->config.id < other.node->config.id;
        }
    };

    struct RingSnapshot {
        std::vector<RingEntry> ring;
        std::unordered_map<std::string, std::shared_ptr<PhysicalNode>> nodes;
        mutable std::atomic<uint32_t> refs{1};
    };

    class SnapshotGuard {
    public:
        SnapshotGuard(const std::atomic<const RingSnapshot*>& m_state,
                      std::atomic<uint32_t>& pin_count) noexcept {
            pin_count.fetch_add(1, std::memory_order_acq_rel);
            m_snap = m_state.load(std::memory_order_acquire);
            if (m_snap != nullptr) {
                m_snap->refs.fetch_add(1, std::memory_order_relaxed);
            }
            pin_count.fetch_sub(1, std::memory_order_release);
        }

        ~SnapshotGuard() {
            if (m_snap != nullptr &&
                m_snap->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                delete m_snap;
            }
        }

        SnapshotGuard(const SnapshotGuard&) = delete;
        SnapshotGuard& operator=(const SnapshotGuard&) = delete;

        const RingSnapshot* operator->() const noexcept { return m_snap; }
        const RingSnapshot& operator*() const noexcept { return *m_snap; }

    private:
        const RingSnapshot* m_snap = nullptr;
    };

    class UpdateLockGuard {
    public:
        explicit UpdateLockGuard(std::atomic_flag& flag) noexcept : m_flag(flag) {
            uint32_t spins = 0;
            while (m_flag.test_and_set(std::memory_order_acquire)) {
                if ((++spins & 0x3fU) == 0U) {
                    std::this_thread::yield();
                }
            }
        }

        ~UpdateLockGuard() {
            m_flag.clear(std::memory_order_release);
        }

        UpdateLockGuard(const UpdateLockGuard&) = delete;
        UpdateLockGuard& operator=(const UpdateLockGuard&) = delete;

    private:
        std::atomic_flag& m_flag;
    };

public:
    using HashFunc = std::function<uint32_t(const std::string&)>;

    explicit ConsistentHash(size_t virtualNodes = 150,
                            HashFunc hash_func = nullptr)
        : m_virtualNodes(virtualNodes)
        , m_hash_func(hash_func ? std::move(hash_func) :
                     [](const std::string& key) { return MurmurHash3::hash32(key); })
        , m_state(new RingSnapshot())
    {
    }

    ~ConsistentHash() {
        publish_and_retire(nullptr);
    }

    ConsistentHash(const ConsistentHash&) = delete;
    ConsistentHash& operator=(const ConsistentHash&) = delete;
    ConsistentHash(ConsistentHash&&) = delete;
    ConsistentHash& operator=(ConsistentHash&&) = delete;

    /**
     * @brief 添加或替换节点到哈希环（重入同名节点时先清理旧虚拟节点）
     */
    void add_node(const NodeConfig& config) {
        auto node = std::make_shared<PhysicalNode>(config);
        UpdateLockGuard guard(m_update_lock);

        const RingSnapshot* current = m_state.load(std::memory_order_acquire);
        auto next = clone_snapshot(*current);

        if (next->nodes.find(config.id) != next->nodes.end()) {
            erase_node_entries(next->ring, config.id);
        }
        next->nodes[config.id] = node;

        const size_t vnodes = compute_vnode_count(config.weight);
        next->ring.reserve(next->ring.size() + vnodes);
        for (size_t i = 0; i < vnodes; ++i) {
            std::string virtual_key = config.id + "#" + std::to_string(i);
            const uint32_t hash = m_hash_func(virtual_key);
            next->ring.push_back(RingEntry{hash, node});
        }
        std::sort(next->ring.begin(), next->ring.end());

        publish_and_retire(next.release());
    }

    /**
     * @brief 从哈希环移除节点（仅删除属于该 nodeId 的虚拟节点，哈希碰撞安全）
     */
    void remove_node(const std::string& nodeId) {
        UpdateLockGuard guard(m_update_lock);

        const RingSnapshot* current = m_state.load(std::memory_order_acquire);
        if (current->nodes.find(nodeId) == current->nodes.end()) {
            return;
        }

        auto next = clone_snapshot(*current);
        erase_node_entries(next->ring, nodeId);
        next->nodes.erase(nodeId);

        publish_and_retire(next.release());
    }

    /**
     * @brief 根据 key 获取对应的节点
     */
    std::optional<NodeConfig> get_node(const std::string& key) const {
        SnapshotGuard state(m_state, m_pin_count);
        if (state->ring.empty()) {
            return std::nullopt;
        }

        const uint32_t hash = m_hash_func(key);
        const size_t start = lower_bound_index(state->ring, hash);
        const auto& chosen = state->ring[start].node;
        chosen->status.record_request();
        return chosen->config;
    }

    /**
     * @brief 获取健康的节点（按不同物理节点计数跳过不健康节点）
     */
    std::optional<NodeConfig> get_healthy_node(const std::string& key, size_t maxRetries = 3) const {
        if (maxRetries == 0) {
            return std::nullopt;
        }

        SnapshotGuard state(m_state, m_pin_count);
        if (state->ring.empty()) {
            return std::nullopt;
        }

        const size_t ring_size = state->ring.size();
        const size_t total_physical = state->nodes.size();
        const size_t max_distinct_probes = std::min(maxRetries, total_physical);

        const uint32_t hash = m_hash_func(key);
        size_t idx = lower_bound_index(state->ring, hash);

        std::array<const PhysicalNode*, 8> inline_unhealthy{};
        std::vector<const PhysicalNode*> extra_unhealthy;
        size_t distinct_unhealthy = 0;

        for (size_t step = 0; step < ring_size; ++step) {
            const PhysicalNode* candidate = state->ring[idx].node.get();
            idx = (idx + 1 == ring_size) ? 0 : (idx + 1);

            if (candidate->status.healthy.load(std::memory_order_acquire)) {
                state->ring[(idx == 0 ? ring_size : idx) - 1].node->status.record_request();
                return candidate->config;
            }

            bool already_seen = false;
            const size_t inline_count = std::min(distinct_unhealthy, inline_unhealthy.size());
            for (size_t i = 0; i < inline_count; ++i) {
                if (inline_unhealthy[i] == candidate) {
                    already_seen = true;
                    break;
                }
            }
            if (!already_seen && distinct_unhealthy > inline_unhealthy.size()) {
                for (const PhysicalNode* seen : extra_unhealthy) {
                    if (seen == candidate) {
                        already_seen = true;
                        break;
                    }
                }
            }

            if (!already_seen) {
                if (distinct_unhealthy < inline_unhealthy.size()) {
                    inline_unhealthy[distinct_unhealthy] = candidate;
                } else {
                    extra_unhealthy.push_back(candidate);
                }
                ++distinct_unhealthy;
                if (distinct_unhealthy >= max_distinct_probes) {
                    break;
                }
            }
        }

        return std::nullopt;
    }

    /**
     * @brief 获取多个不同的物理节点（用于多副本）
     */
    std::vector<NodeConfig> get_nodes(const std::string& key, size_t count) const {
        SnapshotGuard state(m_state, m_pin_count);

        std::vector<NodeConfig> result;
        if (state->ring.empty() || count == 0) {
            return result;
        }

        const size_t target = std::min(count, state->nodes.size());
        result.reserve(target);

        const size_t ring_size = state->ring.size();
        size_t idx = lower_bound_index(state->ring, m_hash_func(key));

        std::vector<const PhysicalNode*> seen;
        seen.reserve(target);

        for (size_t step = 0; step < ring_size && result.size() < target; ++step) {
            const PhysicalNode* candidate = state->ring[idx].node.get();
            idx = (idx + 1 == ring_size) ? 0 : (idx + 1);

            if (std::find(seen.begin(), seen.end(), candidate) == seen.end()) {
                seen.push_back(candidate);
                result.push_back(candidate->config);
            }
        }

        return result;
    }

    void mark_unhealthy(const std::string& nodeId) {
        SnapshotGuard state(m_state, m_pin_count);
        auto it = state->nodes.find(nodeId);
        if (it != state->nodes.end()) {
            it->second->status.record_failure();
        }
    }

    void mark_healthy(const std::string& nodeId) {
        SnapshotGuard state(m_state, m_pin_count);
        auto it = state->nodes.find(nodeId);
        if (it != state->nodes.end()) {
            it->second->status.mark_healthy();
        }
    }

    std::vector<NodeConfig> get_all_nodes() const {
        SnapshotGuard state(m_state, m_pin_count);
        std::vector<NodeConfig> result;
        result.reserve(state->nodes.size());
        for (const auto& entry : state->nodes) {
            result.push_back(entry.second->config);
        }
        return result;
    }

    size_t node_count() const {
        SnapshotGuard state(m_state, m_pin_count);
        return state->nodes.size();
    }

    size_t virtual_node_count() const {
        SnapshotGuard state(m_state, m_pin_count);
        return state->ring.size();
    }

    bool empty() const {
        SnapshotGuard state(m_state, m_pin_count);
        return state->nodes.empty();
    }

    void clear() {
        UpdateLockGuard guard(m_update_lock);
        publish_and_retire(new RingSnapshot());
    }

private:
    static_assert(std::atomic<const RingSnapshot*>::is_always_lock_free,
                  "ConsistentHash requires lock-free pointer atomics");

    size_t compute_vnode_count(uint32_t weight) const noexcept {
        if (weight == 0 || m_virtualNodes == 0) {
            return 0;
        }
        const size_t w = static_cast<size_t>(weight);
        if (m_virtualNodes > std::numeric_limits<size_t>::max() / w) {
            return std::numeric_limits<size_t>::max();
        }
        return m_virtualNodes * w;
    }

    static size_t lower_bound_index(const std::vector<RingEntry>& ring, uint32_t hash) noexcept {
        auto it = std::lower_bound(
            ring.begin(),
            ring.end(),
            hash,
            [](const RingEntry& entry, uint32_t target) noexcept {
                return entry.hash < target;
            });
        return it == ring.end() ? 0 : static_cast<size_t>(it - ring.begin());
    }

    static void erase_node_entries(std::vector<RingEntry>& ring, const std::string& node_id) {
        ring.erase(
            std::remove_if(ring.begin(), ring.end(),
                           [&node_id](const RingEntry& entry) {
                               return entry.node->config.id == node_id;
                           }),
            ring.end());
    }

    static std::unique_ptr<RingSnapshot> clone_snapshot(const RingSnapshot& source) {
        auto next = std::make_unique<RingSnapshot>();
        next->ring = source.ring;
        next->nodes = source.nodes;
        return next;
    }

    void publish_and_retire(RingSnapshot* next) noexcept {
        const RingSnapshot* old = m_state.exchange(next, std::memory_order_acq_rel);
        while (m_pin_count.fetch_add(0, std::memory_order_acq_rel) != 0) {
            std::this_thread::yield();
        }
        if (old != nullptr &&
            old->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete old;
        }
    }

    size_t m_virtualNodes;
    HashFunc m_hash_func;
    std::atomic<const RingSnapshot*> m_state;
    mutable std::atomic<uint32_t> m_pin_count{0};
    std::atomic_flag m_update_lock = ATOMIC_FLAG_INIT;
};

} // namespace galay::utils

#endif // GALAY_UTILS_CONSISTENT_HASH_HPP
