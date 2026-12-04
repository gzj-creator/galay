#include "check.h"
#include <galay/cpp/galay-net/protocol/ethernet.h>
#include <galay/cpp/galay-tcp/protocol/tcp.h>
#include <galay/cpp/galay-udp/protocol/udp.h>

#include <random>


namespace net = galay::net;
namespace tcp = galay::tcp;
namespace udp = galay::udp;

int main() {
    const net::Ipv4Spec ip{.source = {10, 0, 0, 1}, .destination = {10, 0, 0, 2}, .protocol = 6};
    const net::MacAddress mac{};
    std::array<std::byte, 128> storage{};
    auto frame = std::span{storage};
    auto packet = frame.subspan(14);
    auto tcp = packet.subspan(20);
    CHECK(tcp::write_tcp(tcp, {}, ip.source, ip.destination, false) == tcp.size());
    CHECK(net::write_ipv4(packet, ip, false) == packet.size());
    CHECK(net::write_ethernet(frame, mac, mac, net::kEtherTypeIpv4) == 14);
    for (size_t length = 0; length < tcp.size(); ++length) {
        CHECK(!tcp::parse_tcp(tcp.first(length), ip.source, ip.destination, false));
    }
    for (size_t length = 0; length < packet.size(); ++length) {
        CHECK(!net::parse_ipv4(packet.first(length), false));
    }
    for (size_t length = 0; length < 14; ++length) {
        CHECK(!net::parse_ethernet(frame.first(length)));
    }
    CHECK(udp::write_udp(tcp, {1, 2}, ip.source, ip.destination, false) == tcp.size());
    for (size_t length = 0; length < tcp.size(); ++length) {
        CHECK(!udp::parse_udp(tcp.first(length), ip.source, ip.destination, false));
    }
    std::mt19937 random{1234567};
    for (size_t attempt = 0; attempt < 10000; ++attempt) {
        for (auto& byte : storage) {
            byte = static_cast<std::byte>(random() & 255);
        }
        const auto bytes = frame.first(random() % (storage.size() + 1));
        const auto l2 = net::parse_ethernet(bytes);
        CHECK(!l2 || l2->payload().size() + 14 == bytes.size());
        const auto l3 = net::parse_ipv4(bytes, true);
        CHECK(!l3 || l3->payload().size() + l3->header_length() <= bytes.size());
        const auto udp = udp::parse_udp(bytes, ip.source, ip.destination, true);
        CHECK(!udp || (udp->length() == udp->payload().size() + 8 && udp->length() <= bytes.size()));
        const auto segment = tcp::parse_tcp(bytes, ip.source, ip.destination, true);
        if (segment) {
            CHECK(segment->payload().size() + segment->header_length() == bytes.size());
            for (const auto option : segment->options()) {
                CHECK(option.data.size() <= 38);
            }
            std::array<std::pair<uint32_t, uint32_t>, 4> blocks{};
            CHECK(segment->sack_blocks(blocks) <= blocks.size());
        }
    }
    return 0;
}
