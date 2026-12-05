/** @file icmp.h
 *  @brief ICMPv4 echo 与目标不可达差错报文。
 *  @author galay-net
 *  @version 2.0
 */
#ifndef GALAY_NET_PROTOCOL_ICMP_H
#define GALAY_NET_PROTOCOL_ICMP_H

#include "ipv4.h"

namespace galay::net {

/// @brief 支持的 ICMPv4 回显类型，不含差错消息。
enum class IcmpEchoType : uint8_t { kReply = 0, kRequest = 8 };

/// @brief ICMPv4 目标不可达（Type 3）常见代码（RFC 792）。
enum class IcmpDestUnreachableCode : uint8_t {
    kNetUnreachable = 0,
    kHostUnreachable = 1,
    kProtocolUnreachable = 2,
    kPortUnreachable = 3,
};

/// @brief 已校验的回显消息，标识和序号为主机序，载荷借用原消息。
struct IcmpEcho {
    static constexpr size_t kHeaderLength = 8;
    IcmpEchoType type = IcmpEchoType::kReply;
    uint16_t identifier = 0;
    uint16_t sequence = 0;
    std::span<const std::byte> payload{};
};

/// @brief 已校验的 ICMPv4 目标不可达消息（Type 3）；quoted 借用原 IPv4 头及前 8 字节载荷。
struct IcmpDestUnreachable {
    static constexpr uint8_t kType = 3;
    static constexpr size_t kHeaderLength = 8;
    IcmpDestUnreachableCode code = IcmpDestUnreachableCode::kNetUnreachable;
    std::span<const std::byte> quoted{};
};

/// @brief 校验完整 ICMPv4 回显消息的长度、类型、代码和校验和；失败返回解析错误。
std::expected<IcmpEcho, ParseError> parse_icmp_echo(std::span<const std::byte> message) noexcept;
/// @brief 写入回显头并计算整个 out 的校验和；载荷须已位于 8 字节头之后，成功返回消息总长度。
std::expected<size_t, ParseError> write_icmp_echo(std::span<std::byte> out, IcmpEchoType type,
                                                 uint16_t identifier, uint16_t sequence) noexcept;

/// @brief 校验完整 ICMPv4 目标不可达消息的长度、类型、代码与校验和。
std::expected<IcmpDestUnreachable, ParseError>
parse_icmp_dest_unreachable(std::span<const std::byte> message) noexcept;
/// @brief 写入 ICMPv4 目标不可达头并计算整个 out 的校验和；引用数据须已位于 8 字节头之后。
std::expected<size_t, ParseError>
write_icmp_dest_unreachable(std::span<std::byte> out, IcmpDestUnreachableCode code) noexcept;

} // namespace galay::net

#endif
