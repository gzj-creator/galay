/** @file rss.h
 *  @brief 对称 IPv4 RSS 计算与主动连接源端口选择。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 使用端口读回的 RSS key 和重定向表。
 */
#ifndef GALAY_DPDK_TCP_RSS_H
#define GALAY_DPDK_TCP_RSS_H

#include "stack.h"
#include "../core/port.h"

namespace galay::dpdk::tcp {

struct EphemeralPorts {
    uint16_t first = 49152;
    uint16_t last = 65535;
};

std::expected<uint16_t, DpdkError> rss_queue(const TcpFlow& flow, std::span<const uint8_t> key,
                                            std::span<const uint16_t> reta) noexcept;

std::expected<uint16_t, DpdkError> select_source_port(const TcpStack& stack, const Port& port,
    uint16_t queue, Ipv4Address remote, uint16_t remote_port, uint32_t entropy, EphemeralPorts range = {}) noexcept;

} // namespace galay::dpdk::tcp

#endif
