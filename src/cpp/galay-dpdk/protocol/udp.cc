#include "udp.h"
#include "../common/checksum.h"

#include <limits>

namespace galay::dpdk {

uint16_t UdpView::source_port() const noexcept { return read_be16(m_bytes, 0); }
uint16_t UdpView::destination_port() const noexcept { return read_be16(m_bytes, 2); }
uint16_t UdpView::length() const noexcept { return static_cast<uint16_t>(m_bytes.size()); }
std::span<const std::byte> UdpView::payload() const noexcept { return m_bytes.subspan(kHeaderLength); }

std::expected<UdpView, ParseError>
parse_udp(std::span<const std::byte> datagram, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept {
    if (datagram.size() < UdpView::kHeaderLength) {
        return std::unexpected(ParseError{ParseErrorCode::kTruncated, static_cast<uint32_t>(datagram.size())});
    }
    const auto length = read_be16(datagram, 4);
    if (length != datagram.size()) {
        return std::unexpected(ParseError{ParseErrorCode::kBadUdpLength, length});
    }
    if (!skip_checksum && read_be16(datagram, 6) != 0 &&
        internet_checksum(datagram, pseudo_header_sum(std::as_bytes(source_address),
            std::as_bytes(destination_address), kIpProtocolUdp, length)) != 0) {
        return std::unexpected(ParseError{ParseErrorCode::kBadChecksum, 6});
    }
    return UdpView{datagram};
}

std::expected<uint16_t, ParseError>
write_udp(std::span<std::byte> out, const UdpSpec& spec, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept {
    if (out.size() < UdpView::kHeaderLength || out.size() > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected(ParseError{ParseErrorCode::kBadUdpLength, static_cast<uint32_t>(out.size())});
    }
    const auto length = static_cast<uint16_t>(out.size());
    write_be16(out, 0, spec.source_port);
    write_be16(out, 2, spec.destination_port);
    write_be16(out, 4, length);
    write_be16(out, 6, 0);
    const auto pseudo = pseudo_header_sum(std::as_bytes(source_address), std::as_bytes(destination_address),
                                          kIpProtocolUdp, length);
    const auto checksum = skip_checksum ? static_cast<uint16_t>(~internet_checksum_finish(pseudo)) :
                                          internet_checksum(out, pseudo);
    write_be16(out, 6, !skip_checksum && checksum == 0 ? 0xffff : checksum);
    return length;
}

} // namespace galay::dpdk
