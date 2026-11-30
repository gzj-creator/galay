#include "../check.h"

#include <array>
#include <cstddef>

import galay.udp;

int main() {
    namespace udp = galay::udp;
    constexpr galay::net::Ipv4Address sender{192, 0, 2, 1};
    constexpr galay::net::Ipv4Address receiver{192, 0, 2, 2};
    std::array<std::byte, udp::UdpView::kHeaderLength> bytes{};
    CHECK(udp::write_udp(bytes, {5000, 9000}, sender, receiver, false) == bytes.size());
    const auto view = udp::parse_udp(bytes, sender, receiver, false);
    CHECK(view && view->source_port() == 5000 && view->destination_port() == 9000);
    return 0;
}
