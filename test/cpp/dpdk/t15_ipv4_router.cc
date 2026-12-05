#include "check.h"
#include <galay/cpp/galay-net/common/binary.h>
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/stack/ipv4_router.h>
#include "udp_server.h"

namespace net = galay::net;
namespace udp = galay::udp;
namespace arp = galay::arp;
namespace dpdk = galay::dpdk;
namespace stack = dpdk::stack;
namespace fixture = dpdk::example;

int main() {
    auto eal = dpdk::Eal::init(fixture::ring_eal_config());
    CHECK(eal);
    auto pool = dpdk::Mempool::create({.capacity = 255});
    CHECK(pool);
    auto rings = fixture::RingPair::create();
    CHECK(rings);
    auto port = dpdk::Port::start({.port_id = rings->local()}, *pool);
    auto peer_port = dpdk::Port::start({.port_id = rings->peer()}, *pool);
    CHECK(port && peer_port);
    auto local = dpdk::QueueContext::create(*port, 0);
    auto peer = dpdk::QueueContext::create(*peer_port, 0);
    CHECK(local && peer);

    fixture::UdpEchoEndpoint handler;
    stack::UdpEndpoint<fixture::UdpEchoEndpoint> udp;
    CHECK(udp.bind(fixture::kEchoPort, handler) && !udp.bind(fixture::kEchoPort, handler));
    stack::Ipv4Router router{fixture::kLocalIp, fixture::kLocalMac, rte_get_tsc_hz(), &udp};
    dpdk::PollLoop loop{router, *local};
    std::array<std::byte, 13> payload{};
    for (size_t round = 0; round < 8; ++round) {
        for (uint8_t index = 0; index < 32; ++index) {
            payload[0] = static_cast<std::byte>(index);
            payload[12] = static_cast<std::byte>(round);
            CHECK(fixture::inject_udp(*peer, payload));
        }
        CHECK(peer->flush().sent == 32);
        const auto result = loop.poll_once();
        CHECK(result.received == 32 && result.tx.sent == 32);
        std::array<dpdk::Mbuf, 32> responses;
        CHECK(peer->receive(responses) == 32);
        for (uint8_t index = 0; index < 32; ++index) {
            payload[0] = static_cast<std::byte>(index);
            CHECK(fixture::verify_echo(responses[index], payload));
        }
    }
    CHECK(router.stats().udp_delivered == 256 && handler.errors == 0);

    const net::MacAddress broadcast{255, 255, 255, 255, 255, 255};
    auto arp = peer->allocate(0, 60);
    CHECK(arp);
    CHECK(net::write_ethernet(arp->data(), broadcast, fixture::kPeerMac, net::kEtherTypeArp) == 14);
    CHECK(arp::write_arp(arp->data().subspan(14), {arp::ArpOperation::kRequest, fixture::kPeerMac,
                                                  fixture::kPeerIp, {}, fixture::kLocalIp}));
    CHECK(peer->send(std::move(*arp)) && peer->flush().sent == 1 && loop.poll_once().tx.sent == 1);
    {
        std::array<dpdk::Mbuf, 1> response;
        CHECK(peer->receive(response) == 1);
        const auto frame = net::parse_ethernet(response[0].data());
        CHECK(frame && frame->destination() == fixture::kPeerMac && frame->ether_type() == net::kEtherTypeArp);
        const auto reply = arp::parse_arp(frame->payload());
        CHECK(reply && reply->operation == arp::ArpOperation::kReply && reply->sender_ip == fixture::kLocalIp &&
              reply->target_mac == fixture::kPeerMac && reply->target_ip == fixture::kPeerIp);
    }
    CHECK(router.arp().lookup(fixture::kPeerIp, local->now_tsc()) == fixture::kPeerMac);
    CHECK(router.stats().arp_replied == 1 && router.stats().arp_learned == 1);

    auto echo = peer->allocate(0, 60);
    CHECK(echo);
    auto bytes = echo->data();
    bytes[42] = std::byte{0x19};
    CHECK(net::write_icmp_echo(bytes.subspan(34, 9), net::IcmpEchoType::kRequest, 99, 7));
    CHECK(net::write_ipv4(bytes.subspan(14, 29), {.source = fixture::kPeerIp, .destination = fixture::kLocalIp,
                                                .protocol = net::kIpProtocolIcmp}, false));
    CHECK(net::write_ethernet(bytes, fixture::kLocalMac, fixture::kPeerMac, net::kEtherTypeIpv4) == 14);
    CHECK(peer->send(std::move(*echo)) && peer->flush().sent == 1 && loop.poll_once().tx.sent == 1);
    {
        std::array<dpdk::Mbuf, 1> response;
        CHECK(peer->receive(response) == 1);
        const auto answer = net::parse_ipv4(response[0].data().subspan(14), false);
        CHECK(answer && answer->source() == fixture::kLocalIp && answer->destination() == fixture::kPeerIp);
        const auto icmp = net::parse_icmp_echo(answer->payload());
        CHECK(icmp && icmp->identifier == 99 && icmp->sequence == 7 && icmp->type == net::IcmpEchoType::kReply);
        CHECK(icmp->payload.size() == 1 && icmp->payload.front() == std::byte{0x19});
    }

    for (size_t variant = 0; variant < 5; ++variant) {
        auto malformed = peer->allocate(0, 43);
        CHECK(malformed);
        auto frame = malformed->data();
        frame[42] = std::byte{0};
        CHECK(udp::write_udp(frame.subspan(34), {fixture::kPeerPort, fixture::kEchoPort},
                              fixture::kPeerIp, fixture::kLocalIp, false));
        CHECK(net::write_ipv4(frame.subspan(14), {.source = fixture::kPeerIp, .destination = fixture::kLocalIp,
                                                 .protocol = net::kIpProtocolUdp, .more_fragments = variant == 1}, false));
        CHECK(net::write_ethernet(frame, fixture::kLocalMac, fixture::kPeerMac, net::kEtherTypeIpv4) == 14);
        if (variant == 0) { net::write_be16(frame, 16, 60); }
        if (variant == 2) { frame[42] = std::byte{1}; }
        if (variant == 3) { net::write_be16(frame, 38, 7); }
        if (variant == 4) { frame[0] = std::byte{0xff}; }
        CHECK(peer->send(std::move(*malformed)));
    }
    CHECK(peer->flush().sent == 5);
    const auto rejects = loop.poll_once();
    CHECK(rejects.received == 5 && rejects.tx.sent == 0);
    auto stats = router.stats();
    CHECK(stats.invalid_ipv4 == 1 && stats.fragments == 1 && stats.bad_checksum == 1 &&
          stats.invalid_udp == 1 && stats.filtered == 1 && stats.icmp_replied == 1);

    auto fanout = stack::ArpFanout::create("dpdk_test_arp", 2);
    CHECK(fanout);
    const auto duplicate = stack::ArpFanout::create("dpdk_test_arp", 2);
    CHECK(!duplicate && duplicate.error().code() == dpdk::DpdkErrorCode::kRingCreateFailed);
    CHECK(duplicate.error().rte_errno_value() == EEXIST);
    stack::ArpResolver resolver{fixture::kLocalIp, fixture::kLocalMac, rte_get_tsc_hz(), &*fanout};
    auto queued = local->allocate(0, 60);
    CHECK(queued && resolver.transmit(*local, fixture::kPeerIp, std::move(*queued)) && !*queued);
    CHECK(local->flush().sent == 1);
    {
        std::array<dpdk::Mbuf, 1> request;
        CHECK(peer->receive(request) == 1);
        const auto parsed = arp::parse_arp(request[0].data().subspan(14));
        CHECK(parsed && parsed->operation == arp::ArpOperation::kRequest && parsed->target_ip == fixture::kPeerIp);
    }
    CHECK(fanout->publish(1, {fixture::kPeerIp, fixture::kPeerMac}) == 0);
    resolver.on_tick(*local);
    CHECK(local->flush().sent == 1);
    {
        std::array<dpdk::Mbuf, 1> released;
        CHECK(peer->receive(released) == 1 && net::read_octets<6>(released[0].data(), 0) == fixture::kPeerMac);
    }
    {
        const std::array unicast_data{std::byte{'h'}, std::byte{'i'}};
        CHECK(stack::send_udp(*local, resolver, 7000, fixture::kPeerIp, 7001, unicast_data));
        constexpr net::Ipv4Address group{239, 1, 2, 3};
        constexpr net::MacAddress group_mac{0x01, 0x00, 0x5e, 1, 2, 3};
        const std::array mcast_data{std::byte{'m'}, std::byte{'c'}, std::byte{'!'}};
        CHECK(stack::send_udp(*local, resolver, 7002, group, 7003, mcast_data));
        const auto bad_port = stack::send_udp(*local, resolver, 0, fixture::kPeerIp, 7001, unicast_data);
        CHECK(!bad_port && bad_port.error().code() == dpdk::DpdkErrorCode::kParamInvalid);
        std::array<std::byte, 1500> too_large{};
        const auto oversized = stack::send_udp(*local, resolver, 7000, fixture::kPeerIp, 7001, too_large);
        CHECK(!oversized && oversized.error().code() == dpdk::DpdkErrorCode::kMtuInvalid);
        CHECK(local->flush().sent == 2);
        std::array<dpdk::Mbuf, 2> sent_udp;
        CHECK(peer->receive(sent_udp) == 2);
        const auto eth0 = net::parse_ethernet(sent_udp[0].data());
        const auto ip0 = eth0 ? net::parse_ipv4(eth0->payload(), false) : std::unexpected(eth0.error());
        const auto udp0 = ip0 ? galay::udp::parse_udp(ip0->payload(), ip0->source(), ip0->destination(), false)
                              : std::unexpected(ip0.error());
        CHECK(eth0 && eth0->destination() == fixture::kPeerMac && ip0 && ip0->destination() == fixture::kPeerIp &&
              udp0 && udp0->source_port() == 7000 && udp0->destination_port() == 7001 &&
              udp0->payload().size() == unicast_data.size() && udp0->payload()[0] == std::byte{'h'});
        const auto eth1 = net::parse_ethernet(sent_udp[1].data());
        const auto ip1 = eth1 ? net::parse_ipv4(eth1->payload(), false) : std::unexpected(eth1.error());
        const auto udp1 = ip1 ? galay::udp::parse_udp(ip1->payload(), ip1->source(), ip1->destination(), false)
                              : std::unexpected(ip1.error());
        CHECK(eth1 && eth1->destination() == group_mac && ip1 && ip1->destination() == group &&
              udp1 && udp1->source_port() == 7002 && udp1->destination_port() == 7003 &&
              udp1->payload().size() == mcast_data.size() && udp1->payload()[2] == std::byte{'!'});

        // 验证 255.255.255.255 受限广播以及基于 Mbuf&& 原地 prepend 的零拷贝 UDP 发送
        constexpr net::Ipv4Address bcast_ip{255, 255, 255, 255};
        constexpr net::MacAddress bcast_mac{0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        auto zc_mbuf = local->allocate(64, 4);
        CHECK(zc_mbuf);
        const void* original_raw = zc_mbuf->raw();
        zc_mbuf->data()[0] = std::byte{'Z'};
        zc_mbuf->data()[1] = std::byte{'C'};
        zc_mbuf->data()[2] = std::byte{'!'};
        zc_mbuf->data()[3] = std::byte{'!'};
        CHECK(stack::send_udp(*local, resolver, 7004, bcast_ip, 7005, std::move(*zc_mbuf)));
        CHECK(local->flush().sent == 1);
        std::array<dpdk::Mbuf, 1> bcast_rx;
        CHECK(peer->receive(bcast_rx) == 1);
        CHECK(bcast_rx[0].raw() == original_raw);
        const auto eth2 = net::parse_ethernet(bcast_rx[0].data());
        const auto ip2 = eth2 ? net::parse_ipv4(eth2->payload(), false) : std::unexpected(eth2.error());
        const auto udp2 = ip2 ? galay::udp::parse_udp(ip2->payload(), ip2->source(), ip2->destination(), false)
                              : std::unexpected(ip2.error());
        CHECK(eth2 && eth2->destination() == bcast_mac && ip2 && ip2->destination() == bcast_ip &&
              udp2 && udp2->source_port() == 7004 && udp2->destination_port() == 7005 &&
              udp2->payload().size() == 4 && udp2->payload()[0] == std::byte{'Z'});
    }
    // 验证发往未监听单播 UDP 端口触发 ICMPv4 Port Unreachable（Type 3 Code 3，RFC 792）
    {
        constexpr uint16_t kUnboundPort = 54321;
        auto unbound_pkt = peer->allocate(0, 14 + 20 + 8 + 4);
        CHECK(unbound_pkt);
        auto frame = unbound_pkt->data();
        frame[42] = std::byte{'P'};
        frame[43] = std::byte{'I'};
        frame[44] = std::byte{'N'};
        frame[45] = std::byte{'G'};
        CHECK(udp::write_udp(frame.subspan(34), {fixture::kPeerPort, kUnboundPort},
                             fixture::kPeerIp, fixture::kLocalIp, false));
        CHECK(net::write_ipv4(frame.subspan(14), {.source = fixture::kPeerIp, .destination = fixture::kLocalIp,
                                                  .protocol = net::kIpProtocolUdp}, false));
        CHECK(net::write_ethernet(frame, fixture::kLocalMac, fixture::kPeerMac, net::kEtherTypeIpv4) == 14);
        CHECK(peer->send(std::move(*unbound_pkt)) && peer->flush().sent == 1);
        const auto polled = loop.poll_once();
        CHECK(polled.received == 1 && polled.tx.sent == 1);
        CHECK(router.stats().udp_unbound == 1 && router.stats().icmp_port_unreachable_replied == 1);

        std::array<dpdk::Mbuf, 1> icmp_rx;
        CHECK(peer->receive(icmp_rx) == 1);
        const auto eth = net::parse_ethernet(icmp_rx[0].data());
        CHECK(eth && eth->destination() == fixture::kPeerMac && eth->ether_type() == net::kEtherTypeIpv4);
        const auto ip = net::parse_ipv4(eth->payload(), false);
        CHECK(ip && ip->source() == fixture::kLocalIp && ip->destination() == fixture::kPeerIp &&
              ip->protocol() == net::kIpProtocolIcmp);
        const auto unreach = net::parse_icmp_dest_unreachable(ip->payload());
        CHECK(unreach && unreach->code == net::IcmpDestUnreachableCode::kPortUnreachable);
        // RFC 792: 引用原始 IPv4 头（20B）+ 原始 UDP 头前 8 字节（总计 28 字节）
        CHECK(unreach->quoted.size() == 28);
        CHECK(net::read_be16(unreach->quoted, 20) == fixture::kPeerPort);
        CHECK(net::read_be16(unreach->quoted, 22) == kUnboundPort);
    }
    // 验证 UdpEndpoint 高频 bind/unbind 墓碑清理不会触发指数级扩容
    {
        struct NoopUdp {
            void on_udp(dpdk::QueueContext&, dpdk::Mbuf&, const stack::UdpDatagram&) {}
        } noop;
        stack::UdpEndpoint<NoopUdp> ep;
        for (uint16_t iter = 0; iter < 512; ++iter) {
            const uint16_t p = static_cast<uint16_t>(10000 + (iter % 256));
            CHECK(ep.bind(p, noop));
            CHECK(ep.unbind(p));
        }
        CHECK(ep.bind(20000, noop) && ep.unbind(20000));
    }
    CHECK(resolver.pending_drops() == 0 && pool->available() == 255);
    return 0;
}
