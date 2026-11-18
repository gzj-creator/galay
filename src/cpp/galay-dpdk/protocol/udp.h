/** @file udp.h
 *  @brief IPv4 UDP 报文视图与构造。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 写入时载荷已位于 UDP 头之后。
 */
#ifndef GALAY_DPDK_PROTOCOL_UDP_H
#define GALAY_DPDK_PROTOCOL_UDP_H

#include "ipv4.h"

namespace galay::dpdk {

class UdpView {
public:
    static constexpr size_t kHeaderLength = 8;

    uint16_t source_port() const noexcept;
    uint16_t destination_port() const noexcept;
    uint16_t length() const noexcept;
    std::span<const std::byte> payload() const noexcept;

private:
    explicit UdpView(std::span<const std::byte> bytes) noexcept : m_bytes(bytes) {}
    friend std::expected<UdpView, ParseError> parse_udp(std::span<const std::byte>,
        std::span<const uint8_t, 4>, std::span<const uint8_t, 4>, bool) noexcept;

    std::span<const std::byte> m_bytes;
};

struct UdpSpec {
    uint16_t source_port;
    uint16_t destination_port;
};

std::expected<UdpView, ParseError>
parse_udp(std::span<const std::byte> datagram, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept;

std::expected<uint16_t, ParseError>
write_udp(std::span<std::byte> out, const UdpSpec& spec, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept;

} // namespace galay::dpdk

#endif
