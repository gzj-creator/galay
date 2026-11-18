/** @file ipv4_router.h
 *  @brief 本地单播 IPv4 分发及 ARP/ICMP 应答。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 不转发报文，不重组分片；每队列独立状态与计数。
 */
#ifndef GALAY_DPDK_STACK_IPV4_ROUTER_H
#define GALAY_DPDK_STACK_IPV4_ROUTER_H

#include "arp_resolver.h"
#include "icmp.h"
#include "udp_endpoint.h"

namespace galay::dpdk::stack {

struct Ipv4RouterStats {
    uint64_t invalid_ethernet = 0;
    uint64_t invalid_arp = 0;
    uint64_t invalid_ipv4 = 0;
    uint64_t bad_checksum = 0;
    uint64_t fragments = 0;
    uint64_t filtered = 0;
    uint64_t invalid_udp = 0;
    uint64_t invalid_icmp = 0;
    uint64_t unsupported_protocol = 0;
    uint64_t arp_learned = 0;
    uint64_t arp_replied = 0;
    uint64_t icmp_replied = 0;
    uint64_t udp_delivered = 0;
    uint64_t udp_unbound = 0;
    uint64_t tcp_delivered = 0;
    uint64_t response_errors = 0;
};

namespace detail {
std::expected<void, DpdkError> reply_arp(QueueContext& context, Mbuf& packet, const ArpMessage& request,
                                        Ipv4Address address, MacAddress mac);
std::expected<void, DpdkError> reply_icmp(QueueContext& context, Mbuf& packet, const Ipv4Ingress& ingress,
                                         const IcmpEcho& echo);
}

template <typename Handler>
concept TcpPacketHandler = requires(Handler& handler, QueueContext& context, Mbuf& packet, ArpResolver& arp,
                                    const Ipv4Ingress& ingress) {
    { handler.on_tcp(context, packet, ingress, arp) } -> std::same_as<void>;
    { handler.on_tick(context, arp) } -> std::same_as<void>;
};

template <UdpHandler Handler, typename TcpHandler = void>
    requires (std::same_as<TcpHandler, void> || TcpPacketHandler<TcpHandler>)
class Ipv4Router {
public:
    Ipv4Router(Ipv4Address address, MacAddress mac, UdpEndpoint<Handler>& udp, uint64_t tsc_hz,
               ArpFanout* fanout = nullptr, TcpHandler* tcp = nullptr)
        : m_address(address), m_mac(mac), m_udp(udp), m_arp(address, mac, tsc_hz, fanout), m_tcp(tcp) {}

    void on_packets(QueueContext& context, std::span<Mbuf> packets) {
        for (auto& packet : packets) {
            dispatch(context, packet);
        }
    }

    void on_tick(QueueContext& context, uint64_t) {
        m_arp.on_tick(context);
        if constexpr (!std::same_as<TcpHandler, void>) {
            if (m_tcp) {
                m_tcp->on_tick(context, m_arp);
            }
        }
    }

    const Ipv4RouterStats& stats() const noexcept { return m_stats; }
    ArpResolver& arp() noexcept { return m_arp; }

private:
    void handle_arp(QueueContext& context, Mbuf& packet, const EthernetView& ethernet) {
        constexpr MacAddress broadcast{255, 255, 255, 255, 255, 255};
        if (ethernet.destination() != m_mac && ethernet.destination() != broadcast) {
            ++m_stats.filtered;
            return;
        }
        const auto message = parse_arp(ethernet.payload());
        if (!message || message->sender_mac != ethernet.source() || (message->sender_mac[0] & 1) ||
            message->sender_mac == MacAddress{}) {
            ++m_stats.invalid_arp;
            return;
        }
        if (message->target_ip != m_address ||
            (message->operation == ArpOperation::kReply && message->target_mac != m_mac)) {
            ++m_stats.filtered;
            return;
        }
        if (m_arp.learn(context, message->sender_ip, message->sender_mac)) {
            ++m_stats.arp_learned;
        }
        if (message->operation == ArpOperation::kRequest) {
            if (detail::reply_arp(context, packet, *message, m_address, m_mac)) {
                ++m_stats.arp_replied;
            } else {
                ++m_stats.response_errors;
            }
        }
    }

    void dispatch(QueueContext& context, Mbuf& packet) {
        const auto ethernet = parse_ethernet(packet.data());
        if (!ethernet) {
            ++m_stats.invalid_ethernet;
            return;
        }
        if (ethernet->ether_type() == kEtherTypeArp) {
            handle_arp(context, packet, *ethernet);
            return;
        }
        if (ethernet->destination() != m_mac) {
            ++m_stats.filtered;
            return;
        }
        const auto ip_status = packet.ip_checksum();
        if (ip_status == ChecksumStatus::kBad) {
            ++m_stats.bad_checksum;
            return;
        }
        const auto ip = parse_ipv4(ethernet->payload(), ip_status == ChecksumStatus::kGood);
        if (!ip) {
            if (ip.error().code() == ParseErrorCode::kBadChecksum) {
                ++m_stats.bad_checksum;
            } else {
                ++m_stats.invalid_ipv4;
            }
            return;
        }
        if (ip->destination() != m_address || ip->ttl() == 0 || ip->source()[0] == 0 || ip->source()[0] >= 224) {
            ++m_stats.filtered;
            return;
        }
        if (ip->more_fragments() || ip->fragment_offset() != 0) {
            ++m_stats.fragments;
            return;
        }
        const Ipv4Ingress ingress{ethernet->source(), m_mac, *ip};
        if (ip->protocol() == kIpProtocolIcmp) {
            const auto echo = parse_icmp_echo(ip->payload());
            if (!echo) {
                if (echo.error().code() == ParseErrorCode::kBadChecksum) {
                    ++m_stats.bad_checksum;
                } else {
                    ++m_stats.invalid_icmp;
                }
            } else if (echo->type == IcmpEchoType::kRequest) {
                if (detail::reply_icmp(context, packet, ingress, *echo)) {
                    ++m_stats.icmp_replied;
                } else {
                    ++m_stats.response_errors;
                }
            }
            return;
        }
        if (ip->protocol() != kIpProtocolUdp) {
            if constexpr (!std::same_as<TcpHandler, void>) {
                if (ip->protocol() == kIpProtocolTcp && m_tcp) {
                    m_tcp->on_tcp(context, packet, ingress, m_arp);
                    ++m_stats.tcp_delivered;
                    return;
                }
            }
            ++m_stats.unsupported_protocol;
            return;
        }
        const auto transport_status = packet.l4_checksum();
        if (transport_status == ChecksumStatus::kBad) {
            ++m_stats.bad_checksum;
            return;
        }
        const auto udp = parse_udp(ip->payload(), ip->source(), m_address, transport_status == ChecksumStatus::kGood);
        if (!udp) {
            if (udp.error().code() == ParseErrorCode::kBadChecksum) {
                ++m_stats.bad_checksum;
            } else {
                ++m_stats.invalid_udp;
            }
        } else if (m_udp.dispatch(context, packet, UdpDatagram{ingress, *udp})) {
            ++m_stats.udp_delivered;
        } else {
            ++m_stats.udp_unbound;
        }
    }

    Ipv4Address m_address;
    MacAddress m_mac;
    UdpEndpoint<Handler>& m_udp;
    ArpResolver m_arp;
    TcpHandler* m_tcp;
    Ipv4RouterStats m_stats{};
};

} // namespace galay::dpdk::stack

#endif
