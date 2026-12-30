/** @file icmp.cc
 *  @brief ICMPv4 回显请求和应答的编解码与软件校验。
 */
#include "icmp.h"
#include "../common/checksum.h"

#include <algorithm>

namespace galay::net {

/// @brief 验证回显类型、零代码和整条消息的校验和，再返回字段和借用的载荷。
std::expected<IcmpEcho, ParseError> parse_icmp_echo(std::span<const std::byte> message) noexcept {
    if (message.size() < IcmpEcho::kHeaderLength) {
        return std::unexpected(ParseError{ParseErrorCode::kTruncated, static_cast<uint32_t>(message.size())});
    }
    const auto type = static_cast<IcmpEchoType>(read_u8(message, 0));
    if ((type != IcmpEchoType::kRequest && type != IcmpEchoType::kReply) || read_u8(message, 1) != 0) {
        return std::unexpected(ParseError{ParseErrorCode::kBadIcmpHeader, read_be16(message, 0)});
    }
    if (internet_checksum(message) != 0) {
        return std::unexpected(ParseError{ParseErrorCode::kBadChecksum, 2});
    }
    return IcmpEcho{type, read_be16(message, 4), read_be16(message, 6), message.subspan(IcmpEcho::kHeaderLength)};
}

/// @brief 写入回显头，以现有载荷计算整条消息的校验和，不改动载荷。
std::expected<size_t, ParseError> write_icmp_echo(std::span<std::byte> out, IcmpEchoType type,
                                                 uint16_t identifier, uint16_t sequence) noexcept {
    if (out.size() < IcmpEcho::kHeaderLength) {
        return std::unexpected(ParseError{ParseErrorCode::kTruncated, static_cast<uint32_t>(out.size())});
    }
    if (type != IcmpEchoType::kReply && type != IcmpEchoType::kRequest) {
        return std::unexpected(ParseError{ParseErrorCode::kBadIcmpHeader, static_cast<uint8_t>(type)});
    }
    out[0] = static_cast<std::byte>(type);
    out[1] = std::byte{0};
    write_be16(out, 2, 0);
    write_be16(out, 4, identifier);
    write_be16(out, 6, sequence);
    write_be16(out, 2, internet_checksum(out));
    return out.size();
}

std::expected<IcmpDestUnreachable, ParseError>
parse_icmp_dest_unreachable(std::span<const std::byte> message) noexcept {
    if (message.size() < IcmpDestUnreachable::kHeaderLength) {
        return std::unexpected(ParseError{ParseErrorCode::kTruncated, static_cast<uint32_t>(message.size())});
    }
    if (read_u8(message, 0) != IcmpDestUnreachable::kType) {
        return std::unexpected(ParseError{ParseErrorCode::kBadIcmpHeader, read_be16(message, 0)});
    }
    const auto raw_code = read_u8(message, 1);
    if (raw_code > static_cast<uint8_t>(IcmpDestUnreachableCode::kPortUnreachable)) {
        return std::unexpected(ParseError{ParseErrorCode::kBadIcmpHeader, read_be16(message, 0)});
    }
    if (internet_checksum(message) != 0) {
        return std::unexpected(ParseError{ParseErrorCode::kBadChecksum, 2});
    }
    const auto quoted = message.subspan(IcmpDestUnreachable::kHeaderLength);
    if (quoted.size() < Ipv4View::kMinHeaderLength) {
        return std::unexpected(ParseError{ParseErrorCode::kTruncated, static_cast<uint32_t>(quoted.size())});
    }
    const uint8_t version_ihl = read_u8(quoted, 0);
    if ((version_ihl >> 4) != 4) {
        return std::unexpected(ParseError{ParseErrorCode::kBadVersion, static_cast<uint32_t>(version_ihl >> 4)});
    }
    const uint32_t header_length = (version_ihl & 0x0f) * 4u;
    const uint16_t total_length = read_be16(quoted, 2);
    if (header_length < Ipv4View::kMinHeaderLength) {
        return std::unexpected(ParseError{ParseErrorCode::kBadIhl, header_length});
    }
    if (total_length < header_length) {
        return std::unexpected(ParseError{ParseErrorCode::kBadTotalLength, total_length});
    }
    // 引用只需覆盖原 IPv4 头（含选项）及最多 8 字节的原载荷。
    if (quoted.size() < std::min<uint32_t>(total_length, header_length + 8)) {
        return std::unexpected(ParseError{ParseErrorCode::kTruncated, static_cast<uint32_t>(quoted.size())});
    }
    return IcmpDestUnreachable{static_cast<IcmpDestUnreachableCode>(raw_code), quoted};
}

std::expected<size_t, ParseError>
write_icmp_dest_unreachable(std::span<std::byte> out, IcmpDestUnreachableCode code) noexcept {
    if (out.size() < IcmpDestUnreachable::kHeaderLength) {
        return std::unexpected(ParseError{ParseErrorCode::kTruncated, static_cast<uint32_t>(out.size())});
    }
    const auto raw_code = static_cast<uint8_t>(code);
    if (raw_code > static_cast<uint8_t>(IcmpDestUnreachableCode::kPortUnreachable)) {
        return std::unexpected(ParseError{ParseErrorCode::kBadIcmpHeader, raw_code});
    }
    out[0] = static_cast<std::byte>(IcmpDestUnreachable::kType);
    out[1] = static_cast<std::byte>(raw_code);
    write_be16(out, 2, 0);
    write_be16(out, 4, 0);
    write_be16(out, 6, 0);
    write_be16(out, 2, internet_checksum(out));
    return out.size();
}

} // namespace galay::net
