#include "check.h"
#include <galay/cpp/galay-dpdk/protocol/ethernet.h>

namespace dpdk = galay::dpdk;

int main() {
    std::array<std::byte, 17> frame{};
    const dpdk::MacAddress destination{1, 2, 3, 4, 5, 6};
    const dpdk::MacAddress source{7, 8, 9, 10, 11, 12};
    CHECK(dpdk::write_ethernet(frame, destination, source, dpdk::kEtherTypeIpv4) == 14);
    const auto parsed = dpdk::parse_ethernet(frame);
    CHECK(parsed && parsed->destination() == destination && parsed->source() == source);
    CHECK(parsed->ether_type() == dpdk::kEtherTypeIpv4);
    CHECK(parsed->payload().size() == 3 && parsed->payload().data() == frame.data() + 14);
    CHECK(dpdk::parse_ethernet(std::span{frame}.first(14))->payload().empty());
    const auto truncated = dpdk::parse_ethernet(std::span{frame}.first(13));
    CHECK(!truncated && truncated.error().code() == dpdk::ParseErrorCode::kTruncated);
    frame[12] = std::byte{0x81};
    const auto vlan = dpdk::parse_ethernet(frame);
    CHECK(!vlan && vlan.error().code() == dpdk::ParseErrorCode::kUnsupportedEtherType);
    const auto short_write = dpdk::write_ethernet(std::span{frame}.first(13), destination, source, dpdk::kEtherTypeIpv4);
    CHECK(!short_write && short_write.error().code() == dpdk::ParseErrorCode::kTruncated);
    CHECK(short_write.error().detail() == 13);
    return 0;
}
