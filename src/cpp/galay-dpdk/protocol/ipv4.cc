/** @file ipv4.cc
 *  @brief IPv4 头部解析、长度边界验证与最小头部构造。
 */
#include "ipv4.h"
#include "../common/checksum.h"

#include <limits>

namespace galay::dpdk {

/// @brief 从首字节的高四位提取 IP 版本。
uint8_t Ipv4View::version() const noexcept { return read_u8(m_packet, 0) >> 4; }
/// @brief 返回解析时由 IHL 换算并验证的头部字节数。
uint8_t Ipv4View::header_length() const noexcept { return m_header_length; }
/// @brief 返回裁剪后的报文长度，不包含链路层填充。
uint16_t Ipv4View::total_length() const noexcept { return static_cast<uint16_t>(m_packet.size()); }
/// @brief 将分片重组使用的标识字段读为主机序。
uint16_t Ipv4View::identification() const noexcept { return read_be16(m_packet, 4); }
/// @brief 检查分片字段中的 DF 标志。
bool Ipv4View::dont_fragment() const noexcept { return (read_be16(m_packet, 6) & 0x4000) != 0; }
/// @brief 检查表示后续还有分片的 MF 标志。
bool Ipv4View::more_fragments() const noexcept { return (read_be16(m_packet, 6) & 0x2000) != 0; }
/// @brief 提取以 8 字节为单位的 13 位分片偏移，不包含标志位。
uint16_t Ipv4View::fragment_offset() const noexcept { return read_be16(m_packet, 6) & 0x1fff; }
/// @brief 读取线路中的 TTL，不修改报文或递减 TTL。
uint8_t Ipv4View::ttl() const noexcept { return read_u8(m_packet, 8); }
/// @brief 从 IPv4 固定头读取上层协议号。
uint8_t Ipv4View::protocol() const noexcept { return read_u8(m_packet, 9); }

/// @brief 按原字节顺序读取源 IPv4 地址。
Ipv4Address Ipv4View::source() const noexcept {
    return read_octets<4>(m_packet, 12);
}

/// @brief 按原字节顺序读取目的 IPv4 地址。
Ipv4Address Ipv4View::destination() const noexcept {
    return read_octets<4>(m_packet, 16);
}

/// @brief 使用已验证的头长跳过固定头和选项，借用剩余载荷。
std::span<const std::byte> Ipv4View::payload() const noexcept { return m_packet.subspan(m_header_length); }
/// @brief 对包含选项和原校验和字段的完整头部计算 Internet 校验和，不计入载荷。
uint16_t Ipv4View::compute_checksum() const noexcept { return internet_checksum(m_packet.first(m_header_length)); }

/// @brief 先验证总长和 IHL，再裁剪视图并按需检查 IPv4 头校验和。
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

/// @brief 仅写入 20 字节无选项 IPv4 头，支持头部与载荷分离的链式报文。
std::expected<size_t, ParseError>
write_ipv4_header(std::span<std::byte> header_out, uint16_t total_length,
                  const Ipv4Spec& spec, bool skip_checksum) noexcept {
    if (header_out.size() < Ipv4View::kMinHeaderLength) {
        return std::unexpected(ParseError{ParseErrorCode::kTruncated, static_cast<uint32_t>(header_out.size())});
    }
    if (total_length < Ipv4View::kMinHeaderLength) {
        return std::unexpected(ParseError{ParseErrorCode::kBadTotalLength, total_length});
    }
    if (spec.fragment_offset > 0x1fff) {
        return std::unexpected(ParseError{ParseErrorCode::kBadTotalLength, spec.fragment_offset});
    }
    header_out[0] = std::byte{0x45};
    header_out[1] = std::byte{0};
    write_be16(header_out, 2, total_length);
    write_be16(header_out, 4, spec.identification);
    write_be16(header_out, 6, static_cast<uint16_t>((spec.dont_fragment ? 0x4000 : 0) |
                                                    (spec.more_fragments ? 0x2000 : 0) | spec.fragment_offset));
    header_out[8] = static_cast<std::byte>(spec.ttl);
    header_out[9] = static_cast<std::byte>(spec.protocol);
    write_be16(header_out, 10, 0);
    write_octets(header_out, 12, spec.source);
    write_octets(header_out, 16, spec.destination);
    if (!skip_checksum) {
        write_be16(header_out, 10, internet_checksum(header_out.first(Ipv4View::kMinHeaderLength)));
    }
    return Ipv4View::kMinHeaderLength;
}

/// @brief 以输出范围的大小填写总长度，构造无选项 IPv4 头并按需计算校验和。
std::expected<size_t, ParseError>
write_ipv4(std::span<std::byte> out, const Ipv4Spec& spec, bool skip_checksum) noexcept {
    if (out.size() < Ipv4View::kMinHeaderLength || out.size() > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected(ParseError{ParseErrorCode::kBadTotalLength, static_cast<uint32_t>(out.size())});
    }
    const auto written = write_ipv4_header(out.first(Ipv4View::kMinHeaderLength),
                                           static_cast<uint16_t>(out.size()), spec, skip_checksum);
    if (!written) {
        return std::unexpected(written.error());
    }
    return out.size();
}

} // namespace galay::dpdk
