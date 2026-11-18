#include "icmp.h"
#include "../common/checksum.h"

namespace galay::dpdk::stack {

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

} // namespace galay::dpdk::stack
