#include "check.h"
#include <galay/cpp/galay-dpdk/common/binary.h>
#include <galay/cpp/galay-dpdk/common/checksum.h>
#include <galay/cpp/galay-dpdk/protocol/ipv4.h>

namespace dpdk = galay::dpdk;

int main() {
    std::array<std::byte, 68> packet{};
    auto bytes = std::span{packet};
    const dpdk::Ipv4Spec spec{.source = {192, 0, 2, 1}, .destination = {192, 0, 2, 2},
        .protocol = 17, .ttl = 37, .identification = 0x4321, .more_fragments = true,
        .fragment_offset = 7};
    CHECK(dpdk::write_ipv4(bytes.first(24), spec, false) == 24);
    const auto base = dpdk::parse_ipv4(bytes, false);
    CHECK(base && base->version() == 4 && base->header_length() == 20 && base->total_length() == 24);
    CHECK(base->source() == spec.source && base->destination() == spec.destination);
    CHECK(base->identification() == spec.identification && base->ttl() == 37 && base->protocol() == 17);
    CHECK(!base->dont_fragment() && base->more_fragments() && base->fragment_offset() == 7);
    CHECK(base->payload().size() == 4 && base->compute_checksum() == 0);
    packet[8] = std::byte{0};
    CHECK(dpdk::parse_ipv4(bytes, false).error().code() == dpdk::ParseErrorCode::kBadChecksum);
    CHECK(dpdk::parse_ipv4(bytes, true).has_value());
    packet[0] = std::byte{0x4f};
    CHECK(dpdk::parse_ipv4(bytes, true).error().code() == dpdk::ParseErrorCode::kBadIhl);
    dpdk::write_be16(bytes, 2, 61);
    dpdk::write_be16(bytes, 10, 0);
    dpdk::write_be16(bytes, 10, dpdk::internet_checksum(bytes.first(60)));
    const auto extended = dpdk::parse_ipv4(bytes, false);
    CHECK(extended && extended->header_length() == 60 && extended->payload().size() == 1);
    CHECK(dpdk::parse_ipv4(bytes.first(60), true).error().code() == dpdk::ParseErrorCode::kBadTotalLength);
    packet[0] = std::byte{0x65};
    CHECK(dpdk::parse_ipv4(bytes, true).error().code() == dpdk::ParseErrorCode::kBadVersion);
    return 0;
}
