#include "check.h"
#include <galay/cpp/galay-net/common/binary.h>
#include <galay/cpp/galay-net/common/checksum.h>
#include <galay/cpp/galay-arp/protocol/arp.h>
#include <galay/cpp/galay-net/protocol/icmp.h>

namespace net = galay::net;
namespace arp = galay::arp;

int main() {
    constexpr net::Ipv4Address local_ip{192, 0, 2, 1};
    constexpr net::Ipv4Address peer_ip{192, 0, 2, 2};
    constexpr net::MacAddress peer_mac{2, 0, 0, 0, 0, 2};
    std::array<std::byte, 32> wire{};
    CHECK(arp::write_arp(wire, {arp::ArpOperation::kRequest, peer_mac, peer_ip, {}, local_ip}) == 28);
    const auto request = arp::parse_arp(wire);
    CHECK(request && request->sender_mac == peer_mac && request->target_ip == local_ip && request->target_mac == net::MacAddress{});
    CHECK(!arp::parse_arp(std::span{wire}.first(27)));
    wire[4] = std::byte{7};
    const auto invalid = arp::parse_arp(wire);
    CHECK(!invalid && invalid.error().code() == net::ParseErrorCode::kBadArpHeader);

    arp::ArpTable table{10, 1};
    CHECK(table.learn(peer_ip, peer_mac, 7));
    CHECK(table.lookup(peer_ip, 16) == peer_mac && !table.lookup(peer_ip, 17));
    CHECK(!table.learn(peer_ip, {}, 18));
    CHECK(!table.learn({}, peer_mac, 18));
    CHECK(!table.learn(peer_ip, {1, 0, 0, 0, 0, 0}, 18));
    CHECK(table.learn(peer_ip, peer_mac, 19));
    CHECK(table.learn(local_ip, {2, 0, 0, 0, 0, 1}, 20) && !table.lookup(peer_ip, 20));

    auto icmp = std::span{wire}.first(11);
    icmp[10] = std::byte{0xab};
    CHECK(net::write_icmp_echo(icmp, net::IcmpEchoType::kRequest, 703, 4) == 11);
    const auto echo = net::parse_icmp_echo(icmp);
    CHECK(echo && echo->type == net::IcmpEchoType::kRequest && echo->identifier == 703 && echo->sequence == 4);
    CHECK(echo->payload.size() == 3 && echo->payload.back() == std::byte{0xab});
    CHECK(net::write_icmp_echo(icmp, net::IcmpEchoType::kReply, echo->identifier, echo->sequence) == 11);
    CHECK(icmp[0] == std::byte{} && net::parse_icmp_echo(icmp));
    icmp[10] = std::byte{0xba};
    const auto bad_checksum = net::parse_icmp_echo(icmp);
    CHECK(!bad_checksum && bad_checksum.error().code() == net::ParseErrorCode::kBadChecksum);

    std::array<std::byte, 40> unreachable{};
    unreachable[0] = std::byte{3};
    auto quoted = std::span{unreachable}.subspan(net::IcmpDestUnreachable::kHeaderLength);
    const auto parse_quote = [&](size_t length) {
        auto message = std::span{unreachable}.first(net::IcmpDestUnreachable::kHeaderLength + length);
        net::write_be16(message, 2, 0);
        net::write_be16(message, 2, net::internet_checksum(message));
        return net::parse_icmp_dest_unreachable(message);
    };
    CHECK(!parse_quote(0));
    CHECK(net::write_ipv4_header(quoted, 1500, {}, false) == 20);
    CHECK(!parse_quote(19) && !parse_quote(27));
    CHECK(parse_quote(28));
    quoted[0] = std::byte{0x46};
    net::write_be16(quoted, 10, 0);
    net::write_be16(quoted, 10, net::internet_checksum(quoted.first(24)));
    CHECK(!parse_quote(23) && !parse_quote(31));
    const auto with_options = parse_quote(32);
    CHECK(with_options && with_options->quoted.data() == quoted.data() && with_options->quoted.size() == 32);
    net::write_be16(quoted, 2, 23);
    CHECK(!parse_quote(32));
    CHECK(net::write_ipv4_header(quoted, 23, {}, false) == 20);
    CHECK(!parse_quote(22) && parse_quote(23));
    quoted[0] = std::byte{0x44};
    CHECK(!parse_quote(23));
    quoted[0] = std::byte{0x65};
    CHECK(!parse_quote(23));
    return 0;
}
