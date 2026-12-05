/** @file udp.h
 *  @brief IPv4 UDP 报文视图与构造。
 *  @author galay-udp
 *  @version 1.0
 *  @details 写入时载荷已位于 UDP 头之后。
 */
#ifndef GALAY_UDP_PROTOCOL_UDP_H
#define GALAY_UDP_PROTOCOL_UDP_H

#include <galay/cpp/galay-net/protocol/ipv4.h>

namespace galay::udp {

/// @brief 已验证长度的 UDP 数据报视图；借用原数据，数值字段为主机序。
class UdpView {
public:
    static constexpr size_t kHeaderLength = 8;

    /// @brief 返回源端口。
    uint16_t source_port() const noexcept;
    /// @brief 返回目的端口。
    uint16_t destination_port() const noexcept;
    /// @brief 返回 UDP 头部和载荷的总字节数。
    uint16_t length() const noexcept;
    /// @brief 借用 UDP 头之后的载荷。
    std::span<const std::byte> payload() const noexcept;

private:
    /// @brief 保存已验证长度的完整数据报范围，不持有底层数据。
    explicit UdpView(std::span<const std::byte> bytes) noexcept : m_bytes(bytes) {}
    /// @brief 在数据报长度和所要求的校验和检查通过后构造视图。
    friend std::expected<UdpView, net::ParseError> parse_udp(std::span<const std::byte>,
        std::span<const uint8_t, 4>, std::span<const uint8_t, 4>, bool) noexcept;

    std::span<const std::byte> m_bytes;
};

/// @brief 写入 UDP 头所需的主机序源端口和目的端口。
struct UdpSpec {
    uint16_t source_port = 0;
    uint16_t destination_port = 0;
};

/** @brief 解析 IPv4 UDP 数据报，允许存在 RFC 1122 §4.1.3.6 规定的 IP 层尾部填充字节。
 *  @param datagram 不含 IPv4 头与二层尾部填充的传输层切片（至少覆盖 UDP 长度字段指定的范围）。
 *  @param source_address 用于伪首部校验的 IPv4 源地址。
 *  @param destination_address 用于伪首部校验的 IPv4 目的地址。
 *  @param skip_checksum 为 true 时跳过软件校验；IPv4 UDP 校验和为零时也不校验。
 *  @return 成功返回按 UDP 长度字段裁剪后的视图；失败返回长度或校验错误。
 */
std::expected<UdpView, net::ParseError>
parse_udp(std::span<const std::byte> datagram, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept;

/** @brief 写入 UDP 头，不移动或填充载荷。
 *  @param out 完整数据报范围，载荷须预先放在 8 字节 UDP 头之后。
 *  @param spec 源端口和目的端口。
 *  @param source_address 用于伪首部的 IPv4 源地址。
 *  @param destination_address 用于伪首部的 IPv4 目的地址。
 *  @param skip_checksum 为 true 时校验和字段填入未取反的伪首部折叠和，供发送卸载使用。
 *  @return 成功返回数据报总字节数；大小无法表示为有效 UDP 长度时返回错误。
 */
std::expected<uint16_t, net::ParseError>
write_udp(std::span<std::byte> out, const UdpSpec& spec, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept;

} // namespace galay::udp

#endif
