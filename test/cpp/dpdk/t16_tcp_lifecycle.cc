#include "check.h"
#include "tcp_fixture.h"

#include <algorithm>
#include <type_traits>
#include <utility>

static_assert(!std::is_nothrow_copy_constructible_v<galay::tcp::TcpPayload>);
static_assert(!std::is_nothrow_copy_assignable_v<galay::tcp::TcpPayload>);
static_assert(!noexcept(std::declval<const galay::tcp::TcpPayload&>().slice(0)));
static_assert(std::is_nothrow_move_constructible_v<galay::tcp::TcpPayload>);

namespace tcp = galay::tcp;
namespace fixture = tcp::test;

int main() {
    auto server = tcp::TcpStack::create(fixture::tcp_config(), 100);
    auto client_config = fixture::tcp_config(fixture::kClientIp);
    client_config.max_connections = 1;
    auto client = tcp::TcpStack::create(client_config, 100);
    CHECK(server && client && !tcp::TcpStack::create({}));
    fixture::Connection link{*client, *server};
    CHECK(link.open());
    const auto client_id = link.client_id;
    const auto server_id = link.server_id;
    auto established = server->connection_info(server_id);
    CHECK(established && established->state == tcp::TcpState::kEstablished && established->sack && established->timestamps);
    CHECK(established->send_window > 65535 && established->receive_window == 262144);

    tcp::TcpSegment old{.flow = link.server_flow, .sequence = link.client_next, .acknowledgement = link.server_next,
        .flags = {.ack = true}, .timestamp = {{99, 100}}};
    const std::array bytes{std::byte{7}, std::byte{8}, std::byte{9}};
    old.payload = tcp::TcpPayload::borrow(bytes);
    server->input(old);
    server->drain(link.from_server);
    CHECK(link.from_server.events.empty() && link.from_server.segments.size() == 1);
    CHECK(link.from_server.segments[0].acknowledgement == link.client_next);
    link.clear();

    CHECK(client->send(client_id, bytes) == bytes.size());
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 && link.from_client.segments[0].timestamp.has_value());
    const auto& segment = link.from_client.segments[0];
    std::array<std::byte, 64> wire_bytes{};
    auto wire = std::span{wire_bytes}.first(tcp::segment_header_length(segment) + segment.payload.size());
    CHECK(tcp::encode_segment(wire, segment, false) == wire.size());
    const auto parsed = tcp::parse_tcp(wire, fixture::kClientIp, fixture::kServerIp, false);
    CHECK(parsed && parsed->timestamp() == segment.timestamp && std::ranges::equal(parsed->payload(), bytes));
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    CHECK(link.from_server.segments.empty() && link.from_server.events.size() == 1);
    CHECK(link.from_server.events[0].type == tcp::TcpEventType::kData &&
          std::ranges::equal(link.from_server.events[0].data.bytes(), bytes));
    CHECK(!server->consume(server_id, bytes.size() + 1));
    CHECK(server->consume(server_id, bytes.size()));
    server->advance(103);
    server->drain(link.from_server);
    CHECK(link.from_server.segments.empty());
    server->advance(104);
    server->drain(link.from_server);
    CHECK(link.from_server.segments.size() == 1 && link.from_server.segments[0].acknowledgement == link.client_next + bytes.size());
    fixture::transfer(link.from_server, *client);
    client->drain(link.from_client);
    CHECK(link.from_client.events.size() == 1 && link.from_client.events[0].type == tcp::TcpEventType::kWritable);
    link.clear();

    tcp::TcpSegment challenge{.flow = link.server_flow,
        .sequence = link.client_next + static_cast<uint32_t>(bytes.size()) + 1, .flags = {.rst = true}};
    server->input(challenge);
    server->drain(link.from_server);
    CHECK(server->connection_count() == 1 && link.from_server.segments.size() == 1 && link.from_server.segments[0].flags.ack);
    link.clear();

    CHECK(client->shutdown_write(client_id) && !client->send(client_id, bytes));
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 && link.from_client.segments[0].flags.fin);
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    CHECK(link.from_server.events.size() == 1 && link.from_server.events[0].type == tcp::TcpEventType::kPeerClosed);
    CHECK(server->connection_info(server_id)->state == tcp::TcpState::kCloseWait);
    fixture::transfer(link.from_server, *client);
    CHECK(client->connection_info(client_id)->state == tcp::TcpState::kFinWait2);

    CHECK(server->send(server_id, bytes) == bytes.size());
    CHECK(server->shutdown_write(server_id));
    server->drain(link.from_server);
    CHECK(link.from_server.segments.size() == 2 && link.from_server.segments[1].flags.fin);
    const auto fin = link.from_server.segments[1];
    fixture::transfer(link.from_server, *client);
    client->drain(link.from_client);
    CHECK(client->connection_info(client_id)->state == tcp::TcpState::kTimeWait);
    CHECK(link.from_client.events.size() == 2 && link.from_client.events[0].type == tcp::TcpEventType::kData);
    CHECK(link.from_client.events[1].type == tcp::TcpEventType::kPeerClosed);
    fixture::transfer(link.from_client, *server);
    CHECK(server->connection_count() == 0);
    CHECK(!client->connect(fixture::kServerIp, fixture::kServerPort, fixture::kClientPort));
    client->advance(120);
    client->input(fixture::flip(fin));
    client->advance(159);
    CHECK(client->connection_count() == 1);

    client->drain(link.from_client);
    server->drain(link.from_server);
    link.clear();
    server->advance(159);
    CHECK(server->unlisten(fixture::kServerPort) && link.open(fixture::kClientPort + 1));
    const auto blocked = client->connect(fixture::kServerIp, fixture::kServerPort, fixture::kClientPort + 2);
    CHECK(!blocked && blocked.error() == tcp::TcpErrorCode::kCapacity);
    CHECK(client->shutdown_write(link.client_id));
    client->drain(link.from_client);
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    fixture::transfer(link.from_server, *client);
    CHECK(server->shutdown_write(link.server_id));
    server->drain(link.from_server);
    fixture::transfer(link.from_server, *client);
    client->drain(link.from_client);
    CHECK(client->connection_count() == 1 && !client->connection_info(client_id));
    CHECK(client->connection_info(link.client_id)->state == tcp::TcpState::kTimeWait);
    CHECK(std::ranges::any_of(link.from_client.events, [&](const auto& event) {
        return event.connection == client_id && event.type == tcp::TcpEventType::kClosed;
    }));
    client->advance(198);
    CHECK(client->connection_count() == 1);
    client->advance(199);
    CHECK(client->connection_count() == 0 && !client->connection_info(link.client_id));

    auto half_open_cfg = fixture::tcp_config();
    half_open_cfg.syn_cookies = false;
    auto half_open = tcp::TcpStack::create(half_open_cfg);
    CHECK(half_open && half_open->listen({.port = fixture::kServerPort, .backlog = 1}));
    tcp::TcpSegment syn{.flow = link.server_flow, .sequence = 123, .flags = {.syn = true}};
    half_open->input(syn);
    ++syn.flow.remote_port;
    half_open->input(syn);
    CHECK(half_open->connection_count() == 1);
    half_open->advance(139);
    CHECK(half_open->connection_count() == 1);
    half_open->advance(140);
    CHECK(half_open->connection_count() == 0);
    half_open->input(syn);
    CHECK(half_open->connection_count() == 1);
    return 0;
}
