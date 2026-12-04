#include "check.h"
#include <galay/cpp/galay-net/common/binary.h>
#include <galay/cpp/galay-udp/protocol/udp.h>


namespace net = galay::net;
namespace udp = galay::udp;

int main() {
    const net::Ipv4Address source{192, 0, 2, 1};
    const net::Ipv4Address destination{198, 51, 100, 2};
    std::array<std::byte, 11> packet{};
    packet.back() = std::byte{0x42};
    CHECK(udp::write_udp(packet, {0x1234, 0x5678}, source, destination, false) == packet.size());
    const auto parsed = udp::parse_udp(packet, source, destination, false);
    CHECK(parsed && parsed->source_port() == 0x1234 && parsed->destination_port() == 0x5678);
    CHECK(parsed->length() == 11 && parsed->payload().size() == 3 && parsed->payload().back() == packet.back());
    CHECK(udp::parse_udp(packet, source, source, false).error().code() == net::ParseErrorCode::kBadChecksum);
    net::write_be16(packet, 6, 0);
    CHECK(udp::parse_udp(packet, source, source, false).has_value());
    for (const uint16_t bad_length : {7, 12}) {
        net::write_be16(packet, 4, bad_length);
        const auto bad = udp::parse_udp(packet, source, destination, true);
        CHECK(!bad && bad.error().code() == net::ParseErrorCode::kBadUdpLength);
    }
    // RFC 1122 §4.1.3.6: UDP length may be smaller than enclosing IP payload (trailing padding).
    std::array<std::byte, 11> padded{};
    padded[9] = std::byte{0x42};
    padded[10] = std::byte{0xee};
    CHECK(udp::write_udp(std::span<std::byte>(padded).first(10), {0x1234, 0x5678},
                         source, destination, false) == 10);
    const auto trimmed = udp::parse_udp(padded, source, destination, false);
    CHECK(trimmed && trimmed->length() == 10 && trimmed->payload().size() == 2 &&
          trimmed->payload().back() == std::byte{0x42});
    return 0;
}
