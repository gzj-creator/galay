/** @file t20_import_smoke.cc
 *  @brief 验证导入 galay.dpdk 后可链接报文协议和 TCP 核心。
 */
#include "check.h"

#include <array>
#include <cstddef>
#include <string_view>

import galay.dpdk;

/// @brief 通过模块接口写入并解析以太网帧，再创建 TCP 监听端口。
int main() {
    namespace dpdk = galay::dpdk;
    std::array<std::byte, dpdk::EthernetView::kHeaderLength> frame{};
    const dpdk::MacAddress destination{2, 0, 0, 0, 0, 1};
    const dpdk::MacAddress source{2, 0, 0, 0, 0, 2};
    CHECK(dpdk::write_ethernet(frame, destination, source, dpdk::kEtherTypeIpv4) == frame.size());
    const auto parsed = dpdk::parse_ethernet(frame);
    CHECK(parsed && parsed->source() == source && parsed->destination() == destination);

    auto tcp = dpdk::tcp::TcpStack::create({.address = {192, 0, 2, 1}, .isn_secret = {1, 2}});
    CHECK(tcp && tcp->listen({.port = 8080}));
    const auto duplicate = tcp->listen({.port = 8080});
    CHECK(!duplicate && dpdk::tcp::tcp_error_name(duplicate.error()) == "TCP address already in use");
    return 0;
}
