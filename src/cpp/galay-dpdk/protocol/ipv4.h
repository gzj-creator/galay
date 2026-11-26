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

/// @brief 按线路顺序排列的四个 IPv4 地址字节。
using Ipv4Address = std::array<uint8_t, 4>;
inline constexpr uint8_t kIpProtocolIcmp = 1;
inline constexpr uint8_t kIpProtocolTcp = 6;
inline constexpr uint8_t kIpProtocolUdp = 17;

/// @brief 已通过版本和长度校验的 IPv4 视图；借用原报文，数值字段为主机序。
class Ipv4View {
public:
    static constexpr size_t kMinHeaderLength = 20;

    /// @brief 返回 IP 版本，有效视图的该值为 4。
    uint8_t version() const noexcept;
    /// @brief 返回含选项的头部长度，单位为字节。
    uint8_t header_length() const noexcept;
    /// @brief 返回头部与载荷的总字节数，不含二层填充。
    uint16_t total_length() const noexcept;
    /// @brief 返回供分片识别使用的标识字段。
    uint16_t identification() const noexcept;
    /// @brief 返回禁止分片标志（DF）。
    bool dont_fragment() const noexcept;
    /// @brief 返回后续仍有分片的标志（MF）。
    bool more_fragments() const noexcept;
    /// @brief 返回头部中的分片偏移字段，单位为 8 字节。
    uint16_t fragment_offset() const noexcept;
    /// @brief 返回头部中的剩余生存时间（TTL）。
    uint8_t ttl() const noexcept;
    /// @brief 返回封装在载荷中的协议号。
    uint8_t protocol() const noexcept;
    /// @brief 返回源 IPv4 地址。
    Ipv4Address source() const noexcept;
    /// @brief 返回目的 IPv4 地址。
    Ipv4Address destination() const noexcept;
    /// @brief 借用头部之后、total_length 以内的字节。
    std::span<const std::byte> payload() const noexcept;
    /// @brief 计算整个 IPv4 头的校验和（包含现有校验和字段）；验证通过时返回 0。
    uint16_t compute_checksum() const noexcept;

private:
    /// @brief 保存已按总长度裁剪的报文及验证后的头部字节数。
    Ipv4View(std::span<const std::byte> packet, uint8_t header_length) noexcept
        : m_packet(packet), m_header_length(header_length) {}
    /// @brief 验证 IPv4 头与长度边界后构造视图。
    friend std::expected<Ipv4View, ParseError> parse_ipv4(std::span<const std::byte>, bool) noexcept;

    std::span<const std::byte> m_packet;
    uint8_t m_header_length;
};

/// @brief 构造无选项 IPv4 头所需的主机序字段。
struct Ipv4Spec {
    Ipv4Address source{};
    Ipv4Address destination{};
    uint8_t protocol = 0;
    uint8_t ttl = 64;
    uint16_t identification = 0;
    bool dont_fragment = false;
    bool more_fragments = false;
    /// @brief 13 位分片偏移字段，单位为 8 字节。
    uint16_t fragment_offset = 0;
};

/** @brief 校验 IPv4 版本、头部长度及总长度，裁掉总长度之后的字节。
 *  @param packet 从 IPv4 头起始处开始的连续报文。
 *  @param skip_checksum 为 true 时不做软件头校验，例如已确认硬件校验通过。
 *  @return 成功返回借用 packet 的视图；失败返回对应解析错误。
 */
std::expected<Ipv4View, ParseError> parse_ipv4(std::span<const std::byte> packet, bool skip_checksum) noexcept;
/** @brief 写入 20 字节 IPv4 头；载荷须预先放在头部之后。
 *  @param out 恰好覆盖头部和载荷的可写范围，其大小写入总长度字段。
 *  @param spec 无选项 IPv4 头的字段值。
 *  @param skip_checksum 为 true 时将头校验和置零，供发送卸载使用。
 *  @return 成功返回总字节数；长度或片偏移非法时返回错误。
 */
std::expected<size_t, ParseError>
write_ipv4(std::span<std::byte> out, const Ipv4Spec& spec, bool skip_checksum) noexcept;
/** @brief 仅写入 20 字节 IPv4 头，载荷可位于独立的链式分段中。
 *  @param header_out 至少 20 字节的头部缓冲区。
 *  @param total_length IPv4 头与载荷的逻辑总长度（字节）。
 *  @param spec 无选项 IPv4 头的字段值。
 *  @param skip_checksum 为 true 时将头校验和置零，供发送卸载使用。
 *  @return 成功返回固定头长 20；长度或片偏移非法时返回错误。
 */
std::expected<size_t, ParseError>
write_ipv4_header(std::span<std::byte> header_out, uint16_t total_length,
                  const Ipv4Spec& spec, bool skip_checksum) noexcept;

} // namespace galay::dpdk

#endif
