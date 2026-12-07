/** @file stats.h
 *  @brief 轮询队列本地计数器、端口硬件统计与链路状态。
 *  @author galay-dpdk
 *  @version 2.0
 *  @details 队列本地统计只允许队列拥有者读取和修改；硬件统计通过 Port::hardware_stats 查询。
 */
#ifndef GALAY_DPDK_CORE_STATS_H
#define GALAY_DPDK_CORE_STATS_H

#include <cstdint>

namespace galay::dpdk {

/// @brief 队列累计计数；只包含从该上下文经过的收发与分配操作。
struct Stats {
    /// @brief PMD 返回的报文数，包含随后被丢弃的非连续报文。
    uint64_t rx_packets = 0;
    /// @brief RX 中因不是单分段而释放的报文数。
    uint64_t rx_noncontiguous = 0;
    /// @brief PMD 接受的 TX 报文数，不代表已经在链路上发送。
    uint64_t tx_packets = 0;
    /// @brief send 未接管的报文数，例如本地批次已满。
    uint64_t tx_rejected = 0;
    /// @brief 报文池拒绝分配的次数（例如池耗尽或长度越界）。
    uint64_t allocation_failures = 0;
    /// @brief 由跨线程无锁 MPSC 回收环转交本轮询线程批量释放回 L1 cache 的 mbuf 数。
    uint64_t async_mbuf_returns = 0;
};

/// @brief 端口级 PMD 硬件统计快照（对应 rte_eth_stats）。
struct PortHardwareStats {
    uint64_t rx_packets = 0;
    uint64_t tx_packets = 0;
    uint64_t rx_bytes = 0;
    uint64_t tx_bytes = 0;
    /// @brief 因硬件 RX 队列满而被网卡直接丢弃的包数（imissed）。
    uint64_t rx_missed = 0;
    /// @brief 因 RX 报文池耗尽而无法补包丢弃的次数（rx_nombuf）。
    uint64_t rx_nombuf = 0;
    uint64_t rx_errors = 0;
    uint64_t tx_errors = 0;
};

/// @brief 端口物理链路状态快照（对应 rte_eth_link）。
struct PortLinkStatus {
    bool link_up = false;
    bool full_duplex = false;
    uint32_t speed_mbps = 0;
};

/// @brief PMD 接受的报文数及提交后仍在本地批次中的报文数。
struct TxBurst {
    uint64_t sent = 0;
    uint16_t pending = 0;
};

/// @brief 单轮轮询结果：交付的 RX、本轮发送总数及轮末待提交数。
struct PollIteration {
    uint16_t received = 0;
    TxBurst tx{};
};

} // namespace galay::dpdk

#endif
