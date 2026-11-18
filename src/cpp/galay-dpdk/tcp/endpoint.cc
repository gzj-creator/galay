#include "endpoint.h"

#include <rte_ethdev.h>

namespace galay::dpdk::tcp::detail {

TcpPayload retain_input(Mbuf& packet, std::span<const std::byte> payload) noexcept {
    if (payload.empty()) {
        return {};
    }
    return TcpPayload::adopt(payload, packet.release(), [](void* raw) noexcept {
        rte_pktmbuf_refcnt_update(static_cast<rte_mbuf*>(raw), 1);
    }, [](void* raw) noexcept {
        rte_pktmbuf_free(static_cast<rte_mbuf*>(raw));
    });
}

std::expected<void, DpdkError> transmit_segment(QueueContext& context, stack::ArpResolver& arp,
                                                MacAddress mac, const TcpSegment& segment) {
    constexpr size_t l2_length = EthernetView::kHeaderLength;
    constexpr size_t l3_length = Ipv4View::kMinHeaderLength;
    const auto l4_length = segment_header_length(segment);
    auto packet = context.allocate(0, l2_length + l3_length + l4_length + segment.payload.size());
    if (!packet) {
        return std::unexpected(packet.error());
    }
    auto frame = packet->data();
    const bool offload_ip = (context.tx_offloads() & RTE_ETH_TX_OFFLOAD_IPV4_CKSUM) != 0;
    const bool offload_tcp = (context.tx_offloads() & RTE_ETH_TX_OFFLOAD_TCP_CKSUM) != 0;
    const Ipv4Spec ip{.source = segment.flow.local_address, .destination = segment.flow.remote_address,
                      .protocol = kIpProtocolTcp, .dont_fragment = true};
    constexpr MacAddress unresolved{};
    if (!encode_segment(frame.subspan(l2_length + l3_length), segment, offload_tcp) ||
        !write_ipv4(frame.subspan(l2_length), ip, offload_ip) ||
        write_ethernet(frame, unresolved, mac, kEtherTypeIpv4) != l2_length) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const uint64_t flags = (offload_ip || offload_tcp ? RTE_MBUF_F_TX_IPV4 : 0) |
                           (offload_ip ? RTE_MBUF_F_TX_IP_CKSUM : 0) |
                           (offload_tcp ? RTE_MBUF_F_TX_TCP_CKSUM : 0);
    packet->set_tx_offload(flags, l2_length, l3_length, l4_length);
    return arp.transmit(context, segment.flow.remote_address, std::move(*packet));
}

} // namespace galay::dpdk::tcp::detail
