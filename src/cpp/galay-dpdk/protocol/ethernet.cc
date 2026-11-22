/** @file ethernet.cc
 *  @brief Ethernet II 地址、类型和载荷的读取与帧头写入。
 */
#include "ethernet.h"
#include "../common/binary.h"

namespace galay::dpdk {

/// @brief 按原字节顺序读取帧头中的目的 MAC 地址。
MacAddress EthernetView::destination() const noexcept {
    return read_octets<6>(m_frame, 0);
}

/// @brief 从目的地址之后读取六字节源 MAC 地址。
MacAddress EthernetView::source() const noexcept {
    return read_octets<6>(m_frame, 6);
}

/// @brief 从二层固定头末尾读取 EtherType 并转为主机序。
uint16_t EthernetView::ether_type() const noexcept { return read_be16(m_frame, 12); }

/// @brief 从 14 字节固定头之后借用剩余字节，保留可能存在的填充。
std::span<const std::byte> EthernetView::payload() const noexcept {
    return m_frame.subspan(kHeaderLength);
}

/// @brief 先检查固定头长度，再按 EtherType 只接受 IPv4 和 ARP 帧。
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

std::expected<size_t, ParseError>
write_ethernet(std::span<std::byte> out, std::span<const uint8_t, 6> destination,
               std::span<const uint8_t, 6> source, uint16_t ether_type) noexcept {
    if (out.size() < EthernetView::kHeaderLength) {
        return std::unexpected(ParseError{ParseErrorCode::kTruncated, static_cast<uint32_t>(out.size())});
    }
    write_octets(out, 0, destination);
    write_octets(out, 6, source);
    write_be16(out, 12, ether_type);
    return EthernetView::kHeaderLength;
}

} // namespace galay::dpdk
