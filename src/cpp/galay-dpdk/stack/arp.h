/** @file arp.h
 *  @brief Ethernet/IPv4 ARP 报文与本地邻居表。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 学习及查找由同一个队列线程执行。
 */
#ifndef GALAY_DPDK_STACK_ARP_H
#define GALAY_DPDK_STACK_ARP_H

#include "../protocol/ethernet.h"
#include "../protocol/ipv4.h"

#include <optional>
#include <unordered_map>

namespace galay::dpdk::stack {

/// @brief 支持的 ARP 操作码，对应线路上的请求与应答。
enum class ArpOperation : uint16_t { kRequest = 1, kReply = 2 };

/// @brief Ethernet/IPv4 ARP 的主机侧字段；地址按线路字节顺序保存。
struct ArpMessage {
    static constexpr size_t kWireSize = 28;
    ArpOperation operation;
    MacAddress sender_mac;
    Ipv4Address sender_ip;
    MacAddress target_mac;
    Ipv4Address target_ip;
};

/// @brief 解析 Ethernet 载荷中的 ARP 请求或应答；忽略固定长度之后的填充。
std::expected<ArpMessage, ParseError> parse_arp(std::span<const std::byte> payload) noexcept;
/// @brief 写入 28 字节 ARP 载荷，不含 Ethernet 头；目标过短或操作码不支持时返回错误。
std::expected<size_t, ParseError> write_arp(std::span<std::byte> out, const ArpMessage& message) noexcept;

/// @brief 有容量和生存期限制的单线程邻居表；所有时间值使用同一单调时钟和单位。
class ArpTable {
public:
    /// @brief 指定表项生存期和容量；容量为 0 时不学习表项。
    explicit ArpTable(uint64_t lifetime, size_t capacity = 256) : m_lifetime(lifetime), m_capacity(capacity) {}

    /// @brief 记录或刷新有效映射；拒绝无效地址。新表项遇到满表时淘汰任意一项，不按访问顺序淘汰。
    bool learn(Ipv4Address address, MacAddress mac, uint64_t now);
    /// @brief 查找有效 MAC；无表项或表项已过期时返回空，并移除查到的过期项。
    std::optional<MacAddress> lookup(Ipv4Address address, uint64_t now);

private:
    struct Entry {
        MacAddress mac;
        uint64_t observed;
    };

    uint64_t m_lifetime;
    size_t m_capacity;
    std::unordered_map<uint32_t, Entry> m_entries;
};

} // namespace galay::dpdk::stack

#endif
