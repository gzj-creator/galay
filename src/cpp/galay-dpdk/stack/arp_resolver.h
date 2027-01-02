/** @file arp_resolver.h
 *  @brief ARP 跨队列学习广播、默认网关路由、重传探测与平滑预刷新。
 *  @author galay-dpdk
 *  @version 2.0
 *  @details 支持同网段直连与跨网段默认网关；ARP 请求丢失按 250ms 自动重传，到期前自动单播续期。
 */
#ifndef GALAY_DPDK_STACK_ARP_RESOLVER_H
#define GALAY_DPDK_STACK_ARP_RESOLVER_H

#include "../core/queue_context.h"
#include <galay/cpp/galay-arp/protocol/arp.h>

#include <memory>
#include <string>

struct rte_ring;

namespace galay::dpdk::stack {

/// @brief IPv4 子网掩码与默认网关配置；gateway 为全零时仅支持同网段直连 ARP。
struct Ipv4RouteConfig {
    net::Ipv4Address netmask{255, 255, 255, 0};
    net::Ipv4Address gateway{};
};

/// @brief 跨队列复制的邻居映射或待核对应答，不持有 mbuf 或邻居表引用。
struct ArpUpdate {
    net::Ipv4Address address;
    net::MacAddress mac;
    /// @brief 候选应答仅允许发起队列按请求时间窗确认，再广播已确认的映射。
    bool requires_solicitation = false;
    uint64_t received_at = 0;
};

namespace detail {
struct ArpFanoutState {
    std::vector<rte_ring*> rings;
    ~ArpFanoutState();
};
} // namespace detail

/** @brief 为每个工作队列提供一个多生产者、单消费者更新环。
 *  @details 内部使用共享稳定状态持有 rte_ring* 数组，移动 ArpFanout 不会导致已绑定的解析器悬垂。
 */
class ArpFanout {
public:
    /// @brief 用 name 作为环名唯一前缀，在指定 NUMA 节点为 [0, workers) 队列创建更新环。
    static std::expected<ArpFanout, DpdkError> create(const std::string& name, uint16_t workers,
                                                      int socket_id = -1);
    /// @brief 转移更新环所有权，已关联解析器仍安全有效。
    ArpFanout(ArpFanout&& other) noexcept = default;
    ArpFanout& operator=(ArpFanout&&) = delete;
    ~ArpFanout() = default;

    /// @brief 向除 sender 外的队列复制映射；返回未能入环的副本数，不等待也不重试。
    size_t publish(size_t sender, ArpUpdate update) noexcept;
    /// @brief 取出本队列的一条更新；环为空或编号越界时返回空。
    std::optional<ArpUpdate> receive(size_t worker) noexcept;

private:
    friend class ArpResolver;

    explicit ArpFanout(std::shared_ptr<detail::ArpFanoutState> state) noexcept : m_state(std::move(state)) {}

    std::shared_ptr<detail::ArpFanoutState> m_state;
};

/// @brief 单队列邻居解析器：支持默认网关选路、MAC epoch 缓存、ARP 250ms 重传与 45s 单播预刷新。
class ArpResolver {
public:
    /// @brief 指定本地地址、MAC、TSC 频率、可选跨队列广播器及子网/网关路由配置。
    ArpResolver(net::Ipv4Address ip, net::MacAddress mac, uint64_t tsc_hz, ArpFanout* fanout = nullptr,
                Ipv4RouteConfig route = {});

    /// @brief 返回本解析器绑定的本地 IPv4 地址与 MAC 地址。
    net::Ipv4Address address() const noexcept { return m_ip; }
    net::MacAddress mac() const noexcept { return m_mac; }

    /// @brief 按子网掩码与默认网关解析目的 IP 的二层下一跳地址，无路由时返回全零。
    net::Ipv4Address resolve_next_hop(net::Ipv4Address destination) const noexcept;
    /// @brief 判断某 IPv4 地址是否为合法的同子网邻居或已配置默认网关（拒绝 127.0.0.0/8、本机地址与跨网段非网关地址）。
    bool is_valid_neighbor(net::Ipv4Address ip) const noexcept;
    /// @brief 判断某邻居当前是否处于活跃缓存或正在等待本队列 ARP 请求应答（拒绝未请求的伪造新邻居 ARP Reply）。
    bool is_solicited_or_known(net::Ipv4Address ip, uint64_t now) noexcept;
    /// @brief 本队列可确认单播应答时学习并返回 true，否则转交其他队列核对。
    bool learn_reply(QueueContext& context, net::Ipv4Address ip, net::MacAddress mac);
    /// @brief 更新本队列邻居表并尽力向其他队列广播；返回是否学习成功。
    bool learn(QueueContext& context, net::Ipv4Address ip, net::MacAddress mac);
    /// @brief 仅当邻居已在本队列表内有效时原地更新 MAC 与可达时间并广播（RFC 826 Merge_flag，支持 VRRP 免费 ARP 秒级切换）。
    bool update_existing(QueueContext& context, net::Ipv4Address ip, net::MacAddress mac);
    /// @brief 上层双向确认（例如收到合法 TCP ACK）后刷新对应下一跳邻居的可达时间戳。
    void confirm_reachable(net::Ipv4Address destination, uint64_t now) noexcept;
    /// @brief 以 TSC 周期为时间戳查找本队列中的有效邻居；不发出请求。
    std::optional<net::MacAddress> lookup(net::Ipv4Address ip, uint64_t now) noexcept {
        return m_table.lookup(ip, now);
    }
    /// @brief 借用底层邻居表（供连接缓存校验 epoch）。
    const arp::ArpTable& table() const noexcept { return m_table; }
    /// @brief 判断当前是否存在待冲刷的 ARP 待发报文（供上层快速路径守卫 FIFO 顺序）。
    bool has_pending() const noexcept { return !m_pending.empty(); }

    /** @brief 解析目的 IP 的下一跳 MAC；若命中且接近到期，自动触发一次后台单播预刷新。
     *  @return 命中且该下一跳无排队待发报文时返回 MAC、当前表 epoch 和进入预刷新期的时间；否则返回空。
     */
    arp::ArpLookupResult resolve_for_tx(QueueContext& context, net::Ipv4Address destination);

    /** @brief 将已有 Ethernet 头的连续或多段报文发往目的 IP，由解析器选路并填写目的 MAC。
     *  @details 命中邻居表时直接提交 TX 批次；未命中时发起 ARP 请求并暂存于有界待发队列。
     *  @return 成功接管 packet（可能尚待解析）；失败仍归调用者，但目的 MAC 可能已被改写。
     */
    std::expected<void, DpdkError> transmit(QueueContext& context, net::Ipv4Address destination, Mbuf&& packet);
    /// @brief 收取跨队列 ARP 更新、按 250ms 重试丢失的 ARP 请求并释放超过 1 秒的超时报文。
    void on_tick(QueueContext& context);

    /// @brief 累计未能发布或未被本队列接受的更新数。
    uint64_t broadcast_drops() const noexcept { return m_broadcast_drops; }
    /// @brief 累计在待发队列中超时并释放的报文数，不包含入队被拒绝的报文。
    uint64_t pending_drops() const noexcept { return m_pending_drops; }
    /// @brief 累计后台单播预刷新请求未能入队的次数。
    uint64_t refresh_drops() const noexcept { return m_refresh_drops; }
    /// @brief 累计通过上层双向确认成功续期邻居的次数。
    uint64_t reachable_confirmations() const noexcept { return m_reachable_confirmations; }

private:
    struct Pending {
        net::Ipv4Address address;
        Mbuf packet;
        uint64_t queued_at;
    };
    struct SolicitTracker {
        net::Ipv4Address address;
        uint64_t first_solicited;
        uint64_t last_solicited;
        uint64_t last_queued;
        uint8_t attempts;
    };

    /// @brief 使用 TX 头池分配并排入广播或单播 ARP 请求。
    std::expected<void, DpdkError> solicit(QueueContext& context, net::Ipv4Address ip,
                                          std::optional<net::MacAddress> unicast_target = std::nullopt);
    /// @brief 填写二层目的 MAC 并提交给队列；仅成功入队才转移报文所有权。
    std::expected<void, DpdkError> send_resolved(QueueContext& context, net::MacAddress mac, Mbuf&& packet);
    bool within_solicitation_window(const SolicitTracker& tracker, uint64_t now) const noexcept;
    void record_solicitation(net::Ipv4Address ip, uint64_t now, uint8_t attempts) noexcept;
    void erase_solicitation(net::Ipv4Address ip) noexcept;
    bool has_pending_for(net::Ipv4Address ip) const noexcept;
    bool flush_pending_for(QueueContext& context, net::MacAddress mac, net::Ipv4Address ip);

    net::Ipv4Address m_ip;
    net::MacAddress m_mac;
    Ipv4RouteConfig m_route;
    uint64_t m_second;
    uint64_t m_retry_interval;
    arp::ArpTable m_table;
    std::shared_ptr<detail::ArpFanoutState> m_fanout;
    std::vector<Pending> m_pending;
    std::vector<SolicitTracker> m_solicitations;
    uint64_t m_broadcast_drops = 0;
    uint64_t m_pending_drops = 0;
    uint64_t m_refresh_drops = 0;
    uint64_t m_reachable_confirmations = 0;
};

} // namespace galay::dpdk::stack

#endif
