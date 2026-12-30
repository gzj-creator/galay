#include "check.h"
#include "tcp_fixture.h"

#include <algorithm>

namespace tcp = galay::tcp;
namespace fixture = tcp::test;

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
    CHECK(client->send(link.client_id, std::span{data}.subspan(3, 3)) == 3);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 2);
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
    link.clear();
    client->advance(159);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.empty());
    client->advance(160);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 && link.from_client.segments[0].sequence == initial);
    CHECK(client->connection_info(link.client_id)->retransmission_timeout_ms == 80);
    server->advance(160);
    fixture::transfer(link.from_client, *server);
    server->advance(164);
    server->drain(link.from_server);
    fixture::transfer(link.from_server, *client);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 && link.from_client.segments[0].sequence == initial + 3);
    CHECK(client->reset(link.client_id));
    client->drain(link.from_client);
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    CHECK(server->connection_count() == 0 && !link.from_server.events.empty() &&
          link.from_server.events.back().error == tcp::TcpErrorCode::kReset);
    return 0;
}

int rto_configuration() {
    tcp::TcpConfig config{.address = fixture::kClientIp, .isn_secret = {1, 2}};
    auto client = tcp::TcpStack::create(config);
    CHECK(client);
    const auto id = client->connect(fixture::kServerIp, fixture::kServerPort, fixture::kClientPort);
    CHECK(id && client->connection_info(*id)->retransmission_timeout_ms == 1000);
    for (const auto invalid : {0u, config.initial_rto_ms + 1}) {
        config.min_rto_ms = invalid;
        const auto result = tcp::TcpStack::create(config);
        CHECK(!result && result.error() == tcp::TcpErrorCode::kInvalidConfig);
    }
    return 0;
}

int timeout_recovery(bool timestamps, size_t delivered_segments, std::optional<uint32_t> minimum_rto = {}) {
    constexpr uint64_t start = 100;
    constexpr size_t initial_segments = 10;
    auto server_config = fixture::tcp_config();
    tcp::TcpConfig client_config{.address = fixture::kClientIp, .isn_secret = server_config.isn_secret,
                                 .tlp = false, .timestamps = timestamps, .nagle = false};
    if (minimum_rto) {
        client_config.min_rto_ms = *minimum_rto;
    }
    server_config.mtu = client_config.mtu;
    server_config.timestamps = timestamps;
    server_config.delayed_ack_ms = 0;
    auto server = tcp::TcpStack::create(server_config, start);
    auto client = tcp::TcpStack::create(client_config, start);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());

    const size_t mss = timestamps ? 1448 : 1460;
    std::vector<std::byte> data(mss * (initial_segments + 1));
    for (size_t index = 0; index < data.size(); ++index) { data[index] = static_cast<std::byte>(index % 251); }
    size_t received = 0;
    const auto exchange_segments = [&] {
        fixture::transfer(link.from_client, *server);
        server->drain(link.from_server);
        for (const auto& event : link.from_server.events) {
            CHECK(event.type == tcp::TcpEventType::kData && received + event.data.size() <= data.size());
            CHECK(std::ranges::equal(event.data.bytes(), std::span{data}.subspan(received, event.data.size())));
            received += event.data.size();
        }
        link.from_server.events.clear();
        fixture::transfer(link.from_server, *client);
        return 0;
    };

    const auto initial = std::span{data}.first(mss * initial_segments);
    CHECK(client->send(link.client_id, initial) == initial.size());
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == initial_segments);
    link.from_client.segments.resize(delivered_segments);
    CHECK(exchange_segments() == 0 && received == mss * delivered_segments);

    const auto base_rto = client->connection_info(link.client_id)->retransmission_timeout_ms;
    CHECK(base_rto == minimum_rto.value_or(200));
    const auto deadline = start + base_rto;
    client->advance(deadline - 1);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.empty());
    client->advance(deadline);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 && link.from_client.segments.front().payload.size() == mss);
    CHECK(client->connection_info(link.client_id)->retransmission_timeout_ms == 2 * base_rto);
    CHECK(client->send(link.client_id, std::span{data}.last(mss)) == mss);

    for (uint64_t now = deadline; now <= deadline + initial_segments && received < data.size(); ++now) {
        client->advance(now);
        server->advance(now);
        client->drain(link.from_client);
        const auto info = client->connection_info(link.client_id);
        CHECK(info);
        size_t offset = received;
        for (const auto& segment : link.from_client.segments) {
            CHECK(segment.sequence == link.client_next + static_cast<uint32_t>(offset));
            offset += segment.payload.size();
        }
        CHECK(offset - received <= std::min(info->congestion_window, info->send_window));
        CHECK(exchange_segments() == 0);
        if (now == deadline) {
            const auto resumed = client->connection_info(link.client_id);
            CHECK(resumed && resumed->retransmission_timeout_ms == base_rto);
        }
    }
    CHECK(received == data.size());
    const auto info = client->connection_info(link.client_id);
    CHECK(info && info->send_buffered == 0);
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

int reopen_before_persist_drain() {
    auto config = fixture::tcp_config();
    config.receive_capacity = 128;
    auto server = tcp::TcpStack::create(config, 100);
    auto client = tcp::TcpStack::create(fixture::tcp_config(fixture::kClientIp), 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());
    std::array<std::byte, 129> data{};
    data.back() = std::byte{42};
    CHECK(client->send(link.client_id, data) == data.size());
    client->drain(link.from_client);
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    fixture::transfer(link.from_server, *client);
    CHECK(client->connection_info(link.client_id)->send_window == 0);
    link.clear();

    // 探测已入队、尚未发出时收到开窗 ACK，最后一字节须由普通 RTO 保护。
    client->advance(120);
    CHECK(client->has_pending_tx());
    CHECK(server->consume(link.server_id, 128));
    server->drain(link.from_server);
    fixture::transfer(link.from_server, *client);
    CHECK(client->connection_info(link.client_id)->send_window == 128);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 && link.from_client.segments[0].payload.size() == 1);
    link.clear();
    client->advance(140);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1);
    const auto& retry = link.from_client.segments.front();
    CHECK(retry.sequence == link.client_next + 128 && retry.payload.size() == 1 &&
          retry.payload.bytes().front() == data.back());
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
    return recovery() || rto_configuration() || timeout_recovery(false, 0) || timeout_recovery(true, 0) ||
           timeout_recovery(false, 5, 20) || timeout_recovery(true, 5, 20) || zero_window() ||
           reopen_before_persist_drain() || keepalive() || nagle_and_backpressure();
}
