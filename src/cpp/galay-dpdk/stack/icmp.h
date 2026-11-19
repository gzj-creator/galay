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

/// @brief 支持的 ICMPv4 回显类型，不含差错消息。
enum class IcmpEchoType : uint8_t { kReply = 0, kRequest = 8 };

/// @brief 已校验的回显消息，标识和序号为主机序，载荷借用原消息。
struct IcmpEcho {
    static constexpr size_t kHeaderLength = 8;
    IcmpEchoType type;
    uint16_t identifier;
    uint16_t sequence;
    std::span<const std::byte> payload;
};

/// @brief 校验完整 ICMPv4 回显消息的长度、类型、代码和校验和；失败返回解析错误。
std::expected<IcmpEcho, ParseError> parse_icmp_echo(std::span<const std::byte> message) noexcept;
/// @brief 写入回显头并计算整个 out 的校验和；载荷须已位于 8 字节头之后，成功返回消息总长度。
std::expected<size_t, ParseError> write_icmp_echo(std::span<std::byte> out, IcmpEchoType type,
                                                 uint16_t identifier, uint16_t sequence) noexcept;

} // namespace galay::dpdk::stack

#endif
