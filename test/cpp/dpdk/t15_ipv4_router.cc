#include "check.h"
#include <galay/cpp/galay-net/common/binary.h>
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/stack/ipv4_router.h>
#include <galay/cpp/galay-dpdk/stack/udp_receiver.h>
#include <galay/cpp/galay-dpdk/tcp/endpoint.h>
#include "examples/cpp/dpdk/udp_server.h"

#include <algorithm>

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
    stack::Ipv4Router<> receiver{fixture::kLocalIp, fixture::kLocalMac, rte_get_tsc_hz(), nullptr, &*fanout};
    // RingPair 的两个端口都只有队列 0，用独立的队列 1 环转交两侧的更新。
    const auto relay_update = [&]() {
        const auto update = fanout->receive(1);
        return update && fanout->publish(1, *update) == 0;
    };
    auto reply = peer->allocate(0, 60);
    CHECK(reply && net::write_ethernet(reply->data(), fixture::kLocalMac, fixture::kPeerMac, net::kEtherTypeArp));
    CHECK(arp::write_arp(reply->data().subspan(14), {arp::ArpOperation::kReply, fixture::kPeerMac,
                                                     fixture::kPeerIp, fixture::kLocalMac, fixture::kLocalIp}));
    // 请求前到达的应答，即使在本队列发起请求之后才从环内取出，也不得学习。
    local->set_now_tsc(1000);
    receiver.on_packets(*local, std::span{&*reply, 1});
    CHECK(!receiver.arp().lookup(fixture::kPeerIp, local->now_tsc()));
    local->set_now_tsc(1100);
    auto queued = local->allocate(0, 60);
    CHECK(queued && resolver.transmit(*local, fixture::kPeerIp, std::move(*queued)) && !*queued);
    CHECK(local->flush().sent == 1);
    {
        std::array<dpdk::Mbuf, 1> request;
        CHECK(peer->receive(request) == 1);
        const auto parsed = arp::parse_arp(request[0].data().subspan(14));
        CHECK(parsed && parsed->operation == arp::ArpOperation::kRequest && parsed->target_ip == fixture::kPeerIp);
    }
    CHECK(relay_update());
    resolver.on_tick(*local);
    CHECK(!resolver.lookup(fixture::kPeerIp, local->now_tsc()) && resolver.has_pending());
    CHECK(local->flush().sent == 0 && !fanout->receive(1));
    local->set_now_tsc(1200);
    receiver.on_packets(*local, std::span{&*reply, 1});
    CHECK(!receiver.arp().lookup(fixture::kPeerIp, local->now_tsc()));
    CHECK(relay_update());
    resolver.on_tick(*local);
    CHECK(resolver.lookup(fixture::kPeerIp, local->now_tsc()) == fixture::kPeerMac && !resolver.has_pending());
    CHECK(relay_update());
    receiver.on_tick(*local, local->now_tsc());
    CHECK(receiver.arp().lookup(fixture::kPeerIp, local->now_tsc()) == fixture::kPeerMac && !fanout->receive(1));
    *reply = dpdk::Mbuf{};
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

        // 验证共享引用 (refcnt > 1) 的 mbuf 调用 send_udp(Mbuf&&) 时安全回退拷贝，绝不破坏原缓冲 headroom，并正确释放移动句柄引用
        auto shared_mbuf = local->allocate(64, 4);
        CHECK(shared_mbuf);
        shared_mbuf->headroom().back() = std::byte{0xa5};
        shared_mbuf->data()[0] = std::byte{'S'};
        shared_mbuf->data()[1] = std::byte{'H'};
        shared_mbuf->data()[2] = std::byte{'R'};
        shared_mbuf->data()[3] = std::byte{'D'};
        auto keeper = shared_mbuf->retain();
        CHECK(rte_mbuf_refcnt_read(keeper.raw()) == 2);
        CHECK(stack::send_udp(*local, resolver, 7010, bcast_ip, 7011, std::move(*shared_mbuf)));
        CHECK(!*shared_mbuf && rte_mbuf_refcnt_read(keeper.raw()) == 1);
        CHECK(keeper.data().size() == 4 && keeper.data()[0] == std::byte{'S'} &&
              keeper.headroom().back() == std::byte{0xa5});
        CHECK(local->flush().sent == 1);
        std::array<dpdk::Mbuf, 1> shared_rx;
        CHECK(peer->receive(shared_rx) == 1 && shared_rx[0].raw() != keeper.raw());
        const auto shared_ip = net::parse_ipv4(shared_rx[0].data().subspan(14), false);
        const auto shared_udp = shared_ip
            ? galay::udp::parse_udp(shared_ip->payload(), shared_ip->source(), shared_ip->destination(), false)
            : std::unexpected(shared_ip.error());
        CHECK(shared_udp && shared_udp->payload().size() == 4 && shared_udp->payload()[3] == std::byte{'D'});

        // 验证零拷贝快速路径遭遇 kTxQueueFull 失败时无损回滚 prepend 头部，重试发送绝不双重封装头部
        {
            auto tiny_tx = dpdk::QueueContext::create(*port, 0, 1);
            CHECK(tiny_tx);
            auto filler = tiny_tx->allocate(0, 60);
            CHECK(filler && tiny_tx->send(std::move(*filler)) && tiny_tx->tx_is_full());

            auto retry_mbuf = tiny_tx->allocate(64, 4);
            CHECK(retry_mbuf);
            const void* retry_raw = retry_mbuf->raw();
            retry_mbuf->data()[0] = std::byte{'R'};
            retry_mbuf->data()[1] = std::byte{'T'};
            retry_mbuf->data()[2] = std::byte{'R'};
            retry_mbuf->data()[3] = std::byte{'Y'};

            const auto blocked = stack::send_udp(*tiny_tx, resolver, 7012, bcast_ip, 7013, std::move(*retry_mbuf));
            CHECK(!blocked && blocked.error().code() == dpdk::DpdkErrorCode::kTxQueueFull);
            CHECK(*retry_mbuf && retry_mbuf->packet_length() == 4 &&
                  retry_mbuf->data().size() == 4 && retry_mbuf->data()[0] == std::byte{'R'});

            CHECK(tiny_tx->flush().sent == 1);
            std::array<dpdk::Mbuf, 1> filler_rx;
            CHECK(peer->receive(filler_rx) == 1);

            CHECK(stack::send_udp(*tiny_tx, resolver, 7012, bcast_ip, 7013, std::move(*retry_mbuf)));
            CHECK(!*retry_mbuf && tiny_tx->flush().sent == 1);
            std::array<dpdk::Mbuf, 1> retried_rx;
            CHECK(peer->receive(retried_rx) == 1 && retried_rx[0].raw() == retry_raw);
            const auto retried_ip = net::parse_ipv4(retried_rx[0].data().subspan(14), false);
            const auto retried_udp = retried_ip
                ? galay::udp::parse_udp(retried_ip->payload(), retried_ip->source(), retried_ip->destination(), false)
                : std::unexpected(retried_ip.error());
            CHECK(retried_udp && retried_udp->length() == 12 && retried_udp->payload().size() == 4 &&
                  retried_udp->payload()[0] == std::byte{'R'} && retried_udp->payload()[3] == std::byte{'Y'});
        }
    }
    // 验证 RFC 1122 §4.1.3.6 IP 层尾部填充：带填充报文强制走软件 UDP 校验和，且 reply_udp 裁剪填充不回显为载荷
    {
        // 1) 构造 14B Eth + 20B IPv4 (tot_len=36, 含 16B IP 载荷) + 10B UDP (8B 头 + 2B 'O','K') + 6B IP 填充
        auto bad_padded = peer->allocate(0, 14 + 20 + 16);
        CHECK(bad_padded);
        auto bad_frame = bad_padded->data();
        std::ranges::fill(bad_frame.subspan(44), std::byte{0xee});
        bad_frame[42] = std::byte{'O'};
        bad_frame[43] = std::byte{'K'};
        CHECK(udp::write_udp(bad_frame.subspan(34, 10), {fixture::kPeerPort, fixture::kEchoPort},
                             fixture::kPeerIp, fixture::kLocalIp, false) == 10);
        CHECK(net::write_ipv4(bad_frame.subspan(14), {.source = fixture::kPeerIp, .destination = fixture::kLocalIp,
                                                      .protocol = net::kIpProtocolUdp}, false));
        CHECK(net::write_ethernet(bad_frame, fixture::kLocalMac, fixture::kPeerMac, net::kEtherTypeIpv4) == 14);
        // 篡改 UDP 载荷并伪造硬件 RX L4 GOOD，验证存在 IP 尾部填充时路由器强制回退软件校验并拒绝坏包
        bad_frame[43] ^= std::byte{0xff};
        bad_padded->raw()->ol_flags |= RTE_MBUF_F_RX_L4_CKSUM_GOOD;
        const uint64_t bad_cksum_before = router.stats().bad_checksum;
        CHECK(peer->send(std::move(*bad_padded)) && peer->flush().sent == 1);
        CHECK(loop.poll_once().tx.sent == 0);
        CHECK(router.stats().bad_checksum == bad_cksum_before + 1);

        // 2) 发送合法的带 RFC 1122 尾部填充 UDP 包至回显端口，验证应答严格裁剪尾部填充
        auto ok_padded = peer->allocate(0, 14 + 20 + 16);
        CHECK(ok_padded);
        auto ok_frame = ok_padded->data();
        std::ranges::fill(ok_frame.subspan(44), std::byte{0xee});
        ok_frame[42] = std::byte{'O'};
        ok_frame[43] = std::byte{'K'};
        CHECK(udp::write_udp(ok_frame.subspan(34, 10), {fixture::kPeerPort, fixture::kEchoPort},
                             fixture::kPeerIp, fixture::kLocalIp, false) == 10);
        CHECK(net::write_ipv4(ok_frame.subspan(14), {.source = fixture::kPeerIp, .destination = fixture::kLocalIp,
                                                     .protocol = net::kIpProtocolUdp}, false));
        CHECK(net::write_ethernet(ok_frame, fixture::kLocalMac, fixture::kPeerMac, net::kEtherTypeIpv4) == 14);
        CHECK(peer->send(std::move(*ok_padded)) && peer->flush().sent == 1);
        const auto padded_polled = loop.poll_once();
        CHECK(padded_polled.received == 1 && padded_polled.tx.sent == 1);
        std::array<dpdk::Mbuf, 1> padded_reply;
        CHECK(peer->receive(padded_reply) == 1);
        const auto rep_eth = net::parse_ethernet(padded_reply[0].data());
        const auto rep_ip = rep_eth ? net::parse_ipv4(rep_eth->payload(), false) : std::unexpected(rep_eth.error());
        const auto rep_udp = rep_ip
            ? udp::parse_udp(rep_ip->payload(), rep_ip->source(), rep_ip->destination(), false)
            : std::unexpected(rep_ip.error());
        CHECK(rep_ip && rep_ip->total_length() == 30);
        CHECK(rep_udp && rep_udp->length() == 10 && rep_udp->payload().size() == 2 &&
              rep_udp->payload()[0] == std::byte{'O'} && rep_udp->payload()[1] == std::byte{'K'});

        // 3) 模拟网卡硬件 L4 校验将非零 RFC 1122 IP 尾部填充误判为 RTE_MBUF_F_RX_L4_CKSUM_BAD：
        //    路由器必须回退软件校验并正常交付合法包，而真正损坏的填充包仍被拒绝计入 bad_checksum。
        auto hw_false_bad = peer->allocate(0, 14 + 20 + 16);
        CHECK(hw_false_bad);
        auto hw_ok_frame = hw_false_bad->data();
        std::ranges::fill(hw_ok_frame.subspan(44), std::byte{0xee});
        hw_ok_frame[42] = std::byte{'O'};
        hw_ok_frame[43] = std::byte{'K'};
        CHECK(udp::write_udp(hw_ok_frame.subspan(34, 10), {fixture::kPeerPort, fixture::kEchoPort},
                             fixture::kPeerIp, fixture::kLocalIp, false) == 10);
        CHECK(net::write_ipv4(hw_ok_frame.subspan(14), {.source = fixture::kPeerIp, .destination = fixture::kLocalIp,
                                                        .protocol = net::kIpProtocolUdp}, false));
        CHECK(net::write_ethernet(hw_ok_frame, fixture::kLocalMac, fixture::kPeerMac, net::kEtherTypeIpv4) == 14);
        hw_false_bad->raw()->ol_flags |= RTE_MBUF_F_RX_L4_CKSUM_BAD;
        const uint64_t bad_before_hw = router.stats().bad_checksum;
        const uint64_t delivered_before_hw = router.stats().udp_delivered;
        CHECK(peer->send(std::move(*hw_false_bad)) && peer->flush().sent == 1);
        const auto hw_polled = loop.poll_once();
        CHECK(hw_polled.received == 1 && hw_polled.tx.sent == 1);
        CHECK(router.stats().bad_checksum == bad_before_hw &&
              router.stats().udp_delivered == delivered_before_hw + 1);
        std::array<dpdk::Mbuf, 1> hw_reply;
        CHECK(peer->receive(hw_reply) == 1);
        CHECK(fixture::verify_echo(hw_reply[0], std::array{std::byte{'O'}, std::byte{'K'}}));

        auto hw_true_bad = peer->allocate(0, 14 + 20 + 16);
        CHECK(hw_true_bad);
        auto hw_bad_frame = hw_true_bad->data();
        std::ranges::fill(hw_bad_frame.subspan(44), std::byte{0xee});
        hw_bad_frame[42] = std::byte{'O'};
        hw_bad_frame[43] = std::byte{'K'};
        CHECK(udp::write_udp(hw_bad_frame.subspan(34, 10), {fixture::kPeerPort, fixture::kEchoPort},
                             fixture::kPeerIp, fixture::kLocalIp, false) == 10);
        CHECK(net::write_ipv4(hw_bad_frame.subspan(14), {.source = fixture::kPeerIp, .destination = fixture::kLocalIp,
                                                         .protocol = net::kIpProtocolUdp}, false));
        CHECK(net::write_ethernet(hw_bad_frame, fixture::kLocalMac, fixture::kPeerMac, net::kEtherTypeIpv4) == 14);
        hw_bad_frame[42] ^= std::byte{0xff};
        hw_true_bad->raw()->ol_flags |= RTE_MBUF_F_RX_L4_CKSUM_BAD;
        CHECK(peer->send(std::move(*hw_true_bad)) && peer->flush().sent == 1);
        CHECK(loop.poll_once().tx.sent == 0);
        CHECK(router.stats().bad_checksum == bad_before_hw + 1);
    }
    // 验证 ArpResolver::transmit 在待发队列未排空时严格保持 FIFO 顺序，以及 ICMP Unreachable 独立守卫
    {
        constexpr net::Ipv4Address kTargetIp{192, 0, 2, 77};
        auto fifo_tx = dpdk::QueueContext::create(*port, 0, 2);
        CHECK(fifo_tx);
        stack::ArpResolver fifo_arp{fixture::kLocalIp, fixture::kLocalMac, rte_get_tsc_hz()};

        auto p1 = fifo_tx->allocate(0, 60);
        auto p2 = fifo_tx->allocate(0, 60);
        auto p3 = fifo_tx->allocate(0, 60);
        CHECK(p1 && p2 && p3);
        p1->data()[42] = std::byte{1};
        p2->data()[42] = std::byte{2};
        p3->data()[42] = std::byte{3};
        CHECK(fifo_arp.transmit(*fifo_tx, kTargetIp, std::move(*p1)));
        CHECK(fifo_arp.transmit(*fifo_tx, kTargetIp, std::move(*p2)));
        CHECK(fifo_tx->flush().sent == 1);
        std::array<dpdk::Mbuf, 1> arp_req;
        CHECK(peer->receive(arp_req) == 1);

        // 先占满 1 个 TX 槽，使 learn() 仅能冲刷 p1，而 p2 仍留在 m_pending
        auto dummy = fifo_tx->allocate(0, 60);
        CHECK(dummy);
        dummy->data()[42] = std::byte{0};
        CHECK(fifo_tx->send(std::move(*dummy)));
        CHECK(fifo_arp.learn(*fifo_tx, kTargetIp, fixture::kPeerMac));
        CHECK(fifo_tx->flush().sent == 2);
        std::array<dpdk::Mbuf, 2> first_batch;
        CHECK(peer->receive(first_batch) == 2 && first_batch[1].data()[42] == std::byte{1});

        // 此时邻居表已命中但 p2 仍在 m_pending：新到达的 p3 必须排在 p2 之后发出！
        CHECK(fifo_arp.transmit(*fifo_tx, kTargetIp, std::move(*p3)));
        CHECK(fifo_tx->flush().sent == 2);
        std::array<dpdk::Mbuf, 2> second_batch;
        CHECK(peer->receive(second_batch) == 2);
        CHECK(second_batch[0].data()[42] == std::byte{2} && second_batch[1].data()[42] == std::byte{3});

        // 同样验证 TCP transmit_segment（即使连接槽位缓存或邻居表已命中，只要 m_pending 仍有该下一跳待发段也绝不能插队超车！）
        constexpr net::Ipv4Address kTcpTargetIp{192, 0, 2, 78};
        const std::array<std::byte, 4> tcp_payload{std::byte{'T'}, std::byte{'C'}, std::byte{'P'}, std::byte{'!'}};
        const auto make_tcp_seg = [&](uint32_t seq) {
            return galay::tcp::TcpSegment{
                .flow = {fixture::kLocalIp, kTcpTargetIp, 40000, 8080},
                .sequence = seq,
                .acknowledgement = 1,
                .window = 4096,
                .flags = {.psh = true, .ack = true},
                .connection = {0, 1},
                .payload = galay::tcp::TcpPayload::borrow(tcp_payload),
            };
        };
        dpdk::tcp::detail::TcpNeighborCacheEntry tcp_cache{};
        CHECK(dpdk::tcp::detail::transmit_segment(*fifo_tx, fifo_arp, fixture::kLocalMac, make_tcp_seg(1000), &tcp_cache));
        CHECK(dpdk::tcp::detail::transmit_segment(*fifo_tx, fifo_arp, fixture::kLocalMac, make_tcp_seg(1100), &tcp_cache));
        CHECK(fifo_tx->flush().sent == 1);
        CHECK(peer->receive(arp_req) == 1);

        auto tcp_dummy = fifo_tx->allocate(0, 60);
        CHECK(tcp_dummy && fifo_tx->send(std::move(*tcp_dummy)));
        CHECK(fifo_arp.learn(*fifo_tx, kTcpTargetIp, fixture::kPeerMac));
        CHECK(fifo_tx->flush().sent == 2);
        CHECK(peer->receive(first_batch) == 2);
        const auto tcp_ip1 = net::parse_ipv4(first_batch[1].data().subspan(14), false);
        const auto tcp_w1 = tcp_ip1
            ? galay::tcp::parse_tcp(tcp_ip1->payload(), tcp_ip1->source(), tcp_ip1->destination(), false)
            : std::unexpected(tcp_ip1.error());
        CHECK(tcp_w1 && tcp_w1->sequence() == 1000);

        // 即使连接缓存已预热命中当前 epoch，由于 seq=1100 仍在 m_pending，seq=1200 仍须排在 seq=1100 之后发出！
        tcp_cache = {fifo_arp.table().epoch(), fifo_tx->now_tsc() + rte_get_tsc_hz() * 30, 1, fixture::kPeerMac};
        CHECK(dpdk::tcp::detail::transmit_segment(*fifo_tx, fifo_arp, fixture::kLocalMac, make_tcp_seg(1200), &tcp_cache));
        CHECK(fifo_tx->flush().sent == 2);
        CHECK(peer->receive(second_batch) == 2);
        const auto tcp_ip2 = net::parse_ipv4(second_batch[0].data().subspan(14), false);
        const auto tcp_ip3 = net::parse_ipv4(second_batch[1].data().subspan(14), false);
        const auto tcp_w2 = tcp_ip2
            ? galay::tcp::parse_tcp(tcp_ip2->payload(), tcp_ip2->source(), tcp_ip2->destination(), false)
            : std::unexpected(tcp_ip2.error());
        const auto tcp_w3 = tcp_ip3
            ? galay::tcp::parse_tcp(tcp_ip3->payload(), tcp_ip3->source(), tcp_ip3->destination(), false)
            : std::unexpected(tcp_ip3.error());
        CHECK(tcp_w2 && tcp_w3 && tcp_w2->sequence() == 1100 && tcp_w3->sequence() == 1200);

        // 独立调用 reply_icmp_port_unreachable 时拒绝 127.x.x.x 回环源地址
        auto lo_pkt = peer->allocate(0, 14 + 20 + 8);
        CHECK(lo_pkt);
        auto lo_frame = lo_pkt->data();
        CHECK(udp::write_udp(lo_frame.subspan(34), {1234, 5678},
                             net::Ipv4Address{127, 0, 0, 1}, fixture::kLocalIp, false));
        CHECK(net::write_ipv4(lo_frame.subspan(14), {.source = {127, 0, 0, 1}, .destination = fixture::kLocalIp,
                                                     .protocol = net::kIpProtocolUdp}, false));
        CHECK(net::write_ethernet(lo_frame, fixture::kLocalMac, fixture::kPeerMac, net::kEtherTypeIpv4) == 14);
        const auto lo_ip = net::parse_ipv4(lo_frame.subspan(14), false);
        CHECK(lo_ip);
        const auto lo_res = stack::detail::reply_icmp_port_unreachable(
            *local, *lo_pkt, stack::Ipv4Ingress{fixture::kPeerMac, fixture::kLocalMac, *lo_ip});
        CHECK(!lo_res && lo_res.error().code() == dpdk::DpdkErrorCode::kParamInvalid);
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
            void on_udp([[maybe_unused]] dpdk::QueueContext& ctx,
                        [[maybe_unused]] dpdk::Mbuf& pkt,
                        [[maybe_unused]] const stack::UdpDatagram& dg) {}
        } noop;
        stack::UdpEndpoint<NoopUdp> ep;
        for (uint16_t iter = 0; iter < 512; ++iter) {
            const uint16_t p = static_cast<uint16_t>(10000 + (iter % 256));
            CHECK(ep.bind(p, noop));
            CHECK(ep.unbind(p));
        }
        CHECK(ep.bind(20000, noop) && ep.unbind(20000));
    }
    // DPDK-R1-02 & DPDK-R1-RED-01: L2 source MAC / 127.0.0.0/8 loopback filtering, reply MTU enforcement,
    // UdpReceiver loopback rejection, and shared-mbuf detail::reply_arp fallback path.
    {
        constexpr net::Ipv4Address kLoopback{127, 0, 0, 1};
        constexpr net::MacAddress kMcastMac{0x01, 0x00, 0x5e, 0x01, 0x02, 0x03};
        constexpr net::MacAddress kBcastMac{0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        constexpr net::MacAddress kZeroMac{0, 0, 0, 0, 0, 0};

        // 1) Ipv4Router::dispatch filters multicast/broadcast/zero L2 source MAC and 127.0.0.1 source IP.
        const uint64_t filtered_before = router.stats().filtered;
        const uint64_t delivered_before = router.stats().udp_delivered;
        const uint64_t icmp_before = router.stats().icmp_replied;
        const std::array<std::pair<net::MacAddress, net::Ipv4Address>, 4> bad_sources{{
            {kMcastMac, fixture::kPeerIp},
            {kBcastMac, fixture::kPeerIp},
            {kZeroMac, fixture::kPeerIp},
            {fixture::kPeerMac, kLoopback},
        }};
        for (const auto& [src_mac, src_ip] : bad_sources) {
            auto pkt = peer->allocate(0, 14 + 20 + 8 + 2);
            CHECK(pkt);
            auto frame = pkt->data();
            frame[42] = std::byte{'X'};
            frame[43] = std::byte{'Y'};
            CHECK(udp::write_udp(frame.subspan(34), {fixture::kPeerPort, fixture::kEchoPort},
                                 src_ip, fixture::kLocalIp, false) == 10);
            CHECK(net::write_ipv4(frame.subspan(14), {.source = src_ip, .destination = fixture::kLocalIp,
                                                      .protocol = net::kIpProtocolUdp}, false));
            CHECK(net::write_ethernet(frame, fixture::kLocalMac, src_mac, net::kEtherTypeIpv4) == 14);
            CHECK(peer->send(std::move(*pkt)));
        }
        CHECK(peer->flush().sent == 4);
        const auto bad_polled = loop.poll_once();
        CHECK(bad_polled.received == 4 && bad_polled.tx.sent == 0);
        CHECK(router.stats().filtered == filtered_before + 4 &&
              router.stats().udp_delivered == delivered_before &&
              router.stats().icmp_replied == icmp_before);

        // 2) reply_udp & detail::reply_icmp reject invalid source MAC and 127.0.0.1; send_udp rejects 127.0.0.1.
        {
            auto udp_pkt = local->allocate(0, 14 + 20 + 8 + 2);
            CHECK(udp_pkt);
            auto frame = udp_pkt->data();
            CHECK(udp::write_udp(frame.subspan(34), {fixture::kPeerPort, fixture::kEchoPort},
                                 fixture::kPeerIp, fixture::kLocalIp, false) == 10);
            CHECK(net::write_ipv4(frame.subspan(14), {.source = fixture::kPeerIp, .destination = fixture::kLocalIp,
                                                      .protocol = net::kIpProtocolUdp}, false));
            CHECK(net::write_ethernet(frame, fixture::kLocalMac, fixture::kPeerMac, net::kEtherTypeIpv4) == 14);
            const auto ip_ok = net::parse_ipv4(frame.subspan(14), false);
            const auto udp_ok = ip_ok ? udp::parse_udp(ip_ok->payload(), ip_ok->source(), ip_ok->destination(), false)
                                      : std::unexpected(ip_ok.error());
            CHECK(ip_ok && udp_ok);
            for (const auto& bad_mac : {kMcastMac, kBcastMac, kZeroMac}) {
                const auto r = stack::reply_udp(*local, *udp_pkt,
                                                stack::UdpDatagram{{bad_mac, fixture::kLocalMac, *ip_ok}, *udp_ok});
                CHECK(!r && r.error().code() == dpdk::DpdkErrorCode::kParamInvalid &&
                      r.error().rte_errno_value() == EINVAL && *udp_pkt);
            }

            // Loopback source IP in reply_udp
            CHECK(udp::write_udp(frame.subspan(34), {fixture::kPeerPort, fixture::kEchoPort},
                                 kLoopback, fixture::kLocalIp, false) == 10);
            CHECK(net::write_ipv4(frame.subspan(14), {.source = kLoopback, .destination = fixture::kLocalIp,
                                                      .protocol = net::kIpProtocolUdp}, false));
            const auto ip_lo = net::parse_ipv4(frame.subspan(14), false);
            const auto udp_lo = ip_lo ? udp::parse_udp(ip_lo->payload(), ip_lo->source(), ip_lo->destination(), false)
                                      : std::unexpected(ip_lo.error());
            CHECK(ip_lo && udp_lo);
            const auto lo_rep = stack::reply_udp(
                *local, *udp_pkt, stack::UdpDatagram{{fixture::kPeerMac, fixture::kLocalMac, *ip_lo}, *udp_lo});
            CHECK(!lo_rep && lo_rep.error().code() == dpdk::DpdkErrorCode::kParamInvalid &&
                  lo_rep.error().rte_errno_value() == EINVAL && *udp_pkt);

            // Invalid source MAC in detail::reply_icmp
            auto icmp_pkt = local->allocate(0, 14 + 20 + 12);
            CHECK(icmp_pkt);
            auto iframe = icmp_pkt->data();
            CHECK(net::write_icmp_echo(iframe.subspan(34), net::IcmpEchoType::kRequest, 1, 1) == 12);
            CHECK(net::write_ipv4(iframe.subspan(14), {.source = fixture::kPeerIp, .destination = fixture::kLocalIp,
                                                       .protocol = net::kIpProtocolIcmp}, false));
            CHECK(net::write_ethernet(iframe, fixture::kLocalMac, fixture::kPeerMac, net::kEtherTypeIpv4) == 14);
            const auto icmp_ip = net::parse_ipv4(iframe.subspan(14), false);
            const auto icmp_view = icmp_ip ? net::parse_icmp_echo(icmp_ip->payload())
                                           : std::unexpected(icmp_ip.error());
            CHECK(icmp_ip && icmp_view);
            for (const auto& bad_mac : {kMcastMac, kBcastMac, kZeroMac}) {
                const auto ir = stack::detail::reply_icmp(
                    *local, *icmp_pkt, stack::Ipv4Ingress{bad_mac, fixture::kLocalMac, *icmp_ip}, *icmp_view);
                CHECK(!ir && ir.error().code() == dpdk::DpdkErrorCode::kParamInvalid &&
                      ir.error().rte_errno_value() == EINVAL && *icmp_pkt);
            }

            // send_udp (both span & Mbuf&& overloads) rejects 127.0.0.1
            const std::array<std::byte, 4> probe_bytes{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
            const auto send_lo_span = stack::send_udp(*local, resolver, 7100, kLoopback, 7101, probe_bytes);
            CHECK(!send_lo_span && send_lo_span.error().code() == dpdk::DpdkErrorCode::kParamInvalid &&
                  send_lo_span.error().rte_errno_value() == EINVAL);
            auto zc_lo = local->allocate(64, 4);
            CHECK(zc_lo);
            const auto send_lo_mbuf = stack::send_udp(*local, resolver, 7100, kLoopback, 7101, std::move(*zc_lo));
            CHECK(!send_lo_mbuf && send_lo_mbuf.error().code() == dpdk::DpdkErrorCode::kParamInvalid &&
                  send_lo_mbuf.error().rte_errno_value() == EINVAL && *zc_lo);

            // UdpReceiver::on_start rejects 127.0.0.1 local_address and subscription source
            struct DummyRxHandler {
                void on_udp([[maybe_unused]] const stack::UdpDatagram& dg) {}
            } dummy_rx;
            const std::array lo_local_subs{
                stack::UdpSubscription{.destination = kLoopback, .port = 9100, .source = std::nullopt},
            };
            stack::UdpReceiver<DummyRxHandler> bad_local_rx{
                {.local_address = kLoopback, .subscriptions = lo_local_subs,
                 .multicast_mode = stack::UdpMulticastMode::kPreconfigured},
                dummy_rx};
            const auto bad_local_res = bad_local_rx.on_start(*port, *local);
            CHECK(!bad_local_res && bad_local_res.error().code() == dpdk::DpdkErrorCode::kParamInvalid &&
                  bad_local_res.error().rte_errno_value() == EINVAL);

            const std::array lo_src_subs{
                stack::UdpSubscription{.destination = fixture::kLocalIp, .port = 9100, .source = kLoopback},
            };
            stack::UdpReceiver<DummyRxHandler> bad_src_rx{
                {.local_address = fixture::kLocalIp, .subscriptions = lo_src_subs,
                 .multicast_mode = stack::UdpMulticastMode::kPreconfigured},
                dummy_rx};
            const auto bad_src_res = bad_src_rx.on_start(*port, *local);
            CHECK(!bad_src_res && bad_src_res.error().code() == dpdk::DpdkErrorCode::kParamInvalid &&
                  bad_src_res.error().rte_errno_value() == EINVAL);
        }

        // 3) reply_udp & detail::reply_icmp reject oversized replies exceeding context.mtu() with kMtuInvalid (EMSGSIZE).
        {
            rte_ring* mtu_rx = rte_ring_create("t15_mtu_rx", 64, SOCKET_ID_ANY, RING_F_SP_ENQ | RING_F_SC_DEQ);
            rte_ring* mtu_tx = rte_ring_create("t15_mtu_tx", 64, SOCKET_ID_ANY, RING_F_SP_ENQ | RING_F_SC_DEQ);
            CHECK(mtu_rx != nullptr && mtu_tx != nullptr);
            const int mtu_port_id = rte_eth_from_rings("t15_mtu_port", &mtu_rx, 1, &mtu_tx, 1, SOCKET_ID_ANY);
            CHECK(mtu_port_id >= 0);
            auto small_mtu_port = dpdk::Port::start({.port_id = static_cast<uint16_t>(mtu_port_id), .mtu = 576}, *pool);
            CHECK(small_mtu_port);
            {
                auto small_ctx = dpdk::QueueContext::create(*small_mtu_port, 0);
                CHECK(small_ctx && small_ctx->mtu() == 576);

                // 20B IPv4 + 580B UDP = 600B > 576 MTU
                auto big_udp = small_ctx->allocate(0, 14 + 20 + 580);
                CHECK(big_udp);
                auto uframe = big_udp->data();
                CHECK(udp::write_udp(uframe.subspan(34), {fixture::kPeerPort, fixture::kEchoPort},
                                     fixture::kPeerIp, fixture::kLocalIp, false) == 580);
                CHECK(net::write_ipv4(uframe.subspan(14), {.source = fixture::kPeerIp, .destination = fixture::kLocalIp,
                                                           .protocol = net::kIpProtocolUdp}, false));
                CHECK(net::write_ethernet(uframe, fixture::kLocalMac, fixture::kPeerMac, net::kEtherTypeIpv4) == 14);
                const auto u_ip = net::parse_ipv4(uframe.subspan(14), false);
                const auto u_view = u_ip ? udp::parse_udp(u_ip->payload(), u_ip->source(), u_ip->destination(), false)
                                         : std::unexpected(u_ip.error());
                CHECK(u_ip && u_view);
                const auto over_udp = stack::reply_udp(
                    *small_ctx, *big_udp, stack::UdpDatagram{{fixture::kPeerMac, fixture::kLocalMac, *u_ip}, *u_view});
                CHECK(!over_udp && over_udp.error().code() == dpdk::DpdkErrorCode::kMtuInvalid &&
                      over_udp.error().rte_errno_value() == EMSGSIZE && *big_udp);

                // 20B IPv4 + 580B ICMP = 600B > 576 MTU
                auto big_icmp = small_ctx->allocate(0, 14 + 20 + 580);
                CHECK(big_icmp);
                auto iframe = big_icmp->data();
                CHECK(net::write_icmp_echo(iframe.subspan(34), net::IcmpEchoType::kRequest, 7, 8) == 580);
                CHECK(net::write_ipv4(iframe.subspan(14), {.source = fixture::kPeerIp, .destination = fixture::kLocalIp,
                                                           .protocol = net::kIpProtocolIcmp}, false));
                CHECK(net::write_ethernet(iframe, fixture::kLocalMac, fixture::kPeerMac, net::kEtherTypeIpv4) == 14);
                const auto i_ip = net::parse_ipv4(iframe.subspan(14), false);
                const auto i_view = i_ip ? net::parse_icmp_echo(i_ip->payload())
                                         : std::unexpected(i_ip.error());
                CHECK(i_ip && i_view);
                const auto over_icmp = stack::detail::reply_icmp(
                    *small_ctx, *big_icmp, stack::Ipv4Ingress{fixture::kPeerMac, fixture::kLocalMac, *i_ip}, *i_view);
                CHECK(!over_icmp && over_icmp.error().code() == dpdk::DpdkErrorCode::kMtuInvalid &&
                      over_icmp.error().rte_errno_value() == EMSGSIZE && *big_icmp);
            }
            CHECK(small_mtu_port->close());
            rte_ring_free(mtu_rx);
            rte_ring_free(mtu_tx);
        }

        // 4) DPDK-R1-RED-01: Shared (retain()) ARP request mbuf triggers fresh allocation fallback in detail::reply_arp
        // without mutating or taking ownership of the shared request mbuf.
        {
            auto shared_arp = local->allocate(0, 60);
            CHECK(shared_arp);
            std::ranges::fill(shared_arp->data(), std::byte{0xaa});
            CHECK(net::write_ethernet(shared_arp->data(), kBcastMac, fixture::kPeerMac, net::kEtherTypeArp) == 14);
            CHECK(arp::write_arp(shared_arp->data().subspan(14),
                                 {arp::ArpOperation::kRequest, fixture::kPeerMac, fixture::kPeerIp, {}, fixture::kLocalIp}));
            const auto req_view = arp::parse_arp(shared_arp->data().subspan(14));
            CHECK(req_view.has_value());
            auto clone_arp = shared_arp->retain();
            const rte_mbuf* orig_arp_raw = shared_arp->raw();
            CHECK(stack::detail::reply_arp(*local, *shared_arp, *req_view, fixture::kLocalIp, fixture::kLocalMac));
            CHECK(*shared_arp && shared_arp->raw() == orig_arp_raw && shared_arp->data().size() == 60);
            CHECK(shared_arp->data()[59] == std::byte{0xaa});
            const auto req_after = arp::parse_arp(shared_arp->data().subspan(14));
            CHECK(req_after && req_after->operation == arp::ArpOperation::kRequest &&
                  req_after->sender_ip == fixture::kPeerIp);
            CHECK(local->flush().sent == 1);
            std::array<dpdk::Mbuf, 1> arp_out;
            CHECK(peer->receive(arp_out) == 1);
            CHECK(arp_out[0].raw() != orig_arp_raw && arp_out[0].data().size() == 42);
            const auto rep_eth = net::parse_ethernet(arp_out[0].data());
            const auto rep_arp = rep_eth ? arp::parse_arp(rep_eth->payload())
                                         : std::unexpected(net::ParseError{net::ParseErrorCode::kTruncated, 0});
            CHECK(rep_eth && rep_eth->destination() == fixture::kPeerMac &&
                  rep_arp && rep_arp->operation == arp::ArpOperation::kReply &&
                  rep_arp->sender_ip == fixture::kLocalIp && rep_arp->sender_mac == fixture::kLocalMac);
        }
    }
    CHECK(resolver.pending_drops() == 0 && pool->available() == 255);
    return 0;
}
