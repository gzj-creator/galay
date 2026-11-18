#include "check.h"
#include <galay/cpp/galay-dpdk/common/binary.h>
#include <galay/cpp/galay-dpdk/stack/arp.h>
#include <galay/cpp/galay-dpdk/stack/icmp.h>

namespace dpdk = galay::dpdk;
namespace stack = dpdk::stack;

int main() {
    constexpr dpdk::Ipv4Address local_ip{192, 0, 2, 1};
    constexpr dpdk::Ipv4Address peer_ip{192, 0, 2, 2};
    constexpr dpdk::MacAddress peer_mac{2, 0, 0, 0, 0, 2};
    std::array<std::byte, 32> wire{};
    CHECK(stack::write_arp(wire, {stack::ArpOperation::kRequest, peer_mac, peer_ip, {}, local_ip}) == 28);
    const auto request = stack::parse_arp(wire);
    CHECK(request && request->sender_mac == peer_mac && request->target_ip == local_ip && request->target_mac == dpdk::MacAddress{});
    CHECK(!stack::parse_arp(std::span{wire}.first(27)));
    wire[4] = std::byte{7};
    const auto invalid = stack::parse_arp(wire);
    CHECK(!invalid && invalid.error().code() == dpdk::ParseErrorCode::kBadArpHeader);

    stack::ArpTable table{10, 1};
    CHECK(table.learn(peer_ip, peer_mac, 7));
    CHECK(table.lookup(peer_ip, 16) == peer_mac && !table.lookup(peer_ip, 17));
    CHECK(!table.learn(peer_ip, {}, 18));
    CHECK(!table.learn({}, peer_mac, 18));
    CHECK(!table.learn(peer_ip, {1, 0, 0, 0, 0, 0}, 18));
    CHECK(table.learn(peer_ip, peer_mac, 19));
    CHECK(table.learn(local_ip, {2, 0, 0, 0, 0, 1}, 20) && !table.lookup(peer_ip, 20));

    auto icmp = std::span{wire}.first(11);
    icmp[10] = std::byte{0xab};
    CHECK(stack::write_icmp_echo(icmp, stack::IcmpEchoType::kRequest, 703, 4) == 11);
    const auto echo = stack::parse_icmp_echo(icmp);
    CHECK(echo && echo->type == stack::IcmpEchoType::kRequest && echo->identifier == 703 && echo->sequence == 4);
    CHECK(echo->payload.size() == 3 && echo->payload.back() == std::byte{0xab});
    CHECK(stack::write_icmp_echo(icmp, stack::IcmpEchoType::kReply, echo->identifier, echo->sequence) == 11);
    CHECK(icmp[0] == std::byte{} && stack::parse_icmp_echo(icmp));
    icmp[10] = std::byte{0xba};
    const auto bad_checksum = stack::parse_icmp_echo(icmp);
    CHECK(!bad_checksum && bad_checksum.error().code() == dpdk::ParseErrorCode::kBadChecksum);
    return 0;
}
