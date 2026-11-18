#include "check.h"
#include <galay/cpp/galay-dpdk/common/binary.h>
#include <galay/cpp/galay-dpdk/common/checksum.h>
#include <galay/cpp/galay-dpdk/protocol/ethernet.h>
#include <galay/cpp/galay-dpdk/protocol/tcp.h>
#include <galay/cpp/galay-dpdk/protocol/udp.h>

namespace dpdk = galay::dpdk;

int main() {
    constexpr size_t ethernet_size = dpdk::EthernetView::kHeaderLength;
    const dpdk::MacAddress local{2, 0, 0, 0, 0, 1};
    const dpdk::MacAddress peer{2, 0, 0, 0, 0, 2};
    dpdk::Ipv4Spec ip_spec{.source = {10, 0, 0, 1}, .destination = {10, 0, 0, 2},
                           .protocol = 17, .dont_fragment = true};
    for (const bool offload : {false, true}) {
        std::array<std::byte, ethernet_size + 20 + 8 + 5> frame{};
        frame.back() = std::byte{0x7c};
        auto ip = std::span{frame}.subspan(ethernet_size);
        auto udp = ip.subspan(20);
        CHECK(dpdk::write_udp(udp, {101, 202}, ip_spec.source, ip_spec.destination, offload) == udp.size());
        CHECK(dpdk::write_ipv4(ip, ip_spec, offload) == ip.size());
        CHECK(dpdk::write_ethernet(frame, peer, local, dpdk::kEtherTypeIpv4) == ethernet_size);
        const auto ethernet = dpdk::parse_ethernet(frame);
        CHECK(ethernet && ethernet->source() == local && ethernet->destination() == peer);
        const auto network = dpdk::parse_ipv4(ethernet->payload(), offload);
        CHECK(network && network->dont_fragment() && network->source() == ip_spec.source);
        const auto transport = dpdk::parse_udp(network->payload(), network->source(), network->destination(), offload);
        CHECK(transport && transport->source_port() == 101 && transport->destination_port() == 202);
        CHECK(transport->payload().size() == 5 && transport->payload().back() == frame.back());
        std::array<std::byte, 21> tcp{};
        tcp.back() = std::byte{0x12};
        CHECK(dpdk::write_tcp(tcp, {.source_port = 303, .destination_port = 404, .sequence = 50,
                                    .flags = {.psh = true, .ack = true}},
                              ip_spec.source, ip_spec.destination, offload) == tcp.size());
        const auto segment = dpdk::parse_tcp(tcp, ip_spec.source, ip_spec.destination, offload);
        CHECK(segment && segment->sequence() == 50 && segment->flags().psh && segment->payload().size() == 1);
        if (offload) {
            CHECK(dpdk::read_be16(ip, 10) == 0);
            CHECK(dpdk::read_be16(udp, 6) == 0x1421);
            CHECK(dpdk::read_be16(tcp, 16) == 0x141e);
        }
    }
    return 0;
}
