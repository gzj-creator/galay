/** @file arp.cc
 *  @brief Ethernet/IPv4 ARP 编解码与邻居表的学习和过期处理。
 */
#include "arp.h"
#include "../common/binary.h"

namespace galay::dpdk::stack {

/// @brief 验证 Ethernet/IPv4 地址类型、长度和操作码，复制固定字段而不读取链路填充。
std::expected<ArpMessage, ParseError> parse_arp(std::span<const std::byte> payload) noexcept {
    if (payload.size() < ArpMessage::kWireSize) {
        return std::unexpected(ParseError{ParseErrorCode::kTruncated, static_cast<uint32_t>(payload.size())});
    }
    const auto operation = static_cast<ArpOperation>(read_be16(payload, 6));
    if (read_be16(payload, 0) != 1 || read_be16(payload, 2) != kEtherTypeIpv4 || read_be16(payload, 4) != 0x0604 ||
        (operation != ArpOperation::kRequest && operation != ArpOperation::kReply)) {
        return std::unexpected(ParseError{ParseErrorCode::kBadArpHeader, static_cast<uint16_t>(operation)});
    }
    return ArpMessage{operation, read_octets<6>(payload, 8), read_octets<4>(payload, 14),
                      read_octets<6>(payload, 18), read_octets<4>(payload, 24)};
}

/// @brief 校验目标容量和操作码后编码固定 ARP 字段，原样写入地址字节。
std::expected<size_t, ParseError> write_arp(std::span<std::byte> out, const ArpMessage& message) noexcept {
    if (out.size() < ArpMessage::kWireSize) {
        return std::unexpected(ParseError{ParseErrorCode::kTruncated, static_cast<uint32_t>(out.size())});
    }
    if (message.operation != ArpOperation::kRequest && message.operation != ArpOperation::kReply) {
        return std::unexpected(ParseError{ParseErrorCode::kBadArpHeader, static_cast<uint16_t>(message.operation)});
    }
    write_be16(out, 0, 1);
    write_be16(out, 2, kEtherTypeIpv4);
    write_be16(out, 4, 0x0604);
    write_be16(out, 6, static_cast<uint16_t>(message.operation));
    write_octets(out, 8, message.sender_mac);
    write_octets(out, 14, message.sender_ip);
    write_octets(out, 18, message.target_mac);
    write_octets(out, 24, message.target_ip);
    return ArpMessage::kWireSize;
}

/// @brief 过滤不接受的 IP 或 MAC，刷新现有记录；满表插入时淘汰任意一项。
bool ArpTable::learn(Ipv4Address address, MacAddress mac, uint64_t now) {
    if (m_capacity == 0 || address[0] == 0 || address[0] >= 224 || (mac[0] & 1) || mac == MacAddress{}) {
        return false;
    }
    const auto key = read_be32(std::as_bytes(std::span{address}), 0);
    const auto existing = m_entries.find(key);
    if (existing != m_entries.end()) {
        existing->second = {mac, now};
        return true;
    }
    if (m_entries.size() == m_capacity) {
        m_entries.erase(m_entries.begin());
    }
    return m_entries.try_emplace(key, Entry{mac, now}).second;
}

/// @brief 按上次观察时间检查有效期，查到过期记录时删除，不因读取续期。
std::optional<MacAddress> ArpTable::lookup(Ipv4Address address, uint64_t now) {
    const auto found = m_entries.find(read_be32(std::as_bytes(std::span{address}), 0));
    if (found == m_entries.end()) {
        return std::nullopt;
    }
    if (now - found->second.observed >= m_lifetime) {
        m_entries.erase(found);
        return std::nullopt;
    }
    return found->second.mac;
}

} // namespace galay::dpdk::stack
