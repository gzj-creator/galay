#include "check.h"
#include "tcp_fixture.h"
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/tcp/endpoint.h>
#include "ring_fixture.h"

#include <algorithm>
#include <chrono>

namespace dpdk = galay::dpdk;
namespace stack = dpdk::stack;
namespace tcp = dpdk::tcp;
namespace fixture = dpdk::test;

struct NoUdp {
    void on_udp(dpdk::QueueContext&, dpdk::Mbuf&, const stack::UdpDatagram&) {}
};

struct Application {
    std::optional<tcp::ConnectionId> id;
    std::vector<std::byte> received;
    const std::byte* expected_storage = nullptr;
    bool zero_copy = false;
    size_t errors = 0;

    void on_tcp_event(tcp::TcpStack& socket, tcp::TcpEvent event) {
        if (event.type == tcp::TcpEventType::kConnected) {
            id = event.connection;
        } else if (event.type == tcp::TcpEventType::kData) {
            const auto data = event.data.bytes();
            zero_copy |= data.data() == expected_storage;
            received.insert(received.end(), data.begin(), data.end());
            if (!socket.consume(event.connection, data.size())) { ++errors; }
        } else if (event.type == tcp::TcpEventType::kPeerClosed) {
            const auto state = socket.connection_info(event.connection);
            if (state && state->state == tcp::TcpState::kCloseWait && !socket.shutdown_write(event.connection)) { ++errors; }
        } else if (event.type == tcp::TcpEventType::kError) {
            ++errors;
        }
    }
};

template <typename Router>
struct LinkFaults {
    Router& router;
    Application& server;
    std::optional<dpdk::Mbuf> held{};
    uint32_t lost_sequence = 0;
    size_t payloads = 0;
    size_t ticks_elapsed = 0;
    size_t retransmissions = 0;

    void on_packets(dpdk::QueueContext& context, std::span<dpdk::Mbuf> packets) {
        for (auto& packet : packets) {
            const auto ethernet = dpdk::parse_ethernet(packet.data());
            if (ethernet && ethernet->ether_type() == dpdk::kEtherTypeIpv4) {
                const auto ip = dpdk::parse_ipv4(ethernet->payload(), false);
                if (ip && ip->protocol() == dpdk::kIpProtocolTcp) {
                    const auto segment = dpdk::parse_tcp(ip->payload(), ip->source(), ip->destination(), false);
                    if (segment && !segment->payload().empty()) {
                        ++payloads;
                        if (payloads == 1) {
                            lost_sequence = segment->sequence();
                            continue;
                        }
                        if (payloads == 2) {
                            held.emplace(std::move(packet));
                            continue;
                        }
                        if (segment->sequence() == lost_sequence && !retransmissions++) {
                            server.expected_storage = segment->payload().data();
                        }
                    }
                }
            }
            router.on_packets(context, std::span{&packet, 1});
        }
    }

    void on_tick(dpdk::QueueContext& context, uint64_t now) {
        if (held && ++ticks_elapsed == 2) {
            router.on_packets(context, std::span{&*held, 1});
            held.reset();
        }
        router.on_tick(context, now);
    }
};

int main() {
    constexpr dpdk::MacAddress client_mac{2, 0, 0, 0, 0, 31};
    constexpr dpdk::MacAddress server_mac{2, 0, 0, 0, 0, 32};
    const auto config = dpdk::example::ring_eal_config();
    auto eal = dpdk::Eal::init(config);
    CHECK(eal);
    auto pool = dpdk::Mempool::create({.capacity = 255});
    CHECK(pool);
    auto rings = dpdk::example::RingPair::create();
    CHECK(rings);
    auto client_port = dpdk::Port::start({.port_id = rings->local()}, *pool);
    auto server_port = dpdk::Port::start({.port_id = rings->peer()}, *pool);
    CHECK(client_port && server_port);

    auto client = tcp::TcpStack::create(fixture::tcp_config(fixture::kClientIp));
    auto server = tcp::TcpStack::create(fixture::tcp_config());
    CHECK(client && server && server->listen({.port = fixture::kServerPort}));
    const auto port = tcp::select_source_port(*client, *client_port, 0, fixture::kServerIp, fixture::kServerPort, 1);
    CHECK(port && *port == 49153 && !tcp::select_source_port(*client, *client_port, 1, fixture::kServerIp, fixture::kServerPort, 0));
    const auto key = dpdk::PortConfig{}.rss_key;
    const std::array<uint16_t, 8> reta{0, 1, 2, 3, 0, 1, 2, 3};
    const auto forward = tcp::rss_queue({fixture::kClientIp, fixture::kServerIp, *port, fixture::kServerPort}, key, reta);
    const auto reverse = tcp::rss_queue({fixture::kServerIp, fixture::kClientIp, fixture::kServerPort, *port}, key, reta);
    CHECK(forward && reverse && *forward == *reverse && !tcp::rss_queue({}, std::span{key}.first(8), reta));

    auto client_context = dpdk::QueueContext::create(*client_port, 0);
    auto server_context = dpdk::QueueContext::create(*server_port, 0);
    CHECK(client_context && server_context);
    const auto hz = rte_get_tsc_hz();
    Application client_app;
    Application server_app;
    tcp::TcpEndpoint client_endpoint{*client, client_mac, client_app, hz};
    tcp::TcpEndpoint server_endpoint{*server, server_mac, server_app, hz};
    stack::UdpEndpoint<NoUdp> client_udp;
    stack::UdpEndpoint<NoUdp> server_udp;
    stack::Ipv4Router client_router{fixture::kClientIp, client_mac, client_udp, hz, nullptr, &client_endpoint};
    stack::Ipv4Router server_router{fixture::kServerIp, server_mac, server_udp, hz, nullptr, &server_endpoint};
    LinkFaults faults{server_router, server_app};
    dpdk::PollLoop client_loop{client_router, *client_context};
    dpdk::PollLoop server_loop{faults, *server_context};
    const auto progress = [&](auto finished) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (!finished() && std::chrono::steady_clock::now() < deadline) {
            if (client_loop.poll_once().tx.dropped || server_loop.poll_once().tx.dropped) { return false; }
        }
        return finished();
    };
    const auto connection = client_endpoint.connect(*client_port, 0, fixture::kServerIp, fixture::kServerPort, 1);
    CHECK(connection && progress([&] { return client_app.id && server_app.id; }));
    constexpr size_t mss = 524;
    std::array<std::byte, mss * 4> data;
    for (size_t index = 0; index < data.size(); ++index) { data[index] = static_cast<std::byte>(index % 251); }
    CHECK(client->send(*connection, data) == data.size());
    CHECK(progress([&] { return server_app.received.size() == data.size(); }));
    CHECK(std::ranges::equal(server_app.received, data) && server_app.zero_copy);
    CHECK(faults.payloads == 5 && faults.retransmissions == 1 && faults.ticks_elapsed == 2);
    CHECK(client->shutdown_write(*connection));
    CHECK(progress([&] { return client->connection_count() == 0 && server->connection_count() == 0; }));
    CHECK(!client_app.errors && !server_app.errors && client_endpoint.stats().tx_errors == 0 && server_endpoint.stats().tx_errors == 0);
    CHECK(pool->available() == 255);
    return 0;
}
