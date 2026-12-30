/** @file arp.cc
 *  @brief Ethernet/IPv4 ARP 编解码与预分配开放寻址 LRU 邻居表实现。
 */
#include "arp.h"
#include <galay/cpp/galay-net/common/binary.h>

#include <algorithm>
#include <bit>

namespace galay::arp {
namespace {

uint32_t ip_key(net::Ipv4Address address) noexcept {
    return net::read_be32(std::as_bytes(std::span{address}), 0);
}

uint32_t mix32(uint32_t x) noexcept {
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

} // namespace

/// @brief 验证 Ethernet/IPv4 地址类型、长度和操作码，复制固定字段而不读取链路填充。
std::expected<ArpMessage, net::ParseError> parse_arp(std::span<const std::byte> payload) noexcept {
    if (payload.size() < ArpMessage::kWireSize) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kTruncated, static_cast<uint32_t>(payload.size())});
    }
    const auto operation = static_cast<ArpOperation>(net::read_be16(payload, 6));
    if (net::read_be16(payload, 0) != 1 || net::read_be16(payload, 2) != net::kEtherTypeIpv4 ||
        net::read_be16(payload, 4) != 0x0604 ||
        (operation != ArpOperation::kRequest && operation != ArpOperation::kReply)) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kBadArpHeader, static_cast<uint16_t>(operation)});
    }
    return ArpMessage{operation, net::read_octets<6>(payload, 8), net::read_octets<4>(payload, 14),
                      net::read_octets<6>(payload, 18), net::read_octets<4>(payload, 24)};
}

/// @brief 校验目标容量和操作码后编码固定 ARP 字段，原样写入地址字节。
std::expected<size_t, net::ParseError> write_arp(std::span<std::byte> out, const ArpMessage& message) noexcept {
    if (out.size() < ArpMessage::kWireSize) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kTruncated, static_cast<uint32_t>(out.size())});
    }
    if (message.operation != ArpOperation::kRequest && message.operation != ArpOperation::kReply) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kBadArpHeader, static_cast<uint16_t>(message.operation)});
    }
    net::write_be16(out, 0, 1);
    net::write_be16(out, 2, net::kEtherTypeIpv4);
    net::write_be16(out, 4, 0x0604);
    net::write_be16(out, 6, static_cast<uint16_t>(message.operation));
    net::write_octets(out, 8, message.sender_mac);
    net::write_octets(out, 14, message.sender_ip);
    net::write_octets(out, 18, message.target_mac);
    net::write_octets(out, 24, message.target_ip);
    return ArpMessage::kWireSize;
}

ArpTable::ArpTable(uint64_t lifetime, size_t capacity)
    : m_lifetime(lifetime), m_capacity(capacity) {
    if (m_capacity == 0) {
        return;
    }
    m_nodes.resize(m_capacity);
    for (size_t index = 0; index < m_capacity; ++index) {
        m_nodes[index].next = index + 1 < m_capacity ? static_cast<uint32_t>(index + 1) : kEmpty;
    }
    m_free_head = 0;
    const size_t bucket_count = std::bit_ceil(std::max<size_t>(m_capacity * 2, 4));
    m_buckets.assign(bucket_count, kEmpty);
}

uint32_t ArpTable::find_slot(uint32_t key) const noexcept {
    if (m_buckets.empty()) {
        return kEmpty;
    }
    const size_t mask = m_buckets.size() - 1;
    size_t idx = mix32(key) & mask;
    for (size_t probe = 0; probe < m_buckets.size(); ++probe) {
        const uint32_t entry = m_buckets[idx];
        if (entry == kEmpty) {
            return kEmpty;
        }
        if (entry != kTombstone && m_nodes[entry].ip == key) {
            return entry;
        }
        idx = (idx + 1) & mask;
    }
    return kEmpty;
}

void ArpTable::insert_bucket(uint32_t key, uint32_t slot) noexcept {
    if (m_tombstones * 2 >= m_buckets.size()) {
        // learn 已将新节点标为 active，重建时会一并插入。
        rebuild_index();
        return;
    }
    const size_t mask = m_buckets.size() - 1;
    size_t idx = mix32(key) & mask;
    for (size_t probe = 0; probe < m_buckets.size(); ++probe) {
        const uint32_t entry = m_buckets[idx];
        if (entry == kEmpty || entry == kTombstone) {
            if (entry == kTombstone) {
                --m_tombstones;
            }
            m_buckets[idx] = slot;
            m_nodes[slot].bucket = static_cast<uint32_t>(idx);
            return;
        }
        idx = (idx + 1) & mask;
    }
}

void ArpTable::rebuild_index() noexcept {
    std::ranges::fill(m_buckets, kEmpty);
    m_tombstones = 0;
    const size_t mask = m_buckets.size() - 1;
    for (uint32_t slot = 0; slot < m_nodes.size(); ++slot) {
        if (!m_nodes[slot].active) {
            continue;
        }
        size_t idx = mix32(m_nodes[slot].ip) & mask;
        while (m_buckets[idx] != kEmpty) {
            idx = (idx + 1) & mask;
        }
        m_buckets[idx] = slot;
        m_nodes[slot].bucket = static_cast<uint32_t>(idx);
    }
}

void ArpTable::unlink_lru(uint32_t slot) noexcept {
    auto& node = m_nodes[slot];
    if (node.prev != kEmpty) {
        m_nodes[node.prev].next = node.next;
    } else {
        m_lru_head = node.next;
    }
    if (node.next != kEmpty) {
        m_nodes[node.next].prev = node.prev;
    } else {
        m_lru_tail = node.prev;
    }
    node.prev = kEmpty;
    node.next = kEmpty;
}

void ArpTable::push_front_lru(uint32_t slot) noexcept {
    auto& node = m_nodes[slot];
    node.prev = kEmpty;
    node.next = m_lru_head;
    if (m_lru_head != kEmpty) {
        m_nodes[m_lru_head].prev = slot;
    } else {
        m_lru_tail = slot;
    }
    m_lru_head = slot;
}

void ArpTable::touch_lru(uint32_t slot) noexcept {
    if (slot == m_lru_head) {
        return;
    }
    unlink_lru(slot);
    push_front_lru(slot);
}

void ArpTable::remove_slot(uint32_t slot) noexcept {
    auto& node = m_nodes[slot];
    if (node.bucket != kEmpty) {
        m_buckets[node.bucket] = kTombstone;
        ++m_tombstones;
        node.bucket = kEmpty;
    }
    unlink_lru(slot);
    node.active = false;
    node.next = m_free_head;
    m_free_head = slot;
    --m_size;
    ++m_epoch;
}

bool ArpTable::learn(net::Ipv4Address address, net::MacAddress mac, uint64_t now) noexcept {
    if (m_capacity == 0 || address[0] == 0 || address[0] == 127 || address[0] >= 224 ||
        (mac[0] & 1) || mac == net::MacAddress{}) {
        return false;
    }
    const uint32_t key = ip_key(address);
    const uint32_t existing = find_slot(key);
    if (existing != kEmpty) {
        auto& node = m_nodes[existing];
        if (node.mac != mac) {
            node.mac = mac;
            ++m_epoch;
        }
        node.observed = now;
        node.last_refresh_hint = 0;
        touch_lru(existing);
        return true;
    }
    if (m_size == m_capacity) {
        remove_slot(m_lru_tail);
    }
    const uint32_t slot = m_free_head;
    m_free_head = m_nodes[slot].next;
    auto& node = m_nodes[slot];
    node.ip = key;
    node.mac = mac;
    node.observed = now;
    node.last_refresh_hint = 0;
    node.prev = kEmpty;
    node.next = kEmpty;
    node.bucket = kEmpty;
    node.active = true;
    ++m_size;
    insert_bucket(key, slot);
    push_front_lru(slot);
    return true;
}

bool ArpTable::update_existing(net::Ipv4Address address, net::MacAddress mac, uint64_t now) noexcept {
    if (m_capacity == 0 || address[0] == 0 || address[0] == 127 || address[0] >= 224 ||
        (mac[0] & 1) || mac == net::MacAddress{}) {
        return false;
    }
    const uint32_t existing = find_slot(ip_key(address));
    if (existing == kEmpty) {
        return false;
    }
    auto& node = m_nodes[existing];
    if (now >= node.observed && now - node.observed >= m_lifetime) {
        remove_slot(existing);
        return false;
    }
    if (node.mac != mac) {
        node.mac = mac;
        ++m_epoch;
    }
    node.observed = now;
    node.last_refresh_hint = 0;
    touch_lru(existing);
    return true;
}

ArpLookupResult ArpTable::lookup_status(net::Ipv4Address address, uint64_t now) noexcept {
    const uint32_t slot = find_slot(ip_key(address));
    if (slot == kEmpty) {
        return {std::nullopt, false, m_epoch};
    }
    auto& node = m_nodes[slot];
    const uint64_t age = now >= node.observed ? now - node.observed : 0;
    if (age >= m_lifetime) {
        remove_slot(slot);
        return {std::nullopt, false, m_epoch};
    }
    touch_lru(slot);
    bool should_refresh = false;
    const uint64_t refresh_threshold = m_lifetime / 4 * 3 + m_lifetime % 4 * 3 / 4;
    const uint64_t refresh_cooldown = std::max<uint64_t>(1, m_lifetime / 12);
    if (refresh_threshold > 0 && age >= refresh_threshold &&
        (node.last_refresh_hint == 0 || (now >= node.last_refresh_hint && now - node.last_refresh_hint >= refresh_cooldown))) {
        node.last_refresh_hint = now;
        should_refresh = true;
    }
    const uint64_t cache_duration = refresh_threshold == 0 ? m_lifetime : refresh_threshold;
    const uint64_t refresh_at = node.observed +
                                std::min(cache_duration, std::numeric_limits<uint64_t>::max() - node.observed);
    return {node.mac, should_refresh, m_epoch, refresh_at};
}

std::optional<net::MacAddress> ArpTable::lookup(net::Ipv4Address address, uint64_t now) noexcept {
    return lookup_status(address, now).mac;
}

bool ArpTable::confirm_reachable(net::Ipv4Address address, uint64_t now) noexcept {
    const uint32_t slot = find_slot(ip_key(address));
    if (slot == kEmpty) {
        return false;
    }
    auto& node = m_nodes[slot];
    if (now >= node.observed && now - node.observed >= m_lifetime) {
        remove_slot(slot);
        return false;
    }
    node.observed = now;
    node.last_refresh_hint = 0;
    touch_lru(slot);
    return true;
}

} // namespace galay::arp
