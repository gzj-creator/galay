#ifndef GALAY_TCP_TEST_TCP_FIXTURE_H
#define GALAY_TCP_TEST_TCP_FIXTURE_H

#include <galay/cpp/galay-tcp/stack/stack.h>

namespace galay::tcp::test {

inline constexpr net::Ipv4Address kClientIp{192, 0, 2, 31};
inline constexpr net::Ipv4Address kServerIp{192, 0, 2, 32};
inline constexpr uint16_t kClientPort = 60221;
inline constexpr uint16_t kServerPort = 8080;

inline tcp::TcpConfig tcp_config(net::Ipv4Address ip = kServerIp) {
    return {.address = ip, .isn_secret = {0x750053d17083640c, 0x6699ca6bd373acd4},
            .mtu = 576, .initial_rto_ms = 20, .min_rto_ms = 20, .delayed_ack_ms = 4,
            .time_wait_ms = 40, .fin_wait_ms = 100, .tlp = false, .nagle = false};
}

struct Sink {
    std::vector<tcp::TcpSegment> segments;
    std::vector<tcp::TcpEvent> events;
    size_t accept_limit = std::numeric_limits<size_t>::max();

    bool on_segment(const tcp::TcpSegment& segment) {
        if (segments.size() >= accept_limit) {
            return false;
        }
        segments.push_back(segment);
        return true;
    }

    void on_event(tcp::TcpEvent event) { events.push_back(std::move(event)); }
};

inline tcp::TcpSegment flip(tcp::TcpSegment segment) {
    std::swap(segment.flow.local_address, segment.flow.remote_address);
    std::swap(segment.flow.local_port, segment.flow.remote_port);
    return segment;
}

inline void transfer(Sink& source, tcp::TcpStack& destination) {
    for (auto& segment : source.segments) {
        destination.input(flip(std::move(segment)));
    }
    source.segments.clear();
}

class Connection {
public:
    Connection(tcp::TcpStack& client_stack, tcp::TcpStack& server_stack) : client(client_stack), server(server_stack) {}

    bool open(uint16_t local_port = kClientPort) {
        if (!server.listen({.port = kServerPort})) {
            return false;
        }
        const auto connected = client.connect(kServerIp, kServerPort, local_port);
        if (!connected) {
            return false;
        }
        client_id = *connected;
        client.drain(from_client);
        if (from_client.segments.size() != 1 || !from_client.segments[0].flags.syn || from_client.segments[0].flags.ack) {
            return false;
        }
        client_next = from_client.segments[0].sequence + 1;
        transfer(from_client, server);
        server.drain(from_server);
        if (from_server.segments.size() != 1 || !from_server.segments[0].flags.syn || !from_server.segments[0].flags.ack ||
            from_server.segments[0].acknowledgement != client_next) {
            return false;
        }
        server_next = from_server.segments[0].sequence + 1;
        transfer(from_server, client);
        client.drain(from_client);
        if (from_client.segments.size() != 1 || !from_client.segments[0].flags.ack || from_client.events.size() != 1 ||
            from_client.events[0].type != tcp::TcpEventType::kConnected) {
            return false;
        }
        transfer(from_client, server);
        server.drain(from_server);
        if (from_server.events.size() != 1 || from_server.events[0].type != tcp::TcpEventType::kConnected) {
            return false;
        }
        server_id = from_server.events[0].connection;
        server_flow = from_server.events[0].flow;
        clear();
        return true;
    }

    void clear() {
        from_client.events.clear();
        from_client.segments.clear();
        from_server.events.clear();
        from_server.segments.clear();
    }

    tcp::TcpStack& client;
    tcp::TcpStack& server;
    Sink from_client;
    Sink from_server;
    tcp::ConnectionId client_id{};
    tcp::ConnectionId server_id{};
    tcp::TcpFlow server_flow{};
    uint32_t client_next = 0;
    uint32_t server_next = 0;
};

} // namespace galay::tcp::test

#endif
