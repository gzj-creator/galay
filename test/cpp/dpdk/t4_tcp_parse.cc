#include "check.h"
#include <galay/cpp/galay-tcp/protocol/tcp.h>


namespace net = galay::net;
namespace tcp = galay::tcp;

int main() {
    const net::Ipv4Address source{192, 0, 2, 1};
    const net::Ipv4Address destination{198, 51, 100, 2};
    std::array<std::byte, 60> wire{};
    const std::array<std::byte, 40> options{};
    const tcp::TcpSpec spec{.source_port = 0x1234, .destination_port = 80,
        .sequence = 0xf0123456, .acknowledgement = 0x87654321, .flags = {.ack = true},
        .window = 0x4000, .urgent_pointer = 3};
    CHECK(tcp::write_tcp(std::span{wire}.first(20), spec, source, destination, false) == 20);
    const auto header = tcp::parse_tcp(std::span{wire}.first(20), source, destination, false);
    CHECK(header && header->header_length() == 20 && header->options().begin() == header->options().end());
    CHECK(header->source_port() == spec.source_port && header->destination_port() == spec.destination_port);
    CHECK(header->sequence() == spec.sequence && header->acknowledgement() == spec.acknowledgement);
    CHECK(header->window() == spec.window && header->urgent_pointer() == 3 && header->flags().ack);
    auto extended_spec = spec;
    extended_spec.options = options;
    CHECK(tcp::write_tcp(wire, extended_spec, source, destination, false) == wire.size());
    CHECK(tcp::parse_tcp(wire, source, destination, false)->header_length() == 60);
    const auto beyond = tcp::parse_tcp(std::span{wire}.first(59), source, destination, true);
    CHECK(!beyond && beyond.error().code() == net::ParseErrorCode::kBadTcpDataOffset);
    wire[12] = std::byte{0x40};
    CHECK(tcp::parse_tcp(wire, source, destination, true).error().code() == net::ParseErrorCode::kBadTcpDataOffset);
    return 0;
}
