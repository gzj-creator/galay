/** @file ipv4_router.cc
 *  @brief 复用 RX 缓冲区生成 ARP、ICMP 和 UDP 应答。
 */
#include "ipv4_router.h"

#include <cstring>
#include <rte_ethdev.h>

namespace galay::dpdk::stack {
namespace {

/** @brief 复用连续入站帧，交换源和目的地址并改写为无选项 IPv4 应答头。
 *  @return 成功返回裁剪后的可写传输层范围，供调用方改写协议头。
 *  @note ingress 必须借用该 packet；原报文视图在改写后不能再用。
 */
std::expected<std::span<std::byte>, DpdkError>
prepare_reply(Mbuf& packet, const Ipv4Ingress& ingress, bool offload_ip) {
    constexpr size_t ethernet_size = EthernetView::kHeaderLength;
    constexpr size_t header_size = Ipv4View::kMinHeaderLength;
    constexpr size_t prefix = ethernet_size + header_size;
    const auto payload = ingress.ip.payload();
    const Ipv4Spec spec{.source = ingress.ip.destination(), .destination = ingress.ip.source(),
                        .protocol = ingress.ip.protocol(), .dont_fragment = true};
    auto frame = packet.data();
    const size_t input_prefix = ethernet_size + ingress.ip.header_length();
    const auto size = prefix + payload.size();
    if (!packet.is_contiguous() || frame.size() < input_prefix || payload.size() > frame.size() - input_prefix ||
        payload.data() != frame.data() + input_prefix) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    // 应答使用无选项 IPv4 头；原头较长时前移载荷，随后裁掉多余尾部字节。
    if (payload.data() != frame.data() + prefix && !payload.empty()) {
        // memmove 返回目标地址，不报告错误。
        static_cast<void>(std::memmove(frame.data() + prefix, payload.data(), payload.size()));
    }
    const auto trimmed = packet.trim(frame.size() - size);
    if (!trimmed) {
        return std::unexpected(trimmed.error());
    }
    frame = packet.data();
    if (write_ethernet(frame, ingress.source_mac, ingress.destination_mac, kEtherTypeIpv4) != ethernet_size ||
        !write_ipv4(frame.subspan(ethernet_size), spec, offload_ip)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    return frame.subspan(prefix);
}

} // namespace

/// @brief 保留 UDP 载荷，交换端口，并按队列能力设置校验和及卸载后排入 TX 批次。
std::expected<void, DpdkError>
reply_udp(QueueContext& context, Mbuf& packet, const UdpDatagram& datagram) {
    const auto source = datagram.ingress.ip.destination();
    const auto destination = datagram.ingress.ip.source();
    const UdpSpec spec{datagram.udp.destination_port(), datagram.udp.source_port()};
    const bool offload_ip = (context.tx_offloads() & RTE_ETH_TX_OFFLOAD_IPV4_CKSUM) != 0;
    const bool offload_udp = (context.tx_offloads() & RTE_ETH_TX_OFFLOAD_UDP_CKSUM) != 0;
    auto transport = prepare_reply(packet, datagram.ingress, offload_ip);
    if (!transport) {
        return std::unexpected(transport.error());
    }
    if (!write_udp(*transport, spec, source, destination, offload_udp)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const uint64_t flags = (offload_ip || offload_udp ? RTE_MBUF_F_TX_IPV4 : 0) |
                           (offload_ip ? RTE_MBUF_F_TX_IP_CKSUM : 0) |
                           (offload_udp ? RTE_MBUF_F_TX_UDP_CKSUM : 0);
    packet.set_tx_offload(flags, 14, 20, 8);
    return context.send(std::move(packet));
}

/// @brief 将原 mbuf 改为发给 ARP 请求者的单播应答，清除 TX 卸载设置。
std::expected<void, DpdkError> detail::reply_arp(QueueContext& context, Mbuf& packet, const ArpMessage& request,
                                                Ipv4Address address, MacAddress mac) {
    auto frame = packet.data();
    if (write_ethernet(frame, request.sender_mac, mac, kEtherTypeArp) != EthernetView::kHeaderLength ||
        !write_arp(frame.subspan(EthernetView::kHeaderLength),
                   {ArpOperation::kReply, mac, address, request.sender_mac, request.sender_ip})) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    packet.set_tx_offload(0, 0, 0);
    return context.send(std::move(packet));
}

/// @brief 原地构造回显应答，使用软件计算 IPv4 和 ICMP 校验和后排入 TX 批次。
std::expected<void, DpdkError> detail::reply_icmp(QueueContext& context, Mbuf& packet, const Ipv4Ingress& ingress,
                                                 const IcmpEcho& echo) {
    auto transport = prepare_reply(packet, ingress, false);
    if (!transport) {
        return std::unexpected(transport.error());
    }
    if (!write_icmp_echo(*transport, IcmpEchoType::kReply, echo.identifier, echo.sequence)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    packet.set_tx_offload(0, 0, 0);
    return context.send(std::move(packet));
}

} // namespace galay::dpdk::stack
