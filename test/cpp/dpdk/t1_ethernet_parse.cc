#include "check.h"
#include <galay/cpp/galay-net/protocol/ethernet.h>


namespace net = galay::net;

int main() {
    std::array<std::byte, 17> frame{};
    const net::MacAddress destination{1, 2, 3, 4, 5, 6};
    const net::MacAddress source{7, 8, 9, 10, 11, 12};
    CHECK(net::write_ethernet(frame, destination, source, net::kEtherTypeIpv4) == 14);
    const auto parsed = net::parse_ethernet(frame);
    CHECK(parsed && parsed->destination() == destination && parsed->source() == source);
    CHECK(parsed->ether_type() == net::kEtherTypeIpv4);
    CHECK(parsed->payload().size() == 3 && parsed->payload().data() == frame.data() + 14);
    CHECK(net::parse_ethernet(std::span{frame}.first(14))->payload().empty());
    const auto truncated = net::parse_ethernet(std::span{frame}.first(13));
    CHECK(!truncated && truncated.error().code() == net::ParseErrorCode::kTruncated);
    frame[12] = std::byte{0x81};
    const auto vlan = net::parse_ethernet(frame);
    CHECK(!vlan && vlan.error().code() == net::ParseErrorCode::kUnsupportedEtherType);
    const auto short_write = net::write_ethernet(std::span{frame}.first(13), destination, source, net::kEtherTypeIpv4);
    CHECK(!short_write && short_write.error().code() == net::ParseErrorCode::kTruncated);
    CHECK(short_write.error().detail() == 13);
    return 0;
}
