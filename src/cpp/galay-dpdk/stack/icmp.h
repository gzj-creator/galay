/** @file icmp.h
 *  @brief ICMPv4 echo 报文。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 不处理 echo 之外的 ICMP 消息。
 */
#ifndef GALAY_DPDK_STACK_ICMP_H
#define GALAY_DPDK_STACK_ICMP_H

#include "../protocol/ipv4.h"

namespace galay::dpdk::stack {

enum class IcmpEchoType : uint8_t { kReply = 0, kRequest = 8 };

struct IcmpEcho {
    static constexpr size_t kHeaderLength = 8;
    IcmpEchoType type;
    uint16_t identifier;
    uint16_t sequence;
    std::span<const std::byte> payload;
};

std::expected<IcmpEcho, ParseError> parse_icmp_echo(std::span<const std::byte> message) noexcept;
std::expected<size_t, ParseError> write_icmp_echo(std::span<std::byte> out, IcmpEchoType type,
                                                 uint16_t identifier, uint16_t sequence) noexcept;

} // namespace galay::dpdk::stack

#endif
