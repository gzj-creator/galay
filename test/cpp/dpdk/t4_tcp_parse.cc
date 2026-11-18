#include "check.h"
#include <galay/cpp/galay-dpdk/protocol/tcp.h>

namespace dpdk = galay::dpdk;

int main() {
    const dpdk::Ipv4Address source{192, 0, 2, 1};
    const dpdk::Ipv4Address destination{198, 51, 100, 2};
    std::array<std::byte, 60> wire{};
    const std::array<std::byte, 40> options{};
    const dpdk::TcpSpec spec{.source_port = 0x1234, .destination_port = 80,
        .sequence = 0xf0123456, .acknowledgement = 0x87654321, .flags = {.ack = true},
        .window = 0x4000, .urgent_pointer = 3};
    CHECK(dpdk::write_tcp(std::span{wire}.first(20), spec, source, destination, false) == 20);
    const auto header = dpdk::parse_tcp(std::span{wire}.first(20), source, destination, false);
    CHECK(header && header->header_length() == 20 && header->options().begin() == header->options().end());
    CHECK(header->source_port() == spec.source_port && header->destination_port() == spec.destination_port);
    CHECK(header->sequence() == spec.sequence && header->acknowledgement() == spec.acknowledgement);
    CHECK(header->window() == spec.window && header->urgent_pointer() == 3 && header->flags().ack);
    auto extended_spec = spec;
    extended_spec.options = options;
    CHECK(dpdk::write_tcp(wire, extended_spec, source, destination, false) == wire.size());
    CHECK(dpdk::parse_tcp(wire, source, destination, false)->header_length() == 60);
    const auto beyond = dpdk::parse_tcp(std::span{wire}.first(59), source, destination, true);
    CHECK(!beyond && beyond.error().code() == dpdk::ParseErrorCode::kBadTcpDataOffset);
    wire[12] = std::byte{0x40};
    CHECK(dpdk::parse_tcp(wire, source, destination, true).error().code() == dpdk::ParseErrorCode::kBadTcpDataOffset);
    return 0;
}
