// Single-core application echo over two net_ring ports. Both stacks run on the same lcore.
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/tcp/endpoint.h>
#include "examples/cpp/dpdk/ring_fixture.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <numeric>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace dpdk = galay::dpdk;
namespace net = galay::net;
namespace stack = dpdk::stack;
namespace tcp = galay::tcp;

namespace {

using Clock = std::chrono::steady_clock;
using Payload = std::array<std::byte, 256>;
constexpr uint32_t kClients = 100;
constexpr uint16_t kFirstPort = 49152;
constexpr uint16_t kService = 9090;
constexpr net::Ipv4Address kClientIp{192, 0, 2, 11};
constexpr net::Ipv4Address kServerIp{192, 0, 2, 12};
constexpr net::MacAddress kClientMac{2, 0, 0, 0, 0, 1};
constexpr net::MacAddress kServerMac{2, 0, 0, 0, 0, 2};
constexpr std::byte kMeasured{'M'};
constexpr std::byte kWarmup{'W'};

struct Counters {
    uint64_t sent = 0;
    uint64_t received = 0;
    uint64_t server_received = 0;
    uint64_t server_sent = 0;

    void print() const {
        std::cout << " client_sent=" << sent << " client_received=" << received
                  << " server_received=" << server_received << " server_sent=" << server_sent
                  << " client_bytes_sent=" << sent * sizeof(Payload)
                  << " client_bytes_received=" << received * sizeof(Payload)
                  << " server_bytes_received=" << server_received * sizeof(Payload)
                  << " server_bytes_sent=" << server_sent * sizeof(Payload);
    }
};

int64_t timestamp_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

struct Traffic {
    explicit Traffic(bool latency) : histogram(latency ? 1'000'001 : 0) {
        for (uint32_t i = 0; i < kClients; ++i) {
            requests[i].fill(std::byte('a' + i % 26));
            std::memcpy(requests[i].data() + 1, &i, sizeof(i));
        }
    }

    std::array<Payload, kClients> requests{};
    std::array<bool, kClients> pending{};
    std::array<uint64_t, kClients> completed{};
    Counters counts{};
    Counters measured{};
    double seconds = 0;
    std::vector<uint64_t> histogram;
    std::string error;
    std::byte marker = kWarmup;
    bool draining = false;

    const Payload& request(uint32_t id) {
        auto& frame = requests[id];
        frame[0] = marker;
        if (!histogram.empty()) {
            const auto ns = timestamp_ns();
            std::memcpy(frame.data() + 5, &ns, sizeof(ns));
        }
        pending[id] = true;
        if (marker == kMeasured) { ++counts.sent; }
        return frame;
    }

    // Submit the next request from the completion callback, before processing the next flow.
    bool reply(uint32_t id, std::span<const std::byte> data) {
        if (id >= kClients || !pending[id] || !std::ranges::equal(data, requests[id])) {
            error = "unexpected or corrupted reply";
            return false;
        }
        pending[id] = false;
        if (data.front() != kMeasured) { return !draining; }
        if (!histogram.empty()) {
            int64_t sent_ns = 0;
            std::memcpy(&sent_ns, data.data() + 5, sizeof(sent_ns));
            const auto elapsed = timestamp_ns() - sent_ns;
            if (elapsed < 0) {
                error = "negative RTT";
                return false;
            }
            ++histogram[std::min<size_t>(elapsed / 100, histogram.size() - 1)];
        }
        ++completed[id];
        ++counts.received;
        return !draining;
    }

    double percentile(unsigned rank) const {
        const uint64_t target = (counts.received * rank + 99) / 100;
        uint64_t sum = 0;
        for (size_t i = 0; i < histogram.size(); ++i) {
            sum += histogram[i];
            if (sum >= target) { return i / 10.0; }
        }
        return -1;
    }

    template <typename Send, typename Poll>
    bool run(Send send, Poll poll) {
        // Seed the queue clocks before send_udp timestamps the first pending ARP lookup.
        if (!poll() || !error.empty()) { return false; }
        for (uint32_t i = 0; i < kClients; ++i) {
            send(i);
            if (!error.empty()) { return false; }
        }
        const auto warmup_end = Clock::now() + std::chrono::seconds(1);
        while (Clock::now() < warmup_end) {
            if (!poll() || !error.empty()) { return false; }
        }
        marker = kMeasured;
        const auto start = Clock::now();
        const auto end = start + std::chrono::seconds(histogram.empty() ? 5 : 2);
        while (Clock::now() < end) {
            if (!poll() || !error.empty()) { return false; }
        }
        const auto stop = Clock::now();
        seconds = std::chrono::duration<double>(stop - start).count();
        measured = counts;
        draining = true;
        const auto deadline = stop + std::chrono::milliseconds(250);
        while (std::ranges::any_of(pending, [](bool active) { return active; })) {
            if (Clock::now() >= deadline) {
                error = "echo drain timed out";
                return false;
            }
            if (!poll() || !error.empty()) { return false; }
        }
        if (measured.sent < measured.received || measured.sent - measured.received > kClients ||
            counts.sent != counts.received || counts.sent != counts.server_received ||
            counts.sent != counts.server_sent || std::ranges::min(completed) == 0) {
            error = "incomplete echo accounting";
            return false;
        }
        if (!histogram.empty() &&
            (std::accumulate(histogram.begin(), histogram.end(), uint64_t{0}) != counts.received ||
             histogram.back() != 0)) {
            error = "RTT count mismatch or sample at or above 100 ms";
            return false;
        }
        return true;
    }

    bool report(bool is_tcp, int cpu) const {
        std::cout << "meta implementation=galay backend=net_ring scenario=" << (is_tcp ? "tcp" : "udp")
                  << "-echo cpu=" << cpu << " clients=" << kClients << " ready_clients=" << kClients
                  << " payload_bytes=" << sizeof(Payload) << " pipeline=1 warmup_s=1 duration_s="
                  << (histogram.empty() ? 5 : 2) << " queues_per_port=1 rx_burst=64 drain_ms=250";
        if (is_tcp) { std::cout << " server_connections=" << kClients; }
        std::cout << "\nmeasured";
        measured.print();
        std::cout.precision(10);
        std::cout << " measurement_ms=" << seconds * 1000 << " client_pkt_s=" << measured.sent / seconds
                  << " server_pkt_s=" << measured.server_received / seconds
                  << " runtime_errors=0 shutdown_errors=0\nsettled";
        counts.print();
        std::cout << " min_per_client=" << std::ranges::min(completed)
                  << " runtime_errors=0 shutdown_errors=0\n";
        if (!histogram.empty()) {
            std::cout << "rtt n=" << counts.received << " p10_us=" << percentile(10)
                      << " p50_us=" << percentile(50) << " p95_us=" << percentile(95)
                      << " p99_us=" << percentile(99) << " ge100ms=" << histogram.back() << '\n';
        }
        std::cout << "status=ok\n";
        return std::cout.good();
    }
};

struct UdpApp {
    Traffic& traffic;
    stack::ArpResolver* client_arp = nullptr;

    void request(dpdk::QueueContext& queue, uint32_t id) {
        const auto sent = stack::send_udp(queue, *client_arp, kFirstPort + id, kServerIp, kService, traffic.request(id));
        if (!sent) { traffic.error = sent.error().message(); }
    }

    void on_udp(dpdk::QueueContext& queue, dpdk::Mbuf& packet, const stack::UdpDatagram& datagram) {
        const auto& udp = datagram.udp;
        const auto data = udp.payload();
        if (client_arp) {
            if (udp.source_port() != kService || datagram.ingress.ip.source() != kServerIp) {
                traffic.error = "unexpected UDP sender";
                return;
            }
            const uint32_t id = udp.destination_port() - kFirstPort;
            if (traffic.reply(id, data)) { request(queue, id); }
            return;
        }
        const uint32_t id = udp.source_port() - kFirstPort;
        uint32_t encoded_id = 0;
        if (data.size() != sizeof(Payload) || id >= kClients) {
            traffic.error = "invalid UDP request length or port";
            return;
        }
        std::memcpy(&encoded_id, data.data() + 1, sizeof(encoded_id));
        const bool measured = data.front() == kMeasured;
        const auto body = data.subspan(traffic.histogram.empty() ? 5 : 13);
        if (encoded_id != id || (!measured && data.front() != kWarmup) ||
            !std::ranges::all_of(body, [id](std::byte b) { return b == std::byte('a' + id % 26); })) {
            traffic.error = "invalid UDP request payload";
            return;
        }
        if (measured) { ++traffic.counts.server_received; }
        const auto echo = stack::reply_udp(queue, packet, datagram);
        if (!echo) { traffic.error = echo.error().message(); }
        else if (measured) { ++traffic.counts.server_sent; }
    }
};

struct TcpApp {
    Traffic& traffic;
    bool server;
    uint32_t connected = 0;
    std::array<Payload, kClients> input{};
    std::array<size_t, kClients> used{};

    void send(tcp::TcpStack& socket, tcp::ConnectionId connection, const Payload& frame) {
        const auto sent = socket.send(connection, frame);
        if (!sent) { traffic.error = tcp::tcp_error_name(sent.error()); }
        else if (*sent != frame.size()) { traffic.error = "partial TCP frame submission"; }
    }

    void on_tcp_event(tcp::TcpStack& socket, tcp::TcpEvent event) {
        const auto connection = event.connection;
        if (event.type == tcp::TcpEventType::kError) {
            traffic.error = tcp::tcp_error_name(event.error);
        } else if (event.type == tcp::TcpEventType::kConnected) {
            ++connected;
        } else if (event.type == tcp::TcpEventType::kPeerClosed && server) {
            const auto closed = socket.shutdown_write(connection);
            if (!closed) { traffic.error = tcp::tcp_error_name(closed.error()); }
        } else if (event.type == tcp::TcpEventType::kData) {
            const uint32_t id = (server ? event.flow.remote_port : event.flow.local_port) - kFirstPort;
            const auto data = event.data.bytes();
            // Pipeline depth one bounds the stream to one unfinished frame per direction.
            if (id >= kClients || data.empty() || data.size() > input[id].size() - used[id]) {
                traffic.error = "invalid TCP frame or flow";
                return;
            }
            std::memcpy(input[id].data() + used[id], data.data(), data.size());
            used[id] += data.size();
            const auto consumed = socket.consume(connection, data.size());
            if (!consumed) {
                traffic.error = tcp::tcp_error_name(consumed.error());
                return;
            }
            if (used[id] != input[id].size()) { return; }
            used[id] = 0;
            if (!server) {
                if (traffic.reply(id, input[id])) { send(socket, connection, traffic.request(id)); }
                return;
            }
            const bool measured = input[id].front() == kMeasured;
            if (measured) { ++traffic.counts.server_received; }
            send(socket, connection, input[id]);
            if (measured && traffic.error.empty()) { ++traffic.counts.server_sent; }
        }
    }
};

template <typename Client, typename Server>
bool poll_pair(Client& client, Server& server) {
    const auto first = client.poll_once();
    const auto second = server.poll_once();
    return first.tx.pending == 0 && second.tx.pending == 0;
}

bool run_udp(Traffic& traffic, dpdk::QueueContext& client, dpdk::QueueContext& server) {
    UdpApp sender{traffic}, echo{traffic};
    stack::UdpEndpoint<UdpApp> clients, service;
    for (uint32_t i = 0; i < kClients; ++i) {
        const auto bound = clients.bind(kFirstPort + i, sender);
        if (!bound) { traffic.error = bound.error().message(); return false; }
    }
    const auto bound = service.bind(kService, echo);
    if (!bound) { traffic.error = bound.error().message(); return false; }
    const auto hz = rte_get_tsc_hz();
    stack::Ipv4Router client_router{kClientIp, kClientMac, hz, &clients};
    stack::Ipv4Router server_router{kServerIp, kServerMac, hz, &service};
    dpdk::PollLoop client_loop{client_router, client};
    dpdk::PollLoop server_loop{server_router, server};
    sender.client_arp = &client_router.arp();
    return traffic.run([&](uint32_t i) { sender.request(client, i); },
                       [&] { return poll_pair(client_loop, server_loop); });
}

bool run_tcp(Traffic& traffic, dpdk::QueueContext& client, dpdk::QueueContext& server) {
    // Deterministic secrets and a short TIME_WAIT are limited to the isolated ring pair.
    tcp::TcpConfig config{.address = kClientIp, .isn_secret = {1, 2}, .max_connections = kClients,
                          .time_wait_ms = 1, .nagle = false};
    auto cs = tcp::TcpStack::create(config);
    config.address = kServerIp;
    config.isn_secret = {3, 4};
    auto ss = tcp::TcpStack::create(config);
    if (!cs || !ss) {
        traffic.error = tcp::tcp_error_name(!cs ? cs.error() : ss.error());
        return false;
    }
    const auto listening = ss->listen({.port = kService});
    if (!listening) { traffic.error = tcp::tcp_error_name(listening.error()); return false; }
    TcpApp sender{traffic, false}, echo{traffic, true};
    const auto hz = rte_get_tsc_hz();
    auto cep = dpdk::tcp::TcpEndpoint<TcpApp>::create(client, *cs, kClientMac, sender, hz);
    auto sep = dpdk::tcp::TcpEndpoint<TcpApp>::create(server, *ss, kServerMac, echo, hz);
    if (!cep || !sep) {
        traffic.error = (!cep ? cep.error() : sep.error()).message();
        return false;
    }
    stack::Ipv4Router client_router{*cep};
    stack::Ipv4Router server_router{*sep};
    dpdk::PollLoop client_loop{client_router, client};
    dpdk::PollLoop server_loop{server_router, server};
    const auto poll = [&] { return poll_pair(client_loop, server_loop) && traffic.error.empty(); };
    std::array<tcp::ConnectionId, kClients> ids{};
    for (uint32_t i = 0; i < kClients; ++i) {
        const auto id = cs->connect(kServerIp, kService, kFirstPort + i);
        if (!id) { traffic.error = tcp::tcp_error_name(id.error()); return false; }
        ids[i] = *id;
    }
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    while (sender.connected != kClients || echo.connected != kClients) {
        if (Clock::now() >= deadline) { traffic.error = "TCP handshake timeout"; return false; }
        if (!poll()) { return false; }
    }
    if (!traffic.run([&](uint32_t i) { sender.send(*cs, ids[i], traffic.request(i)); }, poll)) {
        return false;
    }
    for (const auto id : ids) {
        const auto closed = cs->shutdown_write(id);
        if (!closed) { traffic.error = tcp::tcp_error_name(closed.error()); return false; }
    }
    const auto close_deadline = Clock::now() + std::chrono::milliseconds(250);
    while (cs->connection_count() || ss->connection_count()) {
        if (Clock::now() >= close_deadline) { traffic.error = "TCP close timeout"; return false; }
        if (!poll()) { return false; }
    }
    for (const auto* endpoint : {&*cep, &*sep}) {
        const auto& stats = endpoint->stats();
        if (stats.tx_errors || stats.bad_checksum || stats.malformed) {
            traffic.error = stats.last_tx_error ? stats.last_tx_error->message() : "invalid TCP segment";
            return false;
        }
    }
    return true;
}

int run_pair(Traffic& traffic, bool is_tcp) {
    auto pool = dpdk::Mempool::create({.capacity = 4095});
    if (!pool) { return dpdk::example::example_error(pool.error()); }
    auto rings = dpdk::example::RingPair::create();
    if (!rings) { return dpdk::example::example_error(rings.error()); }
    auto local = dpdk::Port::start({.port_id = rings->local()}, *pool);
    if (!local) { return dpdk::example::example_error(local.error()); }
    auto peer = dpdk::Port::start({.port_id = rings->peer()}, *pool);
    if (!peer) { return dpdk::example::example_error(peer.error()); }
    {
        auto client = dpdk::QueueContext::create(*local, 0, 256);
        auto server = dpdk::QueueContext::create(*peer, 0, 256);
        if (!client || !server) { return dpdk::example::example_error(!client ? client.error() : server.error()); }
        const bool ok = is_tcp ? run_tcp(traffic, *client, *server) : run_udp(traffic, *client, *server);
        for (const auto* queue : {&*client, &*server}) {
            const auto& stats = queue->stats();
            if (stats.rx_noncontiguous || stats.tx_rejected || stats.allocation_failures || queue->tx_pending()) {
                std::cerr << "queue failure on port " << queue->port_id()
                          << " noncontiguous=" << stats.rx_noncontiguous << " rejected=" << stats.tx_rejected
                          << " allocation_failures=" << stats.allocation_failures
                          << " pending=" << queue->tx_pending() << '\n';
                return 1;
            }
        }
        if (!ok) {
            std::cerr << "echo failed " << (traffic.error.empty() ? "pending TX" : traffic.error) << " sent=" << traffic.counts.sent
                      << " received=" << traffic.counts.received << '\n';
            return 1;
        }
    }
    const auto closed = local->close().and_then([&] { return peer->close(); })
        .and_then([&] { return pool->close(); });
    return closed ? 0 : dpdk::example::example_error(closed.error());
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3 || (std::string_view{argv[1]} != "tcp" && std::string_view{argv[1]} != "udp") ||
        (std::string_view{argv[2]} != "throughput" && std::string_view{argv[2]} != "latency")) {
        std::cerr << "usage: benchmark_dpdk_echo_roundtrip tcp|udp throughput|latency\n";
        return 2;
    }
    const bool is_tcp = std::string_view{argv[1]} == "tcp";
    Traffic traffic{std::string_view{argv[2]} == "latency"};
    auto eal = dpdk::Eal::init(dpdk::example::ring_eal_config());
    if (!eal) { return dpdk::example::example_error(eal.error()); }
    auto thread = dpdk::PollThread::bind();
    if (!thread) { return dpdk::example::example_error(thread.error()); }
    const auto cpu = thread->cpu();
    if (const int status = run_pair(traffic, is_tcp); status != 0) { return status; }
    const auto closed = thread->close().and_then([&] { return eal->close(); });
    if (!closed) { return dpdk::example::example_error(closed.error()); }
    return traffic.report(is_tcp, cpu) ? 0 : 1;
}
