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

struct Stats {
    uint64_t rx_packets = 0;
    uint64_t rx_noncontiguous = 0;
    uint64_t tx_packets = 0;
    uint64_t tx_rejected = 0;
    uint64_t tx_dropped = 0;
    uint64_t allocation_failures = 0;
};

struct TxBurst {
    uint64_t sent = 0;
    uint64_t dropped = 0;
};

struct PollIteration {
    uint16_t received = 0;
    TxBurst tx{};
};

} // namespace galay::dpdk

#endif
