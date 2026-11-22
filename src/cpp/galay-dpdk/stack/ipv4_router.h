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

/** @brief 队列线程的本地 IPv4 分发计数。
 *  @details *_replied 统计应答成功进入 TX 批次，不代表 PMD 已接收；
 *  *_delivered 统计处理器调用次数，不代表应用已接受报文。
 */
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

/** @brief 复用入站 packet 生成 UDP 回显，交换地址和端口，保留 UDP 载荷。
 *  @param datagram 由 packet 解析出的入口视图，调用时仍须有效。
 *  @return 成功将原 mbuf 交给 TX 批次；失败保留所有权，但缓冲区可能已改写。
 *  @note 调用后不应再访问原入口视图；校验和由软件计算或按端口配置卸载。
 */
std::expected<void, DpdkError>
reply_udp(QueueContext& context, Mbuf& packet, const UdpDatagram& datagram);

namespace detail {
/// @brief 将 ARP 请求所在的 mbuf 原地改写为应答并提交到 TX 批次。
std::expected<void, DpdkError> reply_arp(QueueContext& context, Mbuf& packet, const ArpMessage& request,
                                        Ipv4Address address, MacAddress mac);
/// @brief 复用入站 mbuf 构造 ICMPv4 回显应答，保留标识、序号和载荷。
std::expected<void, DpdkError> reply_icmp(QueueContext& context, Mbuf& packet, const Ipv4Ingress& ingress,
                                         const IcmpEcho& echo);
}

/// @brief TCP 处理器契约：接收通过 IPv4 分发的报文，并在每轮轮询推进自身状态。
template <typename Handler>
concept TcpPacketHandler = requires(Handler& handler, QueueContext& context, Mbuf& packet, ArpResolver& arp,
                                    const Ipv4Ingress& ingress) {
    { handler.on_tcp(context, packet, ingress, arp) } -> std::same_as<void>;
    { handler.on_tick(context, arp) } -> std::same_as<void>;
    { handler.address() } -> std::same_as<Ipv4Address>;
    { handler.mac() } -> std::same_as<MacAddress>;
    { handler.tsc_hz() } -> std::same_as<uint64_t>;
};

/// @brief 队列线程的本地 IPv4 入口；处理 ARP 和 ICMP echo，分发 UDP 和可选的 TCP。
template <typename Udp = void, typename TcpHandler = void>
    requires (std::same_as<TcpHandler, void> || TcpPacketHandler<TcpHandler>)
class Ipv4Router {
public:
    /** @brief 为本队列的本地 IP 和 MAC 初始化分发器及邻居表。
     *  @note udp、非空 fanout 和非空 tcp 均由调用方持有且须比本对象活得更久。
     *  tsc_hz 是队列时钟每秒的 TSC 周期数，用于邻居及待发报文的老化。
     */
    Ipv4Router(Ipv4Address address, MacAddress mac, uint64_t tsc_hz, Udp* udp, ArpFanout* fanout = nullptr)
        requires std::same_as<TcpHandler, void>
        : m_address(address), m_mac(mac), m_udp(udp), m_arp(address, mac, tsc_hz, fanout) {}

    template <TcpPacketHandler Endpoint>
        requires std::same_as<Endpoint, TcpHandler>
    explicit Ipv4Router(Endpoint& tcp, ArpFanout* fanout = nullptr, Udp* udp = nullptr)
        : m_address(tcp.address()), m_mac(tcp.mac()), m_udp(udp),
          m_arp(m_address, m_mac, tcp.tsc_hz(), fanout), m_tcp(&tcp) {}

    /// @brief 顺序处理本轮收到的连续帧；未交给应答或处理器的 mbuf 仍由调用方持有。
    void on_packets(QueueContext& context, std::span<Mbuf> packets) {
        for (auto& packet : packets) {
            dispatch(context, packet);
        }
    }

    /// @brief 使用当前队列的 TSC 快照先推进 ARP，再推进可选 TCP 处理器。
    void on_tick(QueueContext& context, uint64_t) {
        m_arp.on_tick(context);
        if constexpr (!std::same_as<TcpHandler, void>) {
            m_tcp->on_tick(context, m_arp);
        }
    }

    /// @brief 借用本队列的累计分发计数，只能在所属队列线程访问。
    const Ipv4RouterStats& stats() const noexcept { return m_stats; }
    /// @brief 借用本队列的邻居解析器，供应用发送本链路 IPv4 帧。
    ArpResolver& arp() noexcept { return m_arp; }

private:
    /// @brief 校验 ARP 的链路地址与目标，学习有效发送者并对本机请求产生应答。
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

    /// @brief 分类单帧并更新统计，仅向协议处理器分发通过本机地址和 IPv4 分片检查的报文。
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
        // 只有 PMD 明确确认校验通过时，才跳过软件头校验。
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
                if (ip->protocol() == kIpProtocolTcp) {
                    m_tcp->on_tcp(context, packet, ingress, m_arp);
                    ++m_stats.tcp_delivered;
                    return;
                }
            }
            ++m_stats.unsupported_protocol;
            return;
        }
        if constexpr (std::same_as<Udp, void>) {
            ++m_stats.unsupported_protocol;
        } else if (m_udp) {
            dispatch_udp(context, packet, ingress);
        } else {
            ++m_stats.unsupported_protocol;
        }
    }

    void dispatch_udp(QueueContext& context, Mbuf& packet, const Ipv4Ingress& ingress)
        requires (!std::same_as<Udp, void>) {
        const auto transport_status = packet.l4_checksum();
        if (transport_status == ChecksumStatus::kBad) {
            ++m_stats.bad_checksum;
            return;
        }
        const auto udp = parse_udp(ingress.ip.payload(), ingress.ip.source(), m_address,
                                   transport_status == ChecksumStatus::kGood);
        if (!udp) {
            if (udp.error().code() == ParseErrorCode::kBadChecksum) {
                ++m_stats.bad_checksum;
            } else {
                ++m_stats.invalid_udp;
            }
        } else if (m_udp->dispatch(context, packet, UdpDatagram{ingress, *udp})) {
            ++m_stats.udp_delivered;
        } else {
            ++m_stats.udp_unbound;
        }
    }

    Ipv4Address m_address;
    MacAddress m_mac;
    Udp* m_udp;
    ArpResolver m_arp;
    TcpHandler* m_tcp = nullptr;
    Ipv4RouterStats m_stats{};
};

template <TcpPacketHandler Endpoint, typename Udp = void>
Ipv4Router(Endpoint&, ArpFanout* = nullptr, Udp* = nullptr) -> Ipv4Router<Udp, Endpoint>;

} // namespace galay::dpdk::stack

#endif
