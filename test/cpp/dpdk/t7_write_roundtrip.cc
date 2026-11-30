#include "check.h"
#include <galay/cpp/galay-net/common/binary.h>
#include <galay/cpp/galay-net/common/checksum.h>
#include <galay/cpp/galay-net/protocol/ethernet.h>
#include <galay/cpp/galay-tcp/protocol/tcp.h>
#include <galay/cpp/galay-udp/protocol/udp.h>


namespace net = galay::net;
namespace tcp = galay::tcp;
namespace udp = galay::udp;

int main() {
    constexpr size_t ethernet_size = net::EthernetView::kHeaderLength;
    const net::MacAddress local{2, 0, 0, 0, 0, 1};
    const net::MacAddress peer{2, 0, 0, 0, 0, 2};
    net::Ipv4Spec ip_spec{.source = {10, 0, 0, 1}, .destination = {10, 0, 0, 2},
                           .protocol = 17, .dont_fragment = true};
    for (const bool offload : {false, true}) {
        std::array<std::byte, ethernet_size + 20 + 8 + 5> frame{};
        frame.back() = std::byte{0x7c};
        auto ip = std::span{frame}.subspan(ethernet_size);
        auto udp = ip.subspan(20);
        CHECK(udp::write_udp(udp, {101, 202}, ip_spec.source, ip_spec.destination, offload) == udp.size());
        CHECK(net::write_ipv4(ip, ip_spec, offload) == ip.size());
        CHECK(net::write_ethernet(frame, peer, local, net::kEtherTypeIpv4) == ethernet_size);
        const auto ethernet = net::parse_ethernet(frame);
        CHECK(ethernet && ethernet->source() == local && ethernet->destination() == peer);
        const auto network = net::parse_ipv4(ethernet->payload(), offload);
        CHECK(network && network->dont_fragment() && network->source() == ip_spec.source);
        const auto transport = udp::parse_udp(network->payload(), network->source(), network->destination(), offload);
        CHECK(transport && transport->source_port() == 101 && transport->destination_port() == 202);
        CHECK(transport->payload().size() == 5 && transport->payload().back() == frame.back());
        std::array<std::byte, 21> tcp{};
        tcp.back() = std::byte{0x12};
        CHECK(tcp::write_tcp(tcp, {.source_port = 303, .destination_port = 404, .sequence = 50,
                                    .flags = {.psh = true, .ack = true}},
                              ip_spec.source, ip_spec.destination, offload) == tcp.size());
        const auto segment = tcp::parse_tcp(tcp, ip_spec.source, ip_spec.destination, offload);
        CHECK(segment && segment->sequence() == 50 && segment->flags().psh && segment->payload().size() == 1);
        if (offload) {
            CHECK(net::read_be16(ip, 10) == 0);
            CHECK(net::read_be16(udp, 6) == 0x1421);
            CHECK(net::read_be16(tcp, 16) == 0x141e);
        }
    }
    return 0;
}
