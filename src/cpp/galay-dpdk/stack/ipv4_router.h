/** @file ipv4_router.h
 *  @brief 本地 IPv4 两阶段批处理分发及 ARP/ICMP 应答。
 *  @author galay-dpdk
 *  @version 2.0
 *  @details RX Burst 内先批量入栈 TCP，批次末尾统一触发一次 on_rx_burst_complete 合并交付与出站。
 */
#ifndef GALAY_DPDK_STACK_IPV4_ROUTER_H
#define GALAY_DPDK_STACK_IPV4_ROUTER_H

#include "arp_resolver.h"
#include "udp_endpoint.h"

#include <galay/cpp/galay-net/common/binary.h>
#include <galay/cpp/galay-net/protocol/icmp.h>

#include <algorithm>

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
    uint64_t icmp_port_unreachable_replied = 0;
    uint64_t udp_delivered = 0;
    uint64_t udp_unbound = 0;
    uint64_t tcp_delivered = 0;
    uint64_t response_errors = 0;
};

/** @brief 复用入站 packet 生成 UDP 回显，交换地址和端口，保留 UDP 载荷。
 *  @param datagram 由 packet 解析出的入口视图，调用时仍须有效。
 *  @return 成功将原 mbuf 交给 TX 批次；失败保留所有权，但缓冲区可能已改写。
 *  @note 只处理单播。调用后不应再访问原入口视图；校验和由软件计算或按端口配置卸载。
 */
std::expected<void, DpdkError>
reply_udp(QueueContext& context, Mbuf& packet, const UdpDatagram& datagram);

/** @brief 构造并发送一个 IPv4 UDP 单播、组播或受限广播（255.255.255.255）报文，自动处理 MAC、ARP 解析与校验和卸载。
 *  @param context 本队列上下文；载荷加协议头不得超过端口 MTU。
 *  @param arp 本队列邻居解析器，提供本地 IPv4/MAC 并负责单播下一跳 ARP 解析。
 */
std::expected<void, DpdkError>
send_udp(QueueContext& context, ArpResolver& arp, uint16_t source_port,
         net::Ipv4Address destination, uint16_t destination_port,
         std::span<const std::byte> payload);

/** @brief 原地前置 L2/L3/L4 头部零拷贝发送已有载荷 mbuf 的 IPv4 UDP 报文。
 *  @param payload_packet 持有连续载荷的 mbuf；独占可写且预留空间 >= 42 字节时原地前置，否则安全回退拷贝；成功时接管所有权，失败时无损回滚头部保留原载荷。
 */
std::expected<void, DpdkError>
send_udp(QueueContext& context, ArpResolver& arp, uint16_t source_port,
         net::Ipv4Address destination, uint16_t destination_port,
         Mbuf&& payload_packet);

namespace detail {
/// @brief 将 ARP 请求所在的 mbuf 原地改写为应答并提交到 TX 批次。
std::expected<void, DpdkError> reply_arp(QueueContext& context, Mbuf& packet, const arp::ArpMessage& request,
                                         net::Ipv4Address address, net::MacAddress mac);
/// @brief 复用入站 mbuf 构造 ICMPv4 回显应答，保留标识、序号和载荷。
std::expected<void, DpdkError> reply_icmp(QueueContext& context, Mbuf& packet, const Ipv4Ingress& ingress,
                                          const net::IcmpEcho& echo);
/// @brief 针对发往本机未监听单播 UDP 端口的报文回复 ICMPv4 Port Unreachable（Type 3 Code 3，RFC 792）。
std::expected<void, DpdkError> reply_icmp_port_unreachable(QueueContext& context, const Mbuf& packet,
                                                           const Ipv4Ingress& ingress);
} // namespace detail

/// @brief 两阶段批处理 TCP 处理器契约：单帧仅入栈，批次末尾统一合并交付事件与按配额发包。
template <typename Handler>
concept TcpPacketHandler = requires(Handler& handler, QueueContext& context, Mbuf& packet, ArpResolver& arp,
                                    const Ipv4Ingress& ingress) {
    { handler.on_tcp_packet(context, packet, ingress, arp) } -> std::same_as<void>;
    { handler.on_rx_burst_complete(context, arp) } -> std::same_as<void>;
    { handler.on_tick(context, arp) } -> std::same_as<void>;
    { handler.address() } -> std::same_as<net::Ipv4Address>;
    { handler.mac() } -> std::same_as<net::MacAddress>;
    { handler.tsc_hz() } -> std::same_as<uint64_t>;
};

/// @brief 队列线程的本地 IPv4 入口；处理 ARP 和 ICMP echo，分发 UDP 和可选的两阶段批处理 TCP。
/// @details 提供 accepts_multicast(address, mac) 的 UDP 端点可接收选择加入的 IPv4 组播。
template <typename Udp = void, typename TcpHandler = void>
    requires (std::same_as<TcpHandler, void> || TcpPacketHandler<TcpHandler>)
class Ipv4Router {
public:
    /** @brief 为本队列的本地 IP 和 MAC 初始化分发器、邻居表与可选默认网关路由。
     *  @note udp、非空 fanout 和非空 tcp 均由调用方持有且须比本对象活得更久。
     */
    Ipv4Router(net::Ipv4Address address, net::MacAddress mac, uint64_t tsc_hz, Udp* udp,
               ArpFanout* fanout = nullptr, Ipv4RouteConfig route = {})
        requires std::same_as<TcpHandler, void>
        : m_address(address), m_mac(mac), m_second_tsc(std::max<uint64_t>(tsc_hz, 1)),
          m_udp(udp), m_arp(address, mac, tsc_hz, fanout, route) {}

    template <TcpPacketHandler Endpoint>
        requires std::same_as<Endpoint, TcpHandler>
    explicit Ipv4Router(Endpoint& tcp, ArpFanout* fanout = nullptr, Udp* udp = nullptr,
                        Ipv4RouteConfig route = {})
        : m_address(tcp.address()), m_mac(tcp.mac()), m_second_tsc(std::max<uint64_t>(tcp.tsc_hz(), 1)),
          m_udp(udp), m_arp(m_address, m_mac, tcp.tsc_hz(), fanout, route), m_tcp(&tcp) {}

    /// @brief 批量处理本轮收到的连续帧；若本批包含 TCP 帧，在末尾统一触发一次批处理完成回调。
    void on_packets(QueueContext& context, std::span<Mbuf> packets) {
        bool had_tcp = false;
        for (auto& packet : packets) {
            had_tcp |= dispatch(context, packet);
        }
        if constexpr (!std::same_as<TcpHandler, void>) {
            if (had_tcp) {
                m_tcp->on_rx_burst_complete(context, m_arp);
            }
        }
    }

    /// @brief 使用当前队列的 TSC 快照先推进 ARP，再推进可选 TCP 处理器。
    void on_tick(QueueContext& context, [[maybe_unused]] uint64_t now_tsc) {
        m_arp.on_tick(context);
        if constexpr (!std::same_as<TcpHandler, void>) {
            m_tcp->on_tick(context, m_arp);
        }
    }

    /// @brief 借用本队列的累计分发计数，只能在所属队列线程访问。
    const Ipv4RouterStats& stats() const noexcept { return m_stats; }
    /// @brief 借用本队列的邻居解析器，供应用发送本链路或跨网段 IPv4 帧。
    ArpResolver& arp() noexcept { return m_arp; }

private:
    static constexpr bool kAcceptsMulticast = requires(Udp& udp, net::Ipv4Address address, net::MacAddress mac) {
        { udp.accepts_multicast(address, mac) } -> std::same_as<bool>;
    };

    static constexpr uint32_t kIcmpErrorLimitPerSec = 1000;

    bool allow_icmp_error(uint64_t now_tsc) noexcept {
        if (!m_icmp_window_initialized || now_tsc < m_icmp_window_tsc ||
            now_tsc - m_icmp_window_tsc >= m_second_tsc) {
            m_icmp_window_tsc = now_tsc;
            m_icmp_sent_in_window = 0;
            m_icmp_window_initialized = true;
        }
        if (m_icmp_sent_in_window >= kIcmpErrorLimitPerSec) {
            return false;
        }
        ++m_icmp_sent_in_window;
        return true;
    }

    void handle_arp(QueueContext& context, Mbuf& packet, const net::EthernetView& ethernet) {
        constexpr net::MacAddress broadcast{255, 255, 255, 255, 255, 255};
        if (ethernet.destination() != m_mac && ethernet.destination() != broadcast) {
            ++m_stats.filtered;
            return;
        }
        const auto message = arp::parse_arp(ethernet.payload());
        if (!message || message->sender_mac != ethernet.source() || (message->sender_mac[0] & 1) ||
            message->sender_mac == net::MacAddress{} ||
            message->sender_ip[0] == 127 || message->sender_ip[0] >= 224) {
            ++m_stats.invalid_arp;
            return;
        }
        // RFC 826 Merge_flag：广播免费 ARP（sender_ip == target_ip）仅允许原地更新已缓存的有效邻居（修复 VRRP 切换 60s 黑洞），绝不插入新表项。
        if (ethernet.destination() == broadcast &&
            message->sender_ip == message->target_ip &&
            message->sender_ip != m_address &&
            message->sender_ip != net::Ipv4Address{}) {
            if (m_arp.update_existing(context, message->sender_ip, message->sender_mac)) {
                ++m_stats.arp_learned;
            } else {
                ++m_stats.filtered;
            }
            return;
        }
        if (message->target_ip != m_address ||
            (message->sender_ip != net::Ipv4Address{} && !m_arp.is_valid_neighbor(message->sender_ip))) {
            ++m_stats.filtered;
            return;
        }
        if (message->operation == arp::ArpOperation::kReply) {
            if (ethernet.destination() != m_mac || message->target_mac != m_mac ||
                !m_arp.learn_reply(context, message->sender_ip, message->sender_mac)) {
                ++m_stats.filtered;
                return;
            }
            ++m_stats.arp_learned;
            return;
        }
        // 先排入 ARP 应答，再由 learn() 冲刷待发队列，避免大量积压数据帧占满 TX 批次饿死 ARP Reply。
        if (detail::reply_arp(context, packet, *message, m_address, m_mac)) {
            ++m_stats.arp_replied;
        } else {
            ++m_stats.response_errors;
        }
        if (m_arp.learn(context, message->sender_ip, message->sender_mac)) {
            ++m_stats.arp_learned;
        }
    }

    /// @brief 分类单帧并更新统计；若成功交付 TCP 处理器则返回 true。
    bool dispatch(QueueContext& context, Mbuf& packet) {
        const auto ethernet = net::parse_ethernet(packet.data());
        if (!ethernet) {
            ++m_stats.invalid_ethernet;
            return false;
        }
        if (ethernet->ether_type() == net::kEtherTypeArp) {
            handle_arp(context, packet, *ethernet);
            return false;
        }
        const auto source_mac = ethernet->source();
        const auto destination_mac = ethernet->destination();
        const bool local_mac = destination_mac == m_mac;
        bool matching_mac = local_mac;
        if constexpr (kAcceptsMulticast) {
            matching_mac = local_mac ||
                           (m_udp && destination_mac[0] == 0x01 && destination_mac[1] == 0x00 &&
                            destination_mac[2] == 0x5e && (destination_mac[3] & 0x80) == 0);
        }
        if (!matching_mac || (source_mac[0] & 1) != 0 || source_mac == net::MacAddress{}) {
            ++m_stats.filtered;
            return false;
        }
        const auto ip_status = packet.ip_checksum();
        if (ip_status == ChecksumStatus::kBad) {
            ++m_stats.bad_checksum;
            return false;
        }
        const auto ip = net::parse_ipv4(ethernet->payload(), ip_status == ChecksumStatus::kGood);
        if (!ip) {
            if (ip.error().code() == net::ParseErrorCode::kBadChecksum) {
                ++m_stats.bad_checksum;
            } else {
                ++m_stats.invalid_ipv4;
            }
            return false;
        }
        const auto destination = ip->destination();
        bool accepted = local_mac && destination == m_address;
        if constexpr (kAcceptsMulticast) {
            if (!local_mac) {
                accepted = ip->protocol() == net::kIpProtocolUdp && (destination[0] & 0xf0) == 0xe0 &&
                           m_udp->accepts_multicast(destination, destination_mac);
            }
        }
        const auto source = ip->source();
        if (!accepted || ip->ttl() == 0 || source[0] == 0 || source[0] == 127 || source[0] >= 224) {
            ++m_stats.filtered;
            return false;
        }
        if (ip->more_fragments() || ip->fragment_offset() != 0) {
            ++m_stats.fragments;
            return false;
        }
        const Ipv4Ingress ingress{source_mac, destination_mac, *ip};
        if (ip->protocol() == net::kIpProtocolIcmp) {
            const auto echo = net::parse_icmp_echo(ip->payload());
            if (!echo) {
                if (echo.error().code() == net::ParseErrorCode::kBadChecksum) {
                    ++m_stats.bad_checksum;
                } else {
                    ++m_stats.invalid_icmp;
                }
            } else if (echo->type == net::IcmpEchoType::kRequest) {
                if (detail::reply_icmp(context, packet, ingress, *echo)) {
                    ++m_stats.icmp_replied;
                } else {
                    ++m_stats.response_errors;
                }
            }
            return false;
        }
        if (ip->protocol() != net::kIpProtocolUdp) {
            if constexpr (!std::same_as<TcpHandler, void>) {
                if (ip->protocol() == net::kIpProtocolTcp) {
                    m_tcp->on_tcp_packet(context, packet, ingress, m_arp);
                    ++m_stats.tcp_delivered;
                    return true;
                }
            }
            ++m_stats.unsupported_protocol;
            return false;
        }
        if constexpr (std::same_as<Udp, void>) {
            ++m_stats.unsupported_protocol;
        } else if (m_udp) {
            dispatch_udp(context, packet, ingress);
        } else {
            ++m_stats.unsupported_protocol;
        }
        return false;
    }

    void dispatch_udp(QueueContext& context, Mbuf& packet, const Ipv4Ingress& ingress)
        requires (!std::same_as<Udp, void>) {
        const auto ip_payload = ingress.ip.payload();
        const bool has_ip_padding = ip_payload.size() >= udp::UdpView::kHeaderLength &&
                                    net::read_be16(ip_payload, 4) < ip_payload.size();
        const auto transport_status = packet.l4_checksum();
        if (transport_status == ChecksumStatus::kBad && !has_ip_padding) {
            ++m_stats.bad_checksum;
            return;
        }
        const bool skip_checksum = (transport_status == ChecksumStatus::kGood) && !has_ip_padding;
        const auto datagram = udp::parse_udp(ip_payload, ingress.ip.source(), ingress.ip.destination(),
                                              skip_checksum);
        if (!datagram) {
            if (datagram.error().code() == net::ParseErrorCode::kBadChecksum) {
                ++m_stats.bad_checksum;
            } else {
                ++m_stats.invalid_udp;
            }
        } else if (m_udp->dispatch(context, packet, UdpDatagram{ingress, *datagram})) {
            ++m_stats.udp_delivered;
        } else {
            ++m_stats.udp_unbound;
            // RFC 1122 §3.2.2 & RFC 1812 §4.3.2.8：仅对单播非回环目标按速率限制生成 ICMP Port Unreachable。
            if (ingress.destination_mac == m_mac && ingress.ip.destination() == m_address &&
                ingress.ip.source()[0] != 127 && allow_icmp_error(context.now_tsc())) {
                if (detail::reply_icmp_port_unreachable(context, packet, ingress)) {
                    ++m_stats.icmp_port_unreachable_replied;
                } else {
                    ++m_stats.response_errors;
                }
            }
        }
    }

    net::Ipv4Address m_address;
    net::MacAddress m_mac;
    uint64_t m_second_tsc = 1;
    uint64_t m_icmp_window_tsc = 0;
    uint32_t m_icmp_sent_in_window = 0;
    bool m_icmp_window_initialized = false;
    Udp* m_udp;
    ArpResolver m_arp;
    TcpHandler* m_tcp = nullptr;
    Ipv4RouterStats m_stats{};
};

template <TcpPacketHandler Endpoint, typename Udp = void>
Ipv4Router(Endpoint&, ArpFanout* = nullptr, Udp* = nullptr, Ipv4RouteConfig = {}) -> Ipv4Router<Udp, Endpoint>;

} // namespace galay::dpdk::stack

#endif
