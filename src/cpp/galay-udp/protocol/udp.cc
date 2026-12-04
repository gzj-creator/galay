/** @file udp.cc
 *  @brief IPv4 UDP 长度和校验和验证，以及 UDP 头部构造。
 */
#include "udp.h"
#include <galay/cpp/galay-net/common/checksum.h>

#include <limits>

namespace galay::udp {

/// @brief 从 UDP 头的第一个网络序字段读取源端口。
uint16_t UdpView::source_port() const noexcept { return net::read_be16(m_bytes, 0); }
/// @brief 从 UDP 头的第二个网络序字段读取目的端口。
uint16_t UdpView::destination_port() const noexcept { return net::read_be16(m_bytes, 2); }
/// @brief 使用已和线路长度字段核对过的范围大小返回总长度。
uint16_t UdpView::length() const noexcept { return static_cast<uint16_t>(m_bytes.size()); }
/// @brief 跳过固定的 8 字节头并借用剩余数据。
std::span<const std::byte> UdpView::payload() const noexcept { return m_bytes.subspan(kHeaderLength); }

/// @brief 校验 UDP 长度（允许 RFC 1122 §4.1.3.6 规定的尾部填充字节），对非零校验和按需结合 IPv4 伪首部验证。
std::expected<UdpView, net::ParseError>
parse_udp(std::span<const std::byte> datagram, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept {
    if (datagram.size() < UdpView::kHeaderLength) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kTruncated, static_cast<uint32_t>(datagram.size())});
    }
    const auto length = net::read_be16(datagram, 4);
    if (length < UdpView::kHeaderLength || length > datagram.size()) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kBadUdpLength, length});
    }
    const auto trimmed = datagram.first(length);
    if (!skip_checksum && net::read_be16(trimmed, 6) != 0 &&
        net::internet_checksum(trimmed, net::pseudo_header_sum(std::as_bytes(source_address),
            std::as_bytes(destination_address), net::kIpProtocolUdp, length)) != 0) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kBadChecksum, 6});
    }
    return UdpView{trimmed};
}

/// @brief 从目标范围得出长度，只写 UDP 头，并填入软件校验和或卸载所需的伪首部和。
std::expected<uint16_t, net::ParseError>
write_udp(std::span<std::byte> out, const UdpSpec& spec, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept {
    if (out.size() < UdpView::kHeaderLength || out.size() > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kBadUdpLength, static_cast<uint32_t>(out.size())});
    }
    const auto length = static_cast<uint16_t>(out.size());
    net::write_be16(out, 0, spec.source_port);
    net::write_be16(out, 2, spec.destination_port);
    net::write_be16(out, 4, length);
    net::write_be16(out, 6, 0);
    const auto pseudo = net::pseudo_header_sum(std::as_bytes(source_address), std::as_bytes(destination_address),
                                          net::kIpProtocolUdp, length);
    const auto checksum = skip_checksum ? static_cast<uint16_t>(~net::internet_checksum_finish(pseudo)) :
                                          net::internet_checksum(out, pseudo);
    // IPv4 UDP 的线路值 0 表示未提供校验和；软件计算得到 0 时改用等价的全 1。
    net::write_be16(out, 6, !skip_checksum && checksum == 0 ? 0xffff : checksum);
    return length;
}

} // namespace galay::udp
