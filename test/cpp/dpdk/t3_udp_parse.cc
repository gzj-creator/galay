#include "check.h"
#include <galay/cpp/galay-dpdk/common/binary.h>
#include <galay/cpp/galay-dpdk/protocol/udp.h>

namespace dpdk = galay::dpdk;

int main() {
    const dpdk::Ipv4Address source{192, 0, 2, 1};
    const dpdk::Ipv4Address destination{198, 51, 100, 2};
    std::array<std::byte, 11> packet{};
    packet.back() = std::byte{0x42};
    CHECK(dpdk::write_udp(packet, {0x1234, 0x5678}, source, destination, false) == packet.size());
    const auto parsed = dpdk::parse_udp(packet, source, destination, false);
    CHECK(parsed && parsed->source_port() == 0x1234 && parsed->destination_port() == 0x5678);
    CHECK(parsed->length() == 11 && parsed->payload().size() == 3 && parsed->payload().back() == packet.back());
    CHECK(dpdk::parse_udp(packet, source, source, false).error().code() == dpdk::ParseErrorCode::kBadChecksum);
    dpdk::write_be16(packet, 6, 0);
    CHECK(dpdk::parse_udp(packet, source, source, false).has_value());
    for (const uint16_t bad_length : {7, 10, 12}) {
        dpdk::write_be16(packet, 4, bad_length);
        const auto bad = dpdk::parse_udp(packet, source, destination, true);
        CHECK(!bad && bad.error().code() == dpdk::ParseErrorCode::kBadUdpLength);
    }
    return 0;
}
