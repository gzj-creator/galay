#include "../check.h"

#include <array>
#include <optional>

import galay.arp;

int main() {
    constexpr galay::net::Ipv4Address address{192, 0, 2, 1};
    constexpr galay::net::MacAddress mac{2, 0, 0, 0, 0, 1};
    galay::arp::ArpTable table{10};
    CHECK(table.learn(address, mac, 1) && table.lookup(address, 2) == mac);
    return 0;
}
