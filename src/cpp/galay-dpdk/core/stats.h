/** @file stats.h
 *  @brief 轮询队列的本地计数器。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 只允许队列拥有者读取和修改。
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
