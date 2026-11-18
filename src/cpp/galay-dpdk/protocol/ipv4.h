/** @file ipv4.h
 *  @brief IPv4 报文视图与最小头部构造。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 视图裁掉 total_length 之后的链路层填充。
 */
#ifndef GALAY_DPDK_PROTOCOL_IPV4_H
#define GALAY_DPDK_PROTOCOL_IPV4_H

#include "error.h"

#include <array>
#include <cstddef>
#include <expected>
#include <span>

namespace galay::dpdk {

using Ipv4Address = std::array<uint8_t, 4>;
inline constexpr uint8_t kIpProtocolIcmp = 1;
inline constexpr uint8_t kIpProtocolTcp = 6;
inline constexpr uint8_t kIpProtocolUdp = 17;

class Ipv4View {
public:
    static constexpr size_t kMinHeaderLength = 20;

    uint8_t version() const noexcept;
    uint8_t header_length() const noexcept;
    uint16_t total_length() const noexcept;
    uint16_t identification() const noexcept;
    bool dont_fragment() const noexcept;
    bool more_fragments() const noexcept;
    uint16_t fragment_offset() const noexcept;
    uint8_t ttl() const noexcept;
    uint8_t protocol() const noexcept;
    Ipv4Address source() const noexcept;
    Ipv4Address destination() const noexcept;
    std::span<const std::byte> payload() const noexcept;
    uint16_t compute_checksum() const noexcept;

private:
    Ipv4View(std::span<const std::byte> packet, uint8_t header_length) noexcept
        : m_packet(packet), m_header_length(header_length) {}
    friend std::expected<Ipv4View, ParseError> parse_ipv4(std::span<const std::byte>, bool) noexcept;

    std::span<const std::byte> m_packet;
    uint8_t m_header_length;
};

struct Ipv4Spec {
    Ipv4Address source{};
    Ipv4Address destination{};
    uint8_t protocol = 0;
    uint8_t ttl = 64;
    uint16_t identification = 0;
    bool dont_fragment = false;
    bool more_fragments = false;
    uint16_t fragment_offset = 0;
};

std::expected<Ipv4View, ParseError> parse_ipv4(std::span<const std::byte> packet, bool skip_checksum) noexcept;
std::expected<size_t, ParseError>
write_ipv4(std::span<std::byte> out, const Ipv4Spec& spec, bool skip_checksum) noexcept;

} // namespace galay::dpdk

#endif
