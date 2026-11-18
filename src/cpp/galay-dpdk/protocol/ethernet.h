/** @file ethernet.h
 *  @brief 无 VLAN 标签的 Ethernet II 报文。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 视图借用原始帧，不持有其缓冲区。
 */
#ifndef GALAY_DPDK_PROTOCOL_ETHERNET_H
#define GALAY_DPDK_PROTOCOL_ETHERNET_H

#include "error.h"

#include <array>
#include <cstddef>
#include <expected>
#include <span>

namespace galay::dpdk {

using MacAddress = std::array<uint8_t, 6>;
inline constexpr uint16_t kEtherTypeIpv4 = 0x0800;
inline constexpr uint16_t kEtherTypeArp = 0x0806;

class EthernetView {
public:
    static constexpr size_t kHeaderLength = 14;

    MacAddress destination() const noexcept;
    MacAddress source() const noexcept;
    uint16_t ether_type() const noexcept;
    std::span<const std::byte> payload() const noexcept;

private:
    explicit EthernetView(std::span<const std::byte> frame) noexcept : m_frame(frame) {}
    friend std::expected<EthernetView, ParseError> parse_ethernet(std::span<const std::byte>) noexcept;

    std::span<const std::byte> m_frame;
};

std::expected<EthernetView, ParseError> parse_ethernet(std::span<const std::byte> frame) noexcept;
size_t write_ethernet(std::span<std::byte> out, std::span<const uint8_t, 6> destination,
                      std::span<const uint8_t, 6> source, uint16_t ether_type) noexcept;

} // namespace galay::dpdk

#endif
