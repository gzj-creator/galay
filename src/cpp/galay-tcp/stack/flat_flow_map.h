/** @file flat_flow_map.h
 *  @brief 预分配开放寻址 TCP 四元组索引表（后移删除，稳态零堆分配）。
 *  @author galay-tcp
 *  @version 2.0
 *  @details 使用带密钥的 SipHash 抗哈希碰撞攻击，负载因子严格 <= 0.5，删除不累积墓碑。
 */
#ifndef GALAY_TCP_STACK_FLAT_FLOW_MAP_H
#define GALAY_TCP_STACK_FLAT_FLOW_MAP_H

#include "segment.h"
#include "slab_pool.h"
#include <galay/cpp/galay-net/common/binary.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <vector>

namespace galay::tcp::detail {

/// @brief 对保留本地与远端角色的四元组计算 64 位带密钥 SipHash-2-4。
inline uint64_t siphash_flow(const TcpFlow& flow, const std::array<uint64_t, 2>& key,
                             uint64_t salt = 0) noexcept {
    uint64_t v0 = key[0] ^ 0x736f6d6570736575ULL;
    uint64_t v1 = key[1] ^ 0x646f72616e646f6dULL;
    uint64_t v2 = key[0] ^ 0x6c7967656e657261ULL;
    uint64_t v3 = key[1] ^ 0x7465646279746573ULL;
    const auto sip_round = [&] {
        v0 += v1;
        v1 = std::rotl(v1, 13) ^ v0;
        v0 = std::rotl(v0, 32);
        v2 += v3;
        v3 = std::rotl(v3, 16) ^ v2;
        v0 += v3;
        v3 = std::rotl(v3, 21) ^ v0;
        v2 += v1;
        v1 = std::rotl(v1, 17) ^ v2;
        v2 = std::rotl(v2, 32);
    };
    const uint64_t local_ip = net::read_be32(std::as_bytes(std::span{flow.local_address}), 0);
    const uint64_t remote_ip = net::read_be32(std::as_bytes(std::span{flow.remote_address}), 0);
    const uint64_t m0 = (local_ip << 32) | remote_ip;
    const uint64_t m1 = (uint64_t{12} << 56) | (static_cast<uint64_t>(flow.local_port) << 16) | flow.remote_port;
    v3 ^= m0;
    sip_round();
    sip_round();
    v0 ^= m0;
    v3 ^= m1;
    sip_round();
    sip_round();
    v0 ^= m1;
    if (salt != 0) {
        v3 ^= salt;
        sip_round();
        sip_round();
        v0 ^= salt;
    }
    v2 ^= 0xff;
    sip_round();
    sip_round();
    sip_round();
    sip_round();
    return v0 ^ v1 ^ v2 ^ v3;
}

/// @brief 固定容量连续开放寻址流表，映射 TcpFlow -> SlabPool 槽位下标。
class FlatFlowMap {
public:
    FlatFlowMap(size_t max_entries, std::array<uint64_t, 2> secret)
        : m_secret(secret),
          m_mask(std::bit_ceil(std::max<size_t>(max_entries * 2, 16)) - 1),
          m_buckets(m_mask + 1) {}

    FlatFlowMap(FlatFlowMap&&) noexcept = default;
    FlatFlowMap& operator=(FlatFlowMap&&) noexcept = default;
    FlatFlowMap(const FlatFlowMap&) = delete;
    FlatFlowMap& operator=(const FlatFlowMap&) = delete;

    /// @brief O(1) 查找四元组对应的连接槽位下标。
    std::optional<uint32_t> find(const TcpFlow& flow) const noexcept {
        size_t idx = static_cast<size_t>(siphash_flow(flow, m_secret)) & m_mask;
        for (size_t probe = 0; probe <= m_mask; ++probe) {
            const auto& bucket = m_buckets[idx];
            if (bucket.slot == kInvalidSlot) {
                return std::nullopt;
            }
            if (bucket.flow == flow) {
                return bucket.slot;
            }
            idx = (idx + 1) & m_mask;
        }
        return std::nullopt;
    }

    bool contains(const TcpFlow& flow) const noexcept { return find(flow).has_value(); }

    /// @brief 插入新四元组映射；若已存在或表已满返回 false。
    bool insert(const TcpFlow& flow, uint32_t slot) noexcept {
        if (m_size * 2 > m_mask) {
            return false;
        }
        const uint64_t hash = siphash_flow(flow, m_secret);
        size_t idx = static_cast<size_t>(hash) & m_mask;
        for (size_t probe = 0; probe <= m_mask; ++probe) {
            auto& bucket = m_buckets[idx];
            if (bucket.slot == kInvalidSlot) {
                bucket = Bucket{flow, slot, static_cast<uint32_t>(hash & m_mask)};
                ++m_size;
                return true;
            }
            if (bucket.flow == flow) {
                return false;
            }
            idx = (idx + 1) & m_mask;
        }
        return false;
    }

    /// @brief 使用后移删除（Backward-Shift Deletion）移除键，彻底避免墓碑退化。
    bool erase(const TcpFlow& flow) noexcept {
        size_t idx = static_cast<size_t>(siphash_flow(flow, m_secret)) & m_mask;
        for (size_t probe = 0; probe <= m_mask; ++probe) {
            if (m_buckets[idx].slot == kInvalidSlot) {
                return false;
            }
            if (m_buckets[idx].flow == flow) {
                size_t hole = idx;
                size_t next = (hole + 1) & m_mask;
                while (m_buckets[next].slot != kInvalidSlot) {
                    const size_t ideal = m_buckets[next].ideal_bucket;
                    // 判断 hole 是否位于 [ideal, next) 的环形探测链内。
                    const size_t dist_next = (next - ideal) & m_mask;
                    const size_t dist_hole = (hole - ideal) & m_mask;
                    if (dist_hole < dist_next) {
                        m_buckets[hole] = m_buckets[next];
                        hole = next;
                    }
                    next = (next + 1) & m_mask;
                }
                m_buckets[hole].slot = kInvalidSlot;
                --m_size;
                return true;
            }
            idx = (idx + 1) & m_mask;
        }
        return false;
    }

    /// @brief 检查是否存在任意活跃或 TIME_WAIT 连接占用指定本地端口（仅在低频 listen 调用）。
    bool any_local_port(uint16_t local_port) const noexcept {
        for (const auto& bucket : m_buckets) {
            if (bucket.slot != kInvalidSlot && bucket.flow.local_port == local_port) {
                return true;
            }
        }
        return false;
    }

    size_t size() const noexcept { return m_size; }

private:
    struct Bucket {
        TcpFlow flow{};
        uint32_t slot = kInvalidSlot;
        uint32_t ideal_bucket = 0;
    };

    std::array<uint64_t, 2> m_secret{};
    size_t m_mask = 0;
    size_t m_size = 0;
    std::vector<Bucket> m_buckets;
};

} // namespace galay::tcp::detail

#endif
