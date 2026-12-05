#include "../check.h"

import galay.tcp;

int main() {
    constexpr galay::net::Ipv4Address local{192, 0, 2, 1};
    auto stack = galay::tcp::TcpStack::create({
        .address = local,
        .isn_secret = {1, 2},
        .congestion = galay::tcp::CongestionAlgorithm::kCubic,
    });
    CHECK(stack && stack->listen({.port = 8080}));
    return 0;
}
