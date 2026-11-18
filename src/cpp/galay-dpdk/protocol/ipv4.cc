#include "ipv4.h"
#include "../common/checksum.h"

#include <limits>

namespace galay::dpdk {

uint8_t Ipv4View::version() const noexcept { return read_u8(m_packet, 0) >> 4; }
uint8_t Ipv4View::header_length() const noexcept { return m_header_length; }
uint16_t Ipv4View::total_length() const noexcept { return static_cast<uint16_t>(m_packet.size()); }
uint16_t Ipv4View::identification() const noexcept { return read_be16(m_packet, 4); }
bool Ipv4View::dont_fragment() const noexcept { return (read_be16(m_packet, 6) & 0x4000) != 0; }
bool Ipv4View::more_fragments() const noexcept { return (read_be16(m_packet, 6) & 0x2000) != 0; }
uint16_t Ipv4View::fragment_offset() const noexcept { return read_be16(m_packet, 6) & 0x1fff; }
uint8_t Ipv4View::ttl() const noexcept { return read_u8(m_packet, 8); }
uint8_t Ipv4View::protocol() const noexcept { return read_u8(m_packet, 9); }

Ipv4Address Ipv4View::source() const noexcept {
    return read_octets<4>(m_packet, 12);
}

Ipv4Address Ipv4View::destination() const noexcept {
    return read_octets<4>(m_packet, 16);
}

std::span<const std::byte> Ipv4View::payload() const noexcept { return m_packet.subspan(m_header_length); }
uint16_t Ipv4View::compute_checksum() const noexcept { return internet_checksum(m_packet.first(m_header_length)); }

std::expected<Ipv4View, ParseError> parse_ipv4(std::span<const std::byte> packet, bool skip_checksum) noexcept {
    if (packet.size() < Ipv4View::kMinHeaderLength) {
        return std::unexpected(ParseError{ParseErrorCode::kTruncated, static_cast<uint32_t>(packet.size())});
    }
    const uint8_t version_ihl = read_u8(packet, 0);
    if ((version_ihl >> 4) != 4) {
        return std::unexpected(ParseError{ParseErrorCode::kBadVersion, static_cast<uint32_t>(version_ihl >> 4)});
    }
    const auto header_length = static_cast<uint8_t>((version_ihl & 0x0f) * 4);
    const uint16_t length = read_be16(packet, 2);
    if (length < Ipv4View::kMinHeaderLength || length > packet.size()) {
        return std::unexpected(ParseError{ParseErrorCode::kBadTotalLength, length});
    }
    if (header_length < Ipv4View::kMinHeaderLength || header_length > length) {
        return std::unexpected(ParseError{ParseErrorCode::kBadIhl, header_length});
    }
    const Ipv4View view{packet.first(length), header_length};
    if (!skip_checksum && view.compute_checksum() != 0) {
        return std::unexpected(ParseError{ParseErrorCode::kBadChecksum, 10});
    }
    return view;
}

std::expected<size_t, ParseError>
write_ipv4(std::span<std::byte> out, const Ipv4Spec& spec, bool skip_checksum) noexcept {
    if (out.size() < Ipv4View::kMinHeaderLength || out.size() > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected(ParseError{ParseErrorCode::kBadTotalLength, static_cast<uint32_t>(out.size())});
    }
    if (spec.fragment_offset > 0x1fff) {
        return std::unexpected(ParseError{ParseErrorCode::kBadTotalLength, spec.fragment_offset});
    }
    out[0] = std::byte{0x45};
    out[1] = std::byte{0};
    write_be16(out, 2, static_cast<uint16_t>(out.size()));
    write_be16(out, 4, spec.identification);
    write_be16(out, 6, static_cast<uint16_t>((spec.dont_fragment ? 0x4000 : 0) |
                                            (spec.more_fragments ? 0x2000 : 0) | spec.fragment_offset));
    out[8] = static_cast<std::byte>(spec.ttl);
    out[9] = static_cast<std::byte>(spec.protocol);
    write_be16(out, 10, 0);
    write_octets(out, 12, spec.source);
    write_octets(out, 16, spec.destination);
    if (!skip_checksum) {
        write_be16(out, 10, internet_checksum(out.first(Ipv4View::kMinHeaderLength)));
    }
    return out.size();
}

} // namespace galay::dpdk
