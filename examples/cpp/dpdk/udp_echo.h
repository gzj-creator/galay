#ifndef GALAY_DPDK_EXAMPLE_UDP_ECHO_H
#define GALAY_DPDK_EXAMPLE_UDP_ECHO_H

#include "ring_fixture.h"

namespace galay::dpdk::example {

inline constexpr net::MacAddress kLocalMac{2, 0, 0, 0, 0, 1};
inline constexpr net::MacAddress kPeerMac{2, 0, 0, 0, 0, 2};
inline constexpr net::Ipv4Address kLocalIp{192, 0, 2, 1};
inline constexpr net::Ipv4Address kPeerIp{192, 0, 2, 2};
inline constexpr uint16_t kEchoPort = 9000;
inline constexpr uint16_t kPeerPort = 8000;

inline std::expected<void, DpdkError> inject_udp(QueueContext& peer, std::span<const std::byte> payload) {
    auto outgoing = peer.allocate(0, 14 + 20 + 8 + payload.size());
    if (!outgoing) {
        return std::unexpected(outgoing.error());
    }
    const auto frame = outgoing->data();
    auto dest = frame.subspan(14 + 20 + 8);
    for (size_t index = 0; index < payload.size(); ++index) {
        dest[index] = payload[index];
    }
    if (!udp::write_udp(frame.subspan(14 + 20), {kPeerPort, kEchoPort}, kPeerIp, kLocalIp, false) ||
        !net::write_ipv4(frame.subspan(14), {.source = kPeerIp, .destination = kLocalIp, .protocol = 17}, false) ||
        !net::write_ethernet(frame, kLocalMac, kPeerMac, net::kEtherTypeIpv4)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPacketEncodeFailed, EINVAL});
    }
    return peer.send(std::move(*outgoing));
}

inline bool verify_echo(const Mbuf& packet, std::span<const std::byte> expected) {
    const auto frame = net::parse_ethernet(packet.data());
    if (!frame || frame->destination() != kPeerMac || frame->source() != kLocalMac) {
        return false;
    }
    const auto ip = net::parse_ipv4(frame->payload(), false);
    if (!ip || ip->source() != kLocalIp || ip->destination() != kPeerIp || ip->protocol() != net::kIpProtocolUdp) {
        return false;
    }
    const auto udp = udp::parse_udp(ip->payload(), kLocalIp, kPeerIp, false);
    if (!udp || udp->source_port() != kEchoPort || udp->destination_port() != kPeerPort ||
        udp->payload().size() != expected.size()) {
        return false;
    }
    for (size_t index = 0; index < expected.size(); ++index) {
        if (udp->payload()[index] != expected[index]) {
            return false;
        }
    }
    return true;
}

struct ManualEcho {
    void on_packets(QueueContext& context, std::span<Mbuf> packets) {
        for (auto& packet : packets) {
            const auto ethernet = net::parse_ethernet(packet.data());
            if (!ethernet || ethernet->ether_type() != net::kEtherTypeIpv4) {
                continue;
            }
            const auto ip = net::parse_ipv4(ethernet->payload(), false);
            if (!ip || ip->protocol() != net::kIpProtocolUdp || ip->header_length() != 20 ||
                ip->more_fragments() || ip->fragment_offset() != 0) {
                continue;
            }
            const auto source = ip->destination();
            const auto destination = ip->source();
            const auto source_mac = ethernet->destination();
            const auto destination_mac = ethernet->source();
            const auto udp = udp::parse_udp(ip->payload(), destination, source, false);
            if (!udp || !packet.trim(packet.data().size() - 14 - ip->total_length())) {
                continue;
            }
            auto frame = packet.data();
            if (!udp::write_udp(frame.subspan(34), {udp->destination_port(), udp->source_port()}, source, destination, false) ||
                !net::write_ipv4(frame.subspan(14), {.source = source, .destination = destination, .protocol = 17}, false) ||
                !net::write_ethernet(frame, destination_mac, source_mac, net::kEtherTypeIpv4)) {
                continue;
            }
            if (!context.send(std::move(packet))) {
                ++rejected;
            }
        }
    }

    size_t rejected = 0;
};

template <PacketHandler Handler>
int run_udp_echo(Handler& handler) {
    auto eal = Eal::init(ring_eal_config());
    if (!eal) { return example_error(eal.error()); }
    auto pool = Mempool::create({.capacity = 127});
    if (!pool) { return example_error(pool.error()); }
    auto rings = RingPair::create();
    if (!rings) { return example_error(rings.error()); }
    auto local_port = Port::start({.port_id = rings->local()}, *pool);
    if (!local_port) { return example_error(local_port.error()); }
    auto peer_port = Port::start({.port_id = rings->peer()}, *pool);
    if (!peer_port) { return example_error(peer_port.error()); }
    auto local = QueueContext::create(*local_port, 0);
    if (!local) { return example_error(local.error()); }
    auto peer = QueueContext::create(*peer_port, 0);
    if (!peer) { return example_error(peer.error()); }
    const std::array payload{std::byte{'e'}, std::byte{'c'}, std::byte{'h'}, std::byte{'o'}};
    const auto inject = inject_udp(*peer, payload);
    if (!inject) { return example_error(inject.error()); }
    if (peer->flush().sent != 1) { return 1; }
    auto binding = PollThread::bind();
    if (!binding) { return example_error(binding.error()); }
    PollLoop loop{handler, *local};
    if (loop.poll_once().tx.sent != 1) { return 1; }
    const auto closed = binding->close();
    if (!closed) { return example_error(closed.error()); }
    std::array<Mbuf, 1> received{};
    if (peer->receive(received) != 1 || !verify_echo(received.front(), payload)) { return 1; }
    return std::puts("UDP echo: 4 bytes verified") < 0 ? 1 : 0;
}

} // namespace galay::dpdk::example

#endif
