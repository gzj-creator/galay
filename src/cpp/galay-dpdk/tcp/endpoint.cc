/** @file endpoint.cc
 *  @brief RX 零拷贝 truesize 载荷托管、每连接 MAC 缓存直通与多段 TSO/校验卸载封装。
 */
#include "endpoint.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <rte_ethdev.h>
#include <rte_lcore.h>

namespace galay::dpdk::tcp::detail {

namespace {

constexpr uint16_t kMinTsoMss = 536;

void retain_dpdk_mbuf(void* raw) noexcept {
    rte_pktmbuf_refcnt_update(static_cast<rte_mbuf*>(raw), 1);
}

void release_dpdk_mbuf(void* raw) noexcept {
    auto* mbuf = static_cast<rte_mbuf*>(raw);
    if (!mbuf) {
        return;
    }
    if (rte_lcore_id() == LCORE_ID_ANY && mbuf->nb_segs == 1) {
        if (rte_mbuf_refcnt_read(mbuf) > 1) {
            if (__rte_mbuf_refcnt_update(mbuf, -1) != 0) {
                return;
            }
            rte_mbuf_refcnt_set(mbuf, 1);
        } else {
            // 与前序共享持有者的 acq_rel 引用计数递减建立 acquire 同步，确保载荷读取先于归还重用。
            std::atomic_thread_fence(std::memory_order_acquire);
        }
        if (dpdk::detail::return_mbuf_async(mbuf, mbuf->port, mbuf->hash.txadapter.txq)) {
            return;
        }
    }
    rte_pktmbuf_free(mbuf);
}

} // namespace

galay::tcp::TcpPayload retain_input(Mbuf& packet, std::span<const std::byte> payload) noexcept {
    if (payload.empty() || !packet) {
        return {};
    }
    const uint32_t truesize = packet.buffer_length();
    const uint16_t queue_id = packet.queue();
    rte_mbuf* raw = packet.release();
    if (!raw) {
        return {};
    }
    raw->hash.txadapter.txq = queue_id;
    return galay::tcp::TcpPayload::adopt(
        payload, raw, &retain_dpdk_mbuf, &release_dpdk_mbuf, truesize);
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
    const bool use_tso = segment.gso_mss >= kMinTsoMss && context.has_tso();
    // 1. 优先命中连接槽位的 MAC 缓存；存在 ARP 待发队列或缓存未命中时走解析器以严格保持 FIFO 顺序。
    net::MacAddress dst_mac{};
    bool mac_resolved = false;
    if (!arp.has_pending() && cache && cache->generation == segment.connection.generation &&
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

    // 3. 当网卡支持多段 TX 且载荷本身来自已有 rte_mbuf 时，直接用 indirect mbuf 零拷贝挂载，跳过载荷 memcpy。
    if (context.has_multi_seg_tx() && segment.payload.owned_by(&retain_dpdk_mbuf)) {
        auto attached = context.attach_payload_chain(
            headers_length, static_cast<rte_mbuf*>(segment.payload.owner()), segment.payload.bytes());
        if (attached) {
            auto hdr_span = attached->data();
            const uint16_t ip_total = static_cast<uint16_t>(l3_length + l4_length + payload_length);
            const auto cksum_mode = use_tso ? galay::tcp::TcpChecksumMode::kHardwareTso
                                  : (offload_tcp ? galay::tcp::TcpChecksumMode::kHardwareChecksum
                                                 : galay::tcp::TcpChecksumMode::kSoftware);
            if (!galay::tcp::encode_segment_header(hdr_span.subspan(l2_length + l3_length), segment, cksum_mode) ||
                !net::write_ipv4_header(hdr_span.subspan(l2_length), ip_total, ip, offload_ip || use_tso) ||
                !net::write_ethernet(hdr_span, dst_mac, mac, net::kEtherTypeIpv4)) {
                return std::unexpected(DpdkError{DpdkErrorCode::kPacketEncodeFailed, EINVAL});
            }
            attached->set_tx_offload(offload_flags, static_cast<uint16_t>(l2_length),
                                     static_cast<uint16_t>(l3_length), static_cast<uint16_t>(l4_length),
                                     use_tso ? segment.gso_mss : 0);
            return mac_resolved ? context.send(std::move(*attached))
                                : arp.transmit(context, segment.flow.remote_address, std::move(*attached));
        }
        if (attached.error().code() == DpdkErrorCode::kMbufAllocFailed) {
            return std::unexpected(attached.error());
        }
    }

    // 4. 大段（TSO 超大段或超出单 mbuf 可用空间的非 TSO 巨型帧）通过头池 + 数据池批量分配多段链封装；常规段走单连续 mbuf 快速路径。
    const uint16_t data_room = context.data_room_size();
    const size_t usable_single_mbuf_room =
        data_room > RTE_PKTMBUF_HEADROOM ? static_cast<size_t>(data_room - RTE_PKTMBUF_HEADROOM) : 0;
    if ((use_tso || total_length > usable_single_mbuf_room) && context.has_multi_seg_tx()) {
        auto head = segment.payload.is_scattered()
            ? context.allocate_chain(headers_length, segment.payload.scatter_spans(), payload_length)
            : context.allocate_chain(headers_length, segment.payload.bytes());
        if (!head) {
            return std::unexpected(head.error());
        }
        auto hdr_span = head->data();
        const uint16_t ip_total = static_cast<uint16_t>(l3_length + l4_length + payload_length);
        const auto cksum_mode = use_tso ? galay::tcp::TcpChecksumMode::kHardwareTso
                              : (offload_tcp ? galay::tcp::TcpChecksumMode::kHardwareChecksum
                                             : galay::tcp::TcpChecksumMode::kSoftware);
        if (!galay::tcp::encode_segment_header(hdr_span.subspan(l2_length + l3_length), segment, cksum_mode) ||
            !net::write_ipv4_header(hdr_span.subspan(l2_length), ip_total, ip, offload_ip || use_tso) ||
            !net::write_ethernet(hdr_span, dst_mac, mac, net::kEtherTypeIpv4)) {
            return std::unexpected(DpdkError{DpdkErrorCode::kPacketEncodeFailed, EINVAL});
        }
        head->set_tx_offload(offload_flags, static_cast<uint16_t>(l2_length),
                             static_cast<uint16_t>(l3_length), static_cast<uint16_t>(l4_length),
                             use_tso ? segment.gso_mss : 0);
        return mac_resolved ? context.send(std::move(*head))
                            : arp.transmit(context, segment.flow.remote_address, std::move(*head));
    }

    auto packet = context.allocate(0, total_length);
    if (!packet) {
        return std::unexpected(packet.error());
    }
    auto frame = packet->data();
    const uint16_t ip_total = static_cast<uint16_t>(l3_length + l4_length + payload_length);
    const auto cksum_mode = use_tso ? galay::tcp::TcpChecksumMode::kHardwareTso
                          : (offload_tcp ? galay::tcp::TcpChecksumMode::kHardwareChecksum
                                         : galay::tcp::TcpChecksumMode::kSoftware);
    if (segment.payload.is_scattered()) {
        size_t written = 0;
        for (const auto sp : segment.payload.scatter_spans()) {
            if (!sp.empty()) {
                std::memcpy(frame.data() + headers_length + written, sp.data(), sp.size());
                written += sp.size();
            }
        }
    } else {
        const auto payload_bytes = segment.payload.bytes();
        if (!payload_bytes.empty()) {
            std::memcpy(frame.data() + headers_length, payload_bytes.data(), payload_bytes.size());
        }
    }
    if (!galay::tcp::encode_segment_header(frame.subspan(l2_length + l3_length, l4_length), segment, cksum_mode) ||
        !net::write_ipv4_header(frame.subspan(l2_length, l3_length), ip_total, ip, offload_ip || use_tso) ||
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
