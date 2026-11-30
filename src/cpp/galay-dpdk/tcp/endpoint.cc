/** @file endpoint.cc
 *  @brief RX 零拷贝 truesize 载荷托管、每连接 MAC 缓存直通与多段 TSO/校验卸载封装。
 */
#include "endpoint.h"

#include <algorithm>
#include <cstring>
#include <rte_ethdev.h>

namespace galay::dpdk::tcp::detail {

galay::tcp::TcpPayload retain_input(Mbuf& packet, std::span<const std::byte> payload) noexcept {
    if (payload.empty()) {
        return {};
    }
    const uint32_t truesize = packet.buffer_length();
    return galay::tcp::TcpPayload::adopt(payload, packet.release(), [](void* raw) noexcept {
        rte_pktmbuf_refcnt_update(static_cast<rte_mbuf*>(raw), 1);
    }, [](void* raw) noexcept {
        rte_pktmbuf_free(static_cast<rte_mbuf*>(raw));
    }, truesize);
}

std::expected<void, DpdkError> transmit_segment(QueueContext& context, stack::ArpResolver& arp,
                                               net::MacAddress mac, const galay::tcp::TcpSegment& segment,
                                               TcpNeighborCacheEntry* cache) {
    constexpr size_t l2_length = net::EthernetView::kHeaderLength;
    constexpr size_t l3_length = net::Ipv4View::kMinHeaderLength;
    const size_t l4_length = galay::tcp::segment_header_length(segment);
    const size_t headers_length = l2_length + l3_length + l4_length;
    const size_t payload_length = segment.payload.size();
    const size_t total_length = headers_length + payload_length;

    const bool offload_ip = (context.tx_offloads() & RTE_ETH_TX_OFFLOAD_IPV4_CKSUM) != 0;
    const bool offload_tcp = (context.tx_offloads() & RTE_ETH_TX_OFFLOAD_TCP_CKSUM) != 0;
    const bool use_tso = segment.gso_mss > 0 && context.has_tso();
    // 1. 优先命中连接槽位的 MAC 缓存；未命中时解析并回填缓存。
    net::MacAddress dst_mac{};
    bool mac_resolved = false;
    if (cache && cache->generation == segment.connection.generation &&
        cache->arp_epoch == arp.table().epoch() && context.now_tsc() < cache->refresh_at) {
        dst_mac = cache->mac;
        mac_resolved = true;
    } else {
        const auto resolved = arp.resolve_for_tx(context, segment.flow.remote_address);
        if (resolved.mac) {
            dst_mac = *resolved.mac;
            mac_resolved = true;
            if (cache) {
                *cache = {resolved.epoch, resolved.refresh_at, segment.connection.generation, dst_mac};
            }
        }
    }

    const net::Ipv4Spec ip{
        .source = segment.flow.local_address,
        .destination = segment.flow.remote_address,
        .protocol = net::kIpProtocolTcp,
        .dont_fragment = true,
    };

    const uint64_t offload_flags =
        (offload_ip || offload_tcp || use_tso ? RTE_MBUF_F_TX_IPV4 : 0) |
        (offload_ip || use_tso ? RTE_MBUF_F_TX_IP_CKSUM : 0) |
        (offload_tcp || use_tso ? RTE_MBUF_F_TX_TCP_CKSUM : 0) |
        (use_tso ? RTE_MBUF_F_TX_TCP_SEG : 0);

    // 2. 纯控制帧从隔离 TX 头池分配，绝不被 RX 池积压饿死。
    if (payload_length == 0) {
        auto packet = context.allocate_header(0, headers_length);
        if (!packet) {
            return std::unexpected(packet.error());
        }
        auto frame = packet->data();
        if (!galay::tcp::encode_segment(frame.subspan(l2_length + l3_length), segment, offload_tcp) ||
            !net::write_ipv4(frame.subspan(l2_length), ip, offload_ip) ||
            !net::write_ethernet(frame, dst_mac, mac, net::kEtherTypeIpv4)) {
            return std::unexpected(DpdkError{DpdkErrorCode::kPacketEncodeFailed, EINVAL});
        }
        packet->set_tx_offload(offload_flags, static_cast<uint16_t>(l2_length),
                               static_cast<uint16_t>(l3_length), static_cast<uint16_t>(l4_length));
        return mac_resolved ? context.send(std::move(*packet))
                            : arp.transmit(context, segment.flow.remote_address, std::move(*packet));
    }

    // 3. 大段（TSO 超大段）通过头 mbuf + 多段数据链封装；常规段走单连续 mbuf 快速路径。
    if (use_tso && context.has_multi_seg_tx()) {
        auto head = context.allocate_header(0, headers_length);
        if (!head) {
            return std::unexpected(head.error());
        }
        auto hdr_span = head->data();
        const uint16_t ip_total = static_cast<uint16_t>(l3_length + l4_length + payload_length);
        if (!galay::tcp::encode_segment_header(hdr_span.subspan(l2_length + l3_length), segment,
                                              galay::tcp::TcpChecksumMode::kHardwareTso) ||
            !net::write_ipv4_header(hdr_span.subspan(l2_length), ip_total, ip, true) ||
            !net::write_ethernet(hdr_span, dst_mac, mac, net::kEtherTypeIpv4)) {
            return std::unexpected(DpdkError{DpdkErrorCode::kPacketEncodeFailed, EINVAL});
        }
        const auto payload_bytes = segment.payload.bytes();
        constexpr size_t kChunkMax = 1920;
        size_t offset = 0;
        while (offset < payload_bytes.size()) {
            const size_t chunk = std::min(kChunkMax, payload_bytes.size() - offset);
            auto seg_mbuf = context.allocate(0, chunk);
            if (!seg_mbuf) {
                return std::unexpected(seg_mbuf.error());
            }
            // memcpy 返回目标地址，不报告错误。
            static_cast<void>(std::memcpy(seg_mbuf->data().data(), payload_bytes.data() + offset, chunk));
            const auto chained = head->chain(std::move(*seg_mbuf));
            if (!chained) {
                return std::unexpected(chained.error());
            }
            offset += chunk;
        }
        head->set_tx_offload(offload_flags, static_cast<uint16_t>(l2_length),
                             static_cast<uint16_t>(l3_length), static_cast<uint16_t>(l4_length),
                             segment.gso_mss);
        return mac_resolved ? context.send(std::move(*head))
                            : arp.transmit(context, segment.flow.remote_address, std::move(*head));
    }

    auto packet = context.allocate(0, total_length);
    if (!packet) {
        return std::unexpected(packet.error());
    }
    auto frame = packet->data();
    if (!galay::tcp::encode_segment(frame.subspan(l2_length + l3_length), segment, offload_tcp) ||
        !net::write_ipv4(frame.subspan(l2_length), ip, offload_ip) ||
        !net::write_ethernet(frame, dst_mac, mac, net::kEtherTypeIpv4)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPacketEncodeFailed, EINVAL});
    }
    packet->set_tx_offload(offload_flags, static_cast<uint16_t>(l2_length),
                           static_cast<uint16_t>(l3_length), static_cast<uint16_t>(l4_length),
                           use_tso ? segment.gso_mss : 0);
    return mac_resolved ? context.send(std::move(*packet))
                        : arp.transmit(context, segment.flow.remote_address, std::move(*packet));
}

} // namespace galay::dpdk::tcp::detail
