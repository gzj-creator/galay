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

/// @brief 按线路顺序排列的六个 MAC 地址字节。
using MacAddress = std::array<uint8_t, 6>;
inline constexpr uint16_t kEtherTypeIpv4 = 0x0800;
inline constexpr uint16_t kEtherTypeArp = 0x0806;

/// @brief 已校验的无标签 Ethernet II 帧视图；底层帧须在使用期间保持有效。
class EthernetView {
public:
    static constexpr size_t kHeaderLength = 14;

    /// @brief 返回目的 MAC 地址。
    MacAddress destination() const noexcept;
    /// @brief 返回源 MAC 地址。
    MacAddress source() const noexcept;
    /// @brief 返回主机序 EtherType。
    uint16_t ether_type() const noexcept;
    /// @brief 借用二层头之后的所有字节，不裁剪链路层填充。
    std::span<const std::byte> payload() const noexcept;

private:
    /// @brief 借用已经验证头长和 EtherType 的帧，不复制数据。
    explicit EthernetView(std::span<const std::byte> frame) noexcept : m_frame(frame) {}
    /// @brief 验证固定头和 EtherType 后构造帧视图。
    friend std::expected<EthernetView, ParseError> parse_ethernet(std::span<const std::byte>) noexcept;

    std::span<const std::byte> m_frame;
};

/** @brief 从连续帧中解析无标签 Ethernet II 头，仅接收 IPv4 和 ARP EtherType。
 *  @return 成功返回借用 frame 的视图；帧头截断或 EtherType 不支持时返回解析错误。
 */
std::expected<EthernetView, ParseError> parse_ethernet(std::span<const std::byte> frame) noexcept;
/** @brief 写入二层头，不修改其后的载荷；ether_type 为主机序。
 *  @return 成功返回头部长度；缓冲区不足时返回 kTruncated 且不写入。
 */
std::expected<size_t, ParseError>
write_ethernet(std::span<std::byte> out, std::span<const uint8_t, 6> destination,
               std::span<const uint8_t, 6> source, uint16_t ether_type) noexcept;

} // namespace galay::dpdk

#endif
