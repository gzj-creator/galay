/** @file arp.h
 *  @brief Ethernet/IPv4 ARP 报文与本地邻居表。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 学习及查找由同一个队列线程执行。
 */
#ifndef GALAY_DPDK_STACK_ARP_H
#define GALAY_DPDK_STACK_ARP_H

#include "../protocol/ethernet.h"
#include "../protocol/ipv4.h"

#include <optional>
#include <unordered_map>

namespace galay::dpdk::stack {

enum class ArpOperation : uint16_t { kRequest = 1, kReply = 2 };

struct ArpMessage {
    static constexpr size_t kWireSize = 28;
    ArpOperation operation;
    MacAddress sender_mac;
    Ipv4Address sender_ip;
    MacAddress target_mac;
    Ipv4Address target_ip;
};

std::expected<ArpMessage, ParseError> parse_arp(std::span<const std::byte> payload) noexcept;
std::expected<size_t, ParseError> write_arp(std::span<std::byte> out, const ArpMessage& message) noexcept;

class ArpTable {
public:
    explicit ArpTable(uint64_t lifetime, size_t capacity = 256) : m_lifetime(lifetime), m_capacity(capacity) {}

    bool learn(Ipv4Address address, MacAddress mac, uint64_t now);
    std::optional<MacAddress> lookup(Ipv4Address address, uint64_t now);

private:
    struct Entry {
        MacAddress mac;
        uint64_t observed;
    };

    uint64_t m_lifetime;
    size_t m_capacity;
    std::unordered_map<uint32_t, Entry> m_entries;
};

} // namespace galay::dpdk::stack

#endif
