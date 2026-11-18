#include "check.h"
#include <galay/cpp/galay-dpdk/protocol/ethernet.h>
#include <galay/cpp/galay-dpdk/protocol/tcp.h>
#include <galay/cpp/galay-dpdk/protocol/udp.h>

#include <random>

namespace dpdk = galay::dpdk;

int main() {
    const dpdk::Ipv4Spec ip{.source = {10, 0, 0, 1}, .destination = {10, 0, 0, 2}, .protocol = 6};
    const dpdk::MacAddress mac{};
    std::array<std::byte, 128> storage{};
    auto frame = std::span{storage};
    auto packet = frame.subspan(14);
    auto tcp = packet.subspan(20);
    CHECK(dpdk::write_tcp(tcp, {}, ip.source, ip.destination, false) == tcp.size());
    CHECK(dpdk::write_ipv4(packet, ip, false) == packet.size());
    CHECK(dpdk::write_ethernet(frame, mac, mac, dpdk::kEtherTypeIpv4) == 14);
    for (size_t length = 0; length < tcp.size(); ++length) {
        CHECK(!dpdk::parse_tcp(tcp.first(length), ip.source, ip.destination, false));
    }
    for (size_t length = 0; length < packet.size(); ++length) {
        CHECK(!dpdk::parse_ipv4(packet.first(length), false));
    }
    for (size_t length = 0; length < 14; ++length) {
        CHECK(!dpdk::parse_ethernet(frame.first(length)));
    }
    CHECK(dpdk::write_udp(tcp, {1, 2}, ip.source, ip.destination, false) == tcp.size());
    for (size_t length = 0; length < tcp.size(); ++length) {
        CHECK(!dpdk::parse_udp(tcp.first(length), ip.source, ip.destination, false));
    }
    std::mt19937 random{1234567};
    for (size_t attempt = 0; attempt < 10000; ++attempt) {
        for (auto& byte : storage) {
            byte = static_cast<std::byte>(random() & 255);
        }
        const auto bytes = frame.first(random() % (storage.size() + 1));
        const auto l2 = dpdk::parse_ethernet(bytes);
        CHECK(!l2 || l2->payload().size() + 14 == bytes.size());
        const auto l3 = dpdk::parse_ipv4(bytes, true);
        CHECK(!l3 || l3->payload().size() + l3->header_length() <= bytes.size());
        const auto udp = dpdk::parse_udp(bytes, ip.source, ip.destination, true);
        CHECK(!udp || udp->payload().size() + 8 == bytes.size());
        const auto segment = dpdk::parse_tcp(bytes, ip.source, ip.destination, true);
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
