#include "check.h"
#include "tcp_fixture.h"
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/tcp/endpoint.h>
#include "examples/cpp/dpdk/ring_fixture.h"

#include <algorithm>
#include <chrono>

namespace net = galay::net;
namespace dpdk = galay::dpdk;
namespace stack = dpdk::stack;
namespace tcp = galay::tcp;
namespace fixture = tcp::test;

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
            const auto ethernet = net::parse_ethernet(packet.data());
            if (ethernet && ethernet->ether_type() == net::kEtherTypeIpv4) {
                const auto ip = net::parse_ipv4(ethernet->payload(), false);
                if (ip && ip->protocol() == net::kIpProtocolTcp) {
                    const auto segment = tcp::parse_tcp(ip->payload(), ip->source(), ip->destination(), false);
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
    constexpr net::MacAddress client_mac{2, 0, 0, 0, 0, 31};
    constexpr net::MacAddress server_mac{2, 0, 0, 0, 0, 32};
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
    const auto port = dpdk::tcp::select_source_port(*client, *client_port, 0, fixture::kServerIp, fixture::kServerPort, 1);
    const auto single_port = dpdk::tcp::select_source_port(*client, fixture::kServerIp, fixture::kServerPort, 1);
    CHECK(port && *port == 49153 && single_port && *single_port == 49153);
    CHECK(!dpdk::tcp::select_source_port(*client, fixture::kServerIp, 0, 1));
    CHECK(!dpdk::tcp::select_source_port(*client, fixture::kServerIp, fixture::kServerPort, 1, {0, 10}));
    CHECK(!dpdk::tcp::select_source_port(*client, fixture::kServerIp, fixture::kServerPort, 1, {20, 10}));
    CHECK(!dpdk::tcp::select_source_port(*client, *client_port, 1, fixture::kServerIp, fixture::kServerPort, 0));
    const std::array<uint8_t, 16> reference_key{
        0x6d, 0x5a, 0x56, 0xda, 0x25, 0x5b, 0x0e, 0xc2, 0x41, 0x67, 0x25, 0x3d, 0x43, 0xa3, 0x8f, 0xb0};
    std::array<uint16_t, 512> reference_reta;
    for (uint16_t index = 0; index < reference_reta.size(); ++index) {
        reference_reta[index] = index;
    }
    CHECK(dpdk::tcp::rss_queue({{66, 9, 149, 187}, {161, 142, 100, 80}, 2794, 1766},
                         reference_key, reference_reta) == (0x51ccc178 & 511));
    auto key = reference_key;
    for (size_t index = 0; index < key.size(); ++index) {
        key[index] = reference_key[index % 2];
    }
    const std::array<uint16_t, 8> reta{0, 1, 2, 3, 0, 1, 2, 3};
    const auto forward = dpdk::tcp::rss_queue({fixture::kClientIp, fixture::kServerIp, *port, fixture::kServerPort}, key, reta);
    const auto reverse = dpdk::tcp::rss_queue({fixture::kServerIp, fixture::kClientIp, fixture::kServerPort, *port}, key, reta);
    CHECK(forward && reverse && *forward == *reverse && !dpdk::tcp::rss_queue({}, std::span{key}.first(8), reta));

    auto client_context = dpdk::QueueContext::create(*client_port, 0);
    auto server_context = dpdk::QueueContext::create(*server_port, 0);
    CHECK(client_context && server_context);
    const auto hz = rte_get_tsc_hz();
    Application client_app;
    Application server_app;
    auto client_endpoint = dpdk::tcp::TcpEndpoint<Application>::create(*client_context, *client, client_mac, client_app, hz, 0, &*client_port);
    auto server_endpoint = dpdk::tcp::TcpEndpoint<Application>::create(*server_context, *server, server_mac, server_app, hz, 0, &*server_port);
    CHECK(client_endpoint && server_endpoint);
    stack::Ipv4Router client_router{*client_endpoint};
    stack::Ipv4Router server_router{*server_endpoint};
    LinkFaults faults{server_router, server_app};
    dpdk::PollLoop client_loop{client_router, *client_context};
    dpdk::PollLoop server_loop{faults, *server_context};
    const auto progress = [&](auto finished) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (!finished() && std::chrono::steady_clock::now() < deadline) {
            if (client_loop.poll_once().tx.pending || server_loop.poll_once().tx.pending) { return false; }
        }
        return finished();
    };
    const auto connection = client_endpoint->connect(fixture::kServerIp, fixture::kServerPort, 1);
    CHECK(connection && progress([&] { return client_app.id && server_app.id; }));
    const auto used = dpdk::tcp::select_source_port(*client, *client_port, 0, fixture::kServerIp, fixture::kServerPort,
                                              0, {*port, *port});
    CHECK(!used && used.error().code() == dpdk::DpdkErrorCode::kSourcePortUnavailable);
    constexpr size_t mss = 524;
    std::array<std::byte, mss * 4> data;
    for (size_t index = 0; index < data.size(); ++index) { data[index] = static_cast<std::byte>(index % 251); }
    CHECK(client->send(*connection, data) == data.size());
    {
        std::vector<dpdk::Mbuf> held;
        for (auto packet = client_context->allocate(0, 1); packet; packet = client_context->allocate(0, 1)) {
            held.push_back(std::move(*packet));
        }
        CHECK(pool->available() == 0);
        CHECK(client_loop.poll_once().tx.sent == 0);
        CHECK(client_context->stats().allocation_failures > 0);
    }
    CHECK(client_loop.poll_once().tx.sent == 4);
    CHECK(progress([&] { return server_app.received.size() == data.size(); }));
    CHECK(std::ranges::equal(server_app.received, data) && server_app.zero_copy);
    CHECK(faults.payloads == 5 && faults.retransmissions == 1 && faults.ticks_elapsed == 2);
    CHECK(client->shutdown_write(*connection));
    CHECK(progress([&] { return client->connection_count() == 0 && server->connection_count() == 0; }));
    CHECK(!client_app.errors && !server_app.errors && client_endpoint->stats().tx_errors == 0 && server_endpoint->stats().tx_errors == 0);
    CHECK(pool->available() == 255);
    return 0;
}
