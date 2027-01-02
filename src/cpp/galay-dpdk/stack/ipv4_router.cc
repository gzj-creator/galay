/** @file ipv4_router.cc
 *  @brief 复用 RX 缓冲区生成 ARP、ICMP 和 UDP 应答。
 */
#include "ipv4_router.h"

#include <algorithm>
#include <cstring>
#include <rte_ethdev.h>

namespace galay::dpdk::stack {
namespace {

bool is_exclusively_writable(const Mbuf& packet) noexcept {
    const rte_mbuf* raw = packet.raw();
    return raw != nullptr &&
           RTE_MBUF_DIRECT(raw) &&
           rte_mbuf_refcnt_read(raw) == 1 &&
           (!RTE_MBUF_HAS_EXTBUF(raw) ||
            (raw->shinfo != nullptr && rte_mbuf_ext_refcnt_read(raw->shinfo) == 1));
}

/** @brief 复用连续入站帧，交换源和目的地址并改写为无选项 IPv4 应答头。
 *  @return 成功返回裁剪后的可写传输层范围，供调用方改写协议头。
 *  @note ingress 必须借用该 packet；原报文视图在改写后不能再用。
 */
std::expected<std::span<std::byte>, DpdkError>
prepare_reply(Mbuf& packet, const Ipv4Ingress& ingress, size_t transport_length, bool offload_ip) {
    constexpr size_t ethernet_size = net::EthernetView::kHeaderLength;
    constexpr size_t header_size = net::Ipv4View::kMinHeaderLength;
    constexpr size_t prefix = ethernet_size + header_size;
    const auto ip_payload = ingress.ip.payload();
    if ((ingress.source_mac[0] & 1) != 0 || ingress.source_mac == net::MacAddress{} ||
        !is_exclusively_writable(packet) || transport_length > ip_payload.size()) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const auto payload = ip_payload.first(transport_length);
    const net::Ipv4Spec spec{.source = ingress.ip.destination(), .destination = ingress.ip.source(),
                        .protocol = ingress.ip.protocol(), .dont_fragment = true};
    auto frame = packet.data();
    const size_t input_prefix = ethernet_size + ingress.ip.header_length();
    const auto size = prefix + payload.size();
    if (!packet.is_contiguous() || frame.size() < input_prefix || ip_payload.size() > frame.size() - input_prefix ||
        ip_payload.data() != frame.data() + input_prefix) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    // 应答使用无选项 IPv4 头；原头较长时前移载荷，随后裁掉多余尾部字节（含二层与 RFC 1122 填充）。
    if (payload.data() != frame.data() + prefix && !payload.empty()) {
        std::memmove(frame.data() + prefix, payload.data(), payload.size());
    }
    const auto trimmed = packet.trim(frame.size() - size);
    if (!trimmed) {
        return std::unexpected(trimmed.error());
    }
    frame = packet.data();
    if (!net::write_ethernet(frame, ingress.source_mac, ingress.destination_mac, net::kEtherTypeIpv4) ||
        !net::write_ipv4(frame.subspan(ethernet_size), spec, offload_ip)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPacketEncodeFailed, EINVAL});
    }
    return frame.subspan(prefix);
}

} // namespace

std::expected<void, DpdkError>
reply_udp(QueueContext& context, Mbuf& packet, const UdpDatagram& datagram) {
    const auto source = datagram.ingress.ip.destination();
    const auto destination = datagram.ingress.ip.source();
    if (source[0] == 0 || source[0] == 127 || source[0] >= 224 ||
        destination[0] == 0 || destination[0] == 127 || destination[0] >= 224 ||
        (datagram.ingress.destination_mac[0] & 1) != 0 || datagram.ingress.destination_mac == net::MacAddress{} ||
        (datagram.ingress.source_mac[0] & 1) != 0 || datagram.ingress.source_mac == net::MacAddress{}) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    if (net::Ipv4View::kMinHeaderLength + datagram.udp.length() > static_cast<size_t>(context.mtu())) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMtuInvalid, EMSGSIZE});
    }
    const udp::UdpSpec spec{datagram.udp.destination_port(), datagram.udp.source_port()};
    const bool offload_ip = (context.tx_offloads() & RTE_ETH_TX_OFFLOAD_IPV4_CKSUM) != 0;
    const bool offload_udp = (context.tx_offloads() & RTE_ETH_TX_OFFLOAD_UDP_CKSUM) != 0;
    auto transport = prepare_reply(packet, datagram.ingress, datagram.udp.length(), offload_ip);
    if (!transport) {
        return std::unexpected(transport.error());
    }
    if (!udp::write_udp(*transport, spec, source, destination, offload_udp)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPacketEncodeFailed, EINVAL});
    }
    const uint64_t flags = (offload_ip || offload_udp ? RTE_MBUF_F_TX_IPV4 : 0) |
                           (offload_ip ? RTE_MBUF_F_TX_IP_CKSUM : 0) |
                           (offload_udp ? RTE_MBUF_F_TX_UDP_CKSUM : 0);
    packet.set_tx_offload(flags, 14, 20, 8);
    return context.send(std::move(packet));
}

namespace {

constexpr net::Ipv4Address kLimitedBroadcast{255, 255, 255, 255};
constexpr net::MacAddress kBroadcastMac{0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

bool valid_udp_destination(net::Ipv4Address source, net::Ipv4Address destination) noexcept {
    if (destination == kLimitedBroadcast) {
        return true;
    }
    return destination[0] != 0 && destination[0] != 127 && destination[0] < 240 && destination != source;
}

std::expected<void, DpdkError>
encode_and_send_udp_packet(QueueContext& context, ArpResolver& arp,
                           uint16_t source_port, net::Ipv4Address destination,
                           uint16_t destination_port, Mbuf& packet) {
    constexpr size_t l2_length = net::EthernetView::kHeaderLength;
    constexpr size_t l3_length = net::Ipv4View::kMinHeaderLength;
    constexpr size_t l4_length = udp::UdpView::kHeaderLength;
    const auto source = arp.address();
    auto frame = packet.data();
    const bool offload_ip = (context.tx_offloads() & RTE_ETH_TX_OFFLOAD_IPV4_CKSUM) != 0;
    const bool offload_udp = (context.tx_offloads() & RTE_ETH_TX_OFFLOAD_UDP_CKSUM) != 0;
    const bool broadcast = destination == kLimitedBroadcast;
    const bool multicast = !broadcast && destination[0] >= 224 && destination[0] < 240;
    const net::MacAddress dst_mac =
        broadcast ? kBroadcastMac
                  : (multicast ? net::MacAddress{0x01, 0x00, 0x5e, static_cast<uint8_t>(destination[1] & 0x7f),
                                                 destination[2], destination[3]}
                               : net::MacAddress{});
    const net::Ipv4Spec ip_spec{
        .source = source,
        .destination = destination,
        .protocol = net::kIpProtocolUdp,
        .dont_fragment = true,
    };
    if (!udp::write_udp(frame.subspan(l2_length + l3_length), {source_port, destination_port},
                        source, destination, offload_udp) ||
        !net::write_ipv4(frame.subspan(l2_length), ip_spec, offload_ip) ||
        !net::write_ethernet(frame, dst_mac, arp.mac(), net::kEtherTypeIpv4)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPacketEncodeFailed, EINVAL});
    }
    const uint64_t flags = (offload_ip || offload_udp ? RTE_MBUF_F_TX_IPV4 : 0) |
                           (offload_ip ? RTE_MBUF_F_TX_IP_CKSUM : 0) |
                           (offload_udp ? RTE_MBUF_F_TX_UDP_CKSUM : 0);
    packet.set_tx_offload(flags, static_cast<uint16_t>(l2_length),
                          static_cast<uint16_t>(l3_length), static_cast<uint16_t>(l4_length));
    return (broadcast || multicast) ? context.send(std::move(packet))
                                    : arp.transmit(context, destination, std::move(packet));
}

} // namespace

std::expected<void, DpdkError>
send_udp(QueueContext& context, ArpResolver& arp, uint16_t source_port,
         net::Ipv4Address destination, uint16_t destination_port,
         std::span<const std::byte> payload) {
    constexpr size_t l2_length = net::EthernetView::kHeaderLength;
    constexpr size_t l3_length = net::Ipv4View::kMinHeaderLength;
    constexpr size_t l4_length = udp::UdpView::kHeaderLength;
    if (source_port == 0 || destination_port == 0 || !valid_udp_destination(arp.address(), destination)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    if (context.mtu() < l3_length + l4_length || payload.size() > static_cast<size_t>(context.mtu()) - l3_length - l4_length) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMtuInvalid, EMSGSIZE});
    }
    auto packet = context.allocate(0, l2_length + l3_length + l4_length + payload.size());
    if (!packet) {
        return std::unexpected(packet.error());
    }
    if (!payload.empty()) {
        std::memcpy(packet->data().data() + l2_length + l3_length + l4_length,
                    payload.data(), payload.size());
    }
    return encode_and_send_udp_packet(context, arp, source_port, destination, destination_port, *packet);
}

std::expected<void, DpdkError>
send_udp(QueueContext& context, ArpResolver& arp, uint16_t source_port,
         net::Ipv4Address destination, uint16_t destination_port,
         Mbuf&& payload_packet) {
    constexpr size_t l2_length = net::EthernetView::kHeaderLength;
    constexpr size_t l3_length = net::Ipv4View::kMinHeaderLength;
    constexpr size_t l4_length = udp::UdpView::kHeaderLength;
    constexpr size_t headers_length = l2_length + l3_length + l4_length;
    if (!payload_packet || !payload_packet.is_contiguous() ||
        source_port == 0 || destination_port == 0 || !valid_udp_destination(arp.address(), destination)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const size_t payload_size = payload_packet.packet_length();
    if (context.mtu() < l3_length + l4_length || payload_size > static_cast<size_t>(context.mtu()) - l3_length - l4_length) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMtuInvalid, EMSGSIZE});
    }
    if (is_exclusively_writable(payload_packet)) {
        auto prepended = payload_packet.prepend_span(headers_length);
        if (prepended) {
            auto sent = encode_and_send_udp_packet(
                context, arp, source_port, destination, destination_port, payload_packet);
            if (!sent && payload_packet) {
                if (!payload_packet.adjust_head(headers_length)) {
                    payload_packet = Mbuf{};
                }
            }
            return sent;
        }
    }
    auto copied = send_udp(context, arp, source_port, destination, destination_port, payload_packet.data());
    if (copied) {
        payload_packet = Mbuf{};
    }
    return copied;
}

std::expected<void, DpdkError> detail::reply_arp(QueueContext& context, Mbuf& packet, const arp::ArpMessage& request,
                                               net::Ipv4Address address, net::MacAddress mac) {
    constexpr size_t arp_frame_size = net::EthernetView::kHeaderLength + arp::ArpMessage::kWireSize;
    Mbuf fresh;
    Mbuf* target = &packet;
    if (!is_exclusively_writable(packet) || !packet.is_contiguous()) {
        auto allocated = context.allocate_header(0, arp_frame_size);
        if (!allocated) {
            allocated = context.allocate(0, arp_frame_size);
        }
        if (!allocated) {
            return std::unexpected(allocated.error());
        }
        fresh = std::move(*allocated);
        target = &fresh;
    } else {
        const size_t frame_size = packet.data().size();
        if (frame_size < arp_frame_size) {
            return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
        }
        if (frame_size > arp_frame_size) {
            const auto trimmed = packet.trim(frame_size - arp_frame_size);
            if (!trimmed) {
                return std::unexpected(trimmed.error());
            }
        }
    }
    auto frame = target->data();
    if (!net::write_ethernet(frame, request.sender_mac, mac, net::kEtherTypeArp) ||
        !arp::write_arp(frame.subspan(net::EthernetView::kHeaderLength),
                        {arp::ArpOperation::kReply, mac, address, request.sender_mac, request.sender_ip})) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPacketEncodeFailed, EINVAL});
    }
    target->set_tx_offload(0, 0, 0);
    return context.send(std::move(*target));
}

std::expected<void, DpdkError> detail::reply_icmp(QueueContext& context, Mbuf& packet, const Ipv4Ingress& ingress,
                                                 const net::IcmpEcho& echo) {
    if ((ingress.source_mac[0] & 1) != 0 || ingress.source_mac == net::MacAddress{} ||
        (ingress.destination_mac[0] & 1) != 0 || ingress.destination_mac == net::MacAddress{}) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const size_t transport_length = ingress.ip.payload().size();
    if (net::Ipv4View::kMinHeaderLength + transport_length > static_cast<size_t>(context.mtu())) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMtuInvalid, EMSGSIZE});
    }
    auto transport = prepare_reply(packet, ingress, transport_length, false);
    if (!transport) {
        return std::unexpected(transport.error());
    }
    if (!net::write_icmp_echo(*transport, net::IcmpEchoType::kReply, echo.identifier, echo.sequence)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPacketEncodeFailed, EINVAL});
    }
    packet.set_tx_offload(0, 0, 0);
    return context.send(std::move(packet));
}

std::expected<void, DpdkError> detail::reply_icmp_port_unreachable(QueueContext& context, const Mbuf& packet,
                                                                   const Ipv4Ingress& ingress) {
    constexpr size_t l2_length = net::EthernetView::kHeaderLength;
    constexpr size_t l3_length = net::Ipv4View::kMinHeaderLength;
    constexpr size_t icmp_header_length = net::IcmpDestUnreachable::kHeaderLength;
    constexpr size_t quoted_l4_bytes = 8;

    const auto source = ingress.ip.destination();
    const auto destination = ingress.ip.source();
    if (ingress.ip.fragment_offset() != 0 ||
        ingress.ip.protocol() == net::kIpProtocolIcmp ||
        source[0] == 0 || source[0] == 127 || source[0] >= 224 ||
        (ingress.destination_mac[0] & 1) != 0 ||
        destination[0] == 0 || destination[0] == 127 || destination[0] >= 224 ||
        (ingress.source_mac[0] & 1) != 0 || ingress.source_mac == net::MacAddress{}) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    if (!packet.is_contiguous()) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const auto original_frame = packet.data();
    const size_t orig_ip_header_len = ingress.ip.header_length();
    const size_t orig_payload_quote = std::min(quoted_l4_bytes, ingress.ip.payload().size());
    const size_t quoted_len = orig_ip_header_len + orig_payload_quote;
    if (original_frame.size() < l2_length + quoted_len) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }

    const size_t total_len = l2_length + l3_length + icmp_header_length + quoted_len;
    if (l3_length + icmp_header_length + quoted_len > static_cast<size_t>(context.mtu())) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMtuInvalid, EMSGSIZE});
    }

    auto reply = context.allocate_header(0, total_len);
    if (!reply) {
        reply = context.allocate(0, total_len);
    }
    if (!reply) {
        return std::unexpected(reply.error());
    }
    auto out = reply->data();
    std::memcpy(out.data() + l2_length + l3_length + icmp_header_length,
                original_frame.data() + l2_length, quoted_len);
    const net::Ipv4Spec ip_spec{
        .source = source,
        .destination = destination,
        .protocol = net::kIpProtocolIcmp,
        .dont_fragment = true,
    };
    const bool offload_ip = (context.tx_offloads() & RTE_ETH_TX_OFFLOAD_IPV4_CKSUM) != 0;
    if (!net::write_icmp_dest_unreachable(out.subspan(l2_length + l3_length),
                                          net::IcmpDestUnreachableCode::kPortUnreachable) ||
        !net::write_ipv4(out.subspan(l2_length), ip_spec, offload_ip) ||
        !net::write_ethernet(out, ingress.source_mac, ingress.destination_mac, net::kEtherTypeIpv4)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPacketEncodeFailed, EINVAL});
    }
    const uint64_t flags = offload_ip ? (RTE_MBUF_F_TX_IPV4 | RTE_MBUF_F_TX_IP_CKSUM) : 0;
    reply->set_tx_offload(flags, static_cast<uint16_t>(l2_length), static_cast<uint16_t>(l3_length));
    return context.send(std::move(*reply));
}

} // namespace galay::dpdk::stack
