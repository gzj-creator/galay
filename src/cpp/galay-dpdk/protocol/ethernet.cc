#include "ethernet.h"
#include "../common/binary.h"

namespace galay::dpdk {

MacAddress EthernetView::destination() const noexcept {
    return read_octets<6>(m_frame, 0);
}

MacAddress EthernetView::source() const noexcept {
    return read_octets<6>(m_frame, 6);
}

uint16_t EthernetView::ether_type() const noexcept { return read_be16(m_frame, 12); }

std::span<const std::byte> EthernetView::payload() const noexcept {
    return m_frame.subspan(kHeaderLength);
}

std::expected<EthernetView, ParseError> parse_ethernet(std::span<const std::byte> frame) noexcept {
    if (frame.size() < EthernetView::kHeaderLength) {
        return std::unexpected(ParseError{ParseErrorCode::kTruncated, static_cast<uint32_t>(frame.size())});
    }
    const auto type = read_be16(frame, 12);
    if (type != kEtherTypeIpv4 && type != kEtherTypeArp) {
        return std::unexpected(ParseError{ParseErrorCode::kUnsupportedEtherType, type});
    }
    return EthernetView{frame};
}

size_t write_ethernet(std::span<std::byte> out, std::span<const uint8_t, 6> destination,
                      std::span<const uint8_t, 6> source, uint16_t ether_type) noexcept {
    if (out.size() < EthernetView::kHeaderLength) {
        return 0;
    }
    write_octets(out, 0, destination);
    write_octets(out, 6, source);
    write_be16(out, 12, ether_type);
    return EthernetView::kHeaderLength;
}

} // namespace galay::dpdk
