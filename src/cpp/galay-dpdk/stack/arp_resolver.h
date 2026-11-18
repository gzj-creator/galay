/** @file arp_resolver.h
 *  @brief ARP 学习广播与有界待发送队列。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 只有更新消息跨核共享，不共享邻居表或 mbuf。
 */
#ifndef GALAY_DPDK_STACK_ARP_RESOLVER_H
#define GALAY_DPDK_STACK_ARP_RESOLVER_H

#include "arp.h"
#include "../core/queue_context.h"

namespace galay::dpdk::stack {

struct ArpUpdate {
    Ipv4Address address;
    MacAddress mac;
    std::array<uint8_t, 2> padding{};
};

class ArpFanout {
public:
    static std::expected<ArpFanout, DpdkError> create(const std::string& name, uint16_t workers);
    ArpFanout(ArpFanout&& other) noexcept;
    ~ArpFanout();

    size_t publish(size_t sender, ArpUpdate update) noexcept;
    std::optional<ArpUpdate> receive(size_t worker) noexcept;

private:
    ArpFanout() = default;

    std::vector<rte_ring*> m_rings;
};

class ArpResolver {
public:
    ArpResolver(Ipv4Address ip, MacAddress mac, uint64_t tsc_hz, ArpFanout* fanout = nullptr);

    bool learn(QueueContext& context, Ipv4Address ip, MacAddress mac);
    std::optional<MacAddress> lookup(Ipv4Address ip, uint64_t now) { return m_table.lookup(ip, now); }
    std::expected<void, DpdkError> transmit(QueueContext& context, Ipv4Address next_hop, Mbuf&& packet);
    void on_tick(QueueContext& context);

    uint64_t broadcast_drops() const noexcept { return m_broadcast_drops; }
    uint64_t pending_drops() const noexcept { return m_pending_drops; }

private:
    struct Pending {
        Ipv4Address address;
        Mbuf packet;
        uint64_t queued_at;
    };

    std::expected<void, DpdkError> solicit(QueueContext& context, Ipv4Address ip);
    std::expected<void, DpdkError> send_resolved(QueueContext& context, MacAddress mac, Mbuf&& packet);

    Ipv4Address m_ip;
    MacAddress m_mac;
    uint64_t m_second;
    ArpTable m_table;
    ArpFanout* m_fanout;
    std::vector<Pending> m_pending;
    uint64_t m_broadcast_drops = 0;
    uint64_t m_pending_drops = 0;
};

} // namespace galay::dpdk::stack

#endif
