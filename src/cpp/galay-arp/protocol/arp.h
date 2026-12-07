/** @file arp.h
 *  @brief Ethernet/IPv4 ARP 报文与零堆分配 LRU 邻居表。
 *  @author galay-arp
 *  @version 2.0
 *  @details 构造后零堆分配；支持可达确认续期、到期前预刷新提示与 epoch 缓存校验。
 */
#ifndef GALAY_ARP_PROTOCOL_ARP_H
#define GALAY_ARP_PROTOCOL_ARP_H

#include <galay/cpp/galay-net/protocol/ethernet.h>
#include <galay/cpp/galay-net/protocol/ipv4.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace galay::arp {

/// @brief 支持的 ARP 操作码，对应线路上的请求与应答。
enum class ArpOperation : uint16_t { kRequest = 1, kReply = 2 };

/// @brief Ethernet/IPv4 ARP 的主机侧字段；地址按线路字节顺序保存。
struct ArpMessage {
    static constexpr size_t kWireSize = 28;
    ArpOperation operation;
    net::MacAddress sender_mac;
    net::Ipv4Address sender_ip;
    net::MacAddress target_mac;
    net::Ipv4Address target_ip;
};

/// @brief 解析 Ethernet 载荷中的 ARP 请求或应答；忽略固定长度之后的填充。
std::expected<ArpMessage, net::ParseError> parse_arp(std::span<const std::byte> payload) noexcept;
/// @brief 写入 28 字节 ARP 载荷，不含 Ethernet 头；目标过短或操作码不支持时返回错误。
std::expected<size_t, net::ParseError> write_arp(std::span<std::byte> out, const ArpMessage& message) noexcept;

/// @brief 邻居查找结果，包含 MAC、预刷新建议、表版本和缓存重查时间。
struct ArpLookupResult {
    std::optional<net::MacAddress> mac{};
    bool should_refresh = false;
    uint64_t epoch = 0;
    /// @brief 到达该时刻后应重新查表；无有效表项时为 0。
    uint64_t refresh_at = 0;
};

/// @brief 有容量和生存期限制的单线程预分配 LRU 邻居表；所有时间值使用同一单调时钟和单位。
class ArpTable {
public:
    /// @brief 指定表项生存期和容量；容量为 0 时不学习表项。
    explicit ArpTable(uint64_t lifetime, size_t capacity = 256);

    /// @brief 记录或刷新有效映射；满表时优先淘汰最久未访问（LRU）表项。
    bool learn(net::Ipv4Address address, net::MacAddress mac, uint64_t now) noexcept;
    /// @brief 仅在目标 IP 已存在且未过期时原地更新其 MAC 与时间戳（RFC 826 Merge_flag，防免费 ARP 污染新表项）。
    bool update_existing(net::Ipv4Address address, net::MacAddress mac, uint64_t now) noexcept;
    /// @brief 查找有效 MAC；无表项或已过期时返回空，并移除过期项。
    std::optional<net::MacAddress> lookup(net::Ipv4Address address, uint64_t now) noexcept;
    /// @brief 查找有效 MAC 并返回预刷新建议与当前 epoch（接近 75% 生存期时建议单播续期）。
    ArpLookupResult lookup_status(net::Ipv4Address address, uint64_t now) noexcept;
    /// @brief 上层双向确认（如收到合法 TCP ACK）后无成本续期已有邻居的可达时间，不递增 epoch。
    bool confirm_reachable(net::Ipv4Address address, uint64_t now) noexcept;
    /// @brief 返回邻居表版本号；仅在 MAC 变化、淘汰或过期删除时递增，供连接缓存校验。
    uint64_t epoch() const noexcept { return m_epoch; }
    /// @brief 返回当前活跃表项数量。
    size_t size() const noexcept { return m_size; }

private:
    static constexpr uint32_t kEmpty = std::numeric_limits<uint32_t>::max();
    static constexpr uint32_t kTombstone = std::numeric_limits<uint32_t>::max() - 1;

    struct Node {
        uint32_t ip = 0;
        net::MacAddress mac{};
        uint64_t observed = 0;
        uint64_t last_refresh_hint = 0;
        uint32_t prev = kEmpty;
        uint32_t next = kEmpty;
        uint32_t bucket = kEmpty;
        bool active = false;
    };

    uint32_t find_slot(uint32_t key) const noexcept;
    void insert_bucket(uint32_t key, uint32_t slot) noexcept;
    void remove_slot(uint32_t slot) noexcept;
    void touch_lru(uint32_t slot) noexcept;
    void unlink_lru(uint32_t slot) noexcept;
    void push_front_lru(uint32_t slot) noexcept;
    void rebuild_index() noexcept;

    uint64_t m_lifetime = 0;
    size_t m_capacity = 0;
    size_t m_size = 0;
    size_t m_tombstones = 0;
    uint64_t m_epoch = 1;
    uint32_t m_lru_head = kEmpty;
    uint32_t m_lru_tail = kEmpty;
    uint32_t m_free_head = kEmpty;
    std::vector<Node> m_nodes;
    std::vector<uint32_t> m_buckets;
};

} // namespace galay::arp

#endif
