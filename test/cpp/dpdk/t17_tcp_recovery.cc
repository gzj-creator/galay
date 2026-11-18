#include "check.h"
#include "tcp_fixture.h"

#include <algorithm>

namespace dpdk = galay::dpdk;
namespace tcp = dpdk::tcp;
namespace fixture = dpdk::test;

int recovery() {
    auto server_config = fixture::tcp_config();
    auto client_config = fixture::tcp_config(fixture::kClientIp);
    server_config.timestamps = client_config.timestamps = false;
    auto server = tcp::TcpStack::create(server_config, 100);
    auto client = tcp::TcpStack::create(client_config, 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());
    constexpr size_t mss = 536;
    std::array<std::byte, mss * 4> data{};
    for (size_t index = 0; index < data.size(); ++index) { data[index] = static_cast<std::byte>(index % 251); }
    CHECK(client->send(link.client_id, data) == data.size());
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 4);
    const auto originals = std::exchange(link.from_client.segments, {});
    for (const size_t index : {3, 1, 2}) {
        server->input(fixture::flip(originals[index]));
        server->drain(link.from_server);
        CHECK(link.from_server.events.empty() && link.from_server.segments.size() == 1);
        const auto& ack = link.from_server.segments[0];
        CHECK(ack.acknowledgement == link.client_next && ack.sack_count >= 1);
        CHECK(ack.sack[0].first <= originals[index].sequence && ack.sack[0].second >= originals[index].sequence + mss);
        fixture::transfer(link.from_server, *client);
    }
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 && link.from_client.segments[0].sequence == originals[0].sequence);
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    CHECK(link.from_server.events.size() == 4 && link.from_server.segments.size() == 1);
    size_t offset = 0;
    for (const auto& event : link.from_server.events) {
        CHECK(event.type == tcp::TcpEventType::kData && std::ranges::equal(event.data.bytes(), std::span{data}.subspan(offset, mss)));
        offset += mss;
    }
    CHECK(offset == data.size() && server->consume(link.server_id, data.size()));
    fixture::transfer(link.from_server, *client);
    CHECK(client->connection_info(link.client_id)->send_buffered == 0);
    link.clear();

    CHECK(client->send(link.client_id, std::span{data}.first(3)) == 3);
    client->drain(link.from_client);
    const auto initial = link.from_client.segments[0].sequence;
    link.clear();
    client->advance(119);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.empty());
    client->advance(120);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 && link.from_client.segments[0].sequence == initial);
    CHECK(client->connection_info(link.client_id)->retransmission_timeout_ms == 40);
    CHECK(client->connection_info(link.client_id)->congestion_window == mss);
    CHECK(client->reset(link.client_id));
    client->drain(link.from_client);
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    CHECK(server->connection_count() == 0 && !link.from_server.events.empty() &&
          link.from_server.events.back().error == tcp::TcpErrorCode::kReset);
    return 0;
}

int zero_window() {
    auto config = fixture::tcp_config();
    config.receive_capacity = 128;
    auto server = tcp::TcpStack::create(config, 100);
    auto client = tcp::TcpStack::create(fixture::tcp_config(fixture::kClientIp), 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());
    std::array<std::byte, 256> data{};
    data[129] = std::byte{42};
    CHECK(client->send(link.client_id, data) == data.size());
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 && link.from_client.segments[0].payload.size() == 128);
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    CHECK(link.from_server.segments.size() == 1 && link.from_server.segments[0].window == 0);
    CHECK(link.from_server.events.size() == 1 && link.from_server.events[0].data.size() == 128);
    fixture::transfer(link.from_server, *client);
    CHECK(client->connection_info(link.client_id)->send_window == 0);
    link.clear();
    client->advance(120);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 && link.from_client.segments[0].payload.size() == 1);
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    CHECK(link.from_server.events.empty() && link.from_server.segments.size() == 1 && link.from_server.segments[0].window == 0);
    CHECK(server->consume(link.server_id, 128));
    server->drain(link.from_server);
    CHECK(link.from_server.segments.size() == 2 && link.from_server.segments.back().window == 128);
    fixture::transfer(link.from_server, *client);
    CHECK(client->connection_info(link.client_id)->send_window == 128);
    client->drain(link.from_client);
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    size_t offset = 128;
    for (const auto& event : link.from_server.events) {
        CHECK(std::ranges::equal(event.data.bytes(), std::span{data}.subspan(offset, event.data.size())));
        offset += event.data.size();
    }
    CHECK(offset == data.size());
    return 0;
}

int keepalive() {
    auto config = fixture::tcp_config(fixture::kClientIp);
    config.keepalive_idle_ms = 30;
    config.keepalive_interval_ms = 10;
    config.keepalive_probes = 2;
    auto client = tcp::TcpStack::create(config, 100);
    auto server = tcp::TcpStack::create(fixture::tcp_config(), 100);
    CHECK(client && server);
    fixture::Connection link{*client, *server};
    CHECK(link.open());
    for (const uint64_t time : {130, 140}) {
        client->advance(time);
        client->drain(link.from_client);
        CHECK(link.from_client.segments.size() == 1 && link.from_client.segments[0].sequence == link.client_next - 1);
        CHECK(link.from_client.events.empty());
        link.clear();
    }
    client->advance(150);
    client->drain(link.from_client);
    CHECK(client->connection_count() == 0 && link.from_client.events.size() == 1);
    CHECK(link.from_client.events[0].type == tcp::TcpEventType::kError &&
          link.from_client.events[0].error == tcp::TcpErrorCode::kTimedOut);
    return 0;
}

int nagle_and_backpressure() {
    auto config = fixture::tcp_config(fixture::kClientIp);
    config.nagle = true;
    config.send_capacity = 4;
    auto client = tcp::TcpStack::create(config, 100);
    auto server = tcp::TcpStack::create(fixture::tcp_config(), 100);
    CHECK(client && server);
    fixture::Connection link{*client, *server};
    CHECK(link.open());

    const std::array data{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
    CHECK(client->send(link.client_id, std::span{data}.first(1)) == 1);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 && link.from_client.segments[0].payload.size() == 1);
    fixture::transfer(link.from_client, *server);

    CHECK(client->send(link.client_id, data) == 3);
    const auto full = client->send(link.client_id, data);
    CHECK(!full && full.error() == tcp::TcpErrorCode::kWouldBlock);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.empty());

    server->advance(104);
    server->drain(link.from_server);
    CHECK(link.from_server.segments.size() == 1);
    fixture::transfer(link.from_server, *client);
    client->drain(link.from_client);
    CHECK(link.from_client.events.size() == 1 && link.from_client.events[0].type == tcp::TcpEventType::kWritable);
    CHECK(link.from_client.segments.size() == 1 &&
          std::ranges::equal(link.from_client.segments[0].payload.bytes(), std::span{data}.first(3)));
    return 0;
}

int main() {
    return recovery() || zero_window() || keepalive() || nagle_and_backpressure();
}
