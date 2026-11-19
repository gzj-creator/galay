/** @file arp_resolver.h
 *  @brief ARP 学习广播与有界待发送队列。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 只有更新消息跨核共享，不共享邻居表或 mbuf。
 */
#ifndef GALAY_DPDK_STACK_ARP_RESOLVER_H
#define GALAY_DPDK_STACK_ARP_RESOLVER_H

#include "arp.h"
#include "../core/queue_context.h"

namespace galay::dpdk::stack {

/// @brief 跨队列复制的邻居映射，只含地址，不持有 mbuf 或邻居表引用。
struct ArpUpdate {
    Ipv4Address address;
    MacAddress mac;
    /// @brief 将环消息大小补齐为 4 字节的倍数。
    std::array<uint8_t, 2> padding{};
};

/** @brief 为每个工作队列提供一个多生产者、单消费者更新环。
 *  @details 多个队列可并发 publish；每个 worker 仅由对应队列线程 receive。
 *  所有使用者停止后才能销毁广播对象。
 */
class ArpFanout {
public:
    /// @brief 用 name 作为环名的唯一前缀，为编号 [0, workers) 的队列创建更新环。
    static std::expected<ArpFanout, DpdkError> create(const std::string& name, uint16_t workers);
    /// @brief 转移更新环所有权；已有解析器借用时不可再移动。
    ArpFanout(ArpFanout&& other) noexcept;
    /// @brief 释放更新环，不等待使用它们的工作线程结束。
    ~ArpFanout();

    /// @brief 向除 sender 外的队列复制映射；返回未能入环的副本数，不等待也不重试。
    size_t publish(size_t sender, ArpUpdate update) noexcept;
    /// @brief 取出本队列的一条更新；环为空或编号越界时返回空。
    std::optional<ArpUpdate> receive(size_t worker) noexcept;

private:
    /// @brief 建立尚不持有更新环的对象，由 create 逐个创建并接管。
    ArpFanout() = default;

    std::vector<rte_ring*> m_rings;
};

/// @brief 单队列的邻居解析器；缓存映射，并暂存等待 ARP 解析的出站报文。
class ArpResolver {
public:
    /// @brief 指定本地地址和每秒 TSC 周期数；可选 fanout 须比本解析器活得更久。
    ArpResolver(Ipv4Address ip, MacAddress mac, uint64_t tsc_hz, ArpFanout* fanout = nullptr);

    /// @brief 更新本队列邻居表并尽力向其他队列广播；返回是否学习成功，不表示广播全部成功。
    bool learn(QueueContext& context, Ipv4Address ip, MacAddress mac);
    /// @brief 以 TSC 周期为时间戳查找本队列中的有效邻居；不发出请求。
    std::optional<MacAddress> lookup(Ipv4Address ip, uint64_t now) { return m_table.lookup(ip, now); }
    /** @brief 将已有 Ethernet 头的连续报文发往本链路下一跳，由解析器填写目的 MAC。
     *  @details 命中邻居表时进入 TX 批次；未命中时按需请求 ARP，并进入容量为 128 的待发队列。
     *  @return 成功接管 packet（可能尚待解析）；失败仍归调用者，但目的 MAC 可能已被改写。
     */
    std::expected<void, DpdkError> transmit(QueueContext& context, Ipv4Address next_hop, Mbuf&& packet);
    /// @brief 收取其他队列的更新并重试已解析的待发报文；释放等待至少一秒的报文。
    void on_tick(QueueContext& context);

    /// @brief 累计未能发布或未被本队列接受的更新数。
    uint64_t broadcast_drops() const noexcept { return m_broadcast_drops; }
    /// @brief 累计在待发队列中超时并释放的报文数，不包含入队被拒绝的报文。
    uint64_t pending_drops() const noexcept { return m_pending_drops; }

private:
    struct Pending {
        Ipv4Address address;
        Mbuf packet;
        uint64_t queued_at;
    };

    /// @brief 为下一跳分配并排入一条广播 ARP 请求，不修改待发列表。
    std::expected<void, DpdkError> solicit(QueueContext& context, Ipv4Address ip);
    /// @brief 以已解析地址填充二层目的 MAC；只有成功入队才转移报文所有权。
    std::expected<void, DpdkError> send_resolved(QueueContext& context, MacAddress mac, Mbuf&& packet);

    Ipv4Address m_ip;
    MacAddress m_mac;
    uint64_t m_second;
    ArpTable m_table;
    ArpFanout* m_fanout;
    std::vector<Pending> m_pending;
    uint64_t m_broadcast_drops = 0;
    uint64_t m_pending_drops = 0;
};

} // namespace galay::dpdk::stack

#endif
