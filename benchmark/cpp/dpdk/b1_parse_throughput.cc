#include <galay/cpp/galay-net/protocol/ethernet.h>
#include <galay/cpp/galay-udp/protocol/udp.h>

#include <chrono>
#include <cstdio>


namespace net = galay::net;
namespace udp = galay::udp;

int main() {
    constexpr size_t iterations = 101000000;
    constexpr net::MacAddress source{2, 0, 0, 0, 0, 1};
    constexpr net::MacAddress destination{2, 0, 0, 0, 0, 2};
    constexpr net::Ipv4Spec spec{.source = {192, 0, 2, 1}, .destination = {192, 0, 2, 2}, .protocol = 17};
    std::array<std::byte, 64> frame{};
    auto ip = std::span{frame}.subspan(14);
    if (!udp::write_udp(ip.subspan(20), {8000, 9000}, spec.source, spec.destination, false) ||
        !net::write_ipv4(ip, spec, false) || !net::write_ethernet(frame, destination, source, net::kEtherTypeIpv4)) {
        return 1;
    }
    size_t total = 0;
    const auto start = std::chrono::steady_clock::now();
    for (size_t index = 0; index < iterations; ++index) {
        const auto ethernet = net::parse_ethernet(frame);
        if (!ethernet) {
            return 1;
        }
        const auto ipv4 = net::parse_ipv4(ethernet->payload(), false);
        if (!ipv4) {
            return 1;
        }
        const auto udp = udp::parse_udp(ipv4->payload(), ipv4->source(), ipv4->destination(), false);
        if (!udp) {
            return 1;
        }
        total += udp->payload().size();
    }
    const auto elapsed = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start);
    if (std::printf("packets=%zu avg_ns=%.2f payload_bytes=%zu\n", iterations, elapsed.count() / iterations, total) < 0) {
        return 1;
    }
    return 0;
}
