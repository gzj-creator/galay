#include "check.h"

#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/tcp/endpoint.h>

#include "examples/cpp/dpdk/ring_fixture.h"

namespace dpdk = galay::dpdk;
namespace net = galay::net;
namespace tcp = galay::tcp;
namespace arp = galay::arp;

namespace {

constexpr net::Ipv4Address kLocalIp{192, 0, 2, 1};
constexpr net::Ipv4Address kPeerA{192, 0, 2, 2};
constexpr net::Ipv4Address kPeerB{192, 0, 2, 3};
constexpr net::MacAddress kLocalMac{2, 0, 0, 0, 0, 1};
constexpr net::MacAddress kMacA{2, 0, 0, 0, 0, 2};
constexpr net::MacAddress kMacB{2, 0, 0, 0, 0, 3};
constexpr net::MacAddress kNewMacB{2, 0, 0, 0, 0, 4};
constexpr net::MacAddress kBroadcast{255, 255, 255, 255, 255, 255};
constexpr uint16_t kLocalPort = 60000;
constexpr uint16_t kRemotePort = 9000;
constexpr uint32_t kRemoteSequence = 123;
constexpr uint64_t kClockHz = 1000000;

struct App {
    void on_tcp_event(tcp::TcpStack&, tcp::TcpEvent) {}
};

dpdk::Mbuf receive_one(dpdk::QueueContext& context) {
    std::array<dpdk::Mbuf, 1> packets;
    if (context.receive(packets) == 0) {
        return {};
    }
    return std::move(packets.front());
}

std::optional<tcp::TcpSegment> receive_tcp(dpdk::QueueContext& context, net::MacAddress destination) {
    const auto packet = receive_one(context);
    const auto ethernet = net::parse_ethernet(packet.data());
    if (!ethernet || ethernet->ether_type() != net::kEtherTypeIpv4 || ethernet->destination() != destination) {
        return std::nullopt;
    }
    const auto ip = net::parse_ipv4(ethernet->payload(), false);
    if (!ip || ip->protocol() != net::kIpProtocolTcp) {
        return std::nullopt;
    }
    const auto wire = tcp::parse_tcp(ip->payload(), ip->source(), ip->destination(), false);
    if (!wire) {
        return std::nullopt;
    }
    return tcp::decode_segment(*ip, *wire, tcp::TcpPayload::copy(wire->payload()));
}

bool receive_arp_request(dpdk::QueueContext& context, net::MacAddress destination) {
    const auto packet = receive_one(context);
    const auto ethernet = net::parse_ethernet(packet.data());
    if (!ethernet || ethernet->ether_type() != net::kEtherTypeArp || ethernet->destination() != destination) {
        return false;
    }
    const auto request = arp::parse_arp(ethernet->payload());
    return request && request->operation == arp::ArpOperation::kRequest && request->target_ip == kPeerB;
}

int test_neighbor_cache(dpdk::QueueContext& local, dpdk::QueueContext& peer) {
    auto core = tcp::TcpStack::create({
        .address = kLocalIp, .isn_secret = {6, 7}, .max_connections = 1,
        .timestamps = false, .nagle = false,
    });
    CHECK(core);
    App app;
    auto endpoint = dpdk::tcp::TcpEndpoint<App>::create(local, *core, kLocalMac, app, kClockHz);
    CHECK(endpoint);
    dpdk::stack::ArpResolver resolver{kLocalIp, kLocalMac, kClockHz};
    const uint64_t start = rte_get_tsc_cycles();
    const auto run_tx = [&](uint64_t now, uint64_t expected) {
        local.set_now_tsc(now);
        endpoint->on_tick(local, resolver);
        const auto result = local.flush();
        return result.sent == expected && result.pending == 0;
    };
    local.set_now_tsc(start);
    CHECK(resolver.learn(local, kPeerA, kMacA) && resolver.learn(local, kPeerB, kMacB));
    const uint64_t initial_epoch = resolver.table().epoch();

    const auto first = core->connect(kPeerA, kRemotePort, kLocalPort);
    CHECK(first && run_tx(start, 1));
    const auto first_syn = receive_tcp(peer, kMacA);
    CHECK(first_syn && first_syn->flags.syn);
    CHECK(core->reset(*first));

    const auto second = core->connect(kPeerB, kRemotePort, kLocalPort);
    CHECK(second && second->slot == first->slot && second->generation != first->generation);
    CHECK(run_tx(start, 1) && resolver.table().epoch() == initial_epoch);
    const auto second_syn = receive_tcp(peer, kMacB);
    CHECK(second_syn && second_syn->flags.syn);

    const tcp::TcpFlow flow{kLocalIp, kPeerB, kLocalPort, kRemotePort};
    uint32_t acknowledged = second_syn->sequence + 1;
    core->input({.flow = flow, .sequence = kRemoteSequence, .acknowledgement = acknowledged,
                 .window = 8192, .flags = {.syn = true, .ack = true}});
    CHECK(run_tx(start, 1) && receive_tcp(peer, kMacB));

    const std::array data{std::byte{0x42}};
    const auto acknowledge_data = [&] {
        ++acknowledged;
        core->input({.flow = flow, .sequence = kRemoteSequence + 1, .acknowledgement = acknowledged,
                     .window = 8192, .flags = {.ack = true}});
    };

    CHECK(resolver.learn(local, kPeerB, kNewMacB));
    CHECK(resolver.table().epoch() != initial_epoch);
    CHECK(core->send(*second, data).value_or(0) == data.size() && run_tx(start, 1));
    const auto after_mac_change = receive_tcp(peer, kNewMacB);
    CHECK(after_mac_change && after_mac_change->payload.size() == data.size());
    acknowledge_data();

    CHECK(core->send(*second, data).value_or(0) == data.size() && run_tx(start + 44 * kClockHz, 1));
    CHECK(receive_tcp(peer, kNewMacB));
    acknowledge_data();

    CHECK(core->send(*second, data).value_or(0) == data.size() && run_tx(start + 45 * kClockHz, 2));
    CHECK(receive_arp_request(peer, kNewMacB) && receive_tcp(peer, kNewMacB));
    acknowledge_data();

    CHECK(core->send(*second, data).value_or(0) == data.size() && run_tx(start + 60 * kClockHz, 1));
    CHECK(receive_arp_request(peer, kBroadcast));
    CHECK(resolver.learn(local, kPeerB, kMacB));
    resolver.on_tick(local);
    CHECK(local.flush().sent == 1 && receive_tcp(peer, kMacB));
    return 0;
}

} // namespace

int main() {
    auto eal = dpdk::Eal::init(dpdk::example::ring_eal_config());
    CHECK(eal);
    {
        auto pool = dpdk::Mempool::create({.capacity = 127, .cache_size = 0});
        CHECK(pool);
        auto rings = dpdk::example::RingPair::create();
        CHECK(rings);
        auto local_port = dpdk::Port::start({.port_id = rings->local(), .auto_offloads = false}, *pool);
        auto peer_port = dpdk::Port::start({.port_id = rings->peer(), .auto_offloads = false}, *pool);
        CHECK(local_port && peer_port);
        {
            auto local = dpdk::QueueContext::create(*local_port, 0);
            auto peer = dpdk::QueueContext::create(*peer_port, 0);
            CHECK(local && peer && test_neighbor_cache(*local, *peer) == 0);
        }
        CHECK(pool->available() == 127);
        CHECK(local_port->close() && peer_port->close() && pool->close());
    }
    CHECK(eal->close());
    return 0;
}
