#include "../check.h"

#include <array>
#include <cstddef>

import galay.net;

int main() {
    namespace net = galay::net;
    constexpr net::MacAddress sender{2, 0, 0, 0, 0, 1};
    constexpr net::MacAddress receiver{2, 0, 0, 0, 0, 2};
    std::array<std::byte, net::EthernetView::kHeaderLength> frame{};
    CHECK(net::write_ethernet(frame, receiver, sender, net::kEtherTypeIpv4) == frame.size());
    const auto view = net::parse_ethernet(frame);
    CHECK(view && view->source() == sender && view->destination() == receiver);
    return 0;
}
