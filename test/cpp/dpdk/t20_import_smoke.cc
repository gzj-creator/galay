/** @file t20_import_smoke.cc
 *  @brief 验证 DPDK 模块及其协议重导出可同时链接。
 */
#include "check.h"

#include <array>
#include <cstddef>
#include <string>
#include <string_view>

import galay.dpdk;

namespace net = galay::net;
namespace tcp = galay::tcp;

int main() {
    namespace dpdk = galay::dpdk;
    CHECK(dpdk::DpdkError{dpdk::DpdkErrorCode::kParamInvalid}.message().size() != 0);
    std::array<std::byte, net::EthernetView::kHeaderLength> frame{};
    const net::MacAddress destination{2, 0, 0, 0, 0, 1};
    const net::MacAddress source{2, 0, 0, 0, 0, 2};
    CHECK(net::write_ethernet(frame, destination, source, net::kEtherTypeIpv4) == frame.size());
    const auto parsed = net::parse_ethernet(frame);
    CHECK(parsed && parsed->source() == source && parsed->destination() == destination);

    auto stack = tcp::TcpStack::create({.address = {192, 0, 2, 1}, .isn_secret = {1, 2}});
    CHECK(stack && stack->listen({.port = 8080}));
    const auto duplicate = stack->listen({.port = 8080});
    CHECK(!duplicate && tcp::tcp_error_name(duplicate.error()) == "TCP address already in use");
#if defined(USE_IOURING) || defined(USE_EPOLL) || defined(USE_KQUEUE)
    dpdk::tcp::DpdkStreamHub hub{stack->slot_capacity()};
    CHECK(hub.stats().immediate_wakes == 0);
#endif
    return 0;
}
